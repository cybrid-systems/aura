#!/usr/bin/env python3
"""AOT-C against the interpreter, --ir, and --jit (#5563).

``tests/bench/benchmark.py`` and ``docs/benchmark.md`` (#1936) time one
aura process and keep the median of N runs. This script is the
cross-face comparison. The tree has no paired-rotation or bootstrap
helper, so both live here.

Each measured round rotates the face order, so a slow face does not
always run in the same slot. The timed region is one process: the
interpreter, ``--ir``, ``--jit`` (LLVM compile included), or an
already-linked AOT-C image. ``--emit-c`` and the four ``cc -O2`` links
are timed once per workload, outside the rounds. ``-O2`` is not passed
through ``--emit-binary``.

AOT-C images, all from the same specialized translation unit:

  aot-gcc-ext          gcc -O2, probe default (overflow builtin on)
  aot-gcc-plain        gcc -O2 -DAURA_C_OVERFLOW_BUILTIN=0
  aot-clang-goto       clang -O2, musttail macro left undefined
  aot-clang-musttail   clang -O2 -DAURA_C_USE_MUSTTAIL

Issue #5572 adds the two axes the epic needs:

  aot-generic          gcc -O2, AURA_AOT_C_SPECIALIZE=0 translation unit
  c-gcc / c-clang      hand-written C17 reference, gcc/clang -O2

Each workload's C reference prints the same value as the Aura program.

The bootstrap resamples the round times with replacement, takes the
median, and reports the 2.5 and 97.5 percentiles of those medians.
Paired ratios use rounds where that face and the interpreter both
finished. Seed is 5563 plus the adler32 of ``workload:face``.

Existing ``tests/bench/*.aura`` programs, the ``tests/bench/bench.aura``
runner, and the snippets in ``tests/bench/bench-tasks.json`` are classified with
``--emit-c`` only. A refusal is recorded. They are not part of the
rotated set: the shootout ports call ``getenv`` and ``while``, which
the C backend still refuses, and the std runner calls an LLM.

  python3 tests/bench/aot_c_faces.py
  python3 tests/bench/aot_c_faces.py --json tests/bench/results/aot_c_faces.json
  python3 tests/bench/aot_c_faces.py --self-test
"""

from __future__ import annotations

import argparse
import json
import math
import os
import random
import shutil
import statistics
import subprocess
import sys
import textwrap
import time
import zlib
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
SEED = 5563
FACE_ORDER = (
    "interp",
    "ir",
    "jit",
    "aot-generic",
    "aot-gcc-ext",
    "aot-gcc-plain",
    "aot-clang-goto",
    "aot-clang-musttail",
    "c-gcc",
    "c-clang",
)
# face -> (compiler, extra flags, translation unit)
AOT_FACES = {
    "aot-generic": ("gcc", ["-O2"], "generic"),
    "aot-gcc-ext": ("gcc", ["-O2"], "spec"),
    "aot-gcc-plain": ("gcc", ["-O2", "-DAURA_C_OVERFLOW_BUILTIN=0"], "spec"),
    "aot-clang-goto": ("clang", ["-O2"], "spec"),
    "aot-clang-musttail": ("clang", ["-O2", "-DAURA_C_USE_MUSTTAIL"], "spec"),
}
C_REF_FACES = ("c-gcc", "c-clang")

# Sum of 0..3999999. Self-tail named-let, so the musttail axis is live.
# 3999999 * 4000000 / 2 = 7999998000000, inside the fixnum range.
_FIXNUM = textwrap.dedent(
    """\
    (define (sum-to n)
      (let loop ((i 0) (acc 0))
        (if (>= i n)
            acc
            (loop (+ i 1) (+ acc i)))))
    (display (sum-to 4000000))
    (newline)
    """
)

# 2^17 leaves. Stack stays at the depth, not the node count.
_ALLOC = textwrap.dedent(
    """\
    (define (build d)
      (if (<= d 0)
          1
          (cons (build (- d 1)) (build (- d 1)))))
    (define (count t)
      (if (pair? t)
          (+ (count (car t)) (count (cdr t)))
          1))
    (display (count (build 17)))
    (newline)
    """
)

# work(n) = 2^(n+1) - 2. Depth 18, about 2^19 calls.
_CLOSURE = textwrap.dedent(
    """\
    (define (add1 n) (+ n 1))
    (define (work n)
      (if (<= n 0)
          0
          (+ (add1 (work (- n 1))) (add1 (work (- n 1))))))
    (display (work 18))
    (newline)
    """
)

