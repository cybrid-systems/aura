#!/usr/bin/env python3
"""The no-runtime C subset: `aura --emit-c --no-runtime` (#5574).

#5575  subset source runs unchanged in the interpreter (std/csub)
#5576  out-of-subset code: exact rule/line/column sets, JSON, nothing written
#5577  region escapes rejected; region capacity traps in C
#5578  struct layout checked by _Static_assert; a corrupted header fails
#5579  generated .c/.h used from hand-written C and from C++
#5580  --freestanding objects need nothing but aura_sub_trap
#5581  runtime -> pure C through the generated std/ffi bridge
#5582  interpreter vs C on the corpus, also under ASan/UBSan
#5583  the ringbuf and checksum examples build as documented
#5628  MISRA rule-subset gate with a deviation record
#5629  #line, map file, DWARF and compiler diagnostics point at .aura
#5630  PID: golden replay, interpreter replay, numbers, tamper turns red
#5763  min/max/abs on NaN and signed zeros match the interpreter bit for bit
#5764  only used helpers are emitted: clang -Wall -Wextra -Werror is clean
#5765  reserved names rejected; prefixes; exports cannot be interposed
#5767  a trap inside a bridged call is a catchable Aura error
#5768  diagnostics without cascades; csub prints nothing; JSON summary
#5769  MISRA gate: void * conversions (R11.5), function-pointer recursion (R17.2)
#5771  region capacity in the interpreter and at compile time; stack budget
"""

from __future__ import annotations

import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "subset_c"))

import harness as h  # noqa: E402

PROCESS_THEME = "subset-c"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PROCESS_GATE = "subset-c"  # Issue #5764: build.py gate runs this theme under gcc and clang
CASES = (
    (5575, "test_subset_source_runs_in_interpreter", "TestSubsetC.test_subset_source_runs_in_interpreter"),
    (5576, "test_negative_fixtures_exact", "TestSubsetC.test_negative_fixtures_exact"),
    (5576, "test_json_diagnostics", "TestSubsetC.test_json_diagnostics"),
    (5576, "test_mixed_file_writes_nothing", "TestSubsetC.test_mixed_file_writes_nothing"),
    (5577, "test_region_rules", "TestSubsetC.test_region_rules"),
    (5578, "test_layout_static_asserts", "TestSubsetC.test_layout_static_asserts"),
    (5579, "test_abi_from_c_and_cpp", "TestSubsetC.test_abi_from_c_and_cpp"),
    (5580, "test_freestanding_objects", "TestSubsetC.test_freestanding_objects"),
    (5581, "test_runtime_bridge", "TestSubsetC.test_runtime_bridge"),
    (5582, "test_differential_corpus", "TestSubsetC.test_differential_corpus"),
    (5582, "test_differential_sanitizers", "TestSubsetC.test_differential_sanitizers"),
    (5583, "test_examples_build", "TestSubsetC.test_examples_build"),
    (5628, "test_misra_gate", "TestSubsetC.test_misra_gate"),
    (5629, "test_map_and_line_directives", "TestSubsetC.test_map_and_line_directives"),
    (5629, "test_debug_info_points_to_aura", "TestSubsetC.test_debug_info_points_to_aura"),
    (5630, "test_pid_golden_replay", "TestSubsetC.test_pid_golden_replay"),
    (5630, "test_pid_tamper_turns_red", "TestSubsetC.test_pid_tamper_turns_red"),
    (5763, "test_minmax_nan_signed_zero", "TestSubsetC.test_minmax_nan_signed_zero"),
    (5764, "test_only_used_helpers", "TestSubsetC.test_only_used_helpers"),
    (5765, "test_prefix_two_modules_one_program", "TestSubsetC.test_prefix_two_modules_one_program"),
    (5765, "test_exports_not_interposed", "TestSubsetC.test_exports_not_interposed"),
    (5767, "test_bridge_trap_is_catchable", "TestSubsetC.test_bridge_trap_is_catchable"),
    (5768, "test_novice_diagnostics", "TestSubsetC.test_novice_diagnostics"),
    (5769, "test_misra_injections", "TestSubsetC.test_misra_injections"),
    (5771, "test_region_capacity", "TestSubsetC.test_region_capacity"),
    (5771, "test_stack_budget", "TestSubsetC.test_stack_budget"),
)

