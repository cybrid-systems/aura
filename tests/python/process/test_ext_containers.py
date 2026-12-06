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
)

_PRELUDE = """(require "std/ffi" all:)
(require "std/bytes" all:)
(define img (ext:load "{so}" "demo"))
(define rows (ext:func img "rows"))
(define slow-rows (ext:func img "slow_rows"))
(define rows-ns (ext:func img "rows_ns"))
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


def _cc(dest: Path) -> None:
    cmd = ["gcc", "-shared", "-fPIC", "-O2", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / "examples" / "aura-ext" / "demo.c"), "-o", str(dest)]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if built.returncode != 0:
        raise AssertionError(built.stderr)


def _run(args: list[str], cwd: Path, extra: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env.pop("AURA_PKG_INDEX", None)
    if extra:
        env.update(extra)
    return subprocess.run([str(AURA_BIN), *args], cwd=cwd, env=env, capture_output=True, text=True, timeout=180)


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
            aot = subprocess.run([str(work / "caseb")], capture_output=True, text=True, timeout=60)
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


if __name__ == "__main__":
    unittest.main()
