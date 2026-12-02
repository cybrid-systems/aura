#!/usr/bin/env python3
"""Regression for the dotted-rest inlining fix (#2578 follow-up, #5687).

The InlinePass inlined a variadic callee's body and bound its rest
parameter to the single argument sitting at that slot, so
((lambda (a . rest) (car rest)) 1 2) read rest = 2 instead of (2) under
--ir and --jit. The pass now refuses a variadic callee; the call path
packs rest (IR #5421, JIT #5222).

The JIT face still mishandles a variadic callee that returns or car's the
bare rest slot (tracked separately), so the JIT assertion here covers the
std/list sort shape, which is what #5687 needs.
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

# (source, expected stdout, also assert on the --jit face)
IR_CASES: list[tuple[str, str, bool]] = [
    (
        "(define (f a . r) (list a r))\n(write (f 1 2 3)) (newline)\n(write (f 1)) (newline)\n",
        "(1 (2 3))\n(1 ())\n",
        False,
    ),
    (
        "(define (g a . r) (car r))\n(write (g 1 2 3)) (newline)\n",
        "2\n",
        False,
    ),
    (
        "(define (mysort lst . less)\n"
        "  (cond ((null? lst) lst)\n"
        "        ((null? less) (list-sort lst))\n"
        "        (else (list-sort lst (car less)))))\n"
        "(write (mysort (list 3 1 2) <)) (newline)\n"
        "(write (mysort < (list 3 1 2))) (newline)\n",
        "(1 2 3)\n(1 2 3)\n",
        True,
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


class TestDottedRestNotInlined(unittest.TestCase):
    def test_ir_matches_interpreter(self) -> None:
        for src, expect, check_jit in IR_CASES:
            with self.subTest(src=src[:40]):
                interp = run_aura(["-e", src])
                ir = run_aura(["--ir", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(interp.stdout, expect)
                self.assertEqual(ir.returncode, 0, ir.stderr)
                self.assertEqual(ir.stdout, expect, ir.stderr)
                if check_jit:
                    jit = run_aura(["--jit", src])
                    self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
                    self.assertEqual(jit.stdout, expect, jit.stderr)


if __name__ == "__main__":
    unittest.main()
