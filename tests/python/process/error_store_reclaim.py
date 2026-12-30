#!/usr/bin/env python3
"""Issue #5924: the error-cause store must reclaim dead slots.

The store is address-stable (readers hold indices while another thread
appends), so reclamation is a free list over the reserved slots, swept by a
full mark. Before the fix, cumulative errors hit slot 0 and every later cause
read back as () -- silently, in all three GC configurations.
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

# One primitive error per iteration; the loop keeps no reference, so every
# slot but `keep` is dead at each mark.
PROGRAM = r"""
(define (msg) (try (car 1) (catch (e) e)))
(define keep (msg))
(display "first=") (write keep) (newline)
(let loop ((i 0))
  (if (< i ITERS)
      (begin (msg) (loop (+ i 1)))
      0))
(display "after=") (write (msg)) (newline)
(display "keep=") (write keep) (newline)
(display "raised=") (write (try (raise "custom-payload") (catch (e) e))) (newline)
(define m (engine:metrics 'gc))
(display "slots=") (display (hash-ref m "gc-error-slots" -1)) (newline)
(display "reused=") (display (hash-ref m "gc-error-reused" -1)) (newline)
"""


def run_program(iters: int, extra_env: dict[str, str] | None = None) -> dict[str, str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
        sf.write(PROGRAM.replace("ITERS", str(iters)))
        src = sf.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    if extra_env:
        env.update(extra_env)
    try:
        r = subprocess.run(
            [str(AURA_BIN), "--load", src],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(300),
        )
    finally:
        os.unlink(src)
    if r.returncode != 0:
        raise AssertionError(r.stderr[-1200:])
    out: dict[str, str] = {}
    for line in r.stdout.splitlines():
        key, _, value = line.partition("=")
        out[key] = value
    return out


# Issue #5924 acceptance: 20100 raise payloads (300 x 67) keep their list,
# number and vector contents across the reclaimed slots.
RAISE_PROGRAM = r"""
(define fails 0) (define ok 0)
(let loop ((r 0))
  (if (< r 300)
    (begin
      (let inner ((k 0))
        (if (< k 200)
          (begin
            (if (= (modulo k 3) 0)
              (try (raise (list 'boom k (make-vector 8 k)))
                   (catch (e)
                     (if (and (pair? e) (eq? (car e) 'boom) (= (cadr e) k)
                              (= (vector-ref (caddr e) 7) k))
                         (set! ok (+ ok 1))
                         (set! fails (+ fails 1)))))
              #f)
            (inner (+ k 1)))))
      (loop (+ r 1)))))
(display "ok=") (display ok) (display " fails=") (display fails) (newline)
"""


class ErrorStoreTests(unittest.TestCase):
    def test_causes_survive_past_reclaimed_slots(self) -> None:
        # 17001 > the pre-fix 16383 cap. reclaim-off has no collector to sweep
        # the slots, so the reservation itself must hold them.
        out = run_program(17000)
        self.assertEqual(out["first"], '"car: not a pair"', out)
        self.assertEqual(out["after"], '"car: not a pair"', out)
        self.assertEqual(out["keep"], '"car: not a pair"', out)
        self.assertEqual(out["raised"], '"custom-payload"', out)

    def test_reclaim_off_keeps_causes_correct(self) -> None:
        out = run_program(17000, {"AURA_GC_RECLAIM_OFF": "1"})
        self.assertEqual(out["after"], '"car: not a pair"', out)
        self.assertEqual(out["raised"], '"custom-payload"', out)

    def test_cumulative_errors_reuse_slots(self) -> None:
        # 1M dropped causes: with sweep + free list the store's high water
        # stays near the live set instead of growing with the error count.
        n = 1_000_000
        out = run_program(n)
        self.assertEqual(out["after"], '"car: not a pair"', out)
        self.assertEqual(out["keep"], '"car: not a pair"', out)
        slots = int(out["slots"])
        reused = int(out["reused"])
        self.assertGreater(reused, n // 2, out)
        self.assertLess(slots, 40000, out)

    def test_non_incremental_collector_also_sweeps(self) -> None:
        n = 200_000
        out = run_program(n, {"AURA_GC_INCREMENTAL": "0", "AURA_GC_CONCURRENT": "0"})
        self.assertEqual(out["after"], '"car: not a pair"', out)
        self.assertGreater(int(out["reused"]), 0, out)

    def test_raise_payloads_survive_all_collectors(self) -> None:
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
            sf.write(RAISE_PROGRAM)
            src = sf.name
        try:
            for extra in ({}, {"AURA_GC_INCREMENTAL": "0", "AURA_GC_CONCURRENT": "0"}, {"AURA_GC_RECLAIM_OFF": "1"}):
                env = dict(os.environ)
                env.update({"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_PATH": str(ROOT / "lib")})
                env.update(extra)
                r = subprocess.run(
                    [str(AURA_BIN), "--load", src],
                    capture_output=True,
                    text=True,
                    env=env,
                    timeout=wait_utils.scaled_timeout(300),
                )
                self.assertEqual(r.returncode, 0, r.stderr[-1200:])
                self.assertIn("ok=20100 fails=0", r.stdout, (extra, r.stdout[-400:]))
        finally:
            os.unlink(src)

    def test_concurrent_errors_keep_their_payload(self) -> None:
        # #5476 shape: several bodies produce and read errors while others
        # append. Reclaimed slots must not alias a live cause.
        prog = r"""
(define (body id)
  (lambda ()
    (define ok 0)
    (let loop ((i 0))
      (if (< i 4000)
          (begin
            (let ((e (try (raise (list 'boom id i)) (catch (c) c))))
              (if (and (pair? e) (eq? (car e) 'boom) (= (cadr e) id) (= (caddr e) i))
                  (set! ok (+ ok 1))
                  0))
            (loop (+ i 1)))
          ok))))
(define fs (map (lambda (id) (fiber:spawn (body id))) (iota 4)))
(define results (map fiber:join fs))
(display (format "ok=~a~n" (apply + results)))
"""
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as sf:
            sf.write(prog)
            src = sf.name
        env = dict(os.environ)
        env.update({"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_PATH": str(ROOT / "lib")})
        try:
            r = subprocess.run(
                [str(AURA_BIN), "--load", src],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(300),
            )
        finally:
            os.unlink(src)
        self.assertEqual(r.returncode, 0, r.stderr[-1200:])
        self.assertIn("ok=16000", r.stdout)


if __name__ == "__main__":
    unittest.main()
