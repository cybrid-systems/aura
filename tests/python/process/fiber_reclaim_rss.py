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
import unittest
from pathlib import Path

import wait_utils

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


CODEC_PROGRAM = r"""
(define NF 16)
(define ITERS 2000)
(define done (channel:create 64))
(define (mk i)
  (let ((h (make-hash)))
    (hash-set! h "i" i)
    (hash-set! h "s" (string-append "payload-" (number->string i)))
    (hash-set! h "v" (vector i (+ i 1) (list i "x" (vector 1 2 3))))
    h))
(define (body id)
  (lambda ()
    (let ((c (channel:create 8)))
      (let loop ((i 0) (bad 0))
        (if (< i ITERS)
          (let ((p (mk i)))
            (channel:send c p)
            (let ((q (channel:recv c)))
              (loop (+ i 1)
                    (+ bad (if (and (hash? q)
                                    (equal? (hash-ref q "s" #f) (string-append "payload-" (number->string i)))
                                    (equal? (hash-ref q "v" #f) (vector i (+ i 1) (list i "x" (vector 1 2 3)))))
                               0 1)))))
          (begin (channel:send done (list id bad)) bad))))))
(define fs (map (lambda (id) (fiber:spawn (body id))) (iota NF)))
(define rs (map (lambda (k) (channel:recv done)) (iota NF)))
(map fiber:join fs)
(display "bad=") (display (apply + (map cadr rs))) (newline)
"""


def run_peak(iters: int, extra_env: dict[str, str] | None = None, backend: str | None = None) -> tuple[int, str]:
    source = PROGRAM.replace("(define ITERS 10000)", f"(define ITERS {iters})")
    return run_source_peak(source, extra_env, backend)


def run_source_peak(
    source: str, extra_env: dict[str, str] | None = None, backend: str | None = None
) -> tuple[int, str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
        sf.write(source)
        src = sf.name
    env = dict(os.environ)
    env.update({"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_PATH": str(ROOT / "lib")})
    if extra_env:
        env.update(extra_env)
    peak = 0
    try:
        cmd = [str(AURA_BIN)]
        if backend:
            cmd.extend(["--fiber-backend", backend])
        # Explicit ci preset replaces the ignored AURA_SANDBOX=off; it must
        # precede --load, which ignores trailing options.
        cmd.extend(["--quiet", "--preset", "ci", "--load", src])
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, text=True)
        while proc.poll() is None:
            peak = max(peak, _hwm_kb(proc.pid))
            wait_utils.pause_for(0.02)
        out, err = proc.communicate(timeout=wait_utils.scaled_timeout(30))
        peak = max(peak, _hwm_kb(proc.pid))
    finally:
        os.unlink(src)
    if proc.returncode != 0:
        raise AssertionError(err[-1200:])
    return peak // 1024, out.strip()


class FiberReclaimRssTests(unittest.TestCase):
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


class CodecInflightRssTests(unittest.TestCase):
    def test_concurrent_codec_decodes_do_not_starve_gc(self) -> None:
        # Issue #5928: every fiber decodes a nested hash payload per iteration.
        # Before the fix any one in-flight decode made every collector stand
        # down, so peak RSS tracked AURA_GC_RECLAIM_OFF under concurrency.
        off_peak, off_out = run_source_peak(CODEC_PROGRAM, {"AURA_GC_RECLAIM_OFF": "1"})
        self.assertEqual(off_out, "bad=0", off_out)
        on_peak, on_out = run_source_peak(CODEC_PROGRAM)
        self.assertEqual(on_out, "bad=0", on_out)
        self.assertLess(on_peak, off_peak * 0.75, (on_peak, off_peak))
        # 16 x 2000 iterations peaked at 80 MiB default vs 170 MiB reclaim-off
        # on the reference runner; the loaded-runner contract is the ratio.
        self.assertLess(on_peak, 400, on_peak)