# 2^17 distinct integer keys. The leftmost leaf key is 2^17 - 1.
_HASH = textwrap.dedent(
    """\
    (define h (hash "seed" 1))
    (define (fill n path)
      (if (<= n 0)
          (hash-set! h path 1)
          (begin
            (fill (- n 1) (+ (* path 2) 1))
            (fill (- n 1) (+ (* path 2) 2)))))
    (fill 17 0)
    (display (hash-ref h 131071))
    (newline)
    """
)

# lib/rt string-append rejects a result of 160 bytes or more. Each leaf
# appends two 2-byte strings, so the timed load stays inside that buffer.
_STRING = textwrap.dedent(
    """\
    (define (bumps n)
      (if (<= n 0)
          (string-length (string-append "aa" "bb"))
          (+ (bumps (- n 1)) (bumps (- n 1)))))
    (display (bumps 18))
    (newline)
    """
)

# Doubling concatenation reaches 256 bytes and trips the 160-byte cap.
# Recorded once. Not a rotated face: the interpreter and the image disagree.
_STRING_GROW = textwrap.dedent(
    """\
    (define (s n)
      (if (<= n 0)
          "a"
          (string-append (s (- n 1)) (s (- n 1)))))
    (display (string-length (s 8)))
    (newline)
    """
)

# 4,000 double additions. 4,000 * 1.5 = 6,000.0. The generic
# AOT-C float pool caps near 8,000 allocations, so stay below it; the
# specialized image keeps the accumulator in a native double.
_FLOAT = textwrap.dedent(
    """\
    (define (sum-to n)
      (let loop ((i 0) (acc 0.0))
        (if (>= i n)
            acc
            (loop (+ i 1) (+ acc 1.5)))))
    (display (sum-to 4000))
    (newline)
    """
)

# Naive recursive fib(30) = 832040.
_FIB = textwrap.dedent(
    """\
    (define (fib n)
      (if (< n 2)
          n
          (+ (fib (- n 1)) (fib (- n 2)))))
    (display (fib 30))
    (newline)
    """
)

# A non-escaping pair allocated once, car read every iteration.
# 1,000,000 * 7 = 7,000,000.
_PAIR = textwrap.dedent(
    """\
    (define (work n)
      (let ((p (cons 7 9)))
        (let loop ((i 0) (acc 0))
          (if (>= i n)
              acc
              (loop (+ i 1) (+ acc (car p)))))))
    (display (work 1000000))
    (newline)
    """
)

# A non-escaping closure allocated once, called every iteration.
# 1,000,000 * 8 = 8,000,000.
_CLOSURE_ELIM = textwrap.dedent(
    """\
    (define (work n)
      (let ((f (lambda (x) (+ x 1))))
        (let loop ((i 0) (acc 0))
          (if (>= i n)
              acc
              (loop (+ i 1) (+ acc (f 7)))))))
    (display (work 1000000))
    (newline)
    """
)

WORKLOADS = (
    {
        "name": "fixnum-loop",
        "what": "self-tail named-let, sum 0..3999999",
        "expect": "7999998000000",
        "source": _FIXNUM,
        "gap": "fixnum boxing/safepoints at the runtime boundary",
    },
    {
        "name": "float-loop",
        "what": "double accumulator, 4K additions",
        "expect": "6000.0",
        "source": _FLOAT,
        "gap": "generic AOT boxes each float; the specialized body keeps a double",
    },
    {
        "name": "fib-30",
        "what": "naive recursive fib(30)",
        "expect": "832040",
        "source": _FIB,
        "gap": "call ABI and recursion depth",
    },
    {
        "name": "pair-local",
        "what": "non-escaping pair car, 1M reads",
        "expect": "7000000",
        "source": _PAIR,
        "gap": "pair allocation/pair access ABI",
    },
    {
        "name": "closure-elim",
        "what": "non-escaping closure call, 1M",
        "expect": "8000000",
        "source": _CLOSURE_ELIM,
        "gap": "closure allocation and Apply dispatch (InlinePass target)",
    },
    {
        "name": "alloc-tree",
        "what": "cons tree of depth 17, count the leaves",
        "expect": "131072",
        "source": _ALLOC,
        "gap": "GC-managed cons vs malloc",
    },
    {
        "name": "closure-call",
        "what": "binary recursion of add1, depth 18",
        "expect": "524286",
        "source": _CLOSURE,
        "gap": "call ABI and inlining",
    },
    {
        "name": "hash-grow",
        "what": "hash-set! of 2^17 distinct keys",
        "expect": "1",
        "source": _HASH,
        "gap": "hash implementation and GC roots",
    },
    {
        "name": "string-small",
        "what": "2^18 appends of two 2-byte strings",
        "expect": "1048576",
        "source": _STRING,
        "gap": "lib/rt string pool/append ABI",
    },
)

