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

import wait_utils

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
    (
        6071,
        "test_scheduler_park_respects_pacer_and_trigger",
        "TestCellPoolCooldown.test_scheduler_park_respects_pacer_and_trigger",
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

SRCTests = """(define live
  (let loop ((i 0) (acc '()))
    (if (< i 25000) (loop (+ i 1) (cons i acc)) acc)))
(define m0 (engine:metrics 'gc))
(define p0 (hash-ref m0 "gc-pause-count" 0))
(define nd0 (hash-ref m0 "gc-sched-step-not-due" 0))
; Issue #6071: one park right after the live spine and BEFORE any worker
; allocation — the scheduler GC step must consult the scaled trigger and
; skip (not due). Without this guaranteed early park the first sched step
; could land after the workers already crossed the trigger window on a
; loaded runner, leaving NOT_DUE at 0 (probe run 52925966988).
(define warm (fiber:spawn (lambda () (fiber:sleep 1))))
(fiber:join warm)
(define (worker-body)
  (let loop ((r 0))
    (if (< r 80)
      (begin
        (let inner ((j 0) (trash '()))
          (if (< j 200) (inner (+ j 1) (cons j trash)) #f))
        (fiber:sleep 2)
        (loop (+ r 1)))
      1)))
(define f1 (fiber:spawn worker-body))
(define f2 (fiber:spawn worker-body))
(define f3 (fiber:spawn worker-body))
(define f4 (fiber:spawn worker-body))
(fiber:join f1)
(fiber:join f2)
(fiber:join f3)
(fiber:join f4)
(define m1 (engine:metrics 'gc))
(display (format "OK=1 LIVE=~a PAUSES=~a NOT_DUE=~a\n"
  (length live)
  (- (hash-ref m1 "gc-pause-count" 0) p0)
  (- (hash-ref m1 "gc-sched-step-not-due" 0) nd0)))
"""

MAX_TAIL_SLOTS = 192


class TestCellPoolCooldown(unittest.TestCase):
    def test_cooldown_snooze_keeps_cell_pool_flat(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "cells.aura").write_text(SRC)
            env = os.environ.copy()
            for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
                env.pop(key, None)
            # #6060 pin: the SLO pacer (#6091) adapts slice budget/trigger
            # between the identical B and C runs, so a larger A/B transient
            # converges after C and the B->C delta is not a snooze growth.
            env["AURA_GC_SLO_PACE"] = "0"
            env["AURA_RUNTIME_DIR"] = str(ROOT)
            proc = subprocess.run(
                [str(AURA_BIN), "cells.aura"],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(240),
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

    def test_scheduler_park_respects_pacer_and_trigger(self) -> None:
        # Issue #6071: frequent fiber parks (sched_mode == 0) must respect the
        # scaled reclaim trigger and pacer cooldown instead of firing STW cycles
        # on every 128-allocation window.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            probe = work / "sched_6071.aura"
            probe.write_text(SRCTests)
            env = os.environ.copy()
            for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
                env.pop(key, None)
            env["AURA_SANDBOX"] = "off"
            env["AURA_PIPELINE_STRICT"] = "0"
            env["AURA_PATH"] = str(ROOT / "lib")
            env["AURA_RUNTIME_DIR"] = str(ROOT)
            proc = subprocess.run(
                [str(AURA_BIN), "--serve-async-bench", str(probe), "--worker-threads=4"],
                cwd=work,
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(120),
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-2000:])
            lines = [ln for ln in proc.stdout.splitlines() if ln.startswith("OK=1")]
            self.assertTrue(lines, proc.stdout[-1000:])
            kv = {tok.split("=")[0]: int(tok.split("=")[1]) for tok in lines[0].split() if "=" in tok}
            self.assertEqual(kv["LIVE"], 25000, kv)
            self.assertGreater(kv["NOT_DUE"], 0, f"expected scheduler parks to respect trigger/cooldown: {kv}")
            self.assertLess(kv["PAUSES"], 60, f"expected bounded STW pause count: {kv}")


if __name__ == "__main__":
    unittest.main()
