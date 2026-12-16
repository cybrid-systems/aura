"""Issue #6039: mixed soak gate distinguishes bounded high-water steps from leaks."""

from __future__ import annotations

import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402


def _load_soak_gate():
    path = ROOT / "tests" / "soak" / "mixed_soak.py"
    spec = importlib.util.spec_from_file_location("mixed_soak_gate_6039", path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


mixed_soak = _load_soak_gate()


def _high_water_row(i: int, env_high: float, cells_high: float) -> dict[str, float]:
    return {
        "env_frames": env_high,
        "env_frames_high_water": env_high,
        "subsystems.runtime_cells.used": cells_high * 8,
        "subsystems.runtime_cells.high_water_objects": cells_high,
        "subsystems.runtime_cells.capacity": cells_high * 8,
    }


class MixedSoakGate(unittest.TestCase):
    def test_bounded_high_water_step_is_context(self) -> None:
        """r13 shape: a step after warmup that stays flat for the rest of the run."""
        rows = []
        for i in range(48):
            env_high = 86.0 if i < 12 else 89.0
            cells_high = 2126.0 if i < 20 else 6148.0
            rows.append(_high_water_row(i, env_high, cells_high))
        self.assertEqual(mixed_soak.sustained_growth_fields(rows, mixed_soak.HIGH_WATER_KEYS), {})
        observed = mixed_soak.growth_fields(rows, mixed_soak.HIGH_WATER_KEYS)
        self.assertIn("env_frames_high_water", observed)
        self.assertIn("subsystems.runtime_cells.high_water_objects", observed)

    def test_sustained_high_water_growth_fails(self) -> None:
        rows = [_high_water_row(i, 80.0 + i * 10.0, 900.0 + i * 100.0) for i in range(24)]
        sustained = mixed_soak.sustained_growth_fields(rows, mixed_soak.HIGH_WATER_KEYS)
        self.assertIn("env_frames_high_water", sustained)
        self.assertIn("subsystems.runtime_cells.high_water_objects", sustained)

    def test_retained_cells_and_env_frames_fail_gate(self) -> None:
        """Real workload retaining mutable let cells + captures every round must fail."""
        if not AURA_BIN.exists():
            self.skipTest(f"{AURA_BIN} not built")
        source = r"""
(define keep '())
(define (round n)
  (let loop ((i 0))
    (if (< i n)
        (begin
          (let ((c 0))
            (set! keep (cons (lambda () (set! c (+ c 1)) c) keep)))
          (loop (+ i 1)))
        #f)))
(define (sample)
  (display (stats:get "engine:alloc-stats"))
  (newline))
(sample)
(define r 0)
(while (< r 6)
  (round 200)
  (sample)
  (set! r (+ r 1)))
"""
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
            f.write(source)
            path = f.name
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "0"
        env["AURA_PATH"] = str(ROOT / "lib")
        try:
            proc = subprocess.run([str(AURA_BIN), path], capture_output=True, text=True, env=env, timeout=120)
        finally:
            os.unlink(path)
        self.assertEqual(proc.returncode, 0, proc.stderr[-1500:])
        docs = [json.loads(line) for line in proc.stdout.splitlines() if line.startswith("{") and line.endswith("}")]
        self.assertGreaterEqual(len(docs), 6, proc.stdout[-1500:])
        rows = [mixed_soak.flatten(doc) for doc in docs]
        # Drop the first two baseline samples; the retained live set still grows.
        growing = mixed_soak.growth_fields(rows[2:], mixed_soak.HEAP_KEYS)
        self.assertIn("env_frames_live", growing)
        self.assertIn("subsystems.runtime_cells.live_objects", growing)
        sustained = mixed_soak.sustained_growth_fields(rows[2:], mixed_soak.HIGH_WATER_KEYS)
        self.assertIn("env_frames_high_water", sustained)
        self.assertIn("subsystems.runtime_cells.high_water_objects", sustained)