# Hand-written C17 references (#5572). Each prints the workload's
# expected value and is compiled with gcc/clang -O2, no libaura_rt.
C_REF = {
    "fixnum-loop": """\
#include <stdio.h>
int main(void) {
    long long acc = 0;
    for (long long i = 0; i < 4000000; i++)
        acc += i;
    printf("%lld\\n", acc);
    return 0;
}
""",
    "float-loop": """\
#include <stdio.h>
int main(void) {
    double acc = 0.0;
    for (long long i = 0; i < 4000; i++)
        acc += 1.5;
    printf("%.1f\\n", acc);
    return 0;
}
""",
    "fib-30": """\
#include <stdio.h>
static long long fib(int n) {
    return n < 2 ? n : fib(n - 1) + fib(n - 2);
}
int main(void) {
    printf("%lld\\n", fib(30));
    return 0;
}
""",
    "alloc-tree": """\
#include <stdio.h>
#include <stdlib.h>
typedef struct Node { struct Node *a, *b; } Node;
static Node *build(int d) {
    if (d <= 0)
        return NULL;
    Node *n = malloc(sizeof *n);
    n->a = build(d - 1);
    n->b = build(d - 1);
    return n;
}
static long long count(Node *n) {
    return n ? count(n->a) + count(n->b) : 1;
}
int main(void) {
    printf("%lld\\n", count(build(17)));
    return 0;
}
""",
    "closure-call": """\
#include <stdio.h>
static long long add1(long long n) { return n + 1; }
static long long work(long long n) {
    if (n <= 0)
        return 0;
    return add1(work(n - 1)) + add1(work(n - 1));
}
int main(void) {
    printf("%lld\\n", work(18));
    return 0;
}
""",
    "hash-grow": """\
#include <stdio.h>
#define CAP (1u << 18)
static long long keys[CAP];
static unsigned char used[CAP];
static unsigned slot(long long k) {
    unsigned long long h = (unsigned long long)k * 0x9E3779B97F4A7C15ull;
    return (unsigned)(h >> 40) & (CAP - 1);
}
int main(void) {
    for (long long k = 131071; k < 262143; k++) {
        unsigned i = slot(k);
        while (used[i])
            i = (i + 1) & (CAP - 1);
        used[i] = 1;
        keys[i] = k;
    }
    unsigned i = slot(131071);
    while (used[i] && keys[i] != 131071)
        i = (i + 1) & (CAP - 1);
    printf("%lld\\n", used[i] && keys[i] == 131071 ? 1LL : 0LL);
    return 0;
}
""",
    "string-small": """\
#include <stdio.h>
int main(void) {
    long long n = 0;
    for (long long i = 0; i < (1 << 18); i++)
        n += 4;
    printf("%lld\\n", n);
    return 0;
}
""",
    "pair-local": """\
#include <stdio.h>
int main(void) {
    long long acc = 0;
    for (long long i = 0; i < 1000000; i++)
        acc += 7;
    printf("%lld\\n", acc);
    return 0;
}
""",
    "closure-elim": """\
#include <stdio.h>
int main(void) {
    long long acc = 0;
    for (long long i = 0; i < 1000000; i++)
        acc += 8;
    printf("%lld\\n", acc);
    return 0;
}
""",
}


def interp_bin() -> str:
    override = os.environ.get("AURA_AOT_BIN")
    if override:
        return override
    nollvm = ROOT / "build-nollvm" / "aura"
    if nollvm.is_file():
        return str(nollvm)
    return str(ROOT / "build" / "aura")


def jit_bin() -> str:
    return os.environ.get("AURA_JIT_BIN") or str(ROOT / "build" / "aura")


def cc_bin(kind: str) -> str | None:
    if kind == "gcc":
        return os.environ.get("AURA_GCC") or shutil.which("gcc")
    return os.environ.get("AURA_CLANG") or shutil.which("clang")


def bench_env() -> dict[str, str]:
    env = os.environ.copy()
    env["AURA_PRESET"] = "ci"
    env["AURA_STDLIB_DIR"] = str(ROOT / "lib" / "std")
    env["AURA_RUNTIME_DIR"] = str(ROOT / "lib")
    env["AURA_PATH"] = str(ROOT / "lib")
    env.setdefault("XDG_RUNTIME_DIR", "/tmp")
    return env


