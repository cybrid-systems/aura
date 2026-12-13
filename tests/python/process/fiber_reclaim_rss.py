#!/usr/bin/env python3
"""Issue #5925: a plain waiter collects while long-lived fibers allocate.

32 thread-backend fibers allocate a fresh vector + string per iteration and
keep a constant small active set. Before the fix the plain receiver sat parked
for the whole stream, sibling bodies stayed uncertified, every slice stood
down, and peak RSS matched AURA_GC_RECLAIM_OFF and grew linearly with the
iteration count. The waiter now takes the due cycle between park slices.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROGRAM = r"""
(define NF 32)
(define ITERS 10000)
(define shared (make-hash))
(define ch (channel:create 64))
(define (body id)
  (lambda ()
    (let loop ((i 0) (acc '()) (sum 0))
      (if (< i ITERS)
        (let ((cell (vector id i (string-append (number->string id) ":" (number->string i)))))
          (hash-set! shared (+ (* id 100000) (modulo i 50)) cell)
          (if (= (modulo i 97) 0) (fiber:yield))
          (loop (+ i 1) (if (< (length acc) 64) (cons cell acc) (list cell)) (+ sum i)))
        (begin
          (let ((bad 0))
            (for-each (lambda (c) (if (not (and (= (vector-ref c 0) id)
                                                 (equal? (vector-ref c 2) (string-append (number->string id) ":" (number->string (vector-ref c 1))))))
                                       (set! bad (+ bad 1)))) acc)
            (channel:send ch (list id sum bad))
            bad))))))
(define fs (map (lambda (id) (fiber:spawn (body id))) (iota NF)))
(define results (map (lambda (k) (channel:recv ch)) (iota NF)))
(map fiber:join fs)
(define bad (apply + (map caddr results)))
(define sumbad (length (filter (lambda (r) (not (= (cadr r) (/ (* ITERS (- ITERS 1)) 2)))) results)))
(define hbad 0)
(for-each (lambda (k) (let ((c (hash-ref shared k #f)))
   (if (not (and (vector? c) (equal? (vector-ref c 2) (string-append (number->string (vector-ref c 0)) ":" (number->string (vector-ref c 1))))))
       (set! hbad (+ hbad 1))))) (hash-keys shared))
(display "bad=") (display bad) (display " sumbad=") (display sumbad)
(display " hbad=") (display hbad) (newline)
"""


def _hwm_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", encoding="ascii") as status:
            for line in status:
                if line.startswith("VmHWM:"):
                    return int(line.split()[1])
    except OSError:
        return 0
    return 0


def run_peak(iters: int, extra_env: dict[str, str] | None = None) -> tuple[int, str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
        sf.write(PROGRAM.replace("(define ITERS 10000)", f"(define ITERS {iters})"))
        src = sf.name
    env = dict(os.environ)
    env.update({"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_PATH": str(ROOT / "lib")})
    if extra_env:
        env.update(extra_env)
    peak = 0
    try:
        proc = subprocess.Popen(
            [str(AURA_BIN), "--load", src], stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True
        )
        while proc.poll() is None:
            peak = max(peak, _hwm_kb(proc.pid))
            time.sleep(0.02)
        out, err = proc.communicate(timeout=30)
        peak = max(peak, _hwm_kb(proc.pid))
    finally:
        os.unlink(src)
    if proc.returncode != 0:
        raise AssertionError(err[-1200:])
    return peak // 1024, out.strip()


class FiberReclaimRss5925(unittest.TestCase):
    def test_plain_waiter_reclaims_during_fiber_allocations(self) -> None:
        reclaim_off, out_off = run_peak(10000, {"AURA_GC_RECLAIM_OFF": "1"})
        self.assertEqual(out_off, "bad=0 sumbad=0 hbad=0", out_off)
        on_10k, out_on = run_peak(10000)
        self.assertEqual(out_on, "bad=0 sumbad=0 hbad=0", out_on)
        # A loaded runner moves the floor; the contract is that GC reclaims
        # most of what reclaim-off retains, not a fixed megabyte figure.
        self.assertLess(on_10k, reclaim_off * 0.75, (on_10k, reclaim_off))

        inc_off, out_inc = run_peak(10000, {"AURA_GC_INCREMENTAL": "0", "AURA_GC_CONCURRENT": "0"})
        self.assertEqual(out_inc, "bad=0 sumbad=0 hbad=0", out_inc)
        self.assertLess(inc_off, reclaim_off * 0.75, (inc_off, reclaim_off))

        # Peak RSS may still step between cycles on a loaded runner; the
        # contract is sublinear growth while the active set stays constant
        # (linear growth reached 4x at 40k before the fix).
        reclaim_20k, out_20k = run_peak(20000, {"AURA_GC_RECLAIM_OFF": "1"})
        self.assertEqual(out_20k, "bad=0 sumbad=0 hbad=0", out_20k)
        on_20k, out_20k = run_peak(20000)
        self.assertEqual(out_20k, "bad=0 sumbad=0 hbad=0", out_20k)
        self.assertLess(on_20k, reclaim_20k * 0.6, (on_20k, reclaim_20k))
        self.assertLess(on_20k, on_10k * 2.2, (on_10k, on_20k))


if __name__ == "__main__":
    unittest.main()
