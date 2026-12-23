#!/usr/bin/env python3
"""Regression for #5761: the closure-registry sweep runs after the stop.

The tree-walker full collect used to erase dead closures from the registry
inside the stop-the-world epoch (~40% of a multi4 pause). The epoch now takes
every closure shard lock, releases the parked threads, and sweeps shard by
shard, dropping each shard's lock when it is done. These programs pin the
cases that move can break:

- concurrent modification: four fibers mint and drop closures (keeping one in
  a hundred) while the main fiber keeps walking the whole registry through
  stats:get "gc-stats"; every kept closure still returns its value, and the
  trace shows sweeps that ran after the stop and freed closures.
- resurrection: one fiber publishes closures in a shared table and drops old
  keys while another copies the newest one out (a reference that moves while
  the sweep may be running); every stolen closure still returns its value.
- weak capture snapshots: the capture-snapshot cache is not a root; dead
  closures' frames go back to the freelist while kept closures still read
  their captured values.
- JIT: the same programs under --jit print the same output.
Each runs with the fiber private heap off and on.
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

PROCESS_THEME = "fiber-closure-sweep"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
PROCESS_GATE = "memory"
CASES = (
    (
        5761,
        "test_concurrent_churn_with_registry_walker",
        "TestClosureSweepAfterStw.test_concurrent_churn_with_registry_walker",
    ),
    (5761, "test_resurrection_through_shared_table", "TestClosureSweepAfterStw.test_resurrection_through_shared_table"),
    (5761, "test_weak_capture_snapshots", "TestClosureSweepAfterStw.test_weak_capture_snapshots"),
    (5761, "test_jit_same_output", "TestClosureSweepAfterStw.test_jit_same_output"),
)

CHURN_SRC = """(define (churn base n)
  (let loop ((i 0) (keep '()) (acc 0))
    (if (= i n)
        (let sum ((ks keep) (s 0)) (if (null? ks) (+ s acc) (sum (cdr ks) (+ s ((car ks))))))
        (let ((f (lambda () (+ base i))))
          (loop (+ i 1) (if (= 0 (modulo i 100)) (cons f keep) keep) (+ acc (- (f) base i)))))))
(define f1 (fiber:spawn (lambda () (churn 1000000 60000))))
(define f2 (fiber:spawn (lambda () (churn 2000000 60000))))
(define f3 (fiber:spawn (lambda () (churn 3000000 60000))))
(define f4 (fiber:spawn (lambda () (churn 4000000 60000))))
(define (walk n s) (if (> n 0) (begin (stats:get "gc-stats") (walk (- n 1) (+ s 1))) s))
(display (walk 3000 0)) (newline)
(display (list (fiber:join f1) (fiber:join f2) (fiber:join f3) (fiber:join f4))) (newline)
"""
CHURN_OUT = "3000\n(617970000 1217970000 1817970000 2417970000)\n"

RESURRECT_SRC = """(define tbl (make-hash-table))
(define state (make-hash-table))
(hash-set! state "done" #f)
(hash-set! state "i" 0)
(define (producer n)
  (let loop ((i 0))
    (if (< i n)
        (begin
          (hash-set! tbl i (let ((v (* i 3))) (lambda () v)))
          (hash-set! state "i" i)
          (if (>= i 8) (hash-remove! tbl (- i 8)))
          (loop (+ i 1)))
        (begin (hash-set! state "done" #t) n))))
(define (stealer)
  (let loop ((got '()) (n 0))
    (if (hash-ref state "done")
        (let check ((g got) (bad 0) (cnt 0))
          (if (null? g) (list "stolen" (> cnt 0) "bad" bad)
              (check (cdr g) (if (= ((cdr (car g))) (* 3 (car (car g)))) bad (+ bad 1)) (+ cnt 1))))
        ;; one lookup: the producer may remove k between a has-key? and a ref
        (let* ((k (hash-ref state "i")) (f (hash-ref tbl k #f)))
          (if f
              (loop (if (= 0 (modulo n 50)) (cons (cons k f) got) got) (+ n 1))
              (loop got (+ n 1)))))))
(define p (fiber:spawn (lambda () (producer 120000))))
(define s (fiber:spawn (lambda () (stealer))))
(display (fiber:join p)) (newline)
(display (fiber:join s)) (newline)
"""
RESURRECT_OUT = "120000\n(stolen #t bad 0)\n"

CAPSNAP_SRC = """(define (mk k) (let ((a (* k 2)) (b (list k k))) (lambda () (+ a (car b) (car (cdr b))))))
(define (run n)
  (let loop ((i 0) (keep '()))
    (if (= i n)
        (let chk ((ks keep) (bad 0)) (if (null? ks) bad (chk (cdr ks) (if (= ((cdr (car ks))) (* 4 (car (car ks)))) bad (+ bad 1)))))
        (let ((f (mk i)) (g (mk (+ i 1))))
          (g)
          (loop (+ i 1) (if (= 0 (modulo i 97)) (cons (cons i f) keep) keep))))))
(define a (fiber:spawn (lambda () (run 80000))))
(define b (fiber:spawn (lambda () (run 80000))))
(display (list "bad" (run 40000) (fiber:join a) (fiber:join b))) (newline)
"""
CAPSNAP_OUT = "(bad 0 0 0)\n"


def run(src: str, private_heap: str, jit: bool = False) -> tuple[int, str, str]:
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / "prog.aura"
        path.write_text(src)
        env = os.environ.copy()
        for key in ("AURA_PRESET", "AURA_KEEP_GOING", "AURA_GC_RECLAIM_OFF"):
            env.pop(key, None)
        env["AURA_RUNTIME_DIR"] = str(ROOT)
        env["AURA_SANDBOX"] = "off"  # the programs share hash tables across fibers
        env["AURA_GC_TRACE"] = "1"
        env["AURA_FIBER_PRIVATE_HEAP"] = private_heap
        # The churn case asserts that at least one deferred closure sweep
        # ran after a stop. Under a loaded gate runner the incremental
        # pacer can finish the collect (and free the closures it already
        # saw) without arming that sweep for this workload, so the trace
        # has no closures_after_stw line even though the program is
        # correct. Whole cycles make the deferred sweep deterministic;
        # the incremental path keeps its own coverage elsewhere.
        env["AURA_GC_INCREMENTAL"] = "0"
        argv = [str(AURA_BIN)] + (["--jit"] if jit else []) + [str(path)]
        r = subprocess.run(
            argv, cwd=td, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(150)
        )
        return r.returncode, r.stdout, r.stderr


def after_stw_sweeps(stderr: str) -> list[dict]:
    out = []
    for line in stderr.splitlines():
        if not line.startswith("{"):
            continue
        try:
            e = json.loads(line)
        except ValueError:
            continue
        if e.get("phase") == "closures_after_stw":
            out.append(e)
    return out


class TestClosureSweepAfterStw(unittest.TestCase):
    def test_concurrent_churn_with_registry_walker(self) -> None:
        for k in ("0", "1"):
            with self.subTest(private_heap=k):
                rc, out, err = run(CHURN_SRC, k)
                self.assertEqual((rc, out), (0, CHURN_OUT), err[-800:])
                sweeps = after_stw_sweeps(err)
                self.assertTrue(sweeps, "no closure sweep ran after the stop")
                self.assertGreater(sum(e.get("freed", 0) for e in sweeps), 0, "the after-stop sweeps freed nothing")

    def test_resurrection_through_shared_table(self) -> None:
        for k in ("0", "1"):
            with self.subTest(private_heap=k):
                rc, out, err = run(RESURRECT_SRC, k)
                self.assertEqual((rc, out), (0, RESURRECT_OUT), err[-800:])

    def test_weak_capture_snapshots(self) -> None:
        for k in ("0", "1"):
            with self.subTest(private_heap=k):
                rc, out, err = run(CAPSNAP_SRC, k)
                self.assertEqual((rc, out), (0, CAPSNAP_OUT), err[-800:])

    def test_jit_same_output(self) -> None:
        for src, want in ((CHURN_SRC, CHURN_OUT), (RESURRECT_SRC, RESURRECT_OUT), (CAPSNAP_SRC, CAPSNAP_OUT)):
            for k in ("0", "1"):
                with self.subTest(private_heap=k, prog=want[:12]):
                    rc, out, err = run(src, k, jit=True)
                    self.assertEqual((rc, out), (0, want), err[-800:])


if __name__ == "__main__":
    unittest.main()
