#!/usr/bin/env python3
"""Regression for dotted-rest binding in the IR/JIT faces (#2578, #5222, #5687).

Two bugs kept ((lambda (a . rest) ...) 1 2) from seeing rest = (2):

  * InlinePass inlined a variadic callee and bound the rest parameter to the
    single argument in that slot (fixed: the pass refuses callee->variadic).
  * The JIT dispatch cached the nominal arg_count args only, so a 3-arg call
    to (define (f a . r) ...) packed (2 0), and an entry shape map
    specialised the rest OpArg away (fixed: copy all actual args; keep
    variadic entries generic).

The interpreter is the reference for every case.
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
    # list rest directly, 2 and 3 arguments (the nominal arg_count is 2)
    (
        "(define (f a . r) (list a r))\n"
        "(write (f 1 2)) (newline)\n"
        "(write (f 1 2 3)) (newline)\n"
        "(write (f 1)) (newline)\n",
        "(1 (2))\n(1 (2 3))\n(1 ())\n",
    ),
    # car of the rest list
    (
        "(define (g a . r) (car r))\n(write (g 1 2 3)) (newline)\n",
        "2\n",
    ),
    # direct lambda application
    (
        "(write ((lambda (a . rest) rest) 1 2)) (newline)\n",
        "(2)\n",
    ),
    # std/list sort's exact shape: cond + list-sort over the rest comparator
    (
        "(define (mysort lst . less)\n"
        "  (cond ((null? lst) lst)\n"
        "        ((null? less) (list-sort lst))\n"
        "        (else (list-sort lst (car less)))))\n"
        "(write (mysort (list 3 1 2) <)) (newline)\n"
        "(write (mysort < (list 3 1 2))) (newline)\n",
        "(1 2 3)\n(1 2 3)\n",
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


class TestDottedRestBinding(unittest.TestCase):
    def test_ir_and_jit_match_interpreter(self) -> None:
        for src, expect in CASES:
            with self.subTest(src=src[:40]):
                interp = run_aura(["-e", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(interp.stdout, expect)
                for face in (["--ir"], ["--jit"]):
                    run = run_aura([*face, src])
                    self.assertEqual(run.returncode, 0, face[0] + ": " + run.stderr)
                    self.assertEqual(run.stdout, expect, face[0] + ": " + run.stderr)


if __name__ == "__main__":
    unittest.main()
