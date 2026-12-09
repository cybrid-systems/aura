#!/usr/bin/env python3
"""Regression for #5761: the env-frame and capture-snapshot sweep runs after the stop.

The tree-walker full collect used to clear every dead env frame and unlink its
capture snapshot inside the stop-the-world epoch. The epoch now settles the
verdict and the freelist, takes every env shard lock, releases the parked
threads, then clears the dead frames shard by shard and unlinks their
snapshots in short chunks. These programs pin the cases that move can break:

- frame reuse during the clear: three fibers and the main fiber mint
  closures over nested let frames (keeping one in fifty) while the main
  fiber also walks the closure registry; a frame handed back by this epoch
  can be reused right after the release, so a reuse that raced the clear
  would hand a kept closure the wrong captures. Every kept closure must
  still return its value, and the trace must show clears after the stop.
- the capture-snapshot programs of the closure sweep test still pass
  (snapshots of dead frames are dropped, live ones are rebuilt on a miss).
Each runs with the fiber private heap off and on. There is no --jit case:
under --jit this program is collected by the IR reclaim (no tw_reclaim
cycle runs), so it would not reach the code this test pins.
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

PROCESS_THEME = "fiber-envframe-sweep"
PROCESS_TIER = "fast"
# Two runs (private heap off/on) share this budget; each subprocess gets
# PROCESS_RUN_TIMEOUT. dist ran the pair in 143 s on a 4-vCPU x86 runner, so
# keep 4-6x headroom: a loaded runner must not turn a slow run into a gate red.
PROCESS_TIMEOUT = 600
PROCESS_RUN_TIMEOUT = 280
PROCESS_GATE = "memory"
CASES = ((5761, "test_frame_reuse_during_clear", "TestEnvFrameSweepAfterStw.test_frame_reuse_during_clear"),)

FRAMES_SRC = """(define (mk a b)
  (let ((x (* a 3)))
    (let ((y (+ x b)))
      (lambda (z) (+ x y z)))))
(define (work seed n)
  (let loop ((i 0) (keep '()) (acc 0))
    (if (= i n)
        (let chk ((ks keep) (bad 0))
          (if (null? ks) (list acc bad)
              (let ((k (car (car ks))) (f (cdr (car ks))))
                (chk (cdr ks) (if (= (f 1) (+ (* 6 (+ seed k)) k 1)) bad (+ bad 1))))))
        (let ((f (mk (+ seed i) i)))
          (loop (+ i 1) (if (= 0 (modulo i 50)) (cons (cons i f) keep) keep) (+ acc (- (f 0) (* 6 (+ seed i)) i)))))))
(define a (fiber:spawn (lambda () (work 1000 120000))))
(define b (fiber:spawn (lambda () (work 2000 120000))))
(define c (fiber:spawn (lambda () (work 3000 120000))))
(define (walk n s) (if (> n 0) (begin (stats:get "gc-stats") (walk (- n 1) (+ s ((mk n 1) 0)))) s))
(display (walk 5000 0)) (newline)
(display (list (work 4000 60000) (fiber:join a) (fiber:join b) (fiber:join c))) (newline)
"""
FRAMES_OUT = "75020000\n((0 0) (0 0) (0 0) (0 0))\n"


def run(src: str, private_heap: str, jit: bool = False) -> tuple[int, str, str]:
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "prog.aura"
        path.write_text(src)
        env = os.environ.copy()
        for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
            env.pop(key, None)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_SANDBOX"] = "off"
        env["AURA_GC_TRACE"] = "1"
        env["AURA_FIBER_PRIVATE_HEAP"] = private_heap
        # The assertion below needs one complete collect after the stop. The
        # slice budget is wall-clock (default 1.5 ms), so a starved runner
        # finishes less work per slice and can end the program mid-cycle,
        # which is how dist x86/4-vCPU went red with an empty sweep list.
        # Give the collector the largest slice the knob allows so the same
        # allocation volume still completes cycles on a slow machine.
        env["AURA_GC_SLICE_US"] = "10000"
        argv = [str(AURA_BIN)] + (["--jit"] if jit else []) + [str(path)]
        r = subprocess.run(argv, cwd=td, env=env, capture_output=True, text=True, timeout=PROCESS_RUN_TIMEOUT)
        return r.returncode, r.stdout, r.stderr


def phase_histogram(stderr: str) -> str:
    counts: dict[str, int] = {}
    for line in stderr.splitlines():
        if not line.startswith("{"):
            continue
        try:
            e = json.loads(line)
        except ValueError:
            continue
        key = f"{e.get('phase', '?')}/{e.get('event', '?')}"
        counts[key] = counts.get(key, 0) + 1
    if not counts:
        return "none"
    return ", ".join(f"{k}x{v}" for k, v in sorted(counts.items()))


def phase_events(stderr: str, phase: str) -> list[dict]:
    out = []
    for line in stderr.splitlines():
        if not line.startswith("{"):
            continue
        try:
            e = json.loads(line)
        except ValueError:
            continue
        if e.get("phase") == phase:
            out.append(e)
    return out


class TestEnvFrameSweepAfterStw(unittest.TestCase):
    def test_frame_reuse_during_clear(self) -> None:
        cleared = 0
        for k in ("0", "1"):
            with self.subTest(private_heap=k):
                rc, out, err = run(FRAMES_SRC, k)
                self.assertEqual((rc, out), (0, FRAMES_OUT), err[-800:])
                sweeps = phase_events(err, "envframes_after_stw")
                if not sweeps:
                    self.fail(
                        "no env-frame sweep ran after the stop "
                        f"(private_heap={k}); trace phases: {phase_histogram(err)}"
                    )
                cleared += sum(e.get("live", 0) for e in sweeps)
        self.assertGreater(cleared, 0, "the after-stop sweeps cleared no frame")


if __name__ == "__main__":
    unittest.main()
