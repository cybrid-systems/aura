#!/usr/bin/env python3
"""End-to-end evo-lifecycle pilot reproducibility + disabled-baseline checks."""

from __future__ import annotations

import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "evo-lifecycle-pilot"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (6207, "pilot closed loop metrics + export", "EvoLifecyclePilot.test_closed_loop"),
    (6207, "lifecycle off matches baseline", "EvoLifecyclePilot.test_baseline_parity"),
    (6207, "exported trajectories are edsl-patch readable", "EvoLifecyclePilot.test_trajectories"),
)

PILOT_PROGRAM = """\
(load "examples/evo-lifecycle/pilot.aura")
(display (json-encode (evo-lifecycle-pilot-report))) (newline)
"""

BASELINE_PROGRAM = """\
(set-code "(define (weight x) (* x 2))\\n(define (score x) (weight x))\\n(define (trend x) (+ x 10))\\n(define (meanrev x) (+ x 5))")
(eval-current)
(display (json-encode (list (weight 3) (score 3) (trend 4) (meanrev 4)))) (newline)
"""


def run_aura(program: str, *, lifecycle: bool) -> str:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(program, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PATH"] = str(ROOT / "lib")
        env.pop("AURA_PIPELINE_STRICT", None)
        if lifecycle:
            env["AURA_LIFECYCLE"] = "1"
        else:
            env.pop("AURA_LIFECYCLE", None)
        proc = subprocess.run(
            [str(AURA_BIN), "--quiet", "--preset", "dev", str(path)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=PROCESS_TIMEOUT,
        )
        if proc.returncode != 0:
            raise AssertionError((proc.returncode, proc.stdout[-1200:], proc.stderr[-1200:]))
        lines = [ln for ln in proc.stdout.strip().splitlines() if ln.strip()]
        if not lines:
            raise AssertionError(("empty output", proc.stderr[-1200:]))
        return lines[-1]


def pilot_report(lifecycle: bool) -> dict:
    return json.loads(run_aura(PILOT_PROGRAM, lifecycle=lifecycle))


class EvoLifecyclePilot(unittest.TestCase):
    def test_closed_loop(self) -> None:
        rep = pilot_report(True)
        self.assertEqual(rep["seed"], 42)
        self.assertTrue(rep["baseline-match"])
        self.assertEqual(rep["fast-count-history"], [3, 2, 1])
        self.assertEqual(rep["stable"], 1)
        self.assertEqual(rep["sweep-count"], 1)
        self.assertEqual(rep["consolidation-count"], 1)
        self.assertEqual(rep["rejections"]["low-surprise"], 1)
        self.assertEqual(rep["rejections"]["rebind-budget-exceeded"], 1)
        self.assertEqual(rep["rejections"]["sweep-expired"], 1)
        self.assertGreaterEqual(rep["trajectory-count"], 2)
        self.assertTrue(rep["trajectory-all-keep"])
        self.assertTrue(rep["trajectory-all-gated"])
        self.assertTrue(rep["trajectory-shape-ok"])

    def test_baseline_parity(self) -> None:
        off = pilot_report(False)
        on = pilot_report(True)
        self.assertEqual(off, on, "AURA_LIFECYCLE switch must not change pilot outcome")
        baseline = json.loads(run_aura(BASELINE_PROGRAM, lifecycle=False))
        self.assertEqual(off["correctness-before"], baseline)
        self.assertEqual(off["correctness-after"], baseline)

    def test_trajectories(self) -> None:
        rep = pilot_report(True)
        rows = json.loads(rep["trajectory-json"])
        self.assertIsInstance(rows, list)
        self.assertGreaterEqual(len(rows), 2)
        required = {
            "v",
            "id",
            "parent",
            "candidate",
            "decision",
            "evidence",
            "ts_ms",
            "decay-score",
            "gate",
            "gen",
            "algo",
        }
        for row in rows:
            self.assertTrue(required.issubset(row), row)
            self.assertEqual(row["v"], 2)
            self.assertEqual(row["decision"], "KEEP")
            self.assertNotEqual(row["gate"], "none")
            self.assertIsInstance(row["evidence"], dict)
            self.assertIsInstance(row["candidate"], str)
            self.assertIsInstance(row["ts_ms"], (int, float))
            self.assertIsInstance(row["decay-score"], (int, float))


if __name__ == "__main__":
    unittest.main()
