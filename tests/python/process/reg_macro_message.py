#!/usr/bin/env python3
"""Regression for #4876: macro denial must be actionable."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

SOURCE = """
(define-hygienic-macro (or2-h a b) (let ((t a)) (if t t b)))
(display (or2-h #f 3)) (newline)
"""


def _run(sandbox, soft=False, timeout=wait_utils.TIMEOUT_ONE_MIN, load=True, preset=None):
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(SOURCE)
        path = f.name
    env = dict(os.environ)
    env.pop("AURA_SANDBOX", None)
    if sandbox is not None:
        env["AURA_SANDBOX"] = sandbox
    env.pop("AURA_PRESET", None)
    if preset is not None:
        env["AURA_PRESET"] = preset
    args = [str(AURA_BIN)]
    if soft:
        args.append("soft")
    if load:
        args.append("--load")
    args.append(path)
    try:
        return subprocess.run(args, capture_output=True, text=True, env=env, timeout=timeout)
    finally:
        os.unlink(path)


class TestMacroDenyMessage(unittest.TestCase):
    def test_restricted_names_the_effect_and_escape(self):
        p = _run(None)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("effect-denied: macro-self-evo not granted", p.stderr)
        self.assertIn("--grant macro", p.stderr)
        self.assertNotIn("unbound variable", p.stderr)

    def test_direct_run_does_not_cascade(self):
        p = _run(None, load=False)
        # #5241: a capability refusal is structurally EffectDenied, so the
        # #5240 exit table (effect belongs to the static bucket) gives 4.
        self.assertEqual(p.returncode, 4, p.stderr)
        self.assertIn("effect-denied: macro-self-evo not granted", p.stderr)
        self.assertNotIn("unbound variable", p.stderr)

    def test_off_expands(self):
        # The default face ignores AURA_SANDBOX=off; the explicit dev preset
        # host-grants MacroSelfEvo so the macro expands.
        p = _run("off", preset="dev")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.strip(), "3")


if __name__ == "__main__":
    unittest.main()