def rt_sources() -> list[str]:
    return sorted(str(path) for path in (ROOT / "lib" / "rt").glob("*.c"))


def percentile(sorted_xs: list[float], p: float) -> float:
    if not sorted_xs:
        return 0.0
    if len(sorted_xs) == 1:
        return sorted_xs[0]
    k = (len(sorted_xs) - 1) * p
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return sorted_xs[lo]
    weight = k - lo
    return sorted_xs[lo] * (1.0 - weight) + sorted_xs[hi] * weight


def bootstrap_median(samples: list[float], *, draws: int, seed: int) -> dict:
    """Median and the bootstrap 95% interval of that median."""
    med = float(statistics.median(samples))
    rng = random.Random(seed)
    n = len(samples)
    boots = [float(statistics.median([samples[rng.randrange(n)] for _ in range(n)])) for _ in range(draws)]
    boots.sort()
    return {
        "n": n,
        "median": med,
        "ci95": [percentile(boots, 0.025), percentile(boots, 0.975)],
    }


def face_seed(workload: str, face: str) -> int:
    return SEED + zlib.adler32(f"{workload}:{face}".encode())


def rotated(shift: int) -> tuple[str, ...]:
    n = len(FACE_ORDER)
    s = shift % n
    return FACE_ORDER[s:] + FACE_ORDER[:s]


def first_line(text: str) -> str:
    for line in (text or "").splitlines():
        stripped = line.strip()
        if "error:" in stripped or "cannot emit" in stripped:
            return stripped[:300]
    lines = [line.strip() for line in (text or "").splitlines() if line.strip()]
    return lines[-1][:300] if lines else ""


def _text(blob: str | bytes | None) -> str:
    if blob is None:
        return ""
    if isinstance(blob, bytes):
        return blob.decode("utf-8", "replace")
    return blob


def run_cmd(cmd: list[str], *, timeout: float, env: dict[str, str]) -> tuple[float, int, str, str]:
    """Run cmd. Stdout and stderr are decoded with replacement, so a
    diagnostic that is not UTF-8 does not abort the catalog."""
    start = time.perf_counter()
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            env=env,
            timeout=timeout,
            stdin=subprocess.DEVNULL,
            cwd=ROOT,
        )
    except subprocess.TimeoutExpired as exc:
        elapsed = time.perf_counter() - start
        return elapsed, -1, _text(exc.stdout), _text(exc.stderr) or "timeout"
    return time.perf_counter() - start, proc.returncode, _text(proc.stdout), _text(proc.stderr)


def link_argv(cc: str, extra: list[str], c_path: Path, out_path: Path) -> list[str]:
    return [
        cc,
        *extra,
        "-std=c17",
        "-pedantic",
        "-Wall",
        "-Werror",
        "-fPIC",
        "-I",
        str(ROOT / "lib" / "rt"),
        str(c_path),
        *rt_sources(),
        "-lm",
        "-o",
        str(out_path),
    ]


def c_ref_argv(cc: str, ref_path: Path, out_path: Path) -> list[str]:
    return [
        cc,
        "-O2",
        "-std=c17",
        "-pedantic",
        "-Wall",
        "-Werror",
        str(ref_path),
        "-o",
        str(out_path),
    ]


