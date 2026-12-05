#!/usr/bin/env python3
"""Issue #5711: native vec:dot / vec:norm / vec:axpy.

The std/vector-math names are bound to core primitives; vec:dot-ref,
vec:norm-ref and vec:axpy-ref stay pure Aura. The native results must match
the reference within 1e-12 (ints stay exact), on the interpreter, --ir, --jit
and --emit-binary faces alike.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "vector-math"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (5711, "test_native_matches_reference_on_all_faces", "VecHot.test_native_matches_reference_on_all_faces"),
    (5711, "test_int_overflow_is_the_arithmetic_error", "VecHot.test_int_overflow_is_the_arithmetic_error"),
    (5711, "test_cosine_512_is_fast", "VecHot.test_cosine_512_is_fast"),
)

PARITY = r"""
(require "std/vector-math" all:)

; deterministic LCG in [-1, 1)
(define seed 12345)
(define (rnd)
  (set! seed (modulo (+ (* seed 1103515245) 12345) 2147483648))
  (- (/ (exact->inexact seed) 1073741824.0) 1.0))
(define (rvec n)
  (let ((v (make-vector n 0.0)))
    (let loop ((i 0))
      (if (< i n) (begin (vector-set! v i (rnd)) (loop (+ i 1))) v))))

(define (rel a b) (/ (abs (- a b)) (max 1.0 (abs b))))
(define worst 0.0)
(define (note! a b) (set! worst (max worst (rel a b))))
(define axpy-same #t)
(define (vec-close? a b)
  (let loop ((i 0))
    (cond ((>= i (vector-length a)) #t)
          ((> (rel (vector-ref a i) (vector-ref b i)) 1e-12) #f)
          (else (loop (+ i 1))))))

(let loop ((t 0))
  (if (< t 40)
      (let* ((n (+ 1 (* t 13)))
             (a (rvec n))
             (b (rvec n))
             (alpha (rnd)))
        (note! (vec:dot a b) (vec:dot-ref a b))
        (note! (vec:norm a) (vec:norm-ref a))
        (if (not (vec-close? (vec:axpy alpha a b) (vec:axpy-ref alpha a b)))
            (set! axpy-same #f))
        (loop (+ t 1)))))
(display (list "FLOAT" (<= worst 1e-12) axpy-same))
(newline)

(define vi (vector 1 2 3))
(define wi (vector 4 5 6))
(display (list "INT" (vec:dot vi wi) (vec:dot-ref vi wi) (vec:norm (vector 3 4))
               (vec:axpy 2 vi wi) (equal? (vec:axpy 2 vi wi) (vec:axpy-ref 2 vi wi))))
(newline)
(display (list "MIXED" (vec:dot (vector 1 2.5) (vector 2 2)) (vec:dot-ref (vector 1 2.5) (vector 2 2))
               (vec:axpy 0.5 vi wi) (equal? (vec:axpy 0.5 vi wi) (vec:axpy-ref 0.5 vi wi))))
(newline)
(display (list "EMPTY" (vec:dot (vector) (vector)) (vec:norm (vector)) (vec:axpy 3 (vector) (vector))))
(newline)
(display (list "LIST" (vec:dot (list 1 2 3) (list 4 5 6)) (vec:axpy 1 (list 1 2) (list 3 4))))
(newline)
(define q (rvec 64))
(define r (rvec 64))
(define hq (vec:f64-pack q))
(define hr (vec:f64-pack r))
(display (list "HANDLE" (<= (rel (vec:dot hq hr) (vec:dot-ref q r)) 1e-12)
               (<= (rel (vec:norm hq) (vec:norm-ref q)) 1e-12)))
(newline)
(vec:release! hq)
(vec:release! hr)
(display (list "BAD" (vec:dot (vector 1 2) (vector 1)) (vec:dot (vector 1 "x") (vector 1 2))))
(newline)
"""

BENCH = r"""
(require "std/vector-math" all:)
(define dim 512)
(define a (make-vector dim 0.0))
(define b (make-vector dim 0.0))
(let loop ((i 0))
  (if (< i dim)
      (begin (vector-set! a i (* 0.001 (+ 1 (modulo i 17))))
             (vector-set! b i (* 0.002 (+ 1 (modulo i 23))))
             (loop (+ i 1)))))
(define ha (vec:f64-pack a))
(define hb (vec:f64-pack b))
(define n 20000)
(define (bench f x y)
  (let ((t0 (monotonic-ms)))
    (let loop ((i 0)) (if (< i n) (begin (f x y) (loop (+ i 1)))))
    (/ (* 1000.0 (- (monotonic-ms) t0)) n)))
(define us-empty (bench (lambda (x y) x) ha hb))
(display (list "US" (bench vec:cosine ha hb) (bench vec:cosine a b) (bench vec:dot a b)
               (bench vec:dot-ref a b) us-empty))
(newline)
"""


def run_aura(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        timeout=300,
        env={**__import__("os").environ, "AURA_SANDBOX": "off"},
    )


class VecHot(unittest.TestCase):
    def test_native_matches_reference_on_all_faces(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            prog = work / "vec.aura"
            prog.write_text(PARITY)
            outs: dict[str, str] = {}
            for face, args in (
                ("interp", ["--load", str(prog)]),
                ("ir", ["--ir", str(prog)]),
                ("jit", ["--jit", str(prog)]),
            ):
                p = run_aura(args, work)
                self.assertEqual(p.returncode, 0, (face, p.stdout, p.stderr[-1200:]))
                outs[face] = p.stdout
            if shutil.which("cc") or shutil.which("gcc"):
                out_bin = work / "vec_aot"
                em = run_aura(["--emit-binary", str(prog), str(out_bin)], work)
                self.assertEqual(em.returncode, 0, (em.stdout, em.stderr[-1200:]))
                ran = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=60)
                self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
                outs["aot"] = ran.stdout
            got = outs["interp"]
            self.assertIn("(FLOAT #t #t)", got)
            self.assertIn("(INT 32 32 5.0 #(6 9 12) #t)", got)
            self.assertIn("(MIXED 7.0 7.0 #(4.5 6.0 7.5) #t)", got)
            self.assertIn("(EMPTY 0 0.0 #())", got)
            self.assertIn("(LIST 32 #(4 6))", got)
            self.assertIn("(HANDLE #t #t)", got)
            self.assertIn("(BAD () ())", got)
            for face, txt in outs.items():
                self.assertEqual(txt, got, f"{face} diverged from interp")

    def test_int_overflow_is_the_arithmetic_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            big = 4611686018427387903
            for expr in (
                f"(vec:dot (vector {big}) (vector 2))",
                f"(vec:dot (vector {big} {big}) (vector 1 1))",
                f"(vec:axpy 2 (vector {big}) (vector 0))",
            ):
                with self.subTest(expr=expr):
                    p = run_aura(["-e", f'(require "std/vector-math" all:) (display {expr})'], work)
                    self.assertIn("integer overflow", p.stdout + p.stderr)

    def test_cosine_512_is_fast(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "bench.aura").write_text(BENCH)
            p = run_aura(["--load", "bench.aura"], work)
            self.assertEqual(p.returncode, 0, p.stderr[-1200:])
            m = re.search(r"\(US ([\d.e+-]+) ([\d.e+-]+) ([\d.e+-]+) ([\d.e+-]+) ([\d.e+-]+)\)", p.stdout)
            self.assertIsNotNone(m, p.stdout)
            cos_h, cos_v, dot_v, dot_ref, empty = (float(x) for x in m.groups())
            print(
                f"512d per call (µs, incl. interpreter call): cosine handles {cos_h:.3f}, "
                f"cosine vectors {cos_v:.3f}, dot vectors {dot_v:.3f}, dot-ref {dot_ref:.3f}, "
                f"empty call {empty:.3f}",
                file=sys.stderr,
            )
            # The kernel is ~0.1 µs; the bound leaves room for a loaded CI box.
            self.assertLess(cos_h - empty, 20.0)
            self.assertLess(dot_v, dot_ref)


if __name__ == "__main__":
    unittest.main()
