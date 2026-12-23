#!/usr/bin/env python3
"""Regression for #5686: never replay a program after leaving native.

exec_jit used to run the native entry first and, when a primitive VALUE
could not be dispatched (append, list?, ...), fall back to eval_ir on the
original input. The whole program ran a second time, so every earlier
top-level form's output was printed again.

The fix scans the lowered IR before the native call: if any function calls
a primitive value the native dispatch refuses, the driver runs the IR once
instead. The fallback is the issue's "refuse before executing" option.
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

CASES: list[tuple[str, str]] = [
    # append is a primitive value the native frame cannot dispatch.
    (
        '(display "x") (newline)\n(display (append (list 1) (append (list 2) (list 3)))) (newline)\n',
        "x\n(1 2 3)\n",
    ),
    # list? walks the evaluator pair heap, so it stays refused too.
    ('(display "a") (display (list? (list 1 2))) (newline)\n', "a#t\n"),
]


def run_aura(args: list[str], timeout: float = 90) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    with tempfile.TemporaryDirectory() as tmp:
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=tmp,
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )


class TestIssue5686NoReplayAfterLeaveNative(unittest.TestCase):
    def test_refused_primitive_value_runs_ir_once(self) -> None:
        for src, expect in CASES:
            with self.subTest(src=src):
                interp = run_aura(["-e", src])
                jit = run_aura(["--jit", src])
                self.assertEqual(interp.returncode, 0, interp.stderr)
                self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
                self.assertEqual(jit.stdout, expect, src)
                self.assertEqual(jit.stdout, interp.stdout, src)

    def test_ffi_proc_value_vector_closure_and_no_replay(self) -> None:
        """Issue #5717: FFI procedures work natively in --jit as values, in vectors, and in closures without replay."""
        src = (
            '(require "std/ffi" all:)\n'
            '(display "once") (newline)\n'
            '(define libc (c-load "libc.so.6"))\n'
            '(define libm (c-load "libm.so.6"))\n'
            '(define c-abs (c-func libc "labs" "(Int) -> Int"))\n'
            '(define c-strlen (c-func libc "strlen" "(String) -> Int"))\n'
            '(define c-fabs (c-func libm "fabs" "(Float) -> Float"))\n'
            "(define (apply1 f x) (f x))\n"
            "(define (make-adder f k) (lambda (x) (+ (f x) k)))\n"
            "(define v (vector c-abs c-strlen c-fabs))\n"
            "(display (apply1 c-abs -7)) (newline)\n"
            "(display ((vector-ref v 0) -9)) (newline)\n"
            '(display ((vector-ref v 1) "aura-jit")) (newline)\n'
            "(display ((vector-ref v 2) -2.5)) (newline)\n"
            "(display ((make-adder c-abs 3) -4)) (newline)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "ffi_jit.aura"
            p.write_text(src)
            interp = run_aura(["--quiet", "--preset", "dev", "--grant", "ffi", str(p)])
            jit = run_aura(["--jit", "--quiet", "--preset", "dev", "--grant", "ffi", str(p)])
            self.assertEqual(interp.returncode, 0, interp.stderr)
            self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
            self.assertEqual(jit.stdout, "once\n7\n9\n8\n2.5\n7\n")
            self.assertEqual(jit.stdout, interp.stdout)

    def test_ffi_hot_loop_jit_stays_native(self) -> None:
        """Issue #5717: 1M-iteration FFI loop under --jit runs natively within 3x of primitive loop."""
        jf = (
            '(require "std/ffi" all:)\n'
            '(define libc (c-load "libc.so.6"))\n'
            '(define c-abs (c-func libc "labs" "(Int) -> Int"))\n'
            "(define (loop i acc) (if (= i 0) acc (loop (- i 1) (+ acc (c-abs -1)))))\n"
            "(display (loop 1000000 0)) (newline)\n"
        )
        jn = (
            "(define (loop i acc) (if (= i 0) acc (loop (- i 1) (+ acc (abs -1)))))\n"
            "(display (loop 1000000 0)) (newline)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            p_jf = Path(td) / "jf.aura"
            p_jn = Path(td) / "jn.aura"
            p_jf.write_text(jf)
            p_jn.write_text(jn)

            t0 = time.monotonic()
            r_jn = run_aura(["--jit", "--quiet", str(p_jn)])
            dt_jn = time.monotonic() - t0
            self.assertEqual(r_jn.returncode, 0, r_jn.stderr)
            self.assertEqual(r_jn.stdout.strip(), "1000000")

            t1 = time.monotonic()
            r_jf = run_aura(["--jit", "--quiet", "--preset", "dev", "--grant", "ffi", str(p_jf)])
            dt_jf = time.monotonic() - t1
            self.assertEqual(r_jf.returncode, 0, r_jf.stderr)
            self.assertEqual(r_jf.stdout.strip(), "1000000")
            # Keep a small floor so fast machines with startup jitter don't flake.
            self.assertLessEqual(
                dt_jf,
                max(dt_jn * 3.0, 0.5),
                f"jf --jit ({dt_jf:.3f}s) exceeded 3x jn --jit ({dt_jn:.3f}s)",
            )


if __name__ == "__main__":
    unittest.main()