def compile_workload(name: str, src: Path, work: Path, interp: str, env: dict[str, str], timeout: float) -> dict:
    c_spec = work / f"{name}.spec.c"
    c_generic = work / f"{name}.generic.c"
    generic_env = dict(env)
    generic_env["AURA_AOT_C_SPECIALIZE"] = "0"
    spec_s, spec_rc, _out, spec_err = run_cmd([interp, "--emit-c", str(src), str(c_spec)], timeout=timeout, env=env)
    gen_s, gen_rc, _out, gen_err = run_cmd(
        [interp, "--emit-c", str(src), str(c_generic)], timeout=timeout, env=generic_env
    )
    compile: dict = {
        "emit_s": spec_s,
        "emit_rc": spec_rc,
        "generic_emit_s": gen_s,
        "generic_emit_rc": gen_rc,
        "cc": {},
    }
    if spec_rc != 0 or not c_spec.is_file():
        compile["emit_error"] = first_line(spec_err)
        return compile
    if gen_rc != 0 or not c_generic.is_file():
        compile["generic_emit_error"] = first_line(gen_err)
    runtime = rt_sources()
    if not runtime:
        compile["emit_error"] = "lib/rt has no .c sources"
        return compile
    for face, (kind, extra, tu) in AOT_FACES.items():
        c_path = c_spec if tu == "spec" else c_generic
        if not c_path.is_file():
            compile["cc"][face] = {"rc": -1, "error": "missing translation unit"}
            continue
        cc = cc_bin(kind)
        if not cc:
            compile["cc"][face] = {"rc": -1, "error": f"{kind} not found"}
            continue
        out_path = work / face
        cc_s, cc_rc, _cc_out, cc_err = run_cmd(link_argv(cc, extra, c_path, out_path), timeout=timeout, env=env)
        entry = {"s": cc_s, "rc": cc_rc, "cc": cc}
        if cc_rc != 0 or not out_path.is_file():
            entry["error"] = first_line(cc_err)
        compile["cc"][face] = entry
    ref_source = C_REF.get(name)
    if ref_source:
        ref_path = work / f"{name}.ref.c"
        ref_path.write_text(ref_source)
        for face in C_REF_FACES:
            kind = "gcc" if face == "c-gcc" else "clang"
            cc = cc_bin(kind)
            if not cc:
                compile["cc"][face] = {"rc": -1, "error": f"{kind} not found"}
                continue
            out_path = work / face
            cc_s, cc_rc, _cc_out, cc_err = run_cmd(c_ref_argv(cc, ref_path, out_path), timeout=timeout, env=env)
            entry = {"s": cc_s, "rc": cc_rc, "cc": cc}
            if cc_rc != 0 or not out_path.is_file():
                entry["error"] = first_line(cc_err)
            compile["cc"][face] = entry
    return compile


def face_cmd(face: str, src: Path, work: Path, interp: str, jit: str) -> list[str] | None:
    if face == "interp":
        return [interp, "--quiet", "--preset", "ci", str(src)]
    if face == "ir":
        return [interp, "--quiet", "--preset", "ci", "--ir", str(src)]
    if face == "jit":
        return [jit, "--quiet", "--preset", "ci", "--jit", str(src)]
    binary = work / face
    if not binary.is_file():
        return None
    return [str(binary)]


def one_sample(cmd: list[str] | None, expect: str, timeout: float, env: dict[str, str]) -> dict:
    if cmd is None:
        return {"ok": False, "s": None, "rc": -1, "detail": "no binary"}
    elapsed, rc, out, err = run_cmd(cmd, timeout=timeout, env=env)
    got = out.strip()
    ok = rc == 0 and got == expect
    sample = {"ok": ok, "s": elapsed, "rc": rc, "stdout": got[:200]}
    if not ok:
        sample["detail"] = first_line(err) or f"stdout {got[:120]!r}"
    return sample


def summarize_face(workload: str, face: str, samples: list[dict | None], *, draws: int) -> dict:
    times = [s["s"] for s in samples if s and s.get("ok") and s.get("s") is not None]
    row: dict = {
        "samples_s": [None if s is None else s.get("s") for s in samples],
        "ok": len(times),
        "dropped": sum(1 for s in samples if s is None or not s.get("ok")),
    }
    if not times:
        row["error"] = next((s.get("detail") for s in samples if s and not s.get("ok")), "no samples")
        return row
    row.update(bootstrap_median(times, draws=draws, seed=face_seed(workload, face)))
    return row


def paired_ratio(
    workload: str, face: str, base: list[dict | None], other: list[dict | None], *, draws: int
) -> dict | None:
    ratios = []
    for left, right in zip(base, other, strict=True):
        if not left or not right or not left.get("ok") or not right.get("ok"):
            continue
        if not left["s"]:
            continue
        ratios.append(right["s"] / left["s"])
    if not ratios:
        return None
    stat = bootstrap_median(ratios, draws=draws, seed=face_seed(workload, face + "/interp"))
    stat["median_ratio"] = stat.pop("median")
    return stat


