#!/usr/bin/env python3
"""Issue #6027+: adaptive compilation observability and behavior.

Rows:
 * P3: `(jit:units)` lists both a per-binding tier unit and a --jit unit
   with their dependency list.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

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
        proc = subprocess.run(args, capture_output=True, text=True, timeout=90, env=env)
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise AssertionError(f"aura {mode} failed rc={proc.returncode}\n{proc.stderr[-1200:]}")
    return proc.stdout


class AdaptiveJit(unittest.TestCase):
    def test_jit_units_lists_tier_and_jit(self) -> None:
        for mode, env in (("", {"AURA_TIER_JIT_SYNC": "1"}), ("--jit", None)):
            with self.subTest(mode=mode or "tw-tier"):
                out = run_aura(mode, env)
                self.assertIn("200010000", out)
                self.assertNotIn("units=0", out)
                self.assertIn("tier=1 state=Live", out)
                self.assertIn("deps=1", out)


if __name__ == "__main__":
    unittest.main()
