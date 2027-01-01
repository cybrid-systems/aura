#!/usr/bin/env python3
"""Regression test for issue #4854 residual: per-fiber string slabs leaked.

Issue #4714 Row 2 gave every scheduler fiber a string slab: the first string
a body mints claims a batch of 512+ real string-heap slots, and the reclaim
skips claimed slots until the batch is closed. Only fiber:spawn's completion
ever closed one (publish_fiber_slab); orch agent / scope bodies -- and every
other scheduler body -- left the batch claimed and its arena in the table
for the life of the process. An erroring agent body (the error message is a
minted string) therefore pinned ~22 KB per agent; the soak grew ~20 MB per
1000 agents whenever the round also called a stdlib closure (foldl,
member?) around the join.

The fiber now runs a body-exit hook that drops the slab of every Evaluator
it minted into, so these loops are flat.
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

ITERS = 1500
WARMUP = 300
# The steady-state window. A real slab leak is per-iteration (~22 KB), so it
# keeps growing in the second half; a one-off allocator step (glibc arena /
# heap-policy warm-up, several MB on some runners) does not. Gating on the
# late window keeps the leak signal and drops that environment noise.
LATE = 900

_SRC = r"""
(define (rss-kb)
  (let* ((s (read-file "/proc/self/status")) (i (string-index s "VmRSS:")))
    (let loop ((j (+ i 6)) (acc 0) (seen #f))
      (let ((c (string-ref s j)))
        (cond ((and (>= c 48) (<= c 57)) (loop (+ j 1) (+ (* acc 10) (- c 48)) #t))
              (seen acc)
              (else (loop (+ j 1) acc seen)))))))
(define (nm r) (format "slab~a" r))
(define (once r)
  __BODY__
  (when (= 0 (modulo r 5)) (gc-heap)))
(define k1 0)
(define k2 0)
(let loop ((r 0))
  (when (< r __ITERS__)
    (once r)
    (when (= r __WARMUP__) (set! k1 (rss-kb)))
    (when (= r __LATE__) (set! k2 (rss-kb)))
    (loop (+ r 1))))
(gc-heap)
(display (format "GROWTH ~a ~a ~a\n" k1 k2 (rss-kb)))
"""

_PROBES = {
    # The soak shape: an erroring agent joined inside a stdlib fold.
    "agent-error-foldl": """(orch:spawn-agent (nm r) (lambda () (error "planned")))
  (foldl (lambda (a k) (hash-ref (orch:agent-join (nm r) :timeout-ms 5000) "ok")) 0 (list 1))""",
    "agent-error-member": """(orch:spawn-agent (nm r) (lambda () (error "planned")))
  (orch:agent-join (nm r) :timeout-ms 5000)
  (member? 1 (list 1))""",
    # A string-minting (non-erroring) body.
    "agent-string-foldl": """(orch:spawn-agent (nm r) (lambda () (string-append "s" (number->string r))))
  (orch:agent-join (nm r) :timeout-ms 5000)
  (foldl + 0 (list 1))""",
    "scope-error-foldl": """(orch:scope-spawn (nm r) (lambda () (error "planned")))
  (orch:scope-join-all :timeout-ms 5000)
  (foldl + 0 (list 1))""",
}

# Pre-fix: ~22 KB/iteration (~26 MB over the whole window, ~13 MB over the
# late one). Post-fix the allocator high-water is well under 1 MB here.
LIMIT_KB = 4 * 1024  # late window (LATE..ITERS, 600 iterations)
TOTAL_LIMIT_KB = 16 * 1024  # whole window; a 22 KB/iteration leak is ~26 MB


def _run(body: str) -> tuple[int, int, int]:
    src = (
        _SRC.replace("__BODY__", body)
        .replace("__ITERS__", str(ITERS))
        .replace("__WARMUP__", str(WARMUP))
        .replace("__LATE__", str(LATE))
    )
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(src)
        path = f.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    try:
        proc = subprocess.run(
            [str(AURA_BIN), "--quiet", "--preset", "ci", "--grant", "read", "--load", path],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(300),
            stdin=subprocess.DEVNULL,
        )
    finally:
        os.unlink(path)
    m = re.search(r"GROWTH (\d+) (\d+) (\d+)", proc.stdout)
    if proc.returncode != 0 or not m:
        raise AssertionError(f"probe failed rc={proc.returncode}\n{proc.stdout[-1500:]}\n{proc.stderr[-1500:]}")
    return int(m.group(1)), int(m.group(2)), int(m.group(3))


class TestFiberSlabRelease(unittest.TestCase):
    def test_agent_and_scope_bodies_release_their_slab(self) -> None:
        for name, body in _PROBES.items():
            with self.subTest(probe=name):
                k0, k1, k2 = _run(body)
                late = k2 - k1
                total = k2 - k0
                self.assertLess(
                    late,
                    LIMIT_KB,
                    f"#4854 {name}: RSS grew {late} KB over the last {ITERS - LATE} "
                    f"iterations ({k1} -> {k2} KB of {k0} -> {k2}): the body's "
                    "per-fiber string slab is not released at fiber exit again.",
                )
                self.assertLess(
                    total,
                    TOTAL_LIMIT_KB,
                    f"#4854 {name}: RSS grew {total} KB over {ITERS - WARMUP} "
                    f"iterations ({k0} -> {k2} KB): the body's per-fiber string "
                    "slab is not released at fiber exit again.",
                )


if __name__ == "__main__":
    unittest.main()
