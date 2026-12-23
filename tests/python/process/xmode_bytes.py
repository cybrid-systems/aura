#!/usr/bin/env python3
"""Issue #5711: the bytes type (std/bytes) on every face.

Every byte 0..255 survives make-bytes / bytes-ref / bytes->list /
string->bytes round trips, typed little/big-endian access, slices share
memory with their source, and the interpreter, --ir, --jit and
--emit-binary (AOT-C, lib/rt/ffi.c) print the same lines.
"""

from __future__ import annotations

import os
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

PROG = r"""
(require "std/bytes" all:)

(define (iota-from i n) (if (= i n) '() (cons i (iota-from (+ i 1) n))))
(define all (iota-from 0 256))
(define b (make-bytes all))
(define (same-bytes? i)
  (cond ((= i 256) #t)
        ((= (bytes-ref b i) i) (same-bytes? (+ i 1)))
        (else #f)))
(display (list "ROUND" (bytes-length b) (same-bytes? 0) (equal? (bytes->list b) all)
               (bytes=? b (bytes-append (bytes-slice b 0 100) (bytes-slice b 100)))))
(newline)

(define w (make-bytes 16))
(bytes-set! w 0 4660 'u16be)
(bytes-set! w 2 -2 'i32le)
(bytes-set! w 8 1.5 'f64be)
(display (list "TYPED" (bytes-ref w 0) (bytes-ref w 1) (bytes-ref w 0 'u16le)
               (bytes-ref w 2 'i32le) (bytes-ref w 2 'u32le) (bytes-ref w 8 'f64be)
               (bytes-ref w 8)))
(newline)

(define s (bytes-slice b 10 13))
(bytes-set! s 0 200)
(display (list "SLICE" (bytes-length s) (bytes-ref b 10) (bytes->list s)
               (bytes-length (bytes-slice s 3)) (bytes? (bytes-slice s 1 2)) (bytes? 7)))
(newline)
(bytes-set! s 0 10)

(define u (string->bytes "héllo→"))
(display (list "UTF8" (bytes-length u) (bytes->string u) (bytes-compare u u)
               (bytes-compare (make-bytes (list 1)) (make-bytes (list 1 0)))
               (bytes-compare (make-bytes (list 255)) (make-bytes (list 1 2)))
               (equal? (string->bytes "ab") (make-bytes (list 97 98)))))
(newline)

(define d (make-bytes 6 0))
(bytes-copy! d 1 (bytes-slice b 251))
(display (list "COPY" (bytes->list d)))
(newline)
"""


def run_aura(args: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(300),
        env={**os.environ, "AURA_SANDBOX": "off"},
    )


class BytesFaces(unittest.TestCase):
    def test_bytes_same_on_all_faces(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            prog = work / "bytes.aura"
            prog.write_text(PROG)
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
                out_bin = work / "bytes_aot"
                em = run_aura(["--emit-binary", str(prog), str(out_bin)], work)
                self.assertEqual(em.returncode, 0, (em.stdout, em.stderr[-1200:]))
                ran = subprocess.run(
                    [str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
                )
                self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
                outs["aot"] = ran.stdout
            got = outs["interp"]
            self.assertIn("(ROUND 256 #t #t #t)", got)
            self.assertIn("(TYPED 18 52 13330 -2 4294967294 1.5 63)", got)
            self.assertIn("(SLICE 3 200 (200 11 12) 0 #t #f)", got)
            self.assertIn("(UTF8 9 héllo→ 0 -1 1 #t)", got)
            self.assertIn("(COPY (0 251 252 253 254 255))", got)
            for face, txt in outs.items():
                self.assertEqual(txt, got, f"{face} diverged from interp")


if __name__ == "__main__":
    unittest.main()
