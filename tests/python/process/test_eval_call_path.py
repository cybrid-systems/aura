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


def load_tests(loader, tests, pattern):
    del loader, tests, pattern
    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        class_name, method_name = spec.split(".")
        suite.addTest(getattr(sys.modules[__name__], class_name)(method_name))
    return suite


if __name__ == "__main__":
    unittest.main()