def run_workload(
    spec: dict, work: Path, *, rounds: int, draws: int, timeout: float, env: dict[str, str], interp: str, jit: str
) -> dict:
    name = spec["name"]
    src = work / f"{name}.aura"
    src.write_text(spec["source"])
    print(f"\n== {name} ==", flush=True)
    compile = compile_workload(name, src, work, interp, env, timeout)
    if compile.get("emit_error"):
        print(f"  emit failed: {compile['emit_error']}", flush=True)
    else:
        parts = [f"emit {compile['emit_s']:.3f}s"]
        for face in (*AOT_FACES, *C_REF_FACES):
            cc = compile["cc"].get(face) or {}
            if cc.get("rc") == 0:
                parts.append(f"{face} {cc['s']:.3f}s")
            else:
                parts.append(f"{face} FAIL")
        print("  compile " + "  ".join(parts), flush=True)
    for face in FACE_ORDER:
        one_sample(face_cmd(face, src, work, interp, jit), spec["expect"], timeout, env)
    series: dict[str, list[dict | None]] = {face: [None] * rounds for face in FACE_ORDER}
    for round_i in range(rounds):
        order = rotated(round_i)
        for face in order:
            sample = one_sample(face_cmd(face, src, work, interp, jit), spec["expect"], timeout, env)
            series[face][round_i] = sample
            mark = "ok" if sample["ok"] else "FAIL"
            shown = f"{sample['s']:.3f}s" if sample.get("s") is not None else "-"
            print(f"  r{round_i} {face:20} {mark} {shown}", flush=True)
    faces = {face: summarize_face(name, face, series[face], draws=draws) for face in FACE_ORDER}
    ratios = {}
    for face in FACE_ORDER:
        if face == "interp":
            continue
        ratio = paired_ratio(name, face, series["interp"], series[face], draws=draws)
        if ratio:
            ratios[face] = ratio
    return {
        "name": name,
        "what": spec["what"],
        "expect": spec["expect"],
        "gap": spec.get("gap", ""),
        "compile": compile,
        "faces": faces,
        "ratio_vs_interp": ratios,
    }


def task_source(hints: list) -> str:
    lines = []
    for hint in hints:
        stripped = str(hint).strip()
        if stripped.startswith("---") and stripped.endswith("---"):
            continue
        lines.append(str(hint))
    return "\n".join(lines).strip()


def classify_file(label: str, path: Path, dest: Path, interp: str, env: dict[str, str]) -> dict:
    _elapsed, rc, _out, err = run_cmd(
        [interp, "--emit-c", str(path), str(dest)], timeout=wait_utils.scaled_timeout(30), env=env
    )
    status = "emitted" if rc == 0 and dest.is_file() else "refused"
    return {
        "kind": label,
        "name": str(path.relative_to(ROOT)),
        "status": status,
        "detail": "" if status == "emitted" else first_line(err),
    }


def classify_text(
    kind: str, name: str, source: str, dest_aura: Path, dest_c: Path, interp: str, env: dict[str, str]
) -> dict:
    if not source.strip():
        return {"kind": kind, "name": name, "status": "no-source", "detail": ""}
    dest_aura.write_text(source)
    _elapsed, rc, _out, err = run_cmd(
        [interp, "--emit-c", str(dest_aura), str(dest_c)], timeout=wait_utils.scaled_timeout(30), env=env
    )
    status = "emitted" if rc == 0 and dest_c.is_file() else "refused"
    return {"kind": kind, "name": name, "status": status, "detail": "" if status == "emitted" else first_line(err)}


def run_catalog(work: Path, interp: str, env: dict[str, str]) -> list[dict]:
    rows = []
    runner = ROOT / "tests" / "bench" / "bench.aura"
    for path in sorted((ROOT / "tests" / "bench").glob("*.aura")):
        if path == runner:
            continue
        rows.append(classify_file("bench-file", path, work / f"cat-{path.stem}.c", interp, env))
        print(f"  catalog {path.name}: {rows[-1]['status']}", flush=True)
    rows.append(classify_file("std-runner", runner, work / "cat-std-bench.c", interp, env))
    print(f"  catalog bench.aura runner: {rows[-1]['status']}", flush=True)
    tasks = json.loads((ROOT / "tests" / "bench" / "bench-tasks.json").read_text(encoding="utf-8"))
    for index, task in enumerate(tasks):
        name = str(task[0]) if task else str(index)
        hints = task[4] if len(task) > 4 and isinstance(task[4], list) else []
        safe = "".join(ch if ch.isalnum() or ch in "-_" else "_" for ch in name)[:80]
        row = classify_text(
            "bench-task", name, task_source(hints), work / f"task-{safe}.aura", work / f"task-{safe}.c", interp, env
        )
        rows.append(row)
        if row["status"] != "emitted":
            print(f"  task {name}: {row['status']}", flush=True)
    counts: dict[str, int] = {}
    for row in rows:
        if row["kind"] != "bench-task":
            continue
        counts[row["status"]] = counts.get(row["status"], 0) + 1
    print(
        "  catalog tasks " + " ".join(f"{key}={counts.get(key, 0)}" for key in ("emitted", "refused", "no-source")),
        flush=True,
    )
    return rows


