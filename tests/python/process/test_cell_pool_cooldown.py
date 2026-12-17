#!/usr/bin/env python3
"""Regression for #6060: the pacer cooldown snooze must not grow the cell pool.

The tree-walker cooldown snooze (#4474 / #5789) moved the allocation trigger to
cur+128 whenever the *pair* freelist still had slots. A let-heavy loop on a
large heap keeps pair garbage around while its cell freelist runs dry, so every
snooze let alloc_cell append about 128 fresh cell slots before the next mark.
Over a 2 h mixed soak runtime_cells.high_water_objects kept ratcheting through
the final tail (2102 -> 2607). A cell pool that grew since the last mark now
suppresses the snooze the same way an empty pair freelist does.

The probe retains 300k pairs (so marks are slow enough for the cooldown to
apply), runs the same let/cons loop three times and reads
engine:alloc-stats after each run. The loop shape is identical in the second
and third run, so the cell slot high-water must stay flat between them; before
the fix the third run added ~520 slots, one ~128-slot step per snooze.
"""

from __future__ import annotations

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

PROCESS_THEME = "cell-pool-cooldown"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PROCESS_GATE = "memory"
CASES = (
    (
        6060,
        "test_cooldown_snooze_keeps_cell_pool_flat",
        "TestCellPoolCooldown.test_cooldown_snooze_keeps_cell_pool_flat",
    ),
)

SRC = """(define keep
  (let loop ((i 0) (acc '()))
    (if (< i 300000) (loop (+ i 1) (cons i acc)) acc)))
(define (work n)
  (let loop ((i 0))
    (if (< i n)
      (begin
        (let ((a i) (b (+ i 1)) (c (cons i i)))
          (+ a b (car c)))
        (loop (+ i 1)))
      #f)))
(define (probe tag)
  (display tag) (display " ") (display (stats:get "engine:alloc-stats")) (newline))
(work 200000)
(probe "A")
(work 1000000)
(probe "B")
(work 1000000)
(probe "C")
(display (length keep)) (newline)
"""

# One snooze step appends ~128 cell slots (kReclaimTriggerFloor). A flat pool
# may still move by one #6021 cell batch; two snooze steps fail.
MAX_TAIL_SLOTS = 192


class TestCellPoolCooldown(unittest.TestCase):
    def test_cooldown_snooze_keeps_cell_pool_flat(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "cells.aura").write_text(SRC)
            env = os.environ.copy()
            for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
                env.pop(key, None)
            env["AURA_RUNTIME_DIR"] = str(ROOT)
            proc = subprocess.run(
                [str(AURA_BIN), "cells.aura"],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=240,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
            high_water: dict[str, int] = {}
            lines = proc.stdout.splitlines()
            for line in lines:
                tag, _, payload = line.partition(" ")
                if tag in ("A", "B", "C"):
                    stats = json.loads(payload)
                    high_water[tag] = int(stats["subsystems"]["runtime_cells"]["high_water_objects"])
            self.assertEqual(sorted(high_water), ["A", "B", "C"], proc.stdout[-2000:])
            self.assertEqual(lines[-1], "300000")
            growth = high_water["C"] - high_water["B"]
            self.assertLessEqual(growth, MAX_TAIL_SLOTS, high_water)


if __name__ == "__main__":
    unittest.main()
