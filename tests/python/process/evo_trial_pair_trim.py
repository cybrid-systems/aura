#!/usr/bin/env python3
"""Regression for #5662: a discarded evo:trial must not grow the pair arena.

The tree-walker sweep frees unreachable pair slots onto the reuse freelist,
but direct pairs_.push_back call sites bypass that freelist and leave the
arena at its allocation high-water size.  The sweep now trims only the dead
tail; every live pair id keeps its old value.  Run enough trials to make the
old behavior obvious (16 new slots per trial), then compare the post-GC
`pairs` counter and the still-live parent list.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROG = """
(require "std/evo-core" all:)
(set-code "(define (score x) (* x 2))")
(eval-current)
(define keep (list 1 2 3))
(define cand (evo:candidate "(lambda (x) (* x 9))" (hash "target" "score")))
(define (one-trial)
  (evo:trial cand
    (hash "apply" evo:default-apply
          "evaluate" (lambda (c)
                       (hash "objectives" (hash "y" (score 5))
                             "constraints" (hash "ok" 0.0)
                             "behavior" (hash))))))
(define (work n)
  (let ((i 0))
    (while (lambda () (< i n))
      (lambda () (one-trial) (gc-heap) (set! i (+ i 1))))))
(define (pairs)
  (hash-ref (stats:get "gc-heap-stats") "pairs" -1))
(define (name-res-buckets)
  (hash-ref (stats:get "gc-heap-stats") "name-res-buckets" -1))
(define (name-res-bytes)
  (hash-ref (stats:get "gc-heap-stats") "name-res-bytes" -1))
(define (workspace-tree-nodes)
  (hash-ref (stats:get "gc-heap-stats") "workspace-tree-nodes" -1))
(define (closure-stamps)
  (hash-ref (stats:get "gc-heap-stats") "closure-tenant-stamps" -1))
(work 16)
(gc-heap)
(define p0 (pairs))
(work 120)
(gc-heap)
(define p1 (pairs))
(display (list 'PAIRS p0 p1 'NR-BUCKETS (name-res-buckets)
               'NR-BYTES (name-res-bytes) 'WS-NODES (workspace-tree-nodes)
               'CLS (closure-stamps)))
(newline)
(display (list 'KEEP keep 'SCORE (score 5) 'WS (workspace :current))) (newline)
"""


def env() -> dict[str, str]:
    out = dict(os.environ)
    out.pop("AURA_SANDBOX", None)
    out.pop("AURA_PRESET", None)
    out.pop("AURA_PIPELINE_STRICT", None)
    return out


class TrialPairTrim(unittest.TestCase):
    def test_discarded_trials_trim_the_pair_tail(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "p.aura").write_text(PROG)
            r = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", "--quiet", "p.aura"],
                cwd=d,
                capture_output=True,
                text=True,
                env=env(),
                timeout=wait_utils.scaled_timeout(180),
            )
            blob = r.stdout + r.stderr
            self.assertEqual(r.returncode, 0, blob)
            m = re.search(
                r"PAIRS (\d+) (\d+) NR-BUCKETS (\d+) NR-BYTES (\d+) WS-NODES (\d+) CLS (\d+)",
                blob,
            )
            self.assertIsNotNone(m, blob)
            p0, p1 = int(m.group(1)), int(m.group(2))
            nr_buckets, nr_bytes = int(m.group(3)), int(m.group(4))
            ws_nodes = int(m.group(5))
            closure_stamps = int(m.group(6))
            # Broken behavior grows by ~16 slots/trial; allow a small live
            # drift from trial-produced values and hash bookkeeping.
            self.assertLessEqual(p1, p0 + 32, f"pair arena grew: {p0} -> {p1}\n{blob}")
            # #5662 P0-1: the per-flat name memo is capped by count and bytes.
            self.assertLessEqual(nr_buckets, 64, f"name-res buckets: {nr_buckets}\n{blob}")
            self.assertLessEqual(nr_bytes, 8 * 1024 * 1024, f"name-res bytes: {nr_bytes}\n{blob}")
            self.assertLessEqual(ws_nodes, 8, f"workspace-tree nodes: {ws_nodes}\n{blob}")
            self.assertLessEqual(closure_stamps, 512, f"closure tenant stamps: {closure_stamps}\n{blob}")
            self.assertIn("KEEP (1 2 3) SCORE 10 WS 0", r.stdout, blob)


if __name__ == "__main__":
    unittest.main()
