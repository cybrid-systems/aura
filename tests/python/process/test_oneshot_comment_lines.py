#!/usr/bin/env python3
"""Regression for #5757: file mode keeps the line of a parse error after an
end-of-line comment inside a form.

The direct-run splitter dropped the text of a ';' comment inside a form, so
the recovery walk could not find that form in the file. Its parse error then
kept form-relative coordinates (l1.aura:2:3 for 3:3, with the wrong snippet
line), and every later form lost its anchor too. The direct run must agree
with --load.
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

PROCESS_THEME = "oneshot-comment-lines"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
CASES = (
    (
        5757,
        "test_end_of_line_comment_keeps_the_line",
        "TestOneshotCommentLines.test_end_of_line_comment_keeps_the_line",
    ),
    (5757, "test_direct_run_matches_load", "TestOneshotCommentLines.test_direct_run_matches_load"),
)

CASE_FILES = {
    # the issue repro
    "l1.aura": ("(display 1)\n(display (if 1 2 3 ; c\n  4))\n", "l1.aura:3:3:", "  3 |   4))"),
    # several end-of-line comments, one holding parens and a quote
    "l2.aura": (
        '(display 1)\n(define (f x) ; ( "\n  (+ x ; more ) text\n     1))\n(display (if 1 2 3 ; z\n  ; whole line\n  4))\n',
        "l2.aura:7:3:",
        "  7 |   4))",
    ),
    # a ';' inside a string is not a comment
    "l3.aura": (
        '(display "a;b")\n(display (string-append "x;y" ; real comment\n  (if 1 2 3\n    4)))\n',
        "l3.aura:4:5:",
        "  4 |     4)))",
    ),
}


def run_aura(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    return subprocess.run(
        [str(AURA_BIN), *args], cwd=cwd, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
    )


def first_location(stderr: str) -> str:
    for line in stderr.splitlines():
        if line.startswith("error: "):
            rest = line[len("error: ") :]
            return rest.split(" ", 1)[0]
    return ""


class TestOneshotCommentLines(unittest.TestCase):
    def test_end_of_line_comment_keeps_the_line(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, (src, loc, snippet) in CASE_FILES.items():
                (work / name).write_text(src)
                got = run_aura([name], work)
                self.assertNotEqual(got.returncode, 0, (name, got.stdout))
                self.assertEqual(first_location(got.stderr), loc, (name, got.stderr))
                self.assertIn(snippet, got.stderr, (name, got.stderr))

    def test_direct_run_matches_load(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, (src, _loc, _snippet) in CASE_FILES.items():
                (work / name).write_text(src)
                direct = run_aura([name], work)
                loaded = run_aura(["--load", name], work)
                self.assertNotEqual(loaded.returncode, 0, (name, loaded.stdout))
                self.assertEqual(
                    first_location(direct.stderr),
                    first_location(loaded.stderr),
                    (name, direct.stderr, loaded.stderr),
                )


if __name__ == "__main__":
    unittest.main()
