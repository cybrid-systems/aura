#!/usr/bin/env python3
"""Issue #5827: concurrent first (require ...) of one module from fibers.

Every fiber body requires std/iter itself, so 32 bodies race the first load.
Before the fix the require body used the shared temp_arena_ / export tables
unsynchronized: ASan saw a multi-terabyte COW-column resize, and runs failed
with SEGV or "unbound variable: <sym:N>". The require gate serializes the
body; every run must print the exact sum.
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

SRC = r"""
(define (work k)
  (require "std/iter" all:)
  (let ((acc 0) (i 0) (add (lambda (x) (+ x k))))
    (while (lambda () (< i 200)) (lambda ()
      (set! acc (add acc))
      (set! i (+ i 1))))
    acc))
(define fs (map (lambda (k) (fiber:spawn (lambda () (work k)))) (iota 32 1)))
(display (apply + (map fiber:join fs)))
(newline)
"""


class FiberRequireTests(unittest.TestCase):
    def test_concurrent_first_require_in_fibers(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            prog = Path(td) / "main.aura"
            prog.write_text(SRC)
            env = dict(os.environ)
            env["AURA_SANDBOX"] = "off"
            env["AURA_PIPELINE_STRICT"] = "0"
            for i in range(6):
                with self.subTest(run=i):
                    p = subprocess.run(
                        [str(AURA_BIN), str(prog)],
                        capture_output=True,
                        text=True,
                        env=env,
                        timeout=wait_utils.scaled_timeout(30),
                    )
                    self.assertEqual(p.returncode, 0, p.stderr[-1200:])
                    lines = p.stdout.strip().splitlines()
                    self.assertTrue(lines, p.stdout[-400:])
                    self.assertEqual(lines[-1], "105600", p.stdout[-400:])


if __name__ == "__main__":
    unittest.main()
