#!/usr/bin/env python3
"""Regression for #5754: a fiber's garbage is reclaimed while the main thread
is still walking.

Both threads were PLAIN walkers to each other's collector, and every
tree-walker sweep stood down while another plain walker existed. A fiber that
churned 300k short strings while the main fiber ran a busy loop never
reclaimed anything (peak RSS ~170-230 MB against ~54 MB for the same work in
the main fiber). A walking plain segment now parks on the #4713 STW epoch at
the node-entry safepoint, so the fiber's collector certifies and marks it.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "fiber-plain-reclaim"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PROCESS_GATE = "memory"  # Issue #5760: build.py gate runs this theme
CASES = (
    (
        5754,
        "test_fiber_garbage_reclaimed_under_main_busy_loop",
        "TestFiberPlainReclaim.test_fiber_garbage_reclaimed_under_main_busy_loop",
    ),
    (
        5754,
        "test_main_live_values_survive_fiber_sweeps",
        "TestFiberPlainReclaim.test_main_live_values_survive_fiber_sweeps",
    ),
)

WORK = """(require "std/iter" all:)
(define state (make-hash-table))
(hash-set! state "done" #f)
(define (work n)
  (let ((i 0) (s "x"))
    (while (lambda () (< i n)) (lambda ()
      (set! s (string-append "key-" (number->string i)))
      (set! i (+ i 1))))
    (hash-set! state "done" #t)
    s))
"""

# The issue shape: the fiber allocates, the main fiber spins without
# allocating. `keep` lives only in the main walker's frames.
FIBER_SRC = (
    WORK
    + """(define fid (fiber:spawn (lambda () (work 300000))))
(let ((keep (list (string-append "keep-" "a") (string-append "keep-" "b") (number->string 12345)))
      (spins 0))
  (while (lambda () (not (hash-ref state "done"))) (lambda () (set! spins (+ spins 1))))
  (display (fiber:join fid)) (newline)
  (display keep) (newline))
"""
)

# Control: the same work in the main fiber.
MAIN_SRC = (
    WORK
    + """(let ((keep (list (string-append "keep-" "a") (string-append "keep-" "b") (number->string 12345))))
  (display (work 300000)) (newline)
  (display keep) (newline))
"""
)

# The main fiber allocates too and checks its own fresh strings after every
# step, so a fiber sweep that missed a main-walker root shows up as `bad`.
CROSS_SRC = (
    WORK
    + """(define fid (fiber:spawn (lambda () (work 300000))))
(define (check lst k)
  (if (null? lst) #t
      (if (string=? (car lst) (string-append "m-" (number->string k)))
          (check (cdr lst) (- k 1))
          #f)))
(let ((acc '()) (k 0) (bad 0))
  (while (lambda () (not (hash-ref state "done"))) (lambda ()
    (set! acc (cons (string-append "m-" (number->string k)) (if (> (length acc) 200) '() acc)))
    (if (not (check acc k)) (set! bad (+ bad 1)))
    (set! k (+ k 1))))
  (display (fiber:join fid)) (newline)
  (display (list "bad" bad)) (newline))
"""
)

# Generous: before the fix the fiber run peaked 110+ MB above the control.
MAX_EXTRA_KB = 40_000


def run_peak(src: str, work: Path, name: str) -> tuple[int, str, str, int]:
    """Run one program; return (exit code, stdout, stderr, peak RSS in kB)."""
    path = work / name
    path.write_text(src)
    env = os.environ.copy()
    for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    env["AURA_SANDBOX"] = "off"  # the programs share a hash table across fibers
    out_path = work / (name + ".out")
    err_path = work / (name + ".err")
    with out_path.open("w") as out_f, err_path.open("w") as err_f:
        proc = subprocess.Popen([str(AURA_BIN), name], cwd=work, env=env, stdout=out_f, stderr=err_f)
    # Reap with wait4 ourselves: it is the only portable per-child peak RSS.
    deadline = time.monotonic() + 120
    status = 0
    usage = None
    while True:
        pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
        if pid == proc.pid:
            break
        if time.monotonic() > deadline:
            proc.kill()
            _, status, usage = os.wait4(proc.pid, 0)
            break
        time.sleep(0.05)
    proc.returncode = os.waitstatus_to_exitcode(status)
    return proc.returncode, out_path.read_text(), err_path.read_text(), usage.ru_maxrss


class TestFiberPlainReclaim(unittest.TestCase):
    def test_fiber_garbage_reclaimed_under_main_busy_loop(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            rc_f, out_f, err_f, peak_f = run_peak(FIBER_SRC, work, "fiber.aura")
            rc_m, out_m, err_m, peak_m = run_peak(MAIN_SRC, work, "main.aura")
            expected = "key-299999\n(keep-a keep-b 12345)\n"
            self.assertEqual((rc_f, out_f), (0, expected), err_f)
            self.assertEqual((rc_m, out_m), (0, expected), err_m)
            self.assertGreater(peak_f, 0)
            self.assertGreater(peak_m, 0)
            self.assertLess(peak_f, peak_m + MAX_EXTRA_KB, (peak_f, peak_m))

    def test_main_live_values_survive_fiber_sweeps(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            rc, out, err, _peak = run_peak(CROSS_SRC, Path(td), "cross.aura")
            self.assertEqual((rc, out), (0, "key-299999\n(bad 0)\n"), err)


if __name__ == "__main__":
    unittest.main()
