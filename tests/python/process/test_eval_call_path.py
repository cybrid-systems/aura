"""Process checks for the interpreter's generic call path.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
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
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "interpreter calls"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 120
CASES = (
    (5838, "walker special forms still dispatch by name", "CallPath.test_special_forms"),
    (5838, "closure and prim calls outside the special-form set", "CallPath.test_plain_calls"),
    (5838, "a generic-path loop gives the same result under --jit", "CallPath.test_jit_agrees"),
    (
        6357,
        "cross-module calls evaluate stateful arguments exactly once across modes",
        "CallPath.test_cross_module_stateful_args_evaluated_once",
    ),
)

SPECIAL = """
(define (f x) (when (> x 0) (unless #f (+ x 1))))
(define (w n) (let ((i 0) (acc 0)) (while (< i n) (set! acc (+ acc i)) (set! i (+ i 1))) acc))
(write (list (f 3) (w 5)
             (try (error "boom") (catch (e) e))
             (guard (e (#t (list 'caught e))) (error "g"))
             (with-arena (1024) 5)))
(newline)
"""

PLAIN = """
(define (id x) x)
(define (twice g x) (g (g x)))
(define (loop-sum n)
  (let loop ((i 0) (acc 0))
    (if (>= i n) acc (loop (+ i 1) (+ acc (abs (id (- i))))))))
(write (list (twice id 7) (apply max (list 3 36 9)) (loop-sum 1000) (string-length "performance-region")))
(newline)
"""

CROSS_MODULE_CALLEE = """
(begin
  (define *sink-state* (vector 0))
  (define (sink a b)
    (vector-set! *sink-state* 0 (+ a b))
    (+ a b))
  (define (bump! box)
    (let ((v (+ (vector-ref box 0) 1)))
      (vector-set! box 0 v)
      v))
  (export sink bump!))
"""

CROSS_MODULE_INLINE_ARGS = """
(require "lib/mod_callee" all:)
(define (run-inline box i)
  (while (< i 200)
    (sink (bump! box) (bump! box))
    (set! i (+ i 1)))
  (vector-ref box 0))
(let ((b1 (vector 0)) (b2 (vector 0)))
  (write (list (run-inline b1 0) (run-inline b2 0)))
  (newline))
"""

CROSS_MODULE_LETSTAR_ARGS = """
(require "lib/mod_callee" all:)
(define (run-letstar box i)
  (while (< i 200)
    (let* ((a (bump! box))
           (b (bump! box)))
      (sink a b))
    (set! i (+ i 1)))
  (vector-ref box 0))
(let ((b1 (vector 0)) (b2 (vector 0)))
  (write (list (run-letstar b1 0) (run-letstar b2 0)))
  (newline))
"""


class CallPath(unittest.TestCase):
    def run_aura(self, src: str, *flags: str) -> subprocess.CompletedProcess[str]:
        env = {k: v for k, v in os.environ.items() if not k.startswith("AURA_")}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "call_path.aura"
            path.write_text(src, encoding="utf-8")
            return subprocess.run(
                [str(AURA_BIN), *flags, str(path)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(60),
            )

    def run_cross_module(
        self,
        main_src: str,
        flags: tuple[str, ...],
        extra_env: dict[str, str] | None = None,
    ) -> subprocess.CompletedProcess[str]:
        env = {k: v for k, v in os.environ.items() if not k.startswith("AURA_")}
        if extra_env:
            env.update(extra_env)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            lib = root / "lib"
            lib.mkdir()
            (lib / "mod_callee.aura").write_text(CROSS_MODULE_CALLEE, encoding="utf-8")
            main_path = root / "main.aura"
            main_path.write_text(main_src, encoding="utf-8")
            return subprocess.run(
                [str(AURA_BIN), "--preset", "ci", *flags, str(main_path)],
                capture_output=True,
                text=True,
                env=env,
                cwd=root,
                timeout=wait_utils.scaled_timeout(60),
            )

    def test_special_forms(self) -> None:
        ran = self.run_aura(SPECIAL)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.strip(), '(4 10 "boom" (caught "g") 5)')

    def test_plain_calls(self) -> None:
        ran = self.run_aura(PLAIN)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.strip(), "(7 36 499500 18)")

    def test_jit_agrees(self) -> None:
        interp = self.run_aura(PLAIN)
        jit = self.run_aura(PLAIN, "--jit")
        self.assertEqual(jit.returncode, 0, jit.stderr)
        self.assertEqual(interp.stdout, jit.stdout)

    def test_cross_module_stateful_args_evaluated_once(self) -> None:
        variants = (
            ("inline-default", CROSS_MODULE_INLINE_ARGS, (), None),
            ("inline-no-adaptive", CROSS_MODULE_INLINE_ARGS, (), {"AURA_JIT_ADAPTIVE": "0"}),
            ("inline-no-tier", CROSS_MODULE_INLINE_ARGS, (), {"AURA_TIER_JIT": "0"}),
            ("inline-ir", CROSS_MODULE_INLINE_ARGS, ("--ir",), None),
            ("inline-jit", CROSS_MODULE_INLINE_ARGS, ("--jit",), None),
            ("letstar-default", CROSS_MODULE_LETSTAR_ARGS, (), None),
            ("letstar-ir", CROSS_MODULE_LETSTAR_ARGS, ("--ir",), None),
            ("letstar-jit", CROSS_MODULE_LETSTAR_ARGS, ("--jit",), None),
        )
        for label, src, flags, extra_env in variants:
            with self.subTest(variant=label):
                ran = self.run_cross_module(src, flags, extra_env)
                self.assertEqual(ran.returncode, 0, ran.stderr)
                self.assertEqual(ran.stdout.strip(), "(400 400)")


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
