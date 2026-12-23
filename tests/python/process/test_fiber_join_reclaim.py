"""Regression for #5761 (step 2c): bodies reclaim while their parent waits in
fiber:join.

A fiber body does not sweep while its plain parent is parked (#4758); the
parent takes that collection instead. It used to take it only after the join
returned, so four bodies churning strings under (map fiber:join ...) ran with
no collection at all (2 cycles, ~650 MB). The parent now steps out of its
park between 20 ms wait slices and runs a due collection there.

Row:
  * memory probe: the same four-body churn completes several collections
    and peaks far below the no-collection footprint.
"""

from __future__ import annotations

import os
import resource
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "fiber-join-reclaim"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
PROCESS_GATE = "memory"
CASES = (
    (
        5761,
        "test_bodies_reclaim_while_parent_joins",
        "TestFiberJoinReclaim.test_bodies_reclaim_while_parent_joins",
    ),
)

MULTI_SRC = r"""(define (step i) (let ((d #f) (s "")) (while (lambda () (not d)) (lambda () (set! s (string-append "x" (number->string i))) (set! d #t))) s))
(define (run n) (let loop ((i 0)) (if (< i n) (begin (step i) (loop (+ i 1))) i)))
(define fs (map (lambda (k) (fiber:spawn (lambda () (run 50000)))) (list 1 2 3 4)))
(display (map fiber:join fs)) (newline)
"""


class TestFiberJoinReclaim(unittest.TestCase):
    def test_bodies_reclaim_while_parent_joins(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "multi4.aura"
            src.write_text(MULTI_SRC)
            env = dict(os.environ, AURA_SANDBOX="off", AURA_PIPELINE_STRICT="0", AURA_GC_TRACE="1")
            r = subprocess.run(
                [str(AURA_BIN), str(src)],
                env=env,
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(150),
            )
        self.assertEqual(r.returncode, 0, r.stderr[-800:])
        self.assertIn("(50000 50000 50000 50000)", r.stdout)
        done = r.stderr.count('"phase":"total"')
        # The only child of this process: its ru_maxrss is the run's peak (kB).
        peak_mb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss / 1024
        # Before: 2 collections, ~650 MB. After: ~9 collections, ~270 MB.
        self.assertGreaterEqual(done, 5, f"only {done} completed collections while the parent joined")
        self.assertLess(peak_mb, 450.0, f"peak RSS {peak_mb:.0f} MB")


if __name__ == "__main__":
    unittest.main()
