#!/usr/bin/env python3
"""Regression for the JIT list primitives and the evaluator-list guard (#5687).

The JIT pair table (g_pair_slots) is not the evaluator's pairs_, so:
  * list/list-sort/append/length called as primitive values run natively
    over the JIT table (aura_jit_list* in aura_jit_runtime.cpp);
  * a prim that mints an EVALUATOR list (hash-keys/hash-values/reverse/read)
    makes exec_jit run the IR once instead, because (car (hash-keys h))
    would read the wrong table and answer 0.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

CASES: list[tuple[str, str]] = [
    (
        "(define xs (list 3 1 2))\n"
        "(write xs) (newline)\n"
        "(write (length xs)) (newline)\n"
        "(write (list-sort xs <)) (newline)\n"
        "(write (append xs (list 4))) (newline)\n",
        "(3 1 2)\n3\n(1 2 3)\n(3 1 2 4)\n",
    ),
    (
        "(write (list-sort < (list 3 1 2))) (newline)\n",
        "(1 2 3)\n",
    ),
    # An evaluator-list producer must not reach a native car.
    (
        '(require "std/hash" all:)\n(write (car (hash-keys (hash \'a 1)))) (newline)\n',
        "a\n",
    ),
]


def run_aura(args: list[str], timeout: float = 60) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    with tempfile.TemporaryDirectory() as tmp:
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=tmp,
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )


class TestJitListPrimitives(unittest.TestCase):
    def test_jit_matches_interpreter(self) -> None:
        for src, expect in CASES:
            with self.subTest(src=src[:40]):
                interp = run_aura(["-e", src])
                jit = run_aura(["--jit", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(interp.stdout, expect)
                self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
                self.assertEqual(jit.stdout, expect, jit.stderr)


if __name__ == "__main__":
    unittest.main()
