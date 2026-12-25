#!/usr/bin/env python3
"""std/evo-lifecycle core + propose/sweep integration tests."""

from __future__ import annotations

import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"
MODULE = ROOT / "lib" / "std" / "evo-lifecycle.aura"

PROCESS_THEME = "evo-lifecycle"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (6204, "core registry, tiers, decay policies", "EvoLifecycle.test_core"),
    (6204, "exported names use evo-life: prefix", "EvoLifecycle.test_exports"),
    (6205, "surprise gate, propose!, sweep!, integrations", "EvoLifecycle.test_propose"),
    (6206, "consolidate promotes + protects + exports", "EvoLifecycle.test_consolidate"),
    (6206, "trajectory export path is caller configured", "EvoLifecycle.test_export_path"),
)


def run_load(rel_path: str, extra_env: dict[str, str] | None = None) -> str:
    with tempfile.TemporaryDirectory() as workdir:
        wrapper = Path(workdir) / "load_probe.aura"
        wrapper.write_text(f'(display (load "{rel_path}")) (newline)\n', encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PATH"] = str(ROOT / "lib")
        env.pop("AURA_LIFECYCLE", None)
        env.pop("AURA_PIPELINE_STRICT", None)
        if extra_env:
            env.update(extra_env)
        proc = subprocess.run(
            [str(AURA_BIN), "--quiet", "--preset", "dev", str(wrapper)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=PROCESS_TIMEOUT,
        )
        if proc.returncode != 0:
            raise AssertionError((proc.returncode, proc.stdout[-1200:], proc.stderr[-1200:]))
        return proc.stdout.strip()


class EvoLifecycle(unittest.TestCase):
    def test_core(self) -> None:
        self.assertEqual(run_load("lib/std/tests/test_evo_lifecycle_core.aura"), "#t")

    def test_exports(self) -> None:
        text = MODULE.read_text(encoding="utf-8")
        match = re.search(r"\(export([^)]*)\)", text)
        self.assertIsNotNone(match)
        names = match.group(1).split()
        self.assertGreater(len(names), 10)
        for name in names:
            self.assertTrue(name.startswith("evo-life:"), name)
            self.assertNotRegex(name, r"-(?:62\d\d)(?:-|$)")

    def test_propose(self) -> None:
        self.assertEqual(run_load("lib/std/tests/test_evo_lifecycle_propose.aura"), "#t")

    def test_consolidate(self) -> None:
        self.assertEqual(run_load("lib/std/tests/test_evo_lifecycle_consolidate.aura"), "#t")

    def test_export_path(self) -> None:
        import json

        with tempfile.TemporaryDirectory() as workdir:
            out_path = Path(workdir) / "trajectories.json"
            program = f"""\
(require "std/evo-lifecycle" all:)
(require "std/gate" all:)
(require "std/contract" all:)
(evo-life:reset!)
(set-code "(define (f x) (+ x 1))")
(eval-current)
(gate:install! (gate:new (hash "name" "export-gate" "compare" "any")))
(define r (evo-life:track! (evo-life:registry) "f" (hash "last-good" "(lambda (x) (+ x 1))")))
(define fb (hash "exec" (hash "result" "ok" "error-kind" "none" "error-code" "" "message" "")
                 "metrics" (hash "delta" (hash "latency" 4.0))))
(define d (evo-life:propose! r "f" "(lambda (x) (* x 2))"
                             (hash "feedback" fb "threshold" 1.0 "budget" 4 "now-ms" 0)))
(display (hash-ref d "decision")) (newline)
(evo-life:export-trajectories (hash-ref d "registry") (hash "path" "{out_path}"))
"""
            path = Path(workdir) / "probe.aura"
            path.write_text(program, encoding="utf-8")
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
            self.assertEqual(proc.returncode, 0, proc.stderr[-1200:])
            self.assertIn("KEEP", proc.stdout)
            rows = json.loads(out_path.read_text(encoding="utf-8"))
            self.assertIsInstance(rows, list)
            self.assertGreaterEqual(len(rows), 1)
            for row in rows:
                self.assertEqual(row["decision"], "KEEP")
                self.assertEqual(row["gate"], "export-gate")
                self.assertEqual(row["v"], 2)
                self.assertEqual(row["candidate"], "f")


if __name__ == "__main__":
    unittest.main()
