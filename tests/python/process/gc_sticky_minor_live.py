"""Incremental sticky minor GC must not reclaim live boxed flonums or hash keys.

With short GC slices (AURA_GC_SLICE_US=1) the incremental sticky collector
used to lose live objects in three ways: the seen bitmaps for boxed flonums
and JIT strings were not grown with the heap mid-cycle, objects shaded during
a minor sweep kept the young mark 2 into the next minor cycle, and a reused
pair slot marked sticky-old during marking or sweeping was not put on a dirty
card. A live flonum inside a freshly parsed list then changed value, and a
live string key of a long-lived hash could be cleared. The workload parses a
nested list of flonums repeatedly and checks both the printed form and the
key set of a long-lived hash.
"""

from __future__ import annotations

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

PROGRAM = r"""
; Regression workload: a small allowlisted s-expression reader builds nested
; lists of freshly allocated boxed flonums while a long-lived string-keyed
; hash stays live. Under incremental sticky minor GC with short slices, a
; live boxed flonum or a live hash key string used to be reclaimed and the
; slot reused, so the printed form or the key set silently changed.
(define (parse-skip s i n)
  (let loop ((k i))
    (if (>= k n) (list k)
      (let ((c (string-ref s k)))
        (if (or (= c 32) (= c 9) (= c 10) (= c 13)) (loop (+ k 1)) (list k))))))
(define (parse-one s i n)
  (if (>= i n) #f
    (let ((c (string-ref s i)))
      (cond
        ((= c 40) (parse-list s (+ i 1) n))
        ((or (and (>= c 48) (<= c 57)) (and (= c 45) (< (+ i 1) n)
                                            (>= (string-ref s (+ i 1)) 48)
                                            (<= (string-ref s (+ i 1)) 57)))
         (parse-num s i n))
        ((or (and (>= c 65) (<= c 90)) (and (>= c 97) (<= c 122))) (parse-sym s i n))
        (else #f)))))
(define (parse-list s i n)
  (let loop ((k i) (acc (list)))
    (let ((j (car (parse-skip s k n))))
      (if (>= j n) #f
        (if (= (string-ref s j) 41) (list (reverse acc) (+ j 1))
          (let ((one (parse-one s j n)))
            (if (not one) #f (loop (car (cdr one)) (cons (car one) acc)))))))))
(define (parse-sym s i n)
  (let loop ((k i))
    (if (or (>= k n) (not (sym-char? (string-ref s k)))) (list (substring s i k) k)
      (loop (+ k 1)))))
(define (sym-char? c)
  (or (and (>= c 65) (<= c 90)) (and (>= c 97) (<= c 122)) (and (>= c 48) (<= c 57)) (= c 45)))
(define (parse-num s i n)
  (let loop ((k (if (= (string-ref s i) 45) (+ i 1) i)) (dot #f) (digits 0))
    (if (>= k n) (finish-num s i k dot digits)
      (let ((c (string-ref s k)))
        (cond
          ((and (>= c 48) (<= c 57)) (loop (+ k 1) dot (+ digits 1)))
          ((and (= c 46) (not dot)) (loop (+ k 1) #t digits))
          (else (finish-num s i k dot digits)))))))
(define (finish-num s i k dot digits)
  (if (or (= digits 0) (<= k i)) #f
    (let ((v (string->number (substring s i k))))
      (if (number? v) (list (exact->inexact v) k) #f))))

(define rules (hash "speed" 8.0 "worth" 1.5 "magnet" 0.3 "slide" 2.0 "pw" 0.08
                    "slide-buffer" 0.1 "jump" 3.3 "forgive" 0.25 "g" 9.8 "ph" 1.2
                    "coyote" 0.12 "pickup-pad" 0.4 "air" 0.5 "jump-buffer" 0.15 "sh" 0.7))
(define rule-keys '("speed" "worth" "magnet" "slide" "pw" "slide-buffer" "jump" "forgive"
                    "g" "ph" "coyote" "pickup-pad" "air" "jump-buffer" "sh"))
(define text "((ground 10.4) (slope 0.08 5.2) (gap 1.075 0.3) ((jump 2.25) (slide 0.45 6.6)) (air 0.5 (lane 1.5 3.0 4.5)) (ground 10.4))")
(define expect (format "~s" (car (parse-one text 0 (string-length text)))))

(define (rules-ok?)
  (let loop ((ks rule-keys))
    (cond ((null? ks) (= (length (hash-keys rules)) (length rule-keys)))
          ((not (hash-ref rules (car ks) #f)) #f)
          (else (loop (cdr ks))))))

(define iters 400)
(let loop ((i 0) (bad 0) (held (list)))
  (if (= i iters)
    (begin (display "iters=") (display iters) (display " bad=") (display bad) (newline)
           (if (> bad 0) (exit 1) 0))
    (let* ((form (car (parse-one text 0 (string-length text))))
           (same (string=? (format "~s" form) expect))
           (rok (rules-ok?))
           (keep (if (< (length held) 64) (cons form held) (cdr held))))
      (if (or (not same) (not rok))
        (begin
          (display "BAD i=") (display i) (display " form=") (display (format "~s" form))
          (display " rules-ok=") (display rok)
          (display " keys=") (display (format "~s" (hash-keys rules))) (newline)))
      (loop (+ i 1) (if (or (not same) (not rok)) (+ bad 1) bad) keep))))
"""


class StickyMinorLiveObjects(unittest.TestCase):
    def _run(self, extra_env: dict[str, str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "sticky_minor_live.aura"
            src.write_text(PROGRAM)
            env = os.environ.copy()
            env.update(AURA_SANDBOX="off", AURA_PIPELINE_STRICT="0")
            env.update(extra_env)
            return subprocess.run(
                [str(AURA_BIN), "--quiet", str(src)],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(240),
                env=env,
            )

    def _check(self, extra_env: dict[str, str]) -> None:
        res = self._run(extra_env)
        out = res.stdout + res.stderr
        self.assertEqual(res.returncode, 0, out[-2000:])
        self.assertIn("iters=400 bad=0", res.stdout, out[-2000:])

    def test_short_slices_keep_live_floats_and_keys(self) -> None:
        self._check({"AURA_GC_SLICE_US": "1", "AURA_GC_STICKY": "1"})

    def test_short_slices_without_jit_keep_live_floats_and_keys(self) -> None:
        self._check({"AURA_GC_SLICE_US": "1", "AURA_GC_STICKY": "1", "AURA_JIT": "0"})
