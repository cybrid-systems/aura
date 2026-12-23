#!/usr/bin/env python3
"""Regression for native foldl on the JIT pair table (#5724).

std/list's helpers call the higher-order foldl primitive. The evaluator's
foldl hands the folding function to apply_closure, which cannot dispatch a
JIT closure (a raw runtime id), so exec_jit refused the whole program and
ran the IR. aura_jit_foldl walks g_pair_slots and calls the function
through the native closure dispatch instead.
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
    # primitive combiner
    ("(write (foldl + 0 (list 1 2 3 4))) (newline)\n", "10\n"),
    # JIT closure combiner
    (
        "(write (foldl (lambda (acc x) (+ acc x)) 0 (list 1 2 3))) (newline)\n",
        "6\n",
    ),
    # std/list's own helper shape (sum) after the module is inlined
    (
        '(require "std/list" all:)\n(write (foldl + 0 (list 5 6 7))) (newline)\n',
        "18\n",
    ),
    # native map / filter with JIT closures
    (
        "(write (map (lambda (x) (* x 2)) (list 1 2 3))) (newline)\n",
        "(2 4 6)\n",
    ),
    (
        "(write (filter (lambda (x) (> x 2)) (list 1 2 3 4))) (newline)\n",
        "(3 4)\n",
    ),
]


def run_aura(
    args: list[str], timeout: float = 60, extra_env: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    if extra_env:
        env.update(extra_env)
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


class TestJitNativeFoldl(unittest.TestCase):
    def test_foldl_matches_interpreter(self) -> None:
        for src, expect in CASES:
            with self.subTest(src=src[:40]):
                interp = run_aura(["-e", src])
                jit = run_aura(["--jit", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(interp.stdout, expect)
                self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
                self.assertEqual(jit.stdout, expect, jit.stderr)

    def test_foldl_is_not_refused(self) -> None:
        src = "(write (foldl + 0 (list 1 2 3))) (newline)\n"
        jit = run_aura(["--jit", src], extra_env={"AURA_JIT_COMPILE_TRACE": "1"})
        self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
        self.assertNotIn("refused primitive value foldl", jit.stderr)
        self.assertNotIn("[jit] fallback", jit.stderr)


if __name__ == "__main__":
    unittest.main()
