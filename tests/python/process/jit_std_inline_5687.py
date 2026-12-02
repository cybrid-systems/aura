#!/usr/bin/env python3
"""Regression for std source inlining on the --jit face (#5687).

run_cli_jit used to eval the std prelude into the evaluator, so every std
binding was an unresolved global to the JIT lowerer and #4607 sent the
whole program to the tree walker. The face now inlines the reachable std
defines (pruned, #5683), so std/list's sort compiles and runs natively;
programs that call a primitive the native frame cannot dispatch still run
the IR once (never a replay).

The inlined std prefix also must not leak its type warnings to the user.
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

SORT_SRC = '(require "std/list" all:)\n(write (sort < (list 3 1 2))) (newline)\n'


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


class TestJitStdInlining(unittest.TestCase):
    def test_std_sort_compiles_and_matches(self) -> None:
        interp = run_aura(["-e", SORT_SRC])
        jit = run_aura(["--jit", SORT_SRC])
        self.assertEqual(interp.returncode, 0, interp.stderr)
        self.assertEqual(interp.stdout, "(1 2 3)\n")
        self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
        self.assertEqual(jit.stdout, interp.stdout)
        # The prelude's own type diagnostics stay out of the user's stderr.
        self.assertNotIn("type warning", jit.stderr)

    def test_std_sort_is_native(self) -> None:
        jit = run_aura(["--jit", SORT_SRC], extra_env={"AURA_JIT_COMPILE_TRACE": "1"})
        self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
        self.assertIn("[jit] fn=sort", jit.stderr)


if __name__ == "__main__":
    unittest.main()
