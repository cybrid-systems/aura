"""Regression tests for #6073, #6074, #6075, #6077 concurrent runtime optimizations."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

PROCESS_THEME = "concurrent-runtime-tlab-cache"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
PARTS = ()
CASES = (
    (
        6073,
        "concurrent fiber call cache, closure capture, cell TLAB, and intern_symbol",
        "ConcurrentRuntimeTlabCacheTest.test_fiber_call_cache_closure_capture_cell_tlab_and_intern_symbol",
    ),
    (
        6075,
        "concurrent fiber string->symbol + format across symbol_table_ reallocations",
        "ConcurrentRuntimeTlabCacheTest.test_concurrent_symbol_table_growth_format_race",
    ),
)

ROOT = Path(__file__).resolve().parents[3]
AURA = Path(os.environ.get("AURA_BIN", ROOT / "build" / "aura"))


def _run_aura(code: str, timeout: int = 30) -> str:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as tf:
        tf.write(code)
        path = Path(tf.name)
    try:
        res = subprocess.run(
            [str(AURA), str(path)],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    finally:
        path.unlink(missing_ok=True)
    assert res.returncode == 0, f"rc={res.returncode}\nstdout={res.stdout}\nstderr={res.stderr}"
    return res.stdout.strip()


class ConcurrentRuntimeTlabCacheTest(unittest.TestCase):
    def test_fiber_call_cache_closure_capture_cell_tlab_and_intern_symbol(self):
        code = r"""
        (define (u0 x) (+ x 1))
        (define (u1 x) (+ x 2))
        (define (u2 x) (+ x 3))
        (define (u3 x) (+ x 4))
        (define (u4 x) (+ x 5))
        (define (u5 x) (+ x 6))
        (define (u6 x) (+ x 7))
        (define (u7 x) (+ x 8))
        (define (u8 x) (+ x 9))
        (define (u9 x) (+ x 10))
        (define (shadow-test)
          (let ((+ (lambda (x y) (- x y)))) (+ 10 3)))
        (define (make-adder base)
          (let ((k base))
            (lambda (v) (+ k v))))
        (define (worker wid)
          (let loop ((i 0) (acc 0))
            (if (= i 150)
                acc
                (let* ((a (u0 i)) (b (u1 a)) (c (u2 b)) (d (u3 c)) (e (u4 d))
                       (f (u5 e)) (g (u6 f)) (h (u7 g)) (j (u8 h)) (k (u9 j))
                       (fn (make-adder wid))
                       (s1 (string->symbol (string-append "sym6075-" (number->string (modulo i 17)))))
                       (s2 (string->symbol (string-append "sym6075-" (number->string (modulo i 17)))))
                       (sh (shadow-test)))
                  (if (not (eq? s1 s2))
                      (error "symbol identity mismatch")
                      (loop (+ i 1) (+ acc (+ (fn k) sh))))))))
        (let ((fibs (map (lambda (w) (fiber:spawn (lambda () (worker w))))
                         (list 1 2 3 4 5 6 7 8))))
          (let ((vals (map fiber:join fibs)))
            (display (foldl + 0 vals))))
        """
        out = _run_aura(code)
        assert out == "169200", f"unexpected output: {out!r}"

    def test_concurrent_symbol_table_growth_format_race(self):
        # Regression: string->symbol calls (read-from-string s) -> intern_symbol
        # (which grows symbol_table_ under symbol_table_mtx_) and then
        # (format "~a" d). Concurrent fibers interning distinct symbols force
        # repeated symbol_table_ reallocations while siblings format symbols;
        # unlocked reads of symbol_table_ produced "" or "<symbol[idx]>",
        # causing string->symbol to fall back to a string and fail eq?.
        code = r"""
        (define (worker wid)
          (let loop ((i 0))
            (if (= i 1000)
                wid
                (let* ((name (string-append "symrace-" (number->string wid) "-" (number->string i)))
                       (s1 (string->symbol name))
                       (s2 (string->symbol name)))
                  (if (or (not (symbol? s1))
                          (not (symbol? s2))
                          (not (eq? s1 s2))
                          (not (equal? (format "~a" s1) name)))
                      (error "symbol identity mismatch")
                      (loop (+ i 1)))))))
        (let ((fibs (map (lambda (w) (fiber:spawn (lambda () (worker w))))
                         (list 1 2 3 4 5 6 7 8))))
          (let ((vals (map fiber:join fibs)))
            (display (foldl + 0 vals))))
        """
        for _ in range(5):
            out = _run_aura(code)
            assert out == "36", f"unexpected output: {out!r}"


if __name__ == "__main__":
    unittest.main()
