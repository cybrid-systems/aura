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

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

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
  (if (< t TRIALS)
      (let* ((n (+ 1 (* t STEP)))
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

KERNEL_BENCH = r"""
#define _POSIX_C_SOURCE 199309L
#include "lib/rt/hot_prims_core.h"
#include <stdio.h>
#include <time.h>
int main(void) {
    enum { D = 512, N = 200000 };
    static double a[D], b[D];
    for (int i = 0; i < D; ++i) {
        a[i] = 0.001 * (1 + i % 17);
        b[i] = 0.002 * (1 + i % 23);
    }
    double best = 1e30;
    volatile double sink = 0.0;
#ifdef CLOCK_THREAD_CPUTIME_ID
    const clockid_t clk = CLOCK_THREAD_CPUTIME_ID;
#else
    const clockid_t clk = CLOCK_MONOTONIC;
#endif
    for (int rep = 0; rep < 3; ++rep) {
        struct timespec t0, t1;
        clock_gettime(clk, &t0);
        for (int k = 0; k < N; ++k) {
            a[k % D] += 1e-12;
            sink += aura_vec_pair_metric_f64(a, b, D, AURA_METRIC_COSINE);
        }
        clock_gettime(clk, &t1);
        double ns = ((t1.tv_sec - t0.tv_sec) * 1e9 + (t1.tv_nsec - t0.tv_nsec)) / N;
        if (ns < best)
            best = ns;
    }
    printf("%.1f\n", best);
    return sink == 0.0;
}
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
(define us-cos-h (bench vec:cosine ha hb))
(define us-cos-v (bench vec:cosine a b))
(define us-dot-v (bench vec:dot a b))
(set! n 50)
(display (list "US" us-cos-h us-cos-v us-dot-v (bench vec:dot-ref a b) us-empty))
(newline)
"""


def preset_args(args: list[str]) -> list[str]:
    # Explicit ci preset replaces the ignored AURA_SANDBOX=off. --emit-binary
    # is dispatched only as argv[1], so the preset follows it.
    if args and args[0] == "--emit-binary":
        return [args[0], "--quiet", "--preset", "ci", *args[1:]]
    return ["--quiet", "--preset", "ci", *args]


def run_aura(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AURA_BIN), *preset_args(args)],
        cwd=cwd,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(300),
        env={**__import__("os").environ, "AURA_SANDBOX": "off"},
    )


class VecHot(unittest.TestCase):
    def test_native_matches_reference_on_all_faces(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            prog = work / "vec.aura"
            # Issue #5809: libaura_rt vectors are sized from their length, so
            # all four faces cover up to 585 dimensions (8 * 73 + 1).
            prog.write_text(PARITY.replace("TRIALS", "8").replace("STEP", "73"))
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
                ran = subprocess.run(
                    [str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
                )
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

    def test_aot_long_vector_constructors(self) -> None:
        # Issue #5809 repro: AOT make-vector 65 was a type error and an
        # over-64 list->vector silently truncated to 64.
        if not (shutil.which("cc") or shutil.which("gcc")):
            self.skipTest("no C compiler for --emit-binary")
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            made = work / "v65.aura"
            made.write_text(
                "(display (vector-length (make-vector 64 0))) (newline)\n"
                "(display (vector-length (make-vector 65 0))) (newline)\n"
            )
            listed = work / "v70.aura"
            listed.write_text(
                "(define l (let loop ((i 0) (acc '())) "
                "(if (< i 70) (loop (+ i 1) (cons i acc)) acc)))\n"
                "(display (vector-length (list->vector l))) (newline)\n"
            )
            for name, src, want in (("v65", made, "64\n65\n"), ("v70", listed, "70\n")):
                with self.subTest(name=name):
                    out_bin = work / name
                    em = run_aura(["--emit-binary", str(src), str(out_bin)], work)
                    self.assertEqual(em.returncode, 0, (em.stdout, em.stderr[-1200:]))
                    ran = subprocess.run(
                        [str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
                    )
                    self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
                    self.assertEqual(ran.stdout, want, name)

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

    def test_cosine_is_fast(self) -> None:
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
            self.assertLess(cos_h, 50.0)
            self.assertLess(dot_v * 10, dot_ref)
            cc = shutil.which("cc") or shutil.which("gcc")
            if cc:
                # The acceptance number is the native kernel: 512-d cosine < 1 µs.
                (work / "kbench.c").write_text(KERNEL_BENCH)
                built = subprocess.run(
                    [
                        cc,
                        "-O2",
                        "-std=c17",
                        f"-I{ROOT}",
                        "kbench.c",
                        str(ROOT / "lib" / "rt" / "hot_prims_core.c"),
                        "-lm",
                        "-lpthread",
                        "-o",
                        "kbench",
                    ],
                    cwd=work,
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(120),
                )
                self.assertEqual(built.returncode, 0, built.stderr[-1200:])
                ran = subprocess.run(
                    [str(work / "kbench")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120)
                )
                self.assertEqual(ran.returncode, 0, ran.stderr)
                ns = float(ran.stdout.strip())
                print(f"native 512-d cosine kernel: {ns:.1f} ns", file=sys.stderr)
                self.assertLess(ns, 1000.0)

    def test_cosine_tail_lengths_and_zero(self) -> None:
        # Exercise single-pass AVX2/scalar cosine across all SIMD remainder lengths
        # (1..17, 33, 513) and zero-norm vectors.
        prog = r"""
(require "std/vector-math" all:)
(define (ref-cos a b)
  (let ((n (vector-length a)))
    (let loop ((i 0) (ab 0.0) (aa 0.0) (bb 0.0))
      (if (= i n)
          (if (or (= aa 0.0) (= bb 0.0)) 0.0 (/ ab (* (sqrt aa) (sqrt bb))))
          (let ((x (vector-ref a i)) (y (vector-ref b i)))
            (loop (+ i 1) (+ ab (* x y)) (+ aa (* x x)) (+ bb (* y y))))))))
(define (check-len n)
  (let ((a (make-vector n 0.0)) (b (make-vector n 0.0)))
    (let loop ((i 0))
      (if (< i n)
          (begin
            (vector-set! a i (+ 0.25 (* 0.13 (modulo (+ (* i 7) 3) 19))))
            (vector-set! b i (- (* 0.17 (modulo (+ (* i 11) 5) 23)) 0.5))
            (loop (+ i 1)))))
    (let ((got (vec:cosine a b)) (want (ref-cos a b)))
      (if (> (abs (- got want)) 1e-12)
          (error (string-append "cosine mismatch at len=" (number->string n)))))))
(for-each check-len '(1 3 7 8 9 15 16 17 33 513))
(let ((z (make-vector 17 0.0)) (v (make-vector 17 1.0)))
  (if (not (= (vec:cosine z v) 0.0)) (error "zero-left cosine"))
  (if (not (= (vec:cosine v z) 0.0)) (error "zero-right cosine")))
(display "OK-COSINE-TAILS")
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "tails.aura").write_text(prog)
            p = run_aura(["--load", "tails.aura"], work)
            self.assertEqual(p.returncode, 0, p.stderr[-1200:])
            self.assertIn("OK-COSINE-TAILS", p.stdout)


if __name__ == "__main__":
    unittest.main()
