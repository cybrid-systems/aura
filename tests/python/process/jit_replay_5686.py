#!/usr/bin/env python3
"""Regression for #5686: never replay a program after leaving native.

exec_jit used to run the native entry first and, when a primitive VALUE
could not be dispatched (append, list?, ...), fall back to eval_ir on the
original input. The whole program ran a second time, so every earlier
top-level form's output was printed again.

The fix scans the lowered IR before the native call: if any function calls
a primitive value the native dispatch refuses, the driver runs the IR once
instead. The fallback is the issue's "refuse before executing" option.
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
    # append is a primitive value the native frame cannot dispatch.
    (
        '(display "x") (newline)\n(display (append (list 1) (append (list 2) (list 3)))) (newline)\n',
        "x\n(1 2 3)\n",
    ),
    # list? walks the evaluator pair heap, so it stays refused too.
    ('(display "a") (display (list? (list 1 2))) (newline)\n', "a#t\n"),
]


def run_aura(args: list[str], timeout: float = 90) -> subprocess.CompletedProcess[str]:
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


class TestIssue5686NoReplayAfterLeaveNative(unittest.TestCase):
    def test_refused_primitive_value_runs_ir_once(self) -> None:
        for src, expect in CASES:
            with self.subTest(src=src):
                interp = run_aura(["-e", src])
                jit = run_aura(["--jit", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
                self.assertEqual(jit.stdout, expect, src)
                self.assertEqual(jit.stdout, interp.stdout, src)


if __name__ == "__main__":
    unittest.main()
