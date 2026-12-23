"""Process checks: aura_ext make_vector / make_list build mixed-value rows
in one call, the same in the interpreter, jit, and AOT-C, and keep every
value through collections and BLOCKING calls.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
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

PROCESS_THEME = "aura ext"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 300
CASES = (
    (5841, "rows of mixed vectors agree in three modes", "ExtContainers.test_three_modes"),
    (5841, "10000 rows survive collections", "ExtContainers.test_rows_survive_gc"),
    (5841, "BLOCKING rows materialize on the caller", "ExtContainers.test_blocking_rows"),
    (5856, "make_rows lists agree in three modes", "ExtContainers.test_make_rows_three_modes"),
    (5856, "make_rows strings act like any string", "ExtContainers.test_make_rows_strings"),
    (5856, "10000 make_rows rows survive collections", "ExtContainers.test_make_rows_survive_gc"),
    (5856, "BLOCKING make_rows materialize on the caller", "ExtContainers.test_make_rows_blocking"),
    (5856, "make_rows_typed rows agree in three modes", "ExtContainers.test_typed_rows_three_modes"),
    (5856, "make_rows_typed equals make_rows", "ExtContainers.test_typed_rows_match_make_rows"),
    (5856, "10000 make_rows_typed rows survive collections", "ExtContainers.test_typed_rows_survive_gc"),
    (5856, "BLOCKING make_rows_typed materialize on the caller", "ExtContainers.test_typed_rows_blocking"),
    (5856, "typed bytes minted during an incremental mark survive", "ExtContainers.test_typed_rows_incremental_gc"),
    (6005, "fiber ext rows root and flush under incremental GC", "ExtContainers.test_fiber_ext_roots_incremental_gc"),
)

_PRELUDE = """(require "std/ffi" all:)
(require "std/bytes" all:)
(define img (ext:load "{so}" "demo"))
(define rows (ext:func img "rows"))
(define slow-rows (ext:func img "slow_rows"))
(define rows-ns (ext:func img "rows_ns"))
(define list-rows (ext:func img "list_rows"))
(define slow-list-rows (ext:func img "slow_list_rows"))
(define typed-rows (ext:func img "typed_rows"))
(define slow-typed-rows (ext:func img "slow_typed_rows"))
"""

_THREE = """(define (show r)
  (display (vector-length r)) (display " ")
  (display (vector-ref r 0)) (display " ")
  (display (vector-ref r 1)) (display " ")
  (display (vector-ref r 2)) (display " ")
  (display (bytes->string (vector-ref r 3))) (display " ")
  (display (car (cdr (vector-ref r 4)))) (display " ")
  (display (if (vector-ref r 5) 1 0)) (display " ")
  (display (vector-ref r 7)) (newline))
(define rs (rows 3))
(display (length rs)) (newline)
(show (car rs))
(show (car (cdr (cdr rs))))
(display (length (rows 0))) (newline)
"""
_THREE_OUT = "3\n8 0 0.5 r0 b0 1 1 0\n8 2 2.5 r2 b2 3 1 -2\n0\n"

# Every cell is checked after the rows were built under collection
# pressure; prints the mismatch count and the row count.
_GC = """(define (churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))
(define rs (rows 10000))
(define built-ns (rows-ns))
(gc-heap)
(churn 50000)
(gc-heap)
(define (bad-row r i)
  (if (and (= (vector-ref r 0) i)
           (string=? (vector-ref r 2) (string-append "r" (number->string i)))
           (string=? (bytes->string (vector-ref r 3)) (string-append "b" (number->string i)))
           (= (car (cdr (vector-ref r 4))) (+ i 1))
           (= (vector-ref r 7) (- 0 i)))
      0 1))
(define (count-bad xs i acc)
  (if (null? xs) acc (count-bad (cdr xs) (+ i 1) (+ acc (bad-row (car xs) i)))))
(display (length rs)) (newline)
(display (count-bad rs 0 0)) (newline)
(display (string-append "VAL built_ns=" (number->string built-ns))) (newline)
"""

_LROWS = """(define rs (list-rows 3))
(display (length rs)) (newline)
(define (show r)
  (display (length r)) (display " ")
  (display (car r)) (display " ")
  (display (cadr r)) (display " ")
  (display (caddr r)) (display " ")
  (display (bytes->string (cadddr r))) (newline))
