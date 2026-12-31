#!/usr/bin/env python3
"""User macros run under an explicit development grant, without AURA_SANDBOX=off.

The dev and ci presets, and --grant macro / --grant macro-self-evo, host-grant
MacroSelfEvo for the process Soft session. The default Restricted face and
--preset prod still refuse user macros, and --deny macro removes the grant.
A plain --load f with AURA_PRESET set runs on that preset's face even when
AURA_SANDBOX=off is present (the default face ignores the hatch, so the hatch
must not drop the preset either).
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

MACRO = (
    "(defmacro (m1 x) (list (quote +) x 1))\n(display (m1 2)) (newline)\n"
    "(define-hygienic-macro (hm x) (+ x 1))\n(display (hm 10)) (newline)\n"
)
DENIED = "effect-denied: macro-self-evo not granted"


class MacroGrant(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.cwd = Path(self.dir.name)
        (self.cwd / "m.aura").write_text(MACRO)

    def tearDown(self) -> None:
        self.dir.cleanup()

    def run_aura(self, *args: str, **extra: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        for k in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
            env.pop(k, None)
        env.update(extra)
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=self.cwd,
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(120),
        )

    def assert_macros_run(self, proc: subprocess.CompletedProcess[str]) -> None:
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(proc.stdout.split(), ["3", "11"], proc.stdout + proc.stderr)
        self.assertNotIn(DENIED, proc.stderr)

    def assert_macros_denied(self, proc: subprocess.CompletedProcess[str]) -> None:
        self.assertNotEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn(DENIED, proc.stderr)

    def test_dev_and_ci_presets_grant_macros(self) -> None:
        for preset in ("dev", "ci"):
            self.assert_macros_run(self.run_aura("--preset", preset, "m.aura"))
            self.assert_macros_run(self.run_aura("--preset", preset, "--load", "m.aura"))
            self.assert_macros_run(self.run_aura("m.aura", AURA_PRESET=preset))

    def test_explicit_macro_grant(self) -> None:
        for token in ("macro", "macro-self-evo"):
            self.assert_macros_run(self.run_aura("--grant", token, "m.aura"))

    def test_deny_macro_removes_preset_grant(self) -> None:
        self.assert_macros_denied(self.run_aura("--preset", "dev", "--deny", "macro", "m.aura"))

    def test_default_and_prod_still_deny_macros(self) -> None:
        self.assert_macros_denied(self.run_aura("m.aura"))
        self.assert_macros_denied(self.run_aura("--load", "m.aura"))
        self.assert_macros_denied(self.run_aura("--preset", "prod", "m.aura"))
        bad = self.run_aura("--preset", "prod", "--grant", "macro", "m.aura")
        self.assertNotEqual(bad.returncode, 0)
        self.assertNotEqual(bad.stdout.split(), ["3", "11"])

    def test_load_with_env_preset_under_ignored_sandbox_off(self) -> None:
        for preset in ("dev", "ci"):
            direct = self.run_aura("m.aura", AURA_PRESET=preset, AURA_SANDBOX="off")
            load = self.run_aura("--load", "m.aura", AURA_PRESET=preset, AURA_SANDBOX="off")
            self.assert_macros_run(direct)
            self.assertEqual(load.returncode, 0, load.stdout + load.stderr)
            self.assertEqual(load.stdout.split(), ["3", "11"], load.stdout + load.stderr)
            self.assertNotIn("sandbox=restricted", load.stderr)


if __name__ == "__main__":
    unittest.main()