EXAMPLES = ROOT / "examples" / "subset_c"
PID = EXAMPLES / "pid"
MISRA = ROOT / "scripts" / "subset_c_misra.py"
CORPUS = sorted(h.POS.glob("*.aura")) + [EXAMPLES / "ringbuf" / "ringbuf.aura", EXAMPLES / "checksum" / "checksum.aura"]
FREESTANDING_OK = {"aura_sub_trap", "memset", "memcpy", "memmove", "memcmp"}
# #5770: Float math with --freestanding calls __builtin_<f>; what the target
# has no instruction for becomes a libm call the embedder links
LIBM = {"sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "exp", "log", "log10", "pow", "floor", "ceil", "trunc"}


def sh(cmd: list[str], cwd: Path, timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, env=h.env(), capture_output=True, text=True, timeout=timeout)


class TestSubsetC(unittest.TestCase):
    cc: str

    @classmethod
    def setUpClass(cls) -> None:
        if not h.AURA_BIN.is_file():
            raise unittest.SkipTest(f"no aura binary at {h.AURA_BIN}")
        cc = h.find_cc()
        if cc is None:
            raise unittest.SkipTest("no C compiler")
        cls.cc = cc

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.work = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def emit_ok(self, src: Path, out: Path, *flags: str) -> Path:
        r = h.emit(src, out, *flags)
        self.assertEqual(r.returncode, 0, f"{src.name}: {r.stderr[-2000:]}")
        return out / (src.stem + ".c")

    # -- #5575 ---------------------------------------------------------
    def test_subset_source_runs_in_interpreter(self) -> None:
        for src in CORPUS + [PID / "pid.aura"]:
            r = sh([str(h.AURA_BIN), str(src)], cwd=self.work)
            self.assertEqual(r.returncode, 0, f"{src.name}: {r.stderr[-800:]}")
            self.assertNotIn("error", r.stdout + r.stderr, src.name)

    # -- #5576 ---------------------------------------------------------
    def test_negative_fixtures_exact(self) -> None:
        fixtures = sorted(h.NEG.glob("*.aura"))
        self.assertGreaterEqual(len(fixtures), 22)
        rules_seen = set()
        for src in fixtures:
            want = h.expectations(src)
            self.assertTrue(want, f"{src.name} has no ;; expect: lines")
            out = self.work / src.stem
            r = h.emit(src, out)
            self.assertEqual(r.returncode, 1, f"{src.name}: {r.stderr}")
            self.assertEqual(h.diagnostics(r.stderr), want, f"{src.name}:\n{r.stderr}")
            self.assertFalse(any(out.iterdir()), f"{src.name}: wrote output despite errors")
            for line in r.stderr.splitlines():
                m = h.DIAG_RE.match(line)
                if m:
                    self.assertTrue(m["file"].endswith(src.name), line)
                    rules_seen.add(m["rule"])
        self.assertEqual(rules_seen, {f"S{n:03d}" for n in range(2, 24)})

    def test_json_diagnostics(self) -> None:
        src = h.NEG / "S010_escape_return.aura"
        r = h.emit(src, self.work, "--error-format=json")
        self.assertEqual(r.returncode, 1)
        objs = [json.loads(line) for line in (r.stdout + r.stderr).splitlines() if line.startswith("{")]
        self.assertTrue(objs, r.stdout + r.stderr)
        first = objs[0]
        self.assertIn("[S010 region-escape-return]", json.dumps(first))
        self.assertIn("docs/subset-c.md#S010", json.dumps(first))
        # #5768: every stderr line is JSON, and the summary counts every violation
        for line in r.stderr.splitlines():
            json.loads(line)
        self.assertEqual(objs[-1]["kind"], "summary")
        many = self.work / "many.aura"
        many.write_text(
            '(require "std/csub" all:)\n'
            + "".join(f"(c-sig f{i} (Int) -> Int)\n(define (f{i} x) (car x))\n" for i in range(60))
        )
        r = h.emit(many, self.work / "many", "--error-format=json")
        lines = [json.loads(line) for line in r.stderr.splitlines()]
        self.assertEqual((lines[-1]["violations"], lines[-1]["shown"]), (60, 50), lines[-1])
        r = h.emit(many, self.work / "many")
        self.assertIn("(60 violation(s), the first 50 shown)", r.stderr)

    def test_novice_diagnostics(self) -> None:
        """#5768: one diagnostic per mistake, at the mistake."""
        cases = {
            # an empty body is S001 only (no "c-sig has no matching define")
            "(c-sig f () -> Int)\n(define (f))\n(c-export f)\n": {("S001", 3)},
            # a rejected field does not cascade into S003 at its accessor
            "(c-struct S (m (Array (Array Int 3) 2)))\n(c-sig g ((Ptr S)) -> Int)\n"
            "(define (g p) (aref (S-m p) 0))\n(c-export g)\n": {("S023", 2)},
        }
        for i, (body, want) in enumerate(cases.items()):
            src = self.work / f"novice{i}.aura"
            src.write_text('(require "std/csub" all:)\n' + body)
            r = h.emit(src, self.work / f"n{i}")
            got = {(d[0], d[1]) for d in h.diagnostics(r.stderr)}
            self.assertEqual(got, want, r.stderr)
        # a file without (require "std/csub" all:) cannot run in the interpreter
        src = self.work / "noreq.aura"
        src.write_text("(c-sig f (Int) -> Int)\n(define (f x) x)\n(c-export f)\n")
        r = h.emit(src, self.work / "noreq")
        self.assertEqual(r.returncode, 1)
        self.assertEqual({(d[0], d[1]) for d in h.diagnostics(r.stderr)}, {("S018", 1)}, r.stderr)
        # running a subset file in the interpreter prints nothing of its own
        r = sh([str(h.AURA_BIN), str(EXAMPLES / "ringbuf" / "ringbuf.aura")], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("ring-reset", r.stdout)

    def test_mixed_file_writes_nothing(self) -> None:
        src = h.NEG / "mixed_eval.aura"
        out_c = self.work / "mixed.c"
        out_c.write_text("/* keep */\n")
        r = h.run([str(h.AURA_BIN), "--emit-c", "--no-runtime", str(src), str(out_c)], cwd=self.work)
        self.assertEqual(r.returncode, 1)
        self.assertIn("S002", r.stderr)
        self.assertIn("no C was written", r.stderr)
        self.assertEqual(out_c.read_text(), "/* keep */\n")
        self.assertFalse((self.work / "mixed.h").exists())

    # -- #5577 ---------------------------------------------------------
    def test_region_rules(self) -> None:
        for name, rule in (
            ("S010_escape_return", "S010"),
            ("S011_escape_scope", "S011"),
            ("S012_escape_store", "S012"),
            ("S013_pointer_rebind", "S013"),
            ("S014_region_use", "S014"),
            ("S022_capacity", "S022"),
        ):
            r = h.emit(h.NEG / f"{name}.aura", self.work / name, "--check-only")
            self.assertEqual(r.returncode, 1)
            self.assertIn(f"error[{rule} ", r.stderr)
        # the interpreter does not enforce capacity, so only C is checked here
        c_path = self.emit_ok(h.POS / "regions.aura", self.work / "regions")
        drv = self.work / "regions" / "cap.c"
        drv.write_text(
            '#include <stdio.h>\n#include <stdlib.h>\n#include "regions.h"\n'
            'int main(int c, char **v) { (void)c; printf("%lld\\n", (long long)exhaust(atoll(v[1]))); return 0; }\n'
        )
        exe = self.work / "regions" / "cap"
        r = sh([self.cc, *h.CFLAGS, str(c_path), str(drv), "-o", str(exe)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        fits = subprocess.run([str(exe), "4"], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
        self.assertEqual((fits.returncode, fits.stdout.strip()), (0, "4"))  # 4 x 16-byte Acc in 64 bytes
        over = subprocess.run([str(exe), "5"], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
        self.assertNotEqual(over.returncode, 0, "region exhaustion must trap (code 7)")
        c_text = (self.work / "regions" / "regions.c").read_text()
        self.assertNotRegex(c_text, r"\b(malloc|calloc|realloc|free)\s*\(")

    # -- #5578 ---------------------------------------------------------
    def test_layout_static_asserts(self) -> None:
        c_path = self.emit_ok(h.POS / "structs.aura", self.work)
        mapping = h.load_map(c_path)
        body = next(s for s in mapping["structs"] if s["name"] == "Body")
        self.assertEqual(body["size"], 112)
        node = next(s for s in mapping["structs"] if s["name"] == "Node")
        self.assertEqual([f["c_name"] for f in node["fields"]], ["value", "next", "has_next"])
        ok = sh([self.cc, *h.CFLAGS, "-c", str(c_path), "-o", "s.o"], cwd=self.work)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        # a hand-written header that disagrees with the generated layout
        hdr = self.work / "structs.h"
        bad = hdr.read_text().replace(
            "    double mass;\n    aura_sub_bool alive;", "    aura_sub_bool alive;\n    double mass;"
        )
        self.assertNotEqual(bad, hdr.read_text())
        hdr.write_text(bad)
        r = sh([self.cc, "-std=c17", "-c", str(c_path), "-o", "s.o"], cwd=self.work)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("layout of Body", r.stderr)

    # -- #5579 ---------------------------------------------------------
    def test_abi_from_c_and_cpp(self) -> None:
        for f in ("ringbuf.aura", "main.c"):
            shutil.copy(EXAMPLES / "ringbuf" / f, self.work / f)
        c_path = self.emit_ok(self.work / "ringbuf.aura", self.work)
        # -fno-stack-protector: the assertion is the emitter's undefined set.
        # Ubuntu arm64 gcc still emits __stack_chk_guard under the default
        # protector; keep that symbol allowed for a toolchain that ignores
        # the flag.
        r = sh(
            [self.cc, *h.CFLAGS, "-fno-stack-protector", "-c", str(c_path), "-o", "ringbuf.o"],
            cwd=self.work,
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        undefined = h.nm_undefined(self.work / "ringbuf.o")
        self.assertFalse({s for s in undefined if s.startswith("aura_")}, undefined)
        # Ubuntu's gcc defaults to -fstack-protector-strong; the arm64
        # prologue reads the libc canary through __stack_chk_guard (x86_64
        # reaches it through %fs). Both are libc symbols, not runtime deps.
        self.assertLessEqual(undefined, {"abort", "__stack_chk_fail", "__stack_chk_guard"}, undefined)
        r = sh([self.cc, "-std=c17", "-Wall", "-Wextra", "-Werror", "ringbuf.o", "main.c", "-o", "rb"], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        run = subprocess.run(
            [str(self.work / "rb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
        )
        self.assertEqual(run.stdout.strip(), "ringbuf ok count=15 next=3")
        cxx = shutil.which("g++") or shutil.which("clang++")
        if cxx:
            (self.work / "use.cpp").write_text(
                '#include "ringbuf.h"\n#include <cstdio>\nint main() { Ring r; ring_reset(&r);\n'
                '  bool ok = ring_push(&r, 5); std::printf("%d %lld\\n", ok ? 1 : 0, (long long)ring_pop(&r));\n'
                "  return 0; }\n"
            )
            r = sh(
                [cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", "use.cpp", "ringbuf.o", "-o", "usecpp"],
                cwd=self.work,
            )
            self.assertEqual(r.returncode, 0, r.stderr)
            run = subprocess.run(
                [str(self.work / "usecpp")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
            )
            self.assertEqual(run.stdout.strip(), "1 5")
        # pointer parameters and Bool cross as declared in the header
        hdr = (self.work / "ringbuf.h").read_text()
        self.assertIn("aura_sub_bool ring_push(Ring *, int64_t);", hdr)
        self.assertIn("int64_t ring_count(const Ring *);", hdr)
        self.assertIn('extern "C"', hdr)

    # -- #5580 ---------------------------------------------------------
    def test_freestanding_objects(self) -> None:
        for src in CORPUS:
            out = self.work / src.stem
            c_path = self.emit_ok(src, out, "--freestanding")
            text = c_path.read_text() + c_path.with_suffix(".h").read_text()
            self.assertEqual(set(re.findall(r"#include <([^>]+)>", text)), {"stddef.h", "stdint.h"}, src.name)
            self.assertNotRegex(text, r"\b(printf|malloc|free|abort|exit)\s*\(")
            obj = out / "x.o"
            for opt in ("-O0", "-O2"):
                r = sh(
                    [self.cc, "-std=c17", opt, "-ffreestanding", "-nostdlib", "-fno-stack-protector",
                     "-Wall", "-Wextra", "-Wconversion", "-Werror", "-c", str(c_path), "-o", str(obj)],
                    cwd=out,
                )  # fmt: skip
                self.assertEqual(r.returncode, 0, f"{src.name} {opt}: {r.stderr}")
                allowed = FREESTANDING_OK | (LIBM if src.stem == "floatmath" else set())
                self.assertLessEqual(h.nm_undefined(obj), allowed, f"{src.name} {opt}")

    # -- #5581 ---------------------------------------------------------
    def test_runtime_bridge(self) -> None:
        src = self.work / "kern.aura"
        src.write_text(
            '(require "std/csub" all:)\n'
            "(c-sig dot3 (Int Int Int) -> Int)\n(define (dot3 a b c) (+ (* a a) (* b b) (* c c)))\n"
            "(c-sig mean2 (Float Float) -> Float)\n(define (mean2 a b) (/ (+ a b) 2.0))\n"
            "(c-export-runtime dot3 mean2)\n"
        )
        lib = self.work / "libkern.so"
        c_path = self.emit_ok(src, self.work, "--bridge", str(lib))
        bridge = self.work / "kern.bridge.aura"
        text = bridge.read_text()
        self.assertIn('(c-func aura-sub-lib "aura_sub_bridge_dot3" "(Int Int Int) -> Int")', text)
        self.assertIn('(c-func aura-sub-lib "aura_sub_bridge_mean2" "(Float Float) -> Float")', text)
        r = sh([self.cc, "-std=c17", "-O2", "-fPIC", "-shared", str(c_path), "-o", str(lib)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        calls = "(display (dot3 1 2 3))(newline)(display (dot3 -4 5 6))(newline)(display (mean2 1.0 2.5))(newline)"
        (self.work / "via_c.aura").write_text('(require "kern.bridge")\n' + calls + "\n")
        (self.work / "interp.aura").write_text(src.read_text() + calls + "\n")
        env = h.env()
        env["AURA_PATH"] = f"{h.LIB}:{self.work}"
        env.pop("AURA_SANDBOX", None)
        via = subprocess.run([str(h.AURA_BIN), "--grant", "ffi", "via_c.aura"], cwd=self.work, env=env,
                             capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))  # fmt: skip
        ref = sh([str(h.AURA_BIN), "interp.aura"], cwd=self.work)
        self.assertEqual(via.returncode, 0, via.stderr)
        self.assertEqual(via.stdout.split()[:3], ["14", "77", "1.75"], via.stdout)
        self.assertEqual(via.stdout.split()[:3], ref.stdout.split()[:3])
        # a region pointer must not cross into the runtime
        bad = h.emit(h.NEG / "S017_runtime_boundary.aura", self.work / "bad", "--bridge", "x.so")
        self.assertEqual(bad.returncode, 1)
        self.assertIn("S017", bad.stderr)

    # -- #5767 ---------------------------------------------------------
    def test_bridge_trap_is_catchable(self) -> None:
        src = self.work / "mathk.aura"
        src.write_text(
            '(require "std/csub" all:)\n'
            "(c-sig sat-add (Int Int) -> Int)\n(define (sat-add a b) (+ a b))\n"
            "(c-sig qdiv (Int Int) -> Int)\n(define (qdiv a b) (quotient a b))\n"
            "(c-sig checked (Int) -> Int)\n(define (checked a) (c-assert (> a 0)) (* a 2))\n"
            "(c-export-runtime sat-add qdiv checked)\n"
        )
        lib = self.work / "libmathk.so"
        c_path = self.emit_ok(src, self.work, "--bridge", str(lib))
        r = sh([self.cc, *h.CFLAGS, "-O2", "-fPIC", "-shared", str(c_path), "-o", str(lib)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        calls = (
            "(define (probe thunk) (try (thunk) (catch (e) 'trapped)))\n"
            "(display (probe (lambda () (sat-add 4611686018427387903 0))))(newline)\n"
            "(display (probe (lambda () (sat-add 4611686018427387903 1))))(newline)\n"
            "(display (probe (lambda () (qdiv 7 0))))(newline)\n"
            "(display (probe (lambda () (checked -1))))(newline)\n"
            "(display (probe (lambda () (checked 21))))(newline)\n"
            "(display (probe (lambda () (qdiv 7 2))))(newline)\n"
            '(display "after-trap")(newline)\n'
        )
        (self.work / "via_c.aura").write_text('(require "mathk.bridge")\n' + calls)
        (self.work / "interp.aura").write_text(src.read_text() + calls)
        env = h.env()
        env["AURA_PATH"] = f"{h.LIB}:{self.work}"
        env.pop("AURA_SANDBOX", None)
        via = subprocess.run([str(h.AURA_BIN), "--grant", "ffi", "via_c.aura"], cwd=self.work, env=env,
                             capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))  # fmt: skip
        ref = sh([str(h.AURA_BIN), "interp.aura"], cwd=self.work)
        want = ["4611686018427387903", "trapped", "trapped", "trapped", "42", "3", "after-trap"]
        self.assertEqual(via.returncode, 0, via.stderr[-2000:])
        self.assertEqual(via.stdout.split(), want, via.stderr[-2000:])
        self.assertEqual(ref.stdout.split(), want, ref.stderr[-2000:])
        # the error names the trap code and the function
        (self.work / "msg.aura").write_text(
            '(require "mathk.bridge")\n(try (qdiv 1 0) (catch (e) (display e)))(newline)\n'
        )
        msg = subprocess.run([str(h.AURA_BIN), "--grant", "ffi", "msg.aura"], cwd=self.work, env=env,
                             capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))  # fmt: skip
        self.assertIn("trap 3", msg.stdout + msg.stderr)
        self.assertIn("qdiv", msg.stdout + msg.stderr)

    # -- #5582 ---------------------------------------------------------
    def test_differential_corpus(self) -> None:
        total = 0
        for src in CORPUS:
            problems = h.diff_file(src, self.work / src.stem, self.cc)
            self.assertEqual(problems, [], src.name)
            total += len(h.calls(src))
        self.assertGreaterEqual(total, 60)

    def test_differential_sanitizers(self) -> None:
        probe = self.work / "probe.c"
        probe.write_text("int main(void) { return 0; }\n")
        san = ("-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-g")
        r = sh([self.cc, *san, str(probe), "-o", str(self.work / "probe")], cwd=self.work)
        if (
            r.returncode != 0
            or subprocess.run([str(self.work / "probe")], timeout=wait_utils.scaled_timeout(30)).returncode != 0
        ):
            self.skipTest("ASan/UBSan not usable with this compiler")
        for src in CORPUS:
            problems = h.diff_file(src, self.work / ("san_" + src.stem), self.cc, extra_cflags=san)
            self.assertEqual(problems, [], src.name)

    # -- #5583 ---------------------------------------------------------
    def test_examples_build(self) -> None:
        for d in ("ringbuf", "checksum", "pid"):
            self.assertTrue((EXAMPLES / d / "README.md").is_file(), d)
        ck = self.work / "ck"
        ck.mkdir()
        shutil.copy(EXAMPLES / "checksum" / "checksum.aura", ck)
        r = sh([str(h.AURA_BIN), "--emit-c", "--no-runtime", "--freestanding", "checksum.aura", "checksum.c"], cwd=ck)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = sh([self.cc, "-std=c17", "-O2", "-ffreestanding", "-nostdlib", "-fno-stack-protector", "-c",
                "checksum.c", "-o", "checksum.o"], cwd=ck)  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(h.nm_undefined(ck / "checksum.o"), {"aura_sub_trap"})
        (ck / "host.c").write_text(
            '#include <stdio.h>\n#include <stdlib.h>\n#include "checksum.h"\n'
            "void aura_sub_trap(int32_t code) { (void)code; abort(); }\n"
            'int main(void) { printf("%lld\\n", (long long)wikipedia_check(0)); return 0; }\n'
        )
        r = sh([self.cc, "-std=c17", "checksum.o", "host.c", "-o", "host"], cwd=ck)
        self.assertEqual(r.returncode, 0, r.stderr)
        out = subprocess.run([str(ck / "host")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30))
        self.assertEqual(out.stdout.strip(), "300286872")  # adler32("Wikipedia") = 0x11E60398

    # -- #5628 ---------------------------------------------------------
    def test_misra_gate(self) -> None:
        files: list[str] = []
        for src in CORPUS + [PID / "pid.aura"]:
            for mode in ((), ("--freestanding",)):
                out = self.work / (src.stem + ("_fs" if mode else ""))
                c_path = self.emit_ok(src, out, *mode)
                files += [str(c_path), str(c_path.with_suffix(".h"))]
        r = subprocess.run([sys.executable, str(MISRA), "--json", "--cc", self.cc, *files],
                           capture_output=True, text=True, timeout=wait_utils.scaled_timeout(300))  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr)
        report = json.loads(r.stdout)
        self.assertEqual(report["undocumented"], [])
        # DEV-005: __builtin_ math in the --freestanding output of pos/floatmath.aura (#5770)
        self.assertEqual(set(report["deviations_used"]), {"DEV-001", "DEV-002", "DEV-003", "DEV-005"})
        print(f"\nsubset-c MISRA: {len(files)} files, {len(report['findings'])} deviated findings", file=sys.stderr)
        # an undocumented violation turns the gate red
        target = Path(files[0])
        target.write_text(target.read_text() + "\nunion aura_sub_u { int64_t a; double b; };\n")
        r = subprocess.run(
            [sys.executable, str(MISRA), "--no-compile", str(target)],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
        )
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn("R19.2", r.stdout)
        # so does a deviation that no longer has a reason or verdict
        devs = json.loads((ROOT / "docs" / "subset-c-misra-deviations.json").read_text())
        devs["deviations"][0]["review"] = {"verdict": "pending"}
        dev_file = self.work / "devs.json"
        dev_file.write_text(json.dumps(devs))
        clean = self.work / "ringbuf" / "ringbuf.c"
        r = subprocess.run([sys.executable, str(MISRA), "--no-compile", "--deviations", str(dev_file), str(clean)],
                           capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))  # fmt: skip
        self.assertEqual(r.returncode, 1, r.stdout)

    # -- #5765 ---------------------------------------------------------
    MODULE = (
        '(require "std/csub" all:)\n'
        "(c-struct Acc (sum Int) (time Int))\n"
        "(c-sig step (Int) -> Int)\n"
        "(define (step x) (+ (* x {k}) 1))\n"
        "(c-sig total (Int) -> Int)\n"
        "(define (total n) (with-region 64 (lambda (r) (let ((a (alloc r Acc)))\n"
        "  (let loop ((i 0)) (when (< i n) (set-Acc-sum! a (+ (Acc-sum a) (step i))) (loop (+ i 1))))\n"
        "  (Acc-sum a)))))\n"
        "(c-sig acc-size ((Ptr Acc)) -> Int)\n"
        "(define (acc-size a) (Acc-time a))\n"
        "(c-export step total acc-size)\n"
    )

    def test_prefix_two_modules_one_program(self) -> None:
        # (c-prefix ...) in one module, --prefix on the command line for the other
        a = self.work / "moda.aura"
        a.write_text("(c-prefix ma-)\n" + self.MODULE.format(k=3))
        b = self.work / "modb.aura"
        b.write_text(self.MODULE.format(k=5))
        ca = self.emit_ok(a, self.work)
        r = sh([str(h.AURA_BIN), "--emit-c", "--no-runtime", "--prefix", "mb_", str(b), str(self.work / "modb.c")],
               cwd=self.work)  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stderr)
        ha, hb = (self.work / "moda.h").read_text(), (self.work / "modb.h").read_text()
        self.assertIn("typedef struct ma_Acc ma_Acc;", ha)
        self.assertIn("int64_t ma_total(int64_t);", ha)
        self.assertIn("typedef struct mb_Acc mb_Acc;", hb)
        main = self.work / "main.c"
        main.write_text(
            '#include <stdio.h>\n#include "moda.h"\n#include "modb.h"\n'
            "int main(void) { ma_Acc x = {0, 7}; mb_Acc y = {0, 9};\n"
            '  printf("%lld %lld %lld\\n", (long long)ma_total(4), (long long)mb_total(4),\n'
            "         (long long)(ma_acc_size(&x) + mb_acc_size(&y))); return 0; }\n"
        )
        r = sh([self.cc, *h.CFLAGS, str(ca), str(self.work / "modb.c"), str(main), "-o", "both"], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        out = subprocess.run(
            [str(self.work / "both")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30)
        )
        self.assertEqual(out.stdout.split(), ["22", "34", "16"])  # 3*6+4, 5*6+4
        # the interpreter accepts (c-prefix ...)
        r = sh([str(h.AURA_BIN), str(a)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertNotIn("error", r.stdout + r.stderr)
        # a prefix that would make a reserved spelling is rejected
        bad = self.work / "bad.aura"
        bad.write_text("(c-prefix aura-)\n" + self.MODULE.format(k=1))
        r = h.emit(bad, self.work / "bad")
        self.assertEqual(r.returncode, 1)
        self.assertIn("S016", r.stderr)

    def test_exports_not_interposed(self) -> None:
        """A program symbol with an exported name does not change the module's own calls."""
        lib = self.work / "lib"
        lib.mkdir()
        src = lib / "mod.aura"
        src.write_text(self.MODULE.format(k=3))
        c_path = self.emit_ok(src, lib)
        code = c_path.read_text()
        self.assertIn("static int64_t aura_fn_step(int64_t", code)
        self.assertRegex(code, r"(?m)^int64_t step\(int64_t a0\)\n\{\n    return aura_fn_step\(a0\);")
        r = sh([self.cc, *h.CFLAGS, "-O2", "-fPIC", "-shared", str(c_path), "-o", "libmod.so"], cwd=lib)
        self.assertEqual(r.returncode, 0, r.stderr)
        app = self.work / "app.c"
        app.write_text(
            '#include <stdio.h>\n#include "lib/mod.h"\n'
            "int64_t step(int64_t x) { (void)x; return INT64_C(1000); }\n"
            'int main(void) { printf("%lld %lld\\n", (long long)total(4), (long long)step(1)); return 0; }\n'
        )
        r = sh([self.cc, *h.CFLAGS, str(app), "-L", str(lib), "-lmod", "-o", "app"], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        env = {**h.env(), "LD_LIBRARY_PATH": str(lib)}
        out = subprocess.run(
            [str(self.work / "app")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(30), env=env
        )
        self.assertEqual(out.stdout.split(), ["22", "1000"], out.stderr)

    # -- #5769 ---------------------------------------------------------
    def test_misra_injections(self) -> None:
        base = self.emit_ok(EXAMPLES / "checksum" / "checksum.aura", self.work / "inj")
        clean = base.read_text()
        cases = {
            "R11.5 explicit": "static int64_t *inj_cast(void *p) { return (int64_t *)p; }\n",
            "R11.5 implicit": "static int64_t *inj_impl(void *p) { int64_t *q = p; return q; }\n",
            "R17.2 fn pointer": (
                "static int64_t inj_rec(int64_t a);\n"
                "static int64_t (*const inj_fp)(int64_t) = inj_rec;\n"
                "static int64_t inj_rec(int64_t a) { return (a > INT64_C(0)) ? inj_fp(a - INT64_C(1)) : INT64_C(0); }\n"
            ),
        }
        for label, code in cases.items():
            with self.subTest(label):
                base.write_text(clean + "\n" + code)
                r = subprocess.run([sys.executable, str(MISRA), "--no-compile", str(base)],
                                   capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))  # fmt: skip
                self.assertEqual(r.returncode, 1, f"{label}: {r.stdout}")
                self.assertIn(label.split()[0], r.stdout, label)
        # the implicit conversion is also a compiler-checked failure
        base.write_text(clean + "\n" + cases["R11.5 implicit"] + "int64_t inj_use(void *p);\n"
                        "int64_t inj_use(void *p) { return *inj_impl(p); }\n")  # fmt: skip
        r = subprocess.run([sys.executable, str(MISRA), "--json", "--cc", self.cc, str(base)],
                           capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))  # fmt: skip
        report = json.loads(r.stdout)
        self.assertIn("compiler", {f["rule"] for f in report["undocumented"]}, r.stdout[-2000:])
        # #5768: the bundle layout (share/subset-c/ with the script and the
        # record side by side, no docs/ tree) finds its deviation record
        share = self.work / "bundle" / "share" / "subset-c"
        share.mkdir(parents=True)
        shutil.copy(MISRA, share / MISRA.name)
        shutil.copy(ROOT / "docs" / "subset-c-misra-deviations.json", share)
        base.write_text(clean)
        r = subprocess.run([sys.executable, str(share / MISRA.name), "--no-compile", str(base)],
                           capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("covered by", r.stdout)
        self.assertIn("subset_c_misra.py", (ROOT / "scripts" / "tools" / "bundle.sh").read_text())

    # -- #5763 ---------------------------------------------------------
    def test_minmax_nan_signed_zero(self) -> None:
        src = h.POS / "minmax.aura"
        self.assertEqual(h.diff_file(src, self.work / "mm", self.cc), [])
        # the harness itself must tell -0.0 from +0.0 and NaN from a number
        self.assertFalse(h.same_value("-0.0", "0", "Float"))
        self.assertFalse(h.same_value("+nan.0", "1.5", "Float"))
        self.assertTrue(h.same_value("+nan.0", "-nan", "Float"))

    # -- #5764 ---------------------------------------------------------
    def test_only_used_helpers(self) -> None:
        for src in CORPUS + [PID / "pid.aura"]:
            for mode in ((), ("--freestanding",)):
                out = self.work / "h" / (src.stem + ("_fs" if mode else ""))
                code = self.emit_ok(src, out, *mode).read_text()
                for name in re.findall(
                    r"^static (?:inline |AURA_SUB_NORETURN )*[\w ]*?\*?\b(aura_sub_\w+)\(", code, re.M
                ):
                    uses = len(re.findall(rf"\b{name}\(", code))
                    self.assertGreater(uses, 1, f"{src.name}{mode}: {name} is defined but never called")
        clang = shutil.which("clang")
        if clang is None:
            return
        for src in CORPUS:
            c_path = self.work / "h" / src.stem / (src.stem + ".c")
            r = sh([clang, "-std=c17", "-Wall", "-Wextra", "-Werror", "-c", str(c_path), "-o",
                    str(c_path.with_suffix(".o"))], cwd=c_path.parent)  # fmt: skip
            self.assertEqual(r.returncode, 0, f"clang {src.name}: {r.stderr[-1500:]}")
            fs = self.work / "h" / (src.stem + "_fs") / (src.stem + ".c")
            r = sh([clang, "--target=thumbv7m-none-eabi", "-std=c17", "-ffreestanding", "-Wall", "-Wextra",
                    "-Werror", "-c", str(fs), "-o", str(fs.with_suffix(".o"))], cwd=fs.parent)  # fmt: skip
            self.assertEqual(r.returncode, 0, f"clang thumbv7m {src.name}: {r.stderr[-1500:]}")

    # -- #5629 ---------------------------------------------------------
    def check_map(self, c_path: Path) -> list[str]:
        """Every map entry must agree with the line the C compiler assigns.

        `#line N` names the next line N, and each further line adds one, so
        the effective Aura line of C line k is N + (k - d - 1) for the last
        directive at line d before k (the rule gcc and clang implement)."""
        mapping = h.load_map(c_path)
        effective: dict[int, int | None] = {}
        current: int | None = None
        for k, text in enumerate(c_path.read_text().splitlines(), 1):
            m = re.match(r'#line (\d+) "([^"]+)"', text)
            if m:
                current = int(m[1]) - 1 if m[2].endswith(Path(mapping["source"]).name) else None
                continue
            if current is not None:
                current += 1
            effective[k] = current
        errors = []
        for e in mapping["entries"]:
            got = effective.get(e["c_line"])
            if got != e["line"]:
                errors.append(f"c_line {e['c_line']}: map says line {e['line']}, compiler assigns {got}")
        return errors

    def test_map_and_line_directives(self) -> None:
        src = self.work / "pid.aura"
        shutil.copy(PID / "pid.aura", src)
        c_path = self.emit_ok(src, self.work / "a")
        mapping = h.load_map(c_path)
        self.assertEqual(self.check_map(c_path), [])
        kinds = {e["kind"] for e in mapping["entries"]}
        self.assertLessEqual({"function", "arith", "field", "contract", "return"}, kinds)
        step = next(f for f in mapping["functions"] if f["name"] == "pid-step")
        contracts = [c for c in step["contracts"] if c["kind"] == "c-assert"]
        self.assertEqual(len(contracts), 2)
        self.assertIn("(within sp)", contracts[0]["text"])
        self.assertTrue(mapping["boilerplate"], "shared helpers must be listed as boilerplate")
        # move the source down three lines: the map follows
        src.write_text(";\n;\n;\n" + src.read_text())
        c2 = self.emit_ok(src, self.work / "b")
        step2 = next(f for f in h.load_map(c2)["functions"] if f["name"] == "pid-step")
        self.assertEqual(step2["line"], step["line"] + 3)
        self.assertEqual([c["line"] for c in step2["contracts"]], [c["line"] + 3 for c in step["contracts"]])
        self.assertEqual(self.check_map(c2), [])
        # a corrupted map is caught
        broken = h.load_map(c2)
        broken["entries"][len(broken["entries"]) // 2]["line"] += 1
        c2.with_suffix(".map.json").write_text(json.dumps(broken))
        self.assertNotEqual(self.check_map(c2), [])

    def test_debug_info_points_to_aura(self) -> None:
        src = self.work / "peek.aura"
        src.write_text(
            '(require "std/csub" all:)\n(c-sig peek (Int) -> Int)\n(define (peek i)\n  (with-region 32\n'
            "    (lambda (r)\n      (let ((a (alloc r (Array Int 4))))\n        (aref a i)))))\n(c-export peek)\n"
        )
        c_path = self.emit_ok(src, self.work)
        (self.work / "m.c").write_text(
            '#include <stdio.h>\n#include <stdlib.h>\n#include "peek.h"\n'
            'int main(int c, char **v) { (void)c; printf("%lld\\n", (long long)peek(atoll(v[1]))); return 0; }\n'
        )
        # compiler diagnostics name the .aura file
        r = sh([self.cc, "-std=c17", "-c", "-Wframe-larger-than=8", str(c_path), "-o", "p.o"], cwd=self.work)
        self.assertIn("peek.aura:3", r.stderr, r.stderr)
        # the DWARF line table (what gdb/lldb read) names the .aura file
        r = sh([self.cc, "-std=c17", "-g", "-O0", str(c_path), "m.c", "-o", "pk"], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        if shutil.which("objdump"):
            d = sh(["objdump", "--dwarf=decodedline", "pk"], cwd=self.work)
            self.assertIn("peek.aura", d.stdout)
        if shutil.which("addr2line") and shutil.which("nm"):
            addr = next(
                line.split()[0]
                for line in sh(["nm", "pk"], cwd=self.work).stdout.splitlines()
                if line.endswith(" peek")
            )
            a2l = sh(["addr2line", "-e", "pk", addr], cwd=self.work)
            self.assertRegex(a2l.stdout.strip(), r"peek\.aura:3$")
        # a crash stack names the .aura line
        asan = sh([self.cc, "-std=c17", "-g", "-O0", "-fsanitize=address", "-DAURA_SUB_NO_BOUNDS_CHECKS",
                   str(c_path), "m.c", "-o", "pka"], cwd=self.work)  # fmt: skip
        if asan.returncode == 0:
            run = subprocess.run(
                [str(self.work / "pka"), "4"], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            if "AddressSanitizer" in run.stderr:
                self.assertRegex(run.stderr, r"in peek \S*peek\.aura:7")

    # -- #5630 ---------------------------------------------------------
    def build_pid(self, pid_src: Path, work: Path) -> Path:
        work.mkdir(parents=True, exist_ok=True)
        c_path = self.emit_ok(pid_src, work)
        exe = work / "replay"
        r = sh(
            [self.cc, "-std=c17", "-O2", "-I", str(work), str(c_path), str(PID / "replay.c"), "-o", str(exe)], cwd=work
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        return exe

    def test_pid_golden_replay(self) -> None:
        golden = PID / "golden.txt"
        rec = self.work / "record"
        r = sh(
            [
                self.cc,
                "-std=c17",
                "-O2",
                "-I",
                str(PID),
                str(PID / "legacy_pid.c"),
                str(PID / "record_golden.c"),
                "-o",
                str(rec),
            ],
            cwd=self.work,
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        out = subprocess.run([str(rec)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
        self.assertEqual(out.stdout, golden.read_text(), "the recorder must reproduce golden.txt")
        rows = [tuple(int(x) for x in line.split()) for line in golden.read_text().splitlines()[1:]]
        outs = [row[2] for row in rows]
        self.assertIn(10000, outs)  # stimulus reaches both actuator limits
        self.assertIn(0, outs)
        exe = self.build_pid(PID / "pid.aura", self.work / "aura")
        run = subprocess.run(
            [str(exe), str(golden)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
        )
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertEqual(run.stdout.strip(), f"replay ok {len(rows)} steps")
        # the interpreter runs the same pid.aura on the same rows
        rows_lit = " ".join(f"({a} {b} {c})" for a, b, c in rows)
        driver = (
            PID.joinpath("pid.aura").read_text()
            + f"\n(define rows '({rows_lit}))\n(define p (Pid))\n"
            + "(pid-init p 1200 150 300 (car (cdr (car rows))) 0 10000 -5000 8000)\n"
            + "(define (go rs bad) (if (null? rs) bad\n"
            + "  (go (cdr rs) (if (= (pid-step p (car (car rs)) (car (cdr (car rs)))) (car (cdr (cdr (car rs))))) bad (+ bad 1)))))\n"
            + "(display (go rows 0))(newline)\n"
        )
        (self.work / "interp_pid.aura").write_text(driver)
        ir = sh(
            [str(h.AURA_BIN), "--grant", "read,mutate", "interp_pid.aura"],
            cwd=self.work,
            timeout=wait_utils.scaled_timeout(300),
        )
        self.assertEqual(ir.returncode, 0, ir.stderr[-800:])
        self.assertEqual(ir.stdout.strip().splitlines()[0], "0", ir.stdout[-400:])
        # speed and size, reproducible method; numbers go to the log
        bench = self.work / "bench"
        r = sh([self.cc, "-std=c17", "-O2", "-I", str(PID), "-I", str(self.work / "aura"), str(PID / "legacy_pid.c"),
                str(self.work / "aura" / "pid.c"), str(PID / "bench.c"), "-o", str(bench)], cwd=self.work)  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stderr)
        b = subprocess.run([str(bench)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120))
        self.assertEqual(b.returncode, 0, b.stdout)
        self.assertIn("same-output yes", b.stdout)
        sizes = []
        for name, c in (("legacy", PID / "legacy_pid.c"), ("aura", self.work / "aura" / "pid.c")):
            obj = self.work / f"{name}.o"
            r = sh([self.cc, "-std=c17", "-O2", "-I", str(PID), "-c", str(c), "-o", str(obj)], cwd=self.work)
            self.assertEqual(r.returncode, 0, r.stderr)
            if shutil.which("size"):
                sz = sh(["size", str(obj)], cwd=self.work).stdout.splitlines()[-1].split()[0]
                sizes.append(f"{name} text={sz}")
        print(f"\nsubset-c PID ({self.cc} -O2): {b.stdout.strip()}; {'; '.join(sizes)}", file=sys.stderr)

    def test_pid_tamper_turns_red(self) -> None:
        text = (PID / "pid.aura").read_text()
        out_clamp = "(clamp (- (+ pterm integ) dterm) (Pid-out-min p) (Pid-out-max p))"
        integ_clamp = (
            "(clamp (+ (Pid-integ p) (quotient (* (Pid-ki p) err) 1000))\n"
            "                       (Pid-integ-min p) (Pid-integ-max p))"
        )
        self.assertIn(out_clamp, text)
        self.assertIn(integ_clamp, text)
        tampered = {
            "no_output_saturation": text.replace(out_clamp, "(- (+ pterm integ) dterm)"),
            "no_anti_windup": text.replace(integ_clamp, "(+ (Pid-integ p) (quotient (* (Pid-ki p) err) 1000))"),
        }
        for name, body in tampered.items():
            d = self.work / name
            d.mkdir()
            src = d / "pid.aura"
            src.write_text(body)
            exe = self.build_pid(src, d / "out")
            run = subprocess.run(
                [str(exe), str(PID / "golden.txt")],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
            )
            self.assertEqual(run.returncode, 1, f"{name}: {run.stdout}")
            self.assertIn("replay FAILED", run.stdout)

    # -- #5771 ---------------------------------------------------------
    def test_region_capacity(self) -> None:
        """#5771: a region too small for its allocs fails in the interpreter
        too, and at compile time when the allocs run on every entry."""
        head = (
            '(require "std/csub" all:)\n'
            "(c-struct Mb (addr Int) (rx (Array Int 256)) (len Int) (ok Bool))\n"  # 8+2048+8+1 -> 2072
        )
        # the interpreter charges the C sizes: 2072 > 2048, 2072 <= 4096
        prog = self.work / "cap_interp.aura"
        prog.write_text(
            head
            + "(define (fits cap) (with-region cap (lambda (r) (let ((m (alloc r Mb))) (set-Mb-addr! m 7) (Mb-addr m)))))\n"
            + "(display (fits 4096)) (newline)\n"
            + "(display (try (fits 2048) (catch (e) 'trapped))) (newline)\n"
            + "(display (try (with-region 20 (lambda (r) (alloc r Bool) (alloc r (Array Int 2)))) (catch (e) 'trapped)))\n"
        )  # fmt: skip
        r = sh([str(h.AURA_BIN), str(prog)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        # Bool at 0, then the Int array aligned to 8: 8 + 16 = 24 > 20, as in C
        self.assertEqual(r.stdout.split(), ["7", "trapped", "trapped"], r.stdout + r.stderr)
        # compile time: the straight-line alloc cannot fit 2048 bytes
        src = self.work / "cap.aura"
        src.write_text(
            head
            + "(c-sig mb-selftest (Int) -> Int)\n"
            + "(define (mb-selftest n)\n"
            + "  (with-region 2048\n"
            + "    (lambda (r) (let ((m (alloc r Mb))) (set-Mb-addr! m n) (Mb-addr m)))))\n"
            + "(c-export mb-selftest)\n"
        )
        r = h.emit(src, self.work / "cap")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual({(d[0], d[1]) for d in h.diagnostics(r.stderr)}, {("S022", 6)}, r.stderr)
        self.assertIn("2072 bytes at offset 0", r.stderr)
        # an alloc in a branch or a loop body is not summed (it may not run)
        src.write_text(
            head
            + "(c-sig pick (Int) -> Int)\n"
            + "(define (pick n)\n"
            + "  (with-region 2100\n"
            + "    (lambda (r) (let ((a (alloc r Mb)))\n"
            + "      (if (> n 0) (let ((b (alloc r Mb))) (Mb-len b)) (Mb-len a))))))\n"
            + "(c-export pick)\n"
        )
        self.emit_ok(src, self.work / "cap2")

    def test_stack_budget(self) -> None:
        """#5771: region bytes per function and along the call graph in
        map.json; --max-stack and the freestanding default reject more."""
        src = self.work / "stack.aura"
        src.write_text(
            '(require "std/csub" all:)\n'
            "(c-sig leaf (Int) -> Int)\n"
            "(define (leaf n) (with-region 512 (lambda (r) (let ((a (alloc r (Array Int 4)))) (aset! a 0 n) (aref a 0)))))\n"
            "(c-sig mid (Int) -> Int)\n"
            "(define (mid n) (with-region 1024 (lambda (r) (let ((a (alloc r (Array Int 4)))) (aset! a 0 n) (+ (aref a 0) (leaf n))))))\n"
            "(c-sig loop (Int) -> Int)\n"
            "(define (loop n) (if (= n 0) (mid 0) (+ 1 (loop (- n 1)))))\n"
            "(c-export mid loop)\n"
        )  # fmt: skip
        c_path = self.emit_ok(src, self.work / "stack")
        fns = {f["name"]: f for f in h.load_map(c_path)["functions"]}
        self.assertEqual((fns["leaf"]["region_bytes"], fns["leaf"]["stack_bound"]), (512, 512))
        self.assertEqual((fns["mid"]["region_bytes"], fns["mid"]["stack_bound"]), (1024, 1536))
        # a (non-tail) recursion without region buffers: frames unbounded, region bytes not
        self.assertEqual((fns["loop"]["recursive"], fns["loop"]["stack_bound"]), (True, None))
        self.assertEqual(fns["loop"]["region_bound"], 1536)
        r = h.emit(src, self.work / "s1", "--max-stack", "1024")
        self.assertEqual({(d[0], d[1]) for d in h.diagnostics(r.stderr)}, {("S022", 5)}, r.stderr)
        self.assertIn("'mid' can put 1536 bytes", r.stderr)
        self.emit_ok(src, self.work / "s2", "--max-stack", "1536")
        # repro 2: a recursion with a 1 MiB region per level
        rec = self.work / "scratch.aura"
        rec.write_text(
            '(require "std/csub" all:)\n'
            "(c-sig scratch (Int) -> Int)\n"
            "(define (scratch n)\n"
            "  (with-region 1048576\n"
            "    (lambda (r)\n"
            "      (let ((a (alloc r (Array Int 1000))))\n"
            "        (aset! a 0 n)\n"
            "        (if (= n 0) 0 (+ (aref a 0) (scratch (- n 1))))))))\n"
            "(c-export scratch)\n"
        )
        c_path = self.emit_ok(rec, self.work / "rec")  # no budget asked: compiles
        fn = h.load_map(c_path)["functions"][0]
        self.assertEqual((fn["region_bytes"], fn["region_bound"], fn["stack_bound"]), (1048576, None, None))
        r = h.emit(rec, self.work / "rec2", "--max-stack", "16384")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertEqual({(d[0], d[1]) for d in h.diagnostics(r.stderr)}, {("S022", 3)}, r.stderr)
        self.assertIn("'scratch' is recursive (scratch) and every level puts 1048576 bytes", r.stderr)
        # --freestanding has a budget by default; 0 turns it off
        r = h.emit(rec, self.work / "rec3", "--freestanding")
        self.assertEqual(r.returncode, 1, r.stderr)
        self.assertIn("--max-stack 8192", r.stderr)
        self.emit_ok(rec, self.work / "rec4", "--freestanding", "--max-stack", "0")
        # a call through a function value reaches every address-taken function
        ind = self.work / "ind.aura"
        ind.write_text(
            '(require "std/csub" all:)\n'
            "(c-sig big (Int) -> Int)\n"
            "(define (big n) (with-region 4000 (lambda (r) (let ((a (alloc r (Array Int 2)))) (aset! a 0 n) (aref a 0)))))\n"
            "(c-sig apply1 ((Fn (Int) Int) Int) -> Int)\n"
            "(define (apply1 f n) (f n))\n"
            "(c-sig top (Int) -> Int)\n"
            "(define (top n) (apply1 big n))\n"
            "(c-export top)\n"
        )  # fmt: skip
        fns = {f["name"]: f for f in h.load_map(self.emit_ok(ind, self.work / "ind"))["functions"]}
        self.assertEqual(fns["apply1"]["stack_bound"], 4000)


if __name__ == "__main__":
    unittest.main()
