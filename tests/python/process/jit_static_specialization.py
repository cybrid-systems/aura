#!/usr/bin/env python3
"""Issue #5568: static slot types drive JIT specialization, with
force-specialize / force-generic / forced-guard-deopt debug modes.

The #5567 slot column carries proven Int/Float/Bool types. exec_jit
merges that column into the JIT shape map (static beats profile
feedback) and the existing entry guard deopts to the IR interpreter on a
mismatch. AURA_JIT_SPEC_TRACE prints the per-function decision so the
wiring is visible without a disassembler.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / os.environ.get("AURA_BUILD_DIR", "build") / "aura"

PROGRAM = r"""
(define (add (: x Int) (: y Int)) (+ x y))
(define (run (: n Int))
  (let loop ((i 0) (acc 0))
    (if (= i n) acc (loop (+ i 1) (add acc i)))))
(display (run 100))
"""


def run_aura(
    args: list[str], extra_env: dict[str, str] | None = None, timeout: float = 45
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in (
        "AURA_SANDBOX",
        "AURA_PRESET",
        "AURA_KEEP_GOING",
        "AURA_PIPELINE_STRICT",
        "AURA_JIT_FORCE_GENERIC",
        "AURA_JIT_FORCE_SPECIALIZE",
        "AURA_JIT_FORCE_GUARD_DEOPT",
        "AURA_JIT_SPEC_TRACE",
    ):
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


class TestIssue5568StaticJitSpecialization(unittest.TestCase):
    def test_static_slots_specialize_and_match_interpreter(self) -> None:
        interp = run_aura(["-e", PROGRAM])
        jit = run_aura(["--jit", PROGRAM], {"AURA_JIT_SPEC_TRACE": "1"})
        self.assertEqual(interp.returncode, 0, interp.stderr)
        self.assertEqual(jit.returncode, 0, jit.stderr)
        self.assertEqual(interp.stdout, jit.stdout)
        self.assertIn("decision=specialized", jit.stderr)
        self.assertRegex(jit.stderr, r"static-slots=[1-9]")

    def test_force_generic_keeps_the_generic_body(self) -> None:
        jit = run_aura(
            ["--jit", PROGRAM],
            {"AURA_JIT_SPEC_TRACE": "1", "AURA_JIT_FORCE_GENERIC": "1"},
        )
        self.assertEqual(jit.returncode, 0, jit.stderr)
        self.assertEqual(jit.stdout, "4950")
        self.assertIn("decision=forced-generic", jit.stderr)
        self.assertNotIn("decision=specialized", jit.stderr)

    def test_force_specialize_is_explicit_and_sound(self) -> None:
        jit = run_aura(
            ["--jit", PROGRAM],
            {"AURA_JIT_SPEC_TRACE": "1", "AURA_JIT_FORCE_SPECIALIZE": "1"},
        )
        self.assertEqual(jit.returncode, 0, jit.stderr)
        self.assertEqual(jit.stdout, "4950")
        self.assertIn("decision=specialized", jit.stderr)
        self.assertIn("force=true", jit.stderr)

    def test_forced_guard_deopt_returns_the_interpreter_value(self) -> None:
        jit = run_aura(
            ["--jit", PROGRAM],
            {"AURA_JIT_FORCE_GUARD_DEOPT": "2"},
        )
        self.assertEqual(jit.returncode, 0, jit.stderr)
        self.assertEqual(jit.stdout, "4950")
        self.assertNotIn("AURA CRASH", jit.stderr)


if __name__ == "__main__":
    unittest.main()
