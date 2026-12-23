"""Process checks for the value a catch / guard clause binds.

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

PROCESS_THEME = "error handling"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
CASES = (
    (5839, "a fresh error string survives allocation in a catch body", "CatchRoot.test_try_fresh_message"),
    (5839, "a catch body that tail-calls keeps the bound value", "CatchRoot.test_try_tail_call_rethrow"),
    (5839, "a guard clause keeps its bound value", "CatchRoot.test_guard_fresh_message"),
    (5839, "the interpreter and --jit agree", "CatchRoot.test_jit_agrees"),
)

PROGRAM = """
(define (churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))
(define (h2) (try (error "x" 1) (catch (e) (churn 20000) e)))
(define (h) (try (error (string-append "bo" "om")) (catch (e) (churn 20000) e)))
(define (again) (try (try (error (string-append "in" "ner")) (catch (e) (churn 20000) (raise e)))
                     (catch (e2) e2)))
(define (count-bad k bad)
  (if (= k 0) bad
      (count-bad (- k 1) (if (equal? (h) "boom") bad (+ bad 1)))))
(write (h2)) (newline)
(write (h)) (newline)
(write (again)) (newline)
(write (count-bad 20 0)) (newline)
"""

GUARD_PROGRAM = """
(define (churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))
(define (g) (guard (e (#t (churn 20000) e)) (error (string-append "gu" "ard"))))
(write (g)) (newline)
"""

EXPECTED = '"x 1"\n"boom"\n"inner"\n0\n'


class CatchRoot(unittest.TestCase):
    def run_aura(self, src: str, *flags: str) -> subprocess.CompletedProcess[str]:
        env = {k: v for k, v in os.environ.items() if not k.startswith("AURA_")}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "catch_root.aura"
            path.write_text(src, encoding="utf-8")
            return subprocess.run(
                [str(AURA_BIN), *flags, str(path)],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(120),
            )

    def test_try_fresh_message(self) -> None:
        ran = self.run_aura(PROGRAM)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.splitlines()[:2], ['"x 1"', '"boom"'])

    def test_try_tail_call_rethrow(self) -> None:
        ran = self.run_aura(PROGRAM)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout, EXPECTED)

    def test_guard_fresh_message(self) -> None:
        ran = self.run_aura(GUARD_PROGRAM)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout, '"guard"\n')

    def test_jit_agrees(self) -> None:
        interp = self.run_aura(PROGRAM)
        jit = self.run_aura(PROGRAM, "--jit")
        self.assertEqual(interp.returncode, 0, interp.stderr)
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
