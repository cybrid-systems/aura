#!/usr/bin/env python3
"""Tests for the naming convention gate: missing doc must fail, not pass (#6143)."""

from __future__ import annotations

import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "coverage" / "checks" / "check_naming_convention.py"


def _load():
    spec = importlib.util.spec_from_file_location("check_naming_convention", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestNamingConventionGate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.m = _load()

    def test_missing_doc_is_an_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "naming_convention.md"
            errors, _hits = self.m.evaluate(missing)
        self.assertTrue(any("missing naming convention document" in e for e in errors), errors)

    def test_repo_doc_passes(self) -> None:
        errors, hits = self.m.evaluate()
        self.assertEqual(errors, [])
        self.assertGreaterEqual(hits, self.m.MIN_TEMPLATE_FILES)

    def test_cli_missing_doc_fails_without_ok(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "naming_convention.md"
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "--doc", str(missing)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(proc.returncode, 1, proc.stderr)
        self.assertNotIn("OK:", proc.stdout)
        self.assertIn("FAIL:", proc.stderr)

    def test_soft_mode_warns_but_exits_zero(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / "naming_convention.md"
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "--soft", "--doc", str(missing)],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("OK:", proc.stdout)
        self.assertIn("FAIL:", proc.stderr)


if __name__ == "__main__":
    unittest.main()
