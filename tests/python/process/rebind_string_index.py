#!/usr/bin/env python3
"""Regression for #5688: string-index must not block unrelated rebinds.

A workspace define that calls string-index made every post-mutate
production solve fail with "solve_delta not SOLVED": the 2-String call
recorded a trivially-true CONSISTENT(String,String) delta constraint that
a later scoped solve pruned but never cleared. consistent_unify now
returns before recording a self-unification; string-index is also
registered with its optional start argument (2 or 3 args).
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


def run_aura(args: list[str], cwd: Path, timeout: float = 120) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    env["AURA_PATH"] = str(ROOT / "lib")
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
        check=False,
    )


WORKSPACES = {
    "two.aura": ('(define (g s) (string-index s "a"))\n(define (fuse bm vec) (+ (* 0.4 bm) (* 0.6 vec)))\n'),
    "three.aura": ('(define (g s) (string-index s "a" 0))\n(define (fuse bm vec) (+ (* 0.4 bm) (* 0.6 vec)))\n'),
}

MUTATE = '(set-code (read-file "{ws}"))\n(eval-current)\n(display (mutate :rebind "{name}" "{body}" "t"))\n(newline)\n'


class TestIssue5688RebindWithStringIndex(unittest.TestCase):
    def _rebind(self, ws: str, name: str, body: str) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / ws).write_text(WORKSPACES[ws], encoding="utf-8")
            (work / "mutate.aura").write_text(MUTATE.format(ws=ws, name=name, body=body), encoding="utf-8")
            return run_aura(["--preset", "dev", "mutate.aura"], work)

    def test_unrelated_rebind_with_two_arg_string_index(self) -> None:
        proc = self._rebind("two.aura", "fuse", "(lambda (bm vec) (+ (* 0.3 bm) (* 0.0 vec)))")
        self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
        self.assertEqual(proc.stdout, "#t\n", proc.stderr[-800:])
        self.assertNotIn("mutation-failed", proc.stderr)

    def test_unrelated_rebind_with_three_arg_string_index(self) -> None:
        proc = self._rebind("three.aura", "fuse", "(lambda (bm vec) (+ (* 0.3 bm) (* 0.0 vec)))")
        self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
        self.assertEqual(proc.stdout, "#t\n", proc.stderr[-800:])
        self.assertNotIn("mutation-failed", proc.stderr)

    def test_rebind_the_string_index_define_itself(self) -> None:
        # No double quotes in the body: they would terminate the outer
        # No double quotes in the body: they would terminate the outer
        proc = self._rebind("two.aura", "g", "(lambda (s) (string-index s (symbol->string (quote b))))")
        self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
        self.assertEqual(proc.stdout, "#t\n", proc.stderr[-800:])
        self.assertNotIn("mutation-failed", proc.stderr)


if __name__ == "__main__":
    unittest.main()
