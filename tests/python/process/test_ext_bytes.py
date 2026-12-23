"""Process checks: aura_ext make_bytes / make_external_bytes return
first-class Aura bytes in the interpreter, jit, and AOT-C.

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
PROCESS_TIMEOUT = 240
CASES = (
    (5842, "make_bytes is bytes? and readable in three modes", "ExtBytes.test_three_modes"),
    (5842, "bytes_view refuses a fixnum", "ExtBytes.test_view_refuses_fixnum"),
    (5842, "external bytes are released once after gc", "ExtBytes.test_external_released"),
    (5842, "f64/f32 vectors are bytes in three modes", "ExtBytes.test_float_vectors"),
    (5842, "BLOCKING make_f64_vector resolves on the fiber", "ExtBytes.test_float_vector_blocking"),
)

_PRELUDE = """(require "std/ffi" all:)
(require "std/bytes" all:)
(define img (ext:load "{so}" "demo"))
(define bytes-copy (ext:func img "bytes_copy"))
(define bytes-wrap (ext:func img "bytes_wrap"))
(define bytes-len (ext:func img "bytes_len"))
(define released (ext:func img "released"))
(define f64-make (ext:func img "f64_make"))
(define f32-make (ext:func img "f32_make"))
(define f64-sum (ext:func img "f64_sum"))
(define f32-sum (ext:func img "f32_sum"))
(define slow-f64 (ext:func img "slow_f64"))
"""

_THREE = """(define b (bytes-copy "hey"))
(display (if (bytes? b) 1 0)) (newline)
(display (bytes-length b)) (newline)
(display (bytes-ref b 1)) (newline)
(display (bytes->string b)) (newline)
(display (bytes-len b)) (newline)
(display (bytes-len (string->bytes "four"))) (newline)
(define w (bytes-wrap 5))
(display (if (bytes? w) 1 0)) (newline)
(display (bytes-ref w 4)) (newline)
(display (bytes-len (bytes-slice w 1 3))) (newline)
"""
_THREE_OUT = "1\n3\n101\nhey\n3\n4\n1\n4\n2\n"

_FLOATS = """(define v (f64-make 4))
(display (if (bytes? v) 1 0)) (newline)
(display (bytes-length v)) (newline)
(display (if (= (bytes-ref v 24 'f64le) 1.5) 1 0)) (newline)
(display (f64-sum v)) (newline)
(display (f64-sum (bytes-slice v 8 16))) (newline)
(display (f64-sum (bytes-slice v 1 9))) (newline)
(display (f64-sum 7)) (newline)
(define w (f32-make 3))
(display (if (bytes? w) 1 0)) (newline)
(display (bytes-length w)) (newline)
(display (if (= (bytes-ref w 8 'f32le) 1.0) 1 0)) (newline)
(display (f32-sum w)) (newline)
(display (f32-sum (bytes-slice w 0 6))) (newline)
(display (bytes-length (f64-make 0))) (newline)
"""
_FLOATS_OUT = "1\n32\n1\n6\n1\n-1\n-1\n1\n12\n1\n3\n-1\n0\n"


def _cc(dest: Path) -> None:
    cmd = ["gcc", "-shared", "-fPIC", "-O2", "-I", str(ROOT / "include")]
    cmd += [str(ROOT / "examples" / "aura-ext" / "demo.c"), "-o", str(dest)]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
    if built.returncode != 0:
        raise AssertionError(built.stderr)


def _run(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    env.pop("AURA_PKG_INDEX", None)
    return subprocess.run(
        [str(AURA_BIN), *args], cwd=cwd, env=env, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120)
    )


class ExtBytes(unittest.TestCase):
    def _script(self, work: Path, body: str) -> Path:
        so = work / "demo.so"
        if not so.exists():
            _cc(so)
        path = work / "case.aura"
        path.write_text(_PRELUDE.replace("{so}", str(so)) + body)
        return path

    def test_three_modes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _THREE)
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            interp = _run([*base, "case.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, _THREE_OUT)
            jit = _run([*base, "--jit", "case.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, _THREE_OUT)
            emitted = _run([*base, "--emit-binary", "case.aura", "caseb"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "caseb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, _THREE_OUT)

    def test_view_refuses_fixnum(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, "(display (bytes-len 0)) (newline)\n(display (bytes-len 7)) (newline)\n")
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "case.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, "-1\n-1\n")

    def test_external_released(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = (
                "(define (touch) (bytes-ref (bytes-wrap 8) 7))\n"
                "(display (touch)) (newline)\n"
                "(gc-heap)\n"
                "(gc-heap)\n"
                "(display (released)) (newline)\n"
            )
            self._script(work, body)
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "case.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, "7\n1\n")

    def test_float_vectors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            self._script(work, _FLOATS)
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            interp = _run([*base, "case.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, _FLOATS_OUT)
            jit = _run([*base, "--jit", "case.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, _FLOATS_OUT)
            emitted = _run([*base, "--emit-binary", "case.aura", "caseb"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "caseb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, _FLOATS_OUT)

    def test_float_vector_blocking(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            body = (
                "(define f (fiber:spawn (lambda () (slow-f64 20))))\n"
                "(define v (fiber:join f))\n"
                "(display (if (bytes? v) 1 0)) (newline)\n"
                "(display (bytes-length v)) (newline)\n"
                "(display (f64-sum v)) (newline)\n"
            )
            self._script(work, body)
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "case.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, "1\n24\n9\n")


if __name__ == "__main__":
    unittest.main()