class ConcurrentVectorHeapReadsTests(unittest.TestCase):
    def test_channel_vector_send_while_fibers_mint_vectors(self) -> None:
        # Issue #6001 follow-up: channel:send encodes nested vectors through
        # vector-length / vector-ref while receiver fibers mint vectors via
        # list->vector. mint_vector reallocates vector_heap_ under
        # alloc_storage_lock_; unlocked reads dereferenced the freed buffer
        # (SIGSEGV in vector-length/vector-ref under AURA_GC_RECLAIM_OFF=1).
        prog = r"""
(define NF 16)
(define ITERS 1500)
(define done (channel:create 64))
(define (body id)
  (lambda ()
    (let ((c (channel:create 8)))
      (let loop ((i 0) (bad 0))
        (if (< i ITERS)
          (let* ((vec (vector id i (+ i 1) (+ i 2)))
                 (payload (hash "v" vec "i" i "s" (string-append "p-" (number->string id)))))
            (channel:send c payload)
            (let ((q (channel:recv c)))
              (loop (+ i 1)
                    (+ bad (if (and (hash? q)
                                    (equal? (hash-ref q "v" #f) vec)
                                    (equal? (hash-ref q "i" #f) i)
                                    (= (vector-length (hash-ref q "v" #f)) 4)
                                    (equal? (vector-ref (hash-ref q "v" #f) 2) (+ i 1)))
                               0 1)))))
          (begin (channel:send done (list id bad)) bad))))))
(define fs (map (lambda (id) (fiber:spawn (body id))) (iota NF)))
(define rs (map (lambda (k) (channel:recv done)) (iota NF)))
(map fiber:join fs)
(display "bad=") (display (apply + (map cadr rs))) (newline)
"""
        _peak, out = run_source_peak(prog, {"AURA_GC_RECLAIM_OFF": "1"})
        self.assertEqual(out, "bad=0", out)


class ThreadFiberHashIntegrityTests(unittest.TestCase):
    def test_thread_fiber_hash_and_string_isolated_under_churn(self) -> None:
        # Issue #5987: concurrent thread fibers parse/build hash payloads and
        # mutate containers while the incremental collector marks/sweeps.
        # A missed incoming-value barrier drops a live string (hash-ref of a
        # replaced key returns "", or another fiber's field value leaks in).
        prog = r"""
(define NF 8)
(define ITERS 800)
(define (body id)
  (lambda ()
    (let ((h (make-hash))
          (v (make-vector 4 ""))
          (p (cons "" "")))
      (hash-set! h "k" "init")
      (let loop ((i 0) (bad 0))
        (if (< i ITERS)
          (let ((s (string-append "payload-" (number->string i))))
            (hash-set! h "k" s)
            (vector-set! v 0 s)
            (set-car! p s)
            (set-cdr! p s)
            (loop (+ i 1)
                  (+ bad (if (and (equal? (hash-ref h "k" #f) s)
                                  (equal? (vector-ref v 0) s)
                                  (equal? (car p) s)
                                  (equal? (cdr p) s))
                             0 1))))
        bad)))))
(define fs (map (lambda (id) (fiber:spawn (body id))) (iota NF)))
(define rs (map (lambda (f) (fiber:join f)) fs))
(display "bad=") (display (apply + rs)) (newline)
"""
        for round_index in range(5):
            _peak, out = run_source_peak(prog)
            self.assertEqual(out, "bad=0", f"round {round_index}: {out}")


class FiberReclaimSchedulerTests(unittest.TestCase):
    def test_scheduler_backend_reclaims_during_fiber_run(self) -> None:
        # Issue #5925: the M:N scheduler runs the root program as a fiber.
        # Every body sweep used to stand down while the suspended root IR
        # driver was on the same pinned worker, so the heap only shrank at
        # the joins (245 MiB at 10k). Local providers are collectable; only
        # a foreign drain still stands the sweep down.
        reclaim_off, out_off = run_peak(10000, {"AURA_GC_RECLAIM_OFF": "1"}, backend="scheduler")
        self.assertEqual(out_off, "bad=0 sumbad=0 hbad=0", out_off)
        on_10k, out_on = run_peak(10000, backend="scheduler")
        self.assertEqual(out_on, "bad=0 sumbad=0 hbad=0", out_on)
        self.assertLess(on_10k, reclaim_off * 0.6, (on_10k, reclaim_off))

        inc_off, out_inc = run_peak(
            10000,
            {"AURA_GC_INCREMENTAL": "0", "AURA_GC_CONCURRENT": "0"},
            backend="scheduler",
        )
        self.assertEqual(out_inc, "bad=0 sumbad=0 hbad=0", out_inc)
        self.assertLess(inc_off, reclaim_off * 0.6, (inc_off, reclaim_off))

        # Constant active set: the peak must not track the iteration count.
        on_20k, out_20k = run_peak(20000, backend="scheduler")
        self.assertEqual(out_20k, "bad=0 sumbad=0 hbad=0", out_20k)
        self.assertLess(on_20k, on_10k * 1.5, (on_10k, on_20k))


if __name__ == "__main__":
    unittest.main()