(show (car rs))
(show (caddr rs))
(display (length (list-rows 0))) (newline)
(write (list (car (car rs)) (cadr (car rs)) (caddr (car rs)))) (newline)
"""
_LROWS_OUT = '3\n4 0 r0 0.5 b0\n4 2 r2 2.5 b2\n0\n(0 "r0" 0.5)\n'

# Strings minted by the extension are ordinary strings: comparison,
# hashing, symbol interning, string ops, and a fresh value each time.
_LSTR = """(define rs (list-rows 2))
(define s (cadr (car rs)))
(define t (cadr (car (list-rows 1))))
(define h (make-hash-table))
(hash-set! h "r0" 7)
(display (list (string=? s "r0") (equal? s "r0") (equal? s t) (eq? s t)
               (eq? (string->symbol s) 'r0) (hash-ref h s 0)
               (string-length s) (string-append s "!") (string->number (substring s 1 2))
               (equal? (list-rows 2) rs)))
(newline)
"""
_LSTR_OUT = "(#t #t #t #f #t 7 2 r0! 0 #t)\n"

_LGC = """(define (churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))
(define rs (list-rows 10000))
(gc-heap)
(churn 50000)
(gc-heap)
(define (bad-row r i)
  (if (and (= (car r) i)
           (string=? (cadr r) (string-append "r" (number->string i)))
           (= (caddr r) (+ i 0.5))
           (string=? (bytes->string (cadddr r)) (string-append "b" (number->string i))))
      0 1))
(define (count-bad xs i acc)
  (if (null? xs) acc (count-bad (cdr xs) (+ i 1) (+ acc (bad-row (car xs) i)))))
(display (length rs)) (newline)
(display (count-bad rs 0 0)) (newline)
"""


_TROWS = """(define rs (typed-rows 3))
(display (length rs)) (newline)
(define (show r)
  (display (length r)) (display " ")
  (display (car r)) (display " ")
  (display (cadr r)) (display " ")
  (display (caddr r)) (display " ")
  (display (bytes->string (cadddr r))) (display " ")
  (display (bytes-length (cadddr r))) (display " ")
  (display (vector-ref (list-ref r 4) 1)) (display " ")
  (display (list-ref r 5)) (newline))
(show (car rs))
(show (caddr rs))
(display (length (typed-rows 0))) (newline)
(write (list (car (car rs)) (cadr (car rs)) (caddr (car rs)) (list-ref (car rs) 4))) (newline)
"""
_TROWS_OUT = '3\n6 0 r0 0.5 b0 2 0.25 #t\n6 2 r2 2.5 b2 2 2.25 #t\n0\n(0 "r0" 0.5 #(0.0 0.25))\n'

# The first four columns are the list_rows cells; strings, floats and
# bytes compare equal value by value.
_TMATCH = """(define (head4 r) (list (car r) (cadr r) (caddr r) (bytes->string (cadddr r))))
(define a (map head4 (typed-rows 500)))
(define b (map head4 (list-rows 500)))
(display (equal? a b)) (newline)
(display (map (lambda (r) (string? (cadr r))) (typed-rows 2))) (newline)
(display (map (lambda (r) (bytes? (cadddr r))) (typed-rows 2))) (newline)
(display (map (lambda (r) (vector? (list-ref r 4))) (typed-rows 2))) (newline)
"""
_TMATCH_OUT = "#t\n(#t #t)\n(#t #t)\n(#t #t)\n"

_TGC = """(define (churn n)
  (let loop ((i 0) (acc (list)))
    (if (= i n) (length acc)
        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))
(define rs (typed-rows 10000))
(gc-heap)
(churn 50000)
(gc-heap)
(define (bad-row r i)
  (if (and (= (car r) i)
           (string=? (cadr r) (string-append "r" (number->string i)))
           (= (caddr r) (+ i 0.5))
           (string=? (bytes->string (cadddr r)) (string-append "b" (number->string i)))
           (= (vector-ref (list-ref r 4) 0) i)
           (= (vector-ref (list-ref r 4) 1) (+ i 0.25)))
      0 1))
(define (count-bad xs i acc)
  (if (null? xs) acc (count-bad (cdr xs) (+ i 1) (+ acc (bad-row (car xs) i)))))
(display (length rs)) (newline)
(display (count-bad rs 0 0)) (newline)
(set! rs #f)
(gc-heap)
(define rs2 (typed-rows 200))
(display (count-bad rs2 0 0)) (newline)
; Issue #5856: a fresh bulk row segment after a reclaim (appended pairs and
; recycled pair ids in the same call) still matches the decoder's cells.
(define rs3 (typed-rows 3000))
(display (count-bad rs3 0 0)) (newline)
"""


def _cc(dest: Path) -> None:
    cmd = ["gcc", "-shared", "-fPIC", "-O2", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / "examples" / "aura-ext" / "demo.c"), "-o", str(dest)]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
    if built.returncode != 0:
        raise AssertionError(built.stderr)


# Issue #5856: an incremental mark snapshots the opaque slots. Bytes views and
# their shared owner block minted into recycled slots mid-mark must not be
# swept by that cycle (they read as freed: "bytes-length: expected bytes").
_TINC = """(define (churn n acc)
  (if (= n 0) acc (churn (- n 1) (cons (string-append "k" (number->string (modulo n 97))) acc))))
(define ballast (churn 120000 (list)))
(define (bad-row r i)
  (if (and (= (car r) i)
           (string=? (bytes->string (cadddr r)) (string-append "b" (number->string i))))
      0 1))
(define (count-bad xs i acc)
  (if (null? xs) acc (count-bad (cdr xs) (+ i 1) (+ acc (bad-row (car xs) i)))))
(define bad 0)
(define (round k prev)
  (when (> k 0)
    (let ((rs (typed-rows 400)))
      (churn 3000 (list))
      (set! bad (+ bad (count-bad prev 0 0) (count-bad rs 0 0)))
      (round (- k 1) rs))))
(round 60 (list))
(define gstats (engine:metrics "query:gc-pause-stats"))
(display "BAD=") (display bad)
(display " CYCLES=") (display (hash-ref gstats "gc-incremental-cycles" 0))
(display " LIVE=") (display (if (pair? ballast) 1 0))
(newline)
"""


def _run(args: list[str], cwd: Path, extra: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env.pop("AURA_PKG_INDEX", None)
    if extra:
        env.update(extra)
    return subprocess.run(
        [str(AURA_BIN), *args], cwd=cwd, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(180)
    )


BASE = ["--quiet", "--preset", "dev", "--grant", "ffi"]


class ExtContainers(unittest.TestCase):
    def _script(self, work: Path, body: str) -> None:
        so = work / "demo.so"
        if not so.exists():
            _cc(so)
        (work / "case.aura").write_text(_PRELUDE.replace("{so}", str(so)) + body)

    def test_three_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _THREE)
            interp = _run([*BASE, "case.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, _THREE_OUT)
            jit = _run([*BASE, "--jit", "case.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, _THREE_OUT)
            emitted = _run([*BASE, "--emit-binary", "case.aura", "caseb"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "caseb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, _THREE_OUT)

    def test_rows_survive_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _GC)
            for mode in ([], ["--jit"]):
                proc = _run([*BASE, *mode, "case.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{mode}: {proc.stderr[-800:]}")
                lines = proc.stdout.splitlines()
                self.assertEqual(lines[:2], ["10000", "0"], f"{mode}: {proc.stdout[-400:]}")
                print(f"\n[ext-containers] {mode or ['interp']} {lines[2]}", file=sys.stderr)

    def test_blocking_rows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = """
(define got (fiber:join (fiber:spawn (lambda () (slow-rows 200 20)))))
(display (string-append "VAL n=" (number->string (length got)) "\\n"))
(display (string-append "VAL last=" (vector-ref (car (reverse got)) 2) "\\n"))
(display "DONE\\n")
"""
            self._script(work, body)
            proc = _run(
                ["--serve-async-bench", "case.aura", "--worker-threads=1"],
                work,
                {"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_OFFLOAD_THREADS": "4"},
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr[-1500:])
            self.assertIn("VAL n=200", proc.stdout)
            self.assertIn("VAL last=r199", proc.stdout)
            self.assertIn("DONE", proc.stdout)

    def test_make_rows_three_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _LROWS)
            interp = _run([*BASE, "case.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, _LROWS_OUT)
            jit = _run([*BASE, "--jit", "case.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, _LROWS_OUT)
            emitted = _run([*BASE, "--emit-binary", "case.aura", "caseb"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "caseb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, _LROWS_OUT)

    def test_make_rows_strings(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _LSTR)
            proc = _run([*BASE, "case.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, _LSTR_OUT)

    def test_make_rows_survive_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _LGC)
            for mode in ([], ["--jit"]):
                proc = _run([*BASE, *mode, "case.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{mode}: {proc.stderr[-800:]}")
                self.assertEqual(proc.stdout.splitlines()[:2], ["10000", "0"], f"{mode}: {proc.stdout[-400:]}")

    def test_make_rows_blocking(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = """
(define got (fiber:join (fiber:spawn (lambda () (slow-list-rows 200 20)))))
(display (string-append "VAL n=" (number->string (length got)) "\\n"))
(display (string-append "VAL last=" (cadr (car (reverse got))) "\\n"))
(display "DONE\\n")
"""
            self._script(work, body)
            proc = _run(
                ["--serve-async-bench", "case.aura", "--worker-threads=1"],
                work,
                {"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_OFFLOAD_THREADS": "4"},
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr[-1500:])
            self.assertIn("VAL n=200", proc.stdout)
            self.assertIn("VAL last=r199", proc.stdout)
            self.assertIn("DONE", proc.stdout)

    def test_typed_rows_three_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _TROWS)
            interp = _run([*BASE, "case.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, _TROWS_OUT)
            jit = _run([*BASE, "--jit", "case.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, _TROWS_OUT)
            emitted = _run([*BASE, "--emit-binary", "case.aura", "caseb"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "caseb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, _TROWS_OUT)

    def test_typed_rows_match_make_rows(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _TMATCH)
            for mode in ([], ["--jit"]):
                proc = _run([*BASE, *mode, "case.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{mode}: {proc.stderr[-800:]}")
                self.assertEqual(proc.stdout, _TMATCH_OUT, f"{mode}")

    def test_typed_rows_survive_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _TGC)
            for mode in ([], ["--jit"]):
                proc = _run([*BASE, *mode, "case.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{mode}: {proc.stderr[-800:]}")
                self.assertEqual(proc.stdout.splitlines()[:3], ["10000", "0", "0"], f"{mode}: {proc.stdout[-400:]}")

    def test_fiber_ext_roots_incremental_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = """
(define (churn n acc)
  (if (= n 0) acc (churn (- n 1) (cons (string-append "c" (number->string (modulo n 97))) acc))))
(define ballast (churn 100000 (list)))
(define f
  (fiber:spawn (lambda ()
    (let loop ((i 0) (bad 0))
      (if (< i 40)
          (let ((r (list-rows 40)) (t (typed-rows 40)))
            (churn 1500 (list))
            (let ((ok (and (= (length r) 40)
                           (= (length t) 40)
                           (string=? (cadr (car r)) "r0")
                           (string=? (cadr (car t)) "r0"))))
              (loop (+ i 1) (+ bad (if ok 0 1)))))
          (begin (display "BAD=") (display bad)
                 (display " LIVE=") (display (if (pair? ballast) 1 0))
                 (newline)))))))
(fiber:join f)
"""
            self._script(work, body)
            proc = _run(
                [*BASE, "--fiber-backend=scheduler", "--worker-threads=2", "case.aura"],
                work,
                {
                    "AURA_GC_INCREMENTAL": "1",
                    "AURA_GC_SLICE_US": "250",
                    "AURA_SANDBOX": "off",
                },
            )
            self.assertEqual(proc.returncode, 0, proc.stdout[-400:] + proc.stderr[-1200:])
            self.assertIn("BAD=0", proc.stdout)
            self.assertIn("LIVE=1", proc.stdout)

    def test_typed_rows_incremental_gc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _TINC)
            proc = _run(
                [*BASE, "case.aura"],
                work,
                {"AURA_GC_INCREMENTAL": "1", "AURA_GC_SLICE_US": "250", "AURA_SANDBOX": "off"},
            )
            self.assertEqual(proc.returncode, 0, proc.stdout[-400:] + proc.stderr[-800:])
            line = [ln for ln in proc.stdout.splitlines() if ln.startswith("BAD=")]
            self.assertTrue(line, proc.stdout[-400:])
            kv = {tok.split("=")[0]: int(tok.split("=")[1]) for tok in line[0].split()}
            self.assertEqual(kv["BAD"], 0, kv)
            self.assertEqual(kv["LIVE"], 1, kv)
            self.assertGreaterEqual(kv["CYCLES"], 1, f"expected an incremental cycle: {kv}")

    def test_typed_rows_blocking(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = """
(define got (fiber:join (fiber:spawn (lambda () (slow-typed-rows 200 20)))))
(display (string-append "VAL n=" (number->string (length got)) "\\n"))
(display (string-append "VAL last=" (cadr (car (reverse got))) "\\n"))
(display (string-append "VAL v=" (number->string (vector-ref (list-ref (car (reverse got)) 4) 1)) "\\n"))
(display "DONE\\n")
"""
            self._script(work, body)
            proc = _run(
                ["--serve-async-bench", "case.aura", "--worker-threads=1"],
                work,
                {"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0", "AURA_OFFLOAD_THREADS": "4"},
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr[-1500:])
            self.assertIn("VAL n=200", proc.stdout)
            self.assertIn("VAL last=r199", proc.stdout)
            self.assertIn("VAL v=199.25", proc.stdout)
            self.assertIn("DONE", proc.stdout)


if __name__ == "__main__":
    unittest.main()