def string_grow_check(work: Path, interp: str, env: dict[str, str], timeout: float) -> dict:
    src = work / "string-grow.aura"
    src.write_text(_STRING_GROW)
    interp_s, interp_rc, interp_out, interp_err = run_cmd([interp, str(src)], timeout=timeout, env=env)
    c_path = work / "string-grow.c"
    emit_s, emit_rc, _out, emit_err = run_cmd([interp, "--emit-c", str(src), str(c_path)], timeout=timeout, env=env)
    check = {
        "what": "doubling string-append to 256 bytes; lib/rt caps one append at 160",
        "interp": {"s": interp_s, "rc": interp_rc, "stdout": interp_out.strip(), "detail": first_line(interp_err)},
        "emit_s": emit_s,
        "emit_rc": emit_rc,
    }
    cc = cc_bin("gcc")
    if emit_rc != 0 or not cc:
        check["aot"] = {"rc": -1, "detail": first_line(emit_err) or "no gcc"}
        return check
    out_path = work / "string-grow-bin"
    cc_s, cc_rc, _cc_out, cc_err = run_cmd(link_argv(cc, ["-O2"], c_path, out_path), timeout=timeout, env=env)
    check["cc_s"] = cc_s
    if cc_rc != 0:
        check["aot"] = {"rc": cc_rc, "detail": first_line(cc_err)}
        return check
    aot_s, aot_rc, aot_out, aot_err = run_cmd([str(out_path)], timeout=timeout, env=env)
    check["aot"] = {"s": aot_s, "rc": aot_rc, "stdout": aot_out.strip(), "detail": first_line(aot_err)}
    return check


def compiler_version(path: str | None) -> str:
    if not path:
        return ""
    proc = subprocess.run([path, "--version"], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30))
    line = (proc.stdout or proc.stderr or "").splitlines()
    return line[0].strip() if line else ""


def host_block(interp: str, jit: str) -> dict:
    git = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, cwd=ROOT)
    uname = os.uname()
    return {
        "machine": uname.machine,
        "release": uname.release,
        "git": (git.stdout or "").strip(),
        "interp": interp,
        "jit": jit,
        "gcc": compiler_version(cc_bin("gcc")),
        "clang": compiler_version(cc_bin("clang")),
        "loadavg": list(os.getloadavg()),
        "sandbox": "off",
        "seed": SEED,
        "method": (
            "paired rotation of face order; bootstrap percentile interval of the median; "
            "benchmark.py remains median-of-N and is not this comparison"
        ),
    }


def print_report(report: dict) -> None:
    print("\n# timings", flush=True)
    for workload in report["workloads"]:
        print(f"\n{workload['name']}: {workload['what']}", flush=True)
        compile = workload["compile"]
        if compile.get("emit_error"):
            print(f"  emit FAILED {compile['emit_error']}", flush=True)
        else:
            print(f"  emit-c {compile['emit_s']:.4f}s", flush=True)
            for face, cc in compile.get("cc", {}).items():
                if cc.get("rc") == 0:
                    print(f"  cc {face} {cc['s']:.4f}s", flush=True)
                else:
                    print(f"  cc {face} FAILED {cc.get('error', '')}", flush=True)
        for face in FACE_ORDER:
            row = workload["faces"][face]
            if "median" not in row:
                print(f"  {face:20} FAILED {row.get('error', '')}", flush=True)
                continue
            lo, hi = row["ci95"]
            ratio = workload["ratio_vs_interp"].get(face)
            ratio_text = ""
            if ratio:
                rlo, rhi = ratio["ci95"]
                ratio_text = f"  ratio {ratio['median_ratio']:.3f} [{rlo:.3f}, {rhi:.3f}]"
            print(
                f"  {face:20} n={row['n']} median {row['median']:.4f}s  ci [{lo:.4f}, {hi:.4f}]{ratio_text}",
                flush=True,
            )
        spec = workload["faces"].get("aot-gcc-ext") or {}
        cref = workload["faces"].get("c-gcc") or {}
        if "median" in spec and "median" in cref and cref["median"] > 0:
            print(
                f"  gap: aot-spec/c-gcc {spec['median'] / cref['median']:.2f}x "
                f"({workload.get('gap', 'runtime boundary')})",
                flush=True,
            )
    grow = report.get("string_grow") or {}
    interp = grow.get("interp") or {}
    aot = grow.get("aot") or {}
    print(
        f"\nstring-grow interp rc={interp.get('rc')} out={interp.get('stdout')!r} "
        f"aot rc={aot.get('rc')} out={aot.get('stdout')!r} detail={aot.get('detail')!r}",
        flush=True,
    )


