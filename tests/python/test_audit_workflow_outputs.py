#!/usr/bin/env python3
"""Unit tests for scripts/audit/audit_workflow_outputs.py."""

from __future__ import annotations

import importlib.util
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "audit" / "audit_workflow_outputs.py"


def _load():
    spec = importlib.util.spec_from_file_location("audit_workflow_outputs", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


class TestWorkflowOutputsAudit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.m = _load()

    def test_valid_workflow_passes(self):
        wf = """
name: test
jobs:
  changes:
    runs-on: ubuntu-latest
    outputs:
      cpp: ${{ steps.filter.outputs.cpp }}
    steps:
      - uses: dorny/paths-filter@v4
        id: filter
        with:
          filters: |
            cpp:
              - 'src/**'
  build:
    needs: [changes]
    if: needs.changes.outputs.cpp == 'true'
    runs-on: ubuntu-latest
    steps:
      - run: echo ok
"""
        self.assertEqual(self.m.scan_workflow_text(wf), [])

    def test_undeclared_output_caught(self):
        wf = """
name: test
jobs:
  changes:
    runs-on: ubuntu-latest
    outputs:
      code: ${{ steps.filter.outputs.code }}
    steps:
      - uses: dorny/paths-filter@v4
        id: filter
        with:
          filters: |
            code:
              - 'src/**'
  tsan-concurrency:
    needs: [changes]
    if: needs.changes.outputs.cpp == 'true'
    runs-on: ubuntu-latest
    steps:
      - run: echo ok
"""
        findings = self.m.scan_workflow_text(wf)
        kinds = [f.kind for f in findings]
        self.assertIn("undeclared-output", kinds, findings)

    def test_missing_needs_caught(self):
        wf = """
name: test
jobs:
  changes:
    runs-on: ubuntu-latest
    outputs:
      cpp: ${{ steps.filter.outputs.cpp }}
    steps: []
  build:
    if: needs.changes.outputs.cpp == 'true'
    runs-on: ubuntu-latest
    steps: []
"""
        findings = self.m.scan_workflow_text(wf)
        kinds = [f.kind for f in findings]
        self.assertIn("missing-needs", kinds, findings)

    def test_undeclared_paths_filter_key_caught(self):
        wf = """
name: test
jobs:
  changes:
    runs-on: ubuntu-latest
    outputs:
      cpp: ${{ steps.filter.outputs.cp }}
    steps:
      - uses: dorny/paths-filter@v4
        id: filter
        with:
          filters: |
            cpp:
              - 'src/**'
"""
        findings = self.m.scan_workflow_text(wf)
        kinds = [f.kind for f in findings]
        self.assertIn("undeclared-filter", kinds, findings)

    def test_ci_ok_unverified_tsan_skip_caught(self):
        wf = """
name: test
jobs:
  changes:
    runs-on: ubuntu-latest
    outputs:
      cpp: ${{ steps.filter.outputs.cpp }}
    steps: []
  tsan-concurrency:
    needs: [changes]
    if: needs.changes.outputs.cpp == 'true'
    runs-on: ubuntu-latest
    steps: []
  ci-ok:
    needs: [tsan-concurrency]
    if: always()
    runs-on: ubuntu-latest
    steps:
      - run: echo ok
"""
        findings = self.m.scan_workflow_text(wf)
        kinds = [f.kind for f in findings]
        self.assertIn("ci-ok-missing-changes", kinds, findings)

    def test_repo_workflows_clean(self):
        findings = self.m.scan_workflows_dir(ROOT / ".github" / "workflows")
        self.assertEqual(findings, [], findings)


if __name__ == "__main__":
    unittest.main()
