#!/usr/bin/env python3
"""Regression for #5685: a primitive VALUE must not leave native.

Lowering turns a primitive name outside prim_call_map into an OpPrimitive
constant + OpCall, so (modulo i n) and (string? x) reach the JIT's
primitive-value dispatch. That path used to allow only six names; every
other primitive left native and the driver re-ran the whole program, so a
later form's predicate/modulo printed every earlier top-level form again
(the interpreter printed it once).

The fix dispatches the pure first-order families on the native frame.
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
    # The issue's minimal repro: string? on the void display returns.
    ('(display "A=") (write (string? (display ""))) (newline)', "A=#f\n"),
    # The issue's counter repro: 1 / #f / 2, printed once.
    (
        "(define counter 0)\n"
        "(define (bump) (set! counter (+ counter 1)) counter)\n"
        "(display (bump))\n"
        "(write (string? (bump)))\n"
        "(write counter)\n"
        "(newline)\n",
        "1#f2\n",
    ),
    # modulo was the other refused primitive (the graph benchmark loop).
    ('(display "x") (newline) (display (modulo 7 3)) (newline)', "x\n1\n"),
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


class TestIssue5685PrimValueNoReplay(unittest.TestCase):
    def test_jit_does_not_replay_earlier_forms(self) -> None:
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
