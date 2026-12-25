#!/usr/bin/env python3
"""Issue #6027+: adaptive compilation observability and behavior.

Rows:
 * P3: `(jit:units)` lists both a per-binding tier unit and a --jit unit
   with their dependency list.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "jit"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (
        6027,
        "jit:units lists TW tier and --jit units with deps",
        "AdaptiveJit.test_jit_units_lists_tier_and_jit",
    ),
    (
        6030,
        "tier2 constant specialization + guard deopt trace",
        "AdaptiveJit.test_tier2_constant_specialization",
    ),
    (
        6032,
        "rebind invalidates and recompiles caller correctly",
        "AdaptiveJit.test_rebind_invalidation_recompile",
    ),
    (
        6033,
        "deopt storm bounded compiles + trace events",
        "AdaptiveJit.test_deopt_storm_bounded",
    ),
    (
        6035,
        "jit:adaptive stats exposes adaptive runtime fields",
        "AdaptiveJit.test_jit_adaptive_stats_fields",
    ),
    (
        6169,
        "Copy-and-Patch Tier-1 stencil four-mode consistency",
        "AdaptiveJit.test_tier1_stencil_modes_consistency",
    ),
    (
        6170,
        "profile-guided devirtualization/inlining with guarded fallback",
        "AdaptiveJit.test_profile_guided_devirt_inline_guard_fallback",
    ),
    (
        6171,
        "Tier-2 loop OSR in top-level and fiber contexts",
        "AdaptiveJit.test_tier2_loop_osr_top_level_and_fiber",
    ),
    (
        6174,
        "Escape analysis driven pair SROA stack allocation",
        "AdaptiveJit.test_escape_sroa_pair_stack_allocation",
    ),
    (
        6176,
        "SIMD vector-fill and vector-copy builtins",
        "AdaptiveJit.test_simd_vector_fill_copy",
    ),
    (
        6177,
        "PGO + LLVM BOLT toolchain pipeline",
        "AdaptiveJit.test_pgo_bolt_toolchain_pipeline",
    ),
    (
        6178,
        "v0.3.15 benchmark matrix and regression gate",
        "AdaptiveJit.test_v0315_benchmark_matrix_gate",
    ),
)

PROGRAM = """\
(define (f x) (+ x 1))
(define n 0)
(let loop ((i 0))
  (if (< i 20000)
      (begin (set! n (+ n (f i))) (loop (+ i 1)))
      #f))
(display n) (newline)
(display (jit:units))
"""


def run_aura(mode: str, extra_env: dict[str, str] | None = None) -> str:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    if extra_env:
        env.update(extra_env)
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
        fh.write(PROGRAM)
        path = fh.name
    try:
        args = [str(AURA_BIN), "--quiet", "--preset", "dev"]
        if mode:
            args.append(mode)
        args.append(path)
        proc = subprocess.run(args, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(90), env=env)
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise AssertionError(f"aura {mode} failed rc={proc.returncode}\n{proc.stderr[-1200:]}")
    return proc.stdout


def run_program(program: str, extra_env: dict[str, str], mode: str = "") -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env.update(extra_env)
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
        fh.write(program)
        path = fh.name
    try:
        args = [str(AURA_BIN), "--quiet", "--preset", "dev"]
        if mode:
            args.append(mode)
        args.append(path)
        proc = subprocess.run(
            args,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(90),
            env=env,
        )
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise AssertionError(f"aura spec probe failed rc={proc.returncode}\n{proc.stderr[-1200:]}")
    return proc


PROGRAM_TIER2_SPEC = """\
(define (choose x n)
  (if (= n 0)
      (if (= x 8) 111 222)
      (choose x (- n 1))))
(define warm 0)
(let loop ((i 0))
  (if (< i 3000000)
      (begin (set! warm (+ warm i)) (loop (+ i 1)))
      #f))
(display warm) (newline)
(define acc 0)
(let loop ((i 0))
  (if (< i 400)
      (begin (set! acc (+ acc (choose 8 0))) (loop (+ i 1)))
      #f))
(display acc) (newline)
(display (choose 9 0)) (newline)
(display (jit:units))
"""


class AdaptiveJit(unittest.TestCase):
    def test_jit_units_lists_tier_and_jit(self) -> None:
        for mode, env in (("", {"AURA_TIER_JIT_SYNC": "1"}), ("--jit", None)):
            with self.subTest(mode=mode or "tw-tier"):
                out = run_aura(mode, env)
                self.assertIn("200010000", out)
                self.assertNotIn("units=0", out)
                self.assertRegex(out, r"tier=[12] state=Live")
                self.assertNotIn("deps=0", out)
                self.assertRegex(out, r"deps=[0-9a-f]+:[0-9]+")

    def test_tier2_constant_specialization(self) -> None:
        proc = run_program(
            PROGRAM_TIER2_SPEC,
            {
                "AURA_TIER_JIT_HOT": "300",
                "AURA_TIER_JIT_SYNC": "1",
                "AURA_JIT_SPEC_TRACE": "1",
            },
        )
        self.assertIn("44400", proc.stdout)
        self.assertIn("222", proc.stdout)
        self.assertIn("tier=2 state=Live", proc.stdout)
        self.assertIn("[tier2-spec]", proc.stderr)
        self.assertIn("branches-eliminated=", proc.stderr)
        self.assertIn("guard-failed", proc.stderr)
        self.assertIn("deopt", proc.stderr)

    def test_tier1_stencil_modes_consistency(self) -> None:
        program = """\
(define (f x) (if (< x 10) (+ (* x 3) 1) (- (* x 2) 1)))
(define total 0)
(let loop ((i 0))
  (if (< i 200)
      (begin (set! total (+ total (f i))) (loop (+ i 1)))
      #f))
(display total) (newline)
"""
        base_env = {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "0", "AURA_TIER_JIT_TRACE": "1"}
        outputs: dict[str, str] = {}
        for mode in ("", "--typecheck", "--ir", "--jit"):
            proc = run_program(program, base_env, mode)
            if mode == "--typecheck":
                self.assertIn("no errors", proc.stdout)
                continue
            outputs[mode or "plain"] = proc.stdout.strip()
            if mode == "":
                self.assertIn("[tier1]", proc.stderr)
                self.assertIn("stencil bytes=", proc.stderr)
        self.assertEqual(set(outputs.values()), {"39665"}, outputs)
        self.assertEqual(set(outputs.keys()), {"plain", "--ir", "--jit"})

    def test_profile_guided_devirt_inline_guard_fallback(self) -> None:
        program = """\
(set-code "(define (inc x) (+ x 1)) (define (dec x) (- x 1)) (define (apply2 f x) (f x))")
(eval-current)
(define acc 0)
(let loop ((i 0))
  (if (< i 5000)
      (begin (set! acc (+ acc (apply2 inc i))) (loop (+ i 1)))
      (begin (display acc) (newline))))
(display (apply2 dec 10)) (newline)
(display (apply2 inc 10)) (newline)
(mutate :rebind "inc" "(lambda (x) (+ x 2))" "t")
(display (apply2 inc 10)) (newline)
"""
        env = {
            "AURA_SANDBOX": "restricted",
            "AURA_TIER_JIT_HOT": "300",
            "AURA_JIT_SPEC_TRACE": "1",
            "AURA_TIER_JIT_SYNC": "1",
        }
        proc = run_program(program, env)
        self.assertEqual(proc.stdout.strip().splitlines(), ["12502500", "9", "11", "12"])
        self.assertIn("inline-sites=1", proc.stderr)
        self.assertIn("devirt-specs=1", proc.stderr)
        baseline = run_program(program, {"AURA_SANDBOX": "restricted", "AURA_JIT": "0"})
        self.assertEqual(proc.stdout.strip(), baseline.stdout.strip())

    def test_tier2_loop_osr_top_level_and_fiber(self) -> None:
        program = """\
(define i 0)
(define acc 0)
(while (< i 20000)
  (set! acc (+ acc i))
  (set! i (+ i 1)))
(display acc) (newline)
(define fb (fiber:spawn (lambda ()
  (let ((j 0) (sum 0))
    (while (< j 20000)
      (set! sum (+ sum j))
      (set! j (+ j 1)))
    sum))))
(display (fiber:join fb)) (newline)
"""
        env = {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_TRACE": "1", "AURA_TIER_JIT_SYNC": "1"}
        proc = run_program(program, env)
        self.assertEqual(proc.stdout.strip().splitlines(), ["199990000", "199990000"])
        self.assertIn("__tier6161__while", proc.stderr)
        self.assertIn("native call ok", proc.stderr)
        baseline = run_program(program, {"AURA_JIT": "0"})
        self.assertEqual(proc.stdout.strip(), baseline.stdout.strip())

    def test_escape_sroa_pair_stack_allocation(self) -> None:
        program = """\
(define i 0)
(define acc 0)
(while (< i 20000)
  (let ((p (cons i (+ i 1))))
    (set! acc (+ acc (car p) (cdr p))))
  (set! i (+ i 1)))
(display acc) (newline)
(define m (engine:metrics "query:alloc-stats"))
(display "STACK=") (display (hash-ref m "stack-replaced-objs" 0))
(display " SREP=") (display (hash-ref m "stack-replaced-bytes" 0))
(newline)
"""
        base_env = {
            "AURA_SANDBOX": "off",
            "AURA_PIPELINE_STRICT": "0",
            "AURA_TIER_JIT_HOT": "2",
            "AURA_TIER_JIT_SYNC": "1",
            "AURA_TIER_JIT_TRACE": "1",
            "AURA_ESCAPE": "1",
        }
        with tempfile.TemporaryDirectory() as cache_on, tempfile.TemporaryDirectory() as cache_off:
            env_on = dict(base_env)
            env_on["AURA_JIT_CACHE_DIR"] = cache_on
            env_off = dict(base_env)
            env_off["AURA_ESCAPE"] = "0"
            env_off["AURA_JIT_CACHE_DIR"] = cache_off
            proc_on = run_program(program, env_on)
            proc_off = run_program(program, env_off)
        self.assertIn("native call ok", proc_on.stderr)
        on_lines = proc_on.stdout.strip().splitlines()
        off_lines = proc_off.stdout.strip().splitlines()
        self.assertEqual(on_lines[0], "400000000")
        self.assertEqual(off_lines[0], on_lines[0])
        on_fields = dict(tok.split("=") for tok in on_lines[1].split())
        off_fields = dict(tok.split("=") for tok in off_lines[1].split())
        self.assertGreater(int(on_fields["STACK"]), 0)
        self.assertGreater(int(on_fields["SREP"]), 0)
        self.assertEqual(int(off_fields["STACK"]), 0)

    def test_simd_vector_fill_copy(self) -> None:
        program = """\
(define v (make-vector 1000 1))
(vector-fill! v 42)
(define w (vector-copy v 10 20))
(display (vector-ref v 999)) (display " ") (display (vector-ref w 9)) (newline)
"""
        proc = run_program(program, {})
        self.assertEqual(proc.stdout.strip(), "42 42")
        baseline = run_program(program, {"AURA_JIT": "0"})
        self.assertEqual(proc.stdout.strip(), baseline.stdout.strip())

    def test_pgo_bolt_toolchain_pipeline(self) -> None:
        root = Path(__file__).resolve().parents[3]
        self.assertTrue((root / "tests" / "pgo_train.py").exists())
        proc = subprocess.run(
            [sys.executable, str(root / "build.py"), "pgo", "bolt", "--self-test"],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(180),
            cwd=root,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr[-1000:])
        self.assertIn("BOLT", proc.stdout)
        dry = subprocess.run(
            [
                sys.executable,
                str(root / "build.py"),
                "pgo",
                "bolt",
                "--dry-run",
                "--binary",
                str(AURA_BIN),
                "--output",
                "/tmp/aura.bolt",
            ],
            capture_output=True,
            text=True,
            timeout=60,
            cwd=root,
        )
        self.assertEqual(dry.returncode, 0, dry.stderr[-800:])
        self.assertIn("--reorder-functions=hfsort", dry.stdout)

    def test_v0315_benchmark_matrix_gate(self) -> None:
        root = Path(__file__).resolve().parents[3]
        self.assertTrue((root / "tests" / "bench" / "matrix_gate.py").exists())
        self.assertTrue((root / "tests" / "bench" / "matrix_thresholds.json").exists())
        proc = subprocess.run(
            [sys.executable, str(root / "tests" / "bench" / "matrix_gate.py"), "--self-test"],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            cwd=root,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr[-1000:] + proc.stdout[-1000:])
        self.assertIn("matrix self-test passed", proc.stdout)

    def test_jit_adaptive_stats_fields(self) -> None:
        program = """\
(define (f x) (+ x 1))
(let loop ((i 0))
  (if (< i 20000)
      (begin (f i) (loop (+ i 1)))
      #f))
(let ((s (stats:get "jit:adaptive")))
  (display (hash-ref s "adaptive-units" 0)) (display " ")
  (display (hash-ref s "adaptive-compiles" -1)) (display " ")
  (display (hash-ref s "adaptive-code-budget" 0)) (display " ")
  (display (hash-ref s "adaptive-trace-events" 0)) (display " ")
  (display (hash-ref s "schema-enabled-compat-a" 0)) (newline))
"""
        proc = run_program(program, {"AURA_TIER_JIT_SYNC": "1"})
        parts = proc.stdout.strip().split()
        self.assertEqual(len(parts), 5, proc.stdout)
        self.assertGreaterEqual(int(parts[0]), 1)
        self.assertGreaterEqual(int(parts[1]), 1)
        self.assertGreater(int(parts[2]), 0)
        self.assertEqual(int(parts[4]), 6026)

    def test_deopt_storm_bounded(self) -> None:
        proc = run_program(
            PROGRAM_TIER2_SPEC,
            {
                "AURA_TIER_JIT_HOT": "300",
                "AURA_TIER_JIT_SYNC": "1",
                "AURA_JIT_SPEC_TRACE": "1",
                "AURA_JIT_ADAPTIVE_TRACE": "1",
            },
        )
        self.assertIn("222", proc.stdout)
        lines = [line for line in proc.stderr.splitlines() if line.startswith("[adaptive]")]
        self.assertTrue(any("tier2" in line or "tier1" in line for line in lines), lines[:10])
        self.assertTrue(any("guard-fail" in line for line in lines), lines[:10])
        self.assertTrue(any("deopt" in line for line in lines), lines[:10])
        compiles = [line for line in lines if "tier1" in line or "tier2" in line]
        self.assertLessEqual(len(compiles), 10, lines)

    def test_rebind_invalidation_recompile(self) -> None:
        program = """\
(set-code "(define (callee x) (+ x 1)) (define (caller x) (callee x))")
(eval-current)
(display (caller 1)) (newline)
(define acc 0)
(let loop ((i 0))
  (if (< i 20000)
      (begin (set! acc (+ acc (caller i))) (loop (+ i 1)))
      #f))
(display acc) (newline)
(mutate :rebind "callee" "(lambda (x) (+ x 2))" "t")
(display (caller 1)) (newline)
(define acc2 0)
(let loop ((i 0))
  (if (< i 20000)
      (begin (set! acc2 (+ acc2 (caller i))) (loop (+ i 1)))
      #f))
(display acc2) (newline)
(display (jit:units))
"""
        proc = run_program(
            program,
            {
                "AURA_PIPELINE_STRICT": "0",
                "AURA_TIER_JIT_SYNC": "1",
            },
        )
        self.assertIn("200010000", proc.stdout)
        self.assertIn("200030000", proc.stdout)
        self.assertTrue(proc.stdout.startswith("2\n"), proc.stdout[:80])
        self.assertIn("\n3\n", proc.stdout)
        self.assertNotIn("units=0", proc.stdout)


if __name__ == "__main__":
    unittest.main()
