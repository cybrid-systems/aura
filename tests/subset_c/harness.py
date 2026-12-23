"""Shared helpers for the no-runtime C subset tests (#5574).

The process tests in tests/python/process/test_subset_c*.py import this
module. It knows how to run `aura --emit-c --no-runtime`, compile the
output with the host C compiler, run the same source in the interpreter,
and compare the two (#5582). Nothing here talks to libaura_rt.
"""

from __future__ import annotations

import json
import math
import os
import re
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
SUBSET = ROOT / "tests" / "subset_c"
POS = SUBSET / "pos"
NEG = SUBSET / "neg"
LIB = ROOT / "lib"
AURA_BIN = ROOT / os.environ.get("AURA_BUILD_DIR", "build") / "aura"

# Strict enough to catch implicit conversions in generated code (#5628 runs
# the stricter rule scan on top of this).
CFLAGS = [
    "-std=c17",
    "-pedantic",
    "-Wall",
    "-Wextra",
    "-Wconversion",
    "-Wsign-conversion",
    "-Wshadow",
    "-Wcast-qual",
    "-Werror",
]

DIAG_RE = re.compile(r"^(?P<file>[^:\n]+):(?P<line>\d+):(?P<col>\d+): error\[(?P<rule>S\d{3}) [a-z-]+\]: (?P<msg>.*)$")
EXPECT_RE = re.compile(r"^;; expect: (S\d{3}) (\d+):(\d+)\s*$")
CALL_RE = re.compile(r"^;; call: (\(.*\))(?:\s*=>\s*(trap))?\s*$")


def find_cc() -> str | None:
    for name in (os.environ.get("CC", ""), "cc", "gcc", "clang"):
        if name and shutil.which(name):
            return name
    return None


def env() -> dict[str, str]:
    e = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        e.pop(key, None)
    e["AURA_SANDBOX"] = "off"
    e["AURA_RUNTIME_DIR"] = str(ROOT)
    e["AURA_PATH"] = str(LIB)
    return e


def run(cmd: list[str], cwd: Path | None = None, timeout: int = 120) -> subprocess.CompletedProcess[str]:
    # #5768: one diagnostic path can emit a non-UTF-8 byte from a source
    # snippet; decode with replacement so the JSON diagnostics still parse
    # and the failure keeps the readable lines instead of raising
    # UnicodeDecodeError in the harness.
    return subprocess.run(cmd, cwd=cwd, env=env(), capture_output=True, text=True, errors="replace", timeout=timeout)