def workload_failed(workload: dict) -> bool:
    if workload["compile"].get("emit_error"):
        return True
    for face in FACE_ORDER:
        row = workload["faces"][face]
        if row.get("ok", 0) == 0:
            return True
    return False


def self_test() -> None:
    assert set(AOT_FACES) | set(C_REF_FACES) <= set(FACE_ORDER)
    assert {spec["name"] for spec in WORKLOADS} == set(C_REF)
    assert all(spec.get("gap") for spec in WORKLOADS)
    assert (4000000 - 1) * 4000000 // 2 == 7999998000000
    assert 2**17 == 131072
    assert (1 << 19) - 2 == 524286
    assert 4 * (1 << 18) == 1048576
    assert 2**17 - 1 == 131071
    stat = bootstrap_median([1.0, 2.0, 3.0, 4.0, 100.0], draws=2000, seed=1)
    assert stat["median"] == 3.0
    assert stat["ci95"][0] <= stat["median"] <= stat["ci95"][1]
    seen = {slot: set() for slot in range(len(FACE_ORDER))}
    for round_i in range(len(FACE_ORDER)):
        order = rotated(round_i)
        assert len(set(order)) == len(FACE_ORDER)
        for slot, face in enumerate(order):
            seen[slot].add(face)
    for faces in seen.values():
        assert faces == set(FACE_ORDER)
    ratios = paired_ratio(
        "self",
        "ir",
        [{"ok": True, "s": 2.0}, {"ok": True, "s": 4.0}],
        [{"ok": True, "s": 1.0}, {"ok": True, "s": 2.0}],
        draws=200,
    )
    assert ratios is not None
    assert ratios["median_ratio"] == 0.5
    argv = link_argv("gcc", ["-O2", "-DAURA_C_OVERFLOW_BUILTIN=0"], Path("out.c"), Path("out"))
    assert argv[1] == "-O2"
    assert "-DAURA_C_OVERFLOW_BUILTIN=0" in argv
    assert "-DAURA_C_USE_MUSTTAIL" not in argv
    assert argv[argv.index("-o") + 1] == "out"
    print("self-test ok", flush=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="AOT-C face comparison (#5563)")
    parser.add_argument("--rounds", type=int, default=8)
    parser.add_argument("--draws", type=int, default=10000)
    parser.add_argument("--timeout", type=float, default=180.0)
    parser.add_argument("--json", type=Path, default=None)
    parser.add_argument("--only", action="append", default=[])
    parser.add_argument("--skip-catalog", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)
    if args.self_test:
        self_test()
        return 0
    if args.rounds < 1 or args.draws < 100:
        print("rounds >= 1 and draws >= 100", file=sys.stderr)
        return 2
    interp = interp_bin()
    jit = jit_bin()
    if not Path(interp).is_file():
        print(f"missing interpreter binary: {interp}", file=sys.stderr)
        return 2
    if not Path(jit).is_file():
        print(f"missing jit binary: {jit}", file=sys.stderr)
        return 2
    selected = [spec for spec in WORKLOADS if not args.only or spec["name"] in args.only]
    if not selected:
        print("no workloads selected", file=sys.stderr)
        return 2
    env = bench_env()
    work = Path("/tmp") / f"aura-aot-c-faces-{os.getpid()}"
    work.mkdir(parents=True, exist_ok=True)
    report: dict = {"host": host_block(interp, jit), "rounds": args.rounds, "draws": args.draws, "workloads": []}
    try:
        for spec in selected:
            report["workloads"].append(
                run_workload(
                    spec,
                    work,
                    rounds=args.rounds,
                    draws=args.draws,
                    timeout=args.timeout,
                    env=env,
                    interp=interp,
                    jit=jit,
                )
            )
        report["string_grow"] = string_grow_check(work, interp, env, args.timeout)
        if not args.skip_catalog:
            print("\n== catalog ==", flush=True)
            report["catalog"] = run_catalog(work, interp, env)
        print_report(report)
    finally:
        if args.json and report.get("workloads"):
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            print(f"\nwrote {args.json}", flush=True)
        shutil.rmtree(work, ignore_errors=True)
    failed = [item["name"] for item in report["workloads"] if workload_failed(item)]
    if failed:
        print("failed workloads: " + ", ".join(failed), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
