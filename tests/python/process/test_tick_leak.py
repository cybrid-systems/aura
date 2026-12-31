#!/usr/bin/env python3
"""Regression test for issue #5668 — per-tick pair-arena leak.

fe0c7560e added trim_pair_tail_after_reclaim() to the file-mode sweep.
The trim ended with pairs_.shrink_to_fit(); pairs_ is a pmr::vector on
runtime_resource_, a monotonic_buffer_resource whose deallocate() is a
no-op. Every trim allocated a fresh block and abandoned the old one, so a
saturated server grew by ~50 KB per tick (29 GB in an hour).

The probe loops on discarded pairs; the automatic reclaim fires every
allocation window and trims each time. VmRSS must stay flat after warmup.
Measured on the pre-fix tree: 41 MB growth over 12 post-warmup batches of
100k iterations; post-fix: under 1 MB.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

BATCHES = 12
SIZE = 100_000
WARMUP = 20_000
# Post-fix growth is <1 MB. The pre-fix monotonic-block leak is ~41 MB
# over the same batches, so 12 MB separates the two shapes with room for
# allocator quanta on other architectures.
GROWTH_BUDGET_KB = 12_000

_PROBE = r"""
(define (rss-kb)
  (let ((s (read-file "/proc/self/status")))
    (let ((n (string-length s)) (i 0) (found -1))
      (while (lambda () (and (= found -1) (< i (- n 6))))
        (lambda ()
          (if (equal? (substring s i (+ i 6)) "VmRSS:") (set! found i) 0)
          (set! i (+ i 1))))
      (if (= found -1) 0
          (let ((k (+ found 6)) (v 0) (done #f))
            (while (lambda () (and (< k n) (or (= (string-ref s k) 32) (= (string-ref s k) 9))))
              (lambda () (set! k (+ k 1))))
            (while (lambda () (and (not done) (< k n)))
              (lambda ()
                (let ((c (string-ref s k)))
                  (if (and (>= c 48) (<= c 57))
                      (begin (set! v (+ (* v 10) (- c 48))) (set! k (+ k 1)))
                      (set! done #t)))))
            v)))))

(define (reclaim-runs)
  (hash-ref (stats:get "gc-heap-stats") "file-reclaim-runs" -1))

(define (work n)
  (let ((i 0))
    (while (lambda () (< i n))
      (lambda ()
        (cons 1 2)
        (set! i (+ i 1))))))

(work __WARMUP__)
(define base (rss-kb))
(display "START ") (display base) (display " RUNS ") (display (reclaim-runs)) (newline)
(define b 0)
(define prev base)
(while (lambda () (< b __BATCHES__))
  (lambda ()
    (work __SIZE__)
    (set! b (+ b 1))
    (let ((now (rss-kb)))
      (display "BATCH ") (display b) (display " ") (display now)
      (display " DELTA ") (display (- now prev)) (newline)
      (set! prev now))))
(display "END RUNS ") (display (reclaim-runs)) (newline)
"""


def _render() -> str:
    return _PROBE.replace("__WARMUP__", str(WARMUP)).replace("__SIZE__", str(SIZE)).replace("__BATCHES__", str(BATCHES))


def _run(source: str, timeout: float = 300.0) -> subprocess.CompletedProcess[str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    try:
        return subprocess.run(
            [str(AURA_BIN), "--grant", "read", "--load", path],
            capture_output=True,
            text=True,
            env=env,
            timeout=timeout,
            stdin=subprocess.DEVNULL,
        )
    finally:
        os.unlink(path)


class TestTickPairLeak(unittest.TestCase):
    def test_tick_pair_rss_is_flat(self) -> None:
        proc = _run(_render())
        self.assertEqual(proc.returncode, 0, proc.stderr[-3000:])
        start = None
        start_runs = None
        end_runs = None
        deltas: list[int] = []
        for line in proc.stdout.splitlines():
            m = re.match(r"START (\d+) RUNS (\d+)$", line)
            if m:
                start = int(m.group(1))
                start_runs = int(m.group(2))
                continue
            m = re.match(r"BATCH \d+ (\d+) DELTA (-?\d+)$", line)
            if m:
                deltas.append(int(m.group(2)))
                continue
            m = re.match(r"END RUNS (\d+)$", line)
            if m:
                end_runs = int(m.group(1))
        self.assertIsNotNone(start, f"no START line in probe output:\n{proc.stdout[-3000:]}")
        self.assertIsNotNone(start_runs, f"no reclaim counter in probe output:\n{proc.stdout[-3000:]}")
        self.assertIsNotNone(end_runs, f"no END RUNS line in probe output:\n{proc.stdout[-3000:]}")
        self.assertEqual(len(deltas), BATCHES, f"expected {BATCHES} samples:\n{proc.stdout[-3000:]}")
        assert start is not None
        assert start_runs is not None
        assert end_runs is not None
        # A flat RSS with no reclaim would be a vacuous pass. Each batch
        # mints far past the 128-allocation window, so the sweep must run.
        self.assertGreaterEqual(
            end_runs - start_runs,
            BATCHES,
            f"#5668: reclaim did not run per batch (runs {start_runs} -> {end_runs})",
        )
        growth = sum(deltas[1:])
        self.assertLess(
            growth,
            GROWTH_BUDGET_KB,
            f"#5668: VmRSS grew {growth} KB over {(BATCHES - 1) * SIZE} "
            f"pair-loop iterations (limit {GROWTH_BUDGET_KB} KB, start "
            f"{start} KB, deltas {deltas}). trim_pair_tail_after_reclaim is "
            f"allocating a fresh monotonic block on every sweep.",
        )


PROCESS_THEME = "tick-pair-leak"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PROCESS_GATE = "memory"  # Issue #5760: build.py gate runs this theme
PARTS = ()
CASES = (
    (
        5668,
        "test_tick_pair_rss_is_flat",
        "TestTickPairLeak.test_tick_pair_rss_is_flat",
    ),
)


if __name__ == "__main__":
    unittest.main()