def emit(src: Path, out_dir: Path, *flags: str) -> subprocess.CompletedProcess[str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    out_c = out_dir / (src.stem + ".c")
    return run([str(AURA_BIN), "--emit-c", "--no-runtime", *flags, str(src), str(out_c)], cwd=out_dir)


def diagnostics(stderr: str) -> set[tuple[str, int, int]]:
    found = set()
    for line in stderr.splitlines():
        m = DIAG_RE.match(line)
        if m:
            found.add((m["rule"], int(m["line"]), int(m["col"])))
    return found


def expectations(src: Path) -> set[tuple[str, int, int]]:
    found = set()
    for line in src.read_text().splitlines():
        m = EXPECT_RE.match(line)
        if m:
            found.add((m[1], int(m[2]), int(m[3])))
    return found


@dataclass
class Call:
    text: str
    name: str
    args: list[str]
    trap: bool


def calls(src: Path) -> list[Call]:
    out = []
    for line in src.read_text().splitlines():
        m = CALL_RE.match(line)
        if not m:
            continue
        inner = m[1][1:-1].split()
        out.append(Call(m[1], inner[0], inner[1:], m[2] == "trap"))
    return out


def load_map(c_path: Path) -> dict:
    return json.loads(c_path.with_suffix(".map.json").read_text())


def c_literal(arg: str, ty: str) -> str:
    if ty == "Int":
        return f"INT64_C({arg})" if not arg.startswith("-") else f"(-INT64_C({arg[1:]}))"
    if ty == "Float":
        return arg if any(ch in arg for ch in ".eE") else arg + ".0"
    if ty == "Bool":
        return "AURA_SUB_TRUE" if arg == "#t" else "AURA_SUB_FALSE"
    raise ValueError(f"no literal for {ty}")


def driver_source(header: str, mapping: dict, cs: list[Call]) -> str:
    sigs = {f["name"]: f for f in mapping["functions"]}
    lines = [
        "#include <stdio.h>",
        "#include <stdlib.h>",
        f'#include "{header}"',
        "int main(int argc, char **argv)",
        "{",
        "    int which = (argc > 1) ? atoi(argv[1]) : -1;",
        "    switch (which) {",
    ]
    for i, call in enumerate(cs):
        f = sigs[call.name]
        args = ", ".join(c_literal(a, t) for a, t in zip(call.args, f["params"], strict=True))
        expr = f"{f['c_name']}({args})"
        ret = f["ret"]
        if ret == "Int":
            body = f'printf("%lld\\n", (long long){expr});'
        elif ret == "Float":
            body = f'printf("%.17g\\n", {expr});'
        elif ret == "Bool":
            body = f'printf("%s\\n", ({expr}) ? "#t" : "#f");'
        else:
            body = f'{expr}; printf("void\\n");'
        lines.append(f"    case {i}: {{ {body} break; }}")
    lines += ["    default: return 2;", "    }", "    return 0;", "}", ""]
    return "\n".join(lines)


def parse_float(text: str) -> float:
    """C printf %.17g ("nan", "-inf") or the interpreter's display ("+nan.0")."""
    t = text.strip().lstrip("+")
    if ("nan" in t or "inf" in t) and t.endswith(".0"):
        t = t[:-2]
    return float(t)


def same_value(interp: str, native: str, ret: str) -> bool:
    """#5763: Floats compare by bits that matter: NaN matches NaN (payload and
    sign are not portable), and +0.0 / -0.0 must agree in sign."""
    if ret == "Float":
        try:
            a = parse_float(interp)
            b = parse_float(native)
        except ValueError:
            return False
        if math.isnan(a) or math.isnan(b):
            return math.isnan(a) and math.isnan(b)
        return a == b and math.copysign(1.0, a) == math.copysign(1.0, b)
    return interp == native


def interp_call(src: Path, call: Call, work: Path) -> subprocess.CompletedProcess[str]:
    prog = work / f"{src.stem}__interp.aura"
    prog.write_text(src.read_text() + f"\n(display {call.text})\n(newline)\n")
    return run([str(AURA_BIN), str(prog)], cwd=work, timeout=wait_utils.scaled_timeout(60))


def build_native(
    src: Path, work: Path, cc: str, extra_cflags: tuple[str, ...] = (), flags: tuple[str, ...] = ()
) -> tuple[Path, dict, list[Call]]:
    r = emit(src, work, *flags)
    if r.returncode != 0:
        raise AssertionError(f"emit failed for {src.name}: {r.stderr}")
    c_path = work / (src.stem + ".c")
    mapping = load_map(c_path)
    cs = calls(src)
    drv = work / f"{src.stem}__driver.c"
    drv.write_text(driver_source(src.stem + ".h", mapping, cs))
    exe = work / f"{src.stem}__native"
    # -lm: Float math compiles to <math.h> calls (#5770)
    cmd = [cc, *CFLAGS, *extra_cflags, "-O2", "-I", str(work), str(c_path), str(drv), "-o", str(exe), "-lm"]
    rc = run(cmd, cwd=work)
    if rc.returncode != 0:
        raise AssertionError(f"cc failed for {src.name}: {' '.join(cmd)}\n{rc.stderr}")
    return exe, mapping, cs


def diff_file(src: Path, work: Path, cc: str, extra_cflags: tuple[str, ...] = ()) -> list[str]:
    """Return a list of mismatch descriptions (empty means identical)."""
    exe, mapping, cs = build_native(src, work, cc, extra_cflags)
    sigs = {f["name"]: f for f in mapping["functions"]}
    problems = []
    for i, call in enumerate(cs):
        ret = sigs[call.name]["ret"]
        native = subprocess.run(
            [str(exe), str(i)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
        )
        interp = interp_call(src, call, work)
        i_out = interp.stdout.strip()
        n_out = native.stdout.strip()
        # A failing call displays an error value in the interpreter (for
        # example "error: type error: integer overflow" once a result leaves
        # the 62-bit fixnum range, #5558); the C side traps.
        interp_trap = interp.returncode != 0 or i_out.startswith("error:")
        native_trap = native.returncode != 0
        if call.trap:
            if not (interp_trap and native_trap):
                problems.append(
                    f"{call.text}: expected a trap on both sides (interp rc={interp.returncode} out={i_out!r}, native rc={native.returncode} out={n_out!r})"
                )
            continue
        if interp_trap or native_trap:
            problems.append(
                f"{call.text}: unexpected failure (interp rc={interp.returncode} {interp.stderr.strip()[:200]!r}, native rc={native.returncode})"
            )
            continue
        if not same_value(i_out, n_out, ret):
            problems.append(f"{call.text}: interpreter {i_out!r} != C {n_out!r}")
    return problems


def nm_undefined(obj: Path) -> set[str]:
    r = subprocess.run(["nm", "-u", str(obj)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
    return {line.split()[-1] for line in r.stdout.splitlines() if line.strip()}
