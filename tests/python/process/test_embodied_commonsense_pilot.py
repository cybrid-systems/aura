#!/usr/bin/env python3
"""End-to-end embodied commonsense pilot: deterministic, hardware-free."""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "embodied-commonsense-pilot"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (6223, "world/reason/temporal/spatial/gate/pilot report", "EmbodiedCommonsensePilot.test_report"),
    (6223, "behavior-tree mermaid state snapshot", "EmbodiedCommonsensePilot.test_mermaid_snapshot"),
    (6223, "pilot report is deterministic across runs", "EmbodiedCommonsensePilot.test_deterministic"),
)

PILOT_PROGRAM = """\
(load "examples/embodied-commonsense/pilot.aura")
(display (json-encode (embodied-commonsense-pilot-report))) (newline)
"""


def run_pilot() -> dict:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(PILOT_PROGRAM, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PATH"] = str(ROOT / "lib")
        env.pop("AURA_PIPELINE_STRICT", None)
        proc = subprocess.run(
            [str(AURA_BIN), "--quiet", "--preset", "dev", str(path)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=PROCESS_TIMEOUT,
        )
        if proc.returncode != 0:
            raise AssertionError((proc.returncode, proc.stdout[-1600:], proc.stderr[-1600:]))
        lines = [ln for ln in proc.stdout.strip().splitlines() if ln.strip()]
        if not lines:
            raise AssertionError(("empty output", proc.stderr[-1200:]))
        return json.loads(lines[-1])


class EmbodiedCommonsensePilot(unittest.TestCase):
    def test_report(self) -> None:
        rep = run_pilot()
        self.assertEqual(rep["seed"], 42)
        self.assertEqual(rep["world-facts"], 5)
        self.assertTrue(rep["derived-reachable"])
        self.assertEqual(rep["explanation-rule"], "r-reach")
        self.assertGreaterEqual(rep["explanation-premises"], 2)
        self.assertTrue(rep["tf-ok"])
        point = rep["tf-cup-in-ee"]
        self.assertEqual(len(point), 3)
        for got, want in zip(point, (0.2, 0.1, -0.3), strict=True):
            self.assertAlmostEqual(got, want, places=9)
        self.assertFalse(rep["stale-vision"])
        self.assertTrue(rep["fresh-vision"])
        self.assertTrue(rep["slip-sustained"])
        self.assertTrue(rep["slip-debounced"])
        self.assertEqual(
            rep["gate-rejections"],
            {
                "grasp-stale": "stale-data",
                "lift-untightened": "precondition",
                "enter-keepout": "spatial",
            },
        )
        self.assertGreaterEqual(rep["gate-explanation-checks"], 5)
        self.assertEqual(rep["behavior-tree-status"], "success")
        self.assertFalse(rep["behavior-tree-grasp-ran"])
        self.assertTrue(rep["behavior-tree-fallback-ran"])
        self.assertEqual(rep["learn-decision"], "KEEP")
        self.assertTrue(rep["learn-accepted"])
        self.assertEqual(rep["learned-contract"], "avoid-slip")
        self.assertTrue(rep["second-run-rejected"])
        self.assertEqual(rep["second-run-kind"], "precondition")
        self.assertEqual(rep["policy-positive"], 3)
        self.assertEqual(rep["policy-negative"], 0)
        self.assertTrue(rep["lifecycle-tracked"])
        self.assertEqual(rep["lifecycle-tier"], "fast")
        self.assertIsInstance(rep["hot-update-health"], str)

    def test_mermaid_snapshot(self) -> None:
        rep = run_pilot()
        mermaid = rep["behavior-tree-mermaid"]
        self.assertTrue(mermaid.startswith("graph TD"))
        self.assertIn("safety-root (selector) [success]", mermaid)
        self.assertIn("try-vla (sequence) [failure]", mermaid)
        self.assertIn("gate-ok (condition) [failure]", mermaid)
        self.assertIn("safe-retreat (action) [success]", mermaid)
        self.assertIn("-->", mermaid)
        tree_json = json.loads(rep["behavior-tree-json"])
        self.assertEqual(tree_json["status"], "success")
        self.assertEqual(tree_json["statuses"]["safe-retreat"], "success")

    def test_deterministic(self) -> None:
        first = run_pilot()
        second = run_pilot()
        self.assertEqual(first, second)


if __name__ == "__main__":
    unittest.main()
