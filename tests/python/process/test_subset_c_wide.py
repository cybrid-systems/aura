#!/usr/bin/env python3
"""std/csub native U64 / I64 value types in the no-runtime C subset.

Wraparound arithmetic, bit 63 / bit 62 values, shifts 0..63, unsigned
comparison and division, arrays / struct fields / pointer load-store,
explicit conversions, hex literals, c-sig / std/ffi round trips, and the
Sv39 satp repro 0x8000000000081FCA.
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "subset_c"))

import harness as h  # noqa: E402

PROCESS_THEME = "subset-c"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PROCESS_GATE = "subset-c"
CASES = (
    (6371, "test_wide_wraparound_and_bits", "TestSubsetCWide.test_wide_wraparound_and_bits"),
    (6371, "test_wide_shifts", "TestSubsetCWide.test_wide_shifts"),
    (6371, "test_wide_unsigned_compare_and_division", "TestSubsetCWide.test_wide_unsigned_compare_and_division"),
    (6371, "test_wide_arrays_structs_pointers", "TestSubsetCWide.test_wide_arrays_structs_pointers"),
    (6371, "test_wide_conversions_and_literals", "TestSubsetCWide.test_wide_conversions_and_literals"),
    (6371, "test_wide_ffi_round_trip", "TestSubsetCWide.test_wide_ffi_round_trip"),
    (6371, "test_satp_repro", "TestSubsetCWide.test_satp_repro"),
    (6371, "test_int_behaviour_unchanged", "TestSubsetCWide.test_int_behaviour_unchanged"),
)

HEAD = '(require "std/csub" all:)\n'

WIDE = (
    HEAD
    + r"""
(c-struct Page (satp U64) (off I64) (words (Array U64 4)) (tag U32))

(c-sig w-add (U64 U64) -> U64)
(define (w-add a b) (+ a b))
(c-sig w-mul (U64 U64) -> U64)
(define (w-mul a b) (* a b))
(c-sig w-sub (U64 U64) -> U64)
(define (w-sub a b) (- a b))
(c-sig w-neg (U64) -> U64)
(define (w-neg a) (- a))
(c-sig s-add (I64 I64) -> I64)
(define (s-add a b) (+ a b))
(c-sig s-neg (I64) -> I64)
(define (s-neg a) (- a))
(c-sig bits (U64 U64) -> U64)
(define (bits a b)
  (bitwise-xor (bitwise-ior (bitwise-and a b) (bitwise-not a)) 0x0F0F0F0F0F0F0F0F))

(c-sig shl (U64 Int) -> U64)
(define (shl a n) (shift-left a n))
(c-sig shr (U64 Int) -> U64)
(define (shr a n) (shift-right a n))
(c-sig sshr (I64 Int) -> I64)
(define (sshr a n) (shift-right a n))
(c-sig sshl (I64 Int) -> I64)
(define (sshl a n) (shift-left a n))

(c-sig ult (U64 U64) -> Bool)
(define (ult a b) (< a b))
(c-sig ugt (U64 U64) -> Bool)
(define (ugt a b) (> a b))
(c-sig slt (I64 I64) -> Bool)
(define (slt a b) (< a b))
(c-sig udiv (U64 U64) -> U64)
(define (udiv a b) (quotient a b))
(c-sig urem (U64 U64) -> U64)
(define (urem a b) (remainder a b))
(c-sig sdiv (I64 I64) -> I64)
(define (sdiv a b) (quotient a b))

(c-sig arrays (U64) -> U64)
(define (arrays v)
  (with-region 256
    (lambda (r)
      (let ((p (alloc r Page)) (a (alloc r (Array U64 4))) (q (alloc r U64)))
        (set-Page-satp! p (bitwise-ior (shift-left 8 60) 0x81FCA))
        (set-Page-off! p -5)
        (aset! (Page-words p) 2 v)
        (aset! a 3 0xFFFFFFFFFFFFFFFF)
        (ptr-set! q 0xFEDCBA9876543210)
        (+ (Page-satp p) (i64->u64 (Page-off p)) (aref (Page-words p) 2) (aref a 3) (ptr-ref q))))))

(c-sig conv (Int) -> U64)
(define (conv x)
  (+ (int->u64 x)
     (u32->u64 4294967295)
     (int->u64 (u64->u32 0x1FFFFFFFF))
     (i32->u64 -1)
     (i64->u64 (u64->i64 0x8000000000000000))))

(c-sig back (U64) -> Int)
(define (back x) (+ (u64->int x) (i64->int (u64->i64 5))))
(c-sig narrow-signed (I64) -> Int)
(define (narrow-signed x) (i64->i32 x))

(c-sig big-lit () -> U64)
(define (big-lit) 18446744073709551615)
(c-sig hex-i64 () -> I64)
(define (hex-i64) 0xFFFFFFFFFFFFFFFF)
(c-sig bit62 () -> U64)
(define (bit62) (shift-left 1 62))
(c-sig bit63 () -> U64)
(define (bit63) 0x8000000000000000)

(c-sig make-satp (U64) -> U64)
(define (make-satp ppn) (bitwise-ior (shift-left 8 60) ppn))

(c-export w-add w-mul w-sub w-neg s-add s-neg bits shl shr sshr sshl ult ugt slt udiv urem sdiv
          arrays conv back narrow-signed big-lit hex-i64 bit62 bit63 make-satp)
"""
)

MAIN = r"""#include <stdio.h>
#include <inttypes.h>
#include <stdint.h>
#include "wide.h"
static void pu(const char *n, uint64_t v) { printf("%s=%" PRIu64 "\n", n, v); }
static void pi(const char *n, int64_t v) { printf("%s=%" PRId64 "\n", n, v); }
int main(void) {
    pu("add", w_add(UINT64_MAX, 1));
    pu("mul", w_mul(UINT64_C(1) << 63, 2));
    pu("sub", w_sub(0, 1));
    pu("neg", w_neg(1));
    pi("sadd", s_add(INT64_MAX, 1));
    pi("sneg", s_neg(INT64_MIN));
    pu("bits", bits(UINT64_C(0xFF00FF00FF00FF00), UINT64_C(0xFFFF0000FFFF0000)));
    pu("shl63", shl(1, 63));
    pu("shl0", shl(UINT64_C(0x1234), 0));
    pu("shr63", shr(UINT64_C(1) << 63, 63));
    pu("shr62", shr(UINT64_C(1) << 62, 1));
    pi("sshr63", sshr(INT64_MIN, 63));
    pi("sshr4", sshr(-16, 2));
    pi("sshl63", sshl(1, 63));
    printf("ult=%d ugt=%d slt=%d\n", ult(UINT64_MAX, 1), ugt(UINT64_C(1) << 63, UINT64_C(1) << 62), slt(-1, 1));
    pu("udiv", udiv(UINT64_MAX, 2));
    pu("urem", urem(UINT64_MAX, 10));
    pi("sdiv", sdiv(-7, 2));
    pi("sdivmin", sdiv(INT64_MIN, -1));
    pu("arrays", arrays(7));
    pu("conv", conv(1));
    pi("back", back(100));
    pi("i32", narrow_signed(-4294967295LL));
    pu("big", big_lit());
    pi("hexi64", hex_i64());
    pu("bit62", bit62());
    pu("bit63", bit63());
    printf("satp=0x%016" PRIX64 "\n", make_satp(0x81FCA));
    return 0;
}
"""


def sh(cmd: list[str], cwd: Path, timeout: int = 120) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, env=h.env(), capture_output=True, text=True,
                          timeout=wait_utils.scaled_timeout(timeout))  # fmt: skip


class TestSubsetCWide(unittest.TestCase):
    cc: str
    out: dict[str, str]

    @classmethod
    def setUpClass(cls) -> None:
        if not h.AURA_BIN.is_file():
            raise unittest.SkipTest(f"no aura binary at {h.AURA_BIN}")
        cc = h.find_cc()
        if cc is None:
            raise unittest.SkipTest("no C compiler")
        cls.cc = cc
        cls._tmp = tempfile.TemporaryDirectory()
        work = Path(cls._tmp.name)
        src = work / "wide.aura"
        src.write_text(WIDE)
        r = h.emit(src, work)
        if r.returncode != 0:
            raise AssertionError(r.stderr)
        (work / "main.c").write_text(MAIN)
        r = sh([cc, *h.CFLAGS, str(work / "wide.c"), str(work / "main.c"), "-o", str(work / "wide")], work)
        if r.returncode != 0:
            raise AssertionError(r.stderr)
        r = sh([str(work / "wide")], work)
        if r.returncode != 0:
            raise AssertionError(f"exit {r.returncode}: {r.stderr}")
        cls.out = dict(line.split("=", 1) for line in r.stdout.split("\n") if "=" in line)
        cls.work = work

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def test_wide_wraparound_and_bits(self) -> None:
        self.assertEqual(self.out["add"], "0")
        self.assertEqual(self.out["mul"], "0")
        self.assertEqual(self.out["sub"], str(2**64 - 1))
        self.assertEqual(self.out["neg"], str(2**64 - 1))
        self.assertEqual(self.out["sadd"], str(-(2**63)))
        self.assertEqual(self.out["sneg"], str(-(2**63)))
        a, b = 0xFF00FF00FF00FF00, 0xFFFF0000FFFF0000
        mask = 2**64 - 1
        self.assertEqual(self.out["bits"], str(((a & b) | (~a & mask)) ^ 0x0F0F0F0F0F0F0F0F))
        self.assertEqual(self.out["bit62"], str(2**62))
        self.assertEqual(self.out["bit63"], str(2**63))

    def test_wide_shifts(self) -> None:
        self.assertEqual(self.out["shl63"], str(2**63))
        self.assertEqual(self.out["shl0"], str(0x1234))
        self.assertEqual(self.out["shr63"], "1")
        self.assertEqual(self.out["shr62"], str(2**61))
        self.assertEqual(self.out["sshr63"], "-1")
        self.assertEqual(self.out["sshr4"], "-4")
        self.assertEqual(self.out["sshl63"], str(-(2**63)))
        # counts outside 0..63 trap 1
        src = self.work / "shift_trap.c"
        src.write_text('#include "wide.h"\nint main(void) { return (int)shl(1, 64); }\n')
        exe = self.work / "shift_trap"
        r = sh([self.cc, *h.CFLAGS, str(self.work / "wide.c"), str(src), "-o", str(exe)], self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = sh([str(exe)], self.work)
        self.assertNotEqual(r.returncode, 0)

    def test_wide_unsigned_compare_and_division(self) -> None:
        self.assertEqual(self.out["ult"], "0 ugt=1 slt=1")
        self.assertEqual(self.out["udiv"], str((2**64 - 1) // 2))
        self.assertEqual(self.out["urem"], str((2**64 - 1) % 10))
        self.assertEqual(self.out["sdiv"], "-3")
        self.assertEqual(self.out["sdivmin"], str(-(2**63)))

    def test_wide_arrays_structs_pointers(self) -> None:
        m = 2**64
        want = (0x8000000000081FCA + (m - 5) + 7 + (m - 1) + 0xFEDCBA9876543210) % m
        self.assertEqual(self.out["arrays"], str(want))
        text = (self.work / "wide.c").read_text()
        self.assertIn("uint64_t satp;", (self.work / "wide.h").read_text())
        self.assertIn("int64_t off;", (self.work / "wide.h").read_text())
        self.assertIn("uint64_t words[4];", (self.work / "wide.h").read_text())
        self.assertTrue(text)

    def test_wide_conversions_and_literals(self) -> None:
        m = 2**64
        # conv: 1 + (2^32-1) + 2^32-1 + (2^64-1) + 2^63, then reinterpret? u64->i64 keeps bits
        want = (1 + (2**32 - 1) + (2**32 - 1) + (m - 1) + 2**63) % m
        self.assertEqual(self.out["conv"], str(want))
        self.assertEqual(self.out["back"], "105")
        self.assertEqual(self.out["i32"], "1")
        self.assertEqual(self.out["big"], str(m - 1))
        self.assertEqual(self.out["hexi64"], "-1")

    def test_satp_repro(self) -> None:
        self.assertEqual(self.out["satp"], "0x8000000000081FCA")
        # the original Int signature still traps: 8 << 60 leaves the fixnum range
        src = self.work / "int_satp.aura"
        src.write_text(
            HEAD + "(c-sig make-satp (Int) -> Int)\n"
            "(define (make-satp ppn) (bitwise-ior (shift-left 8 60) ppn))\n(c-export make-satp)\n"
        )
        out = self.work / "int_satp"
        c = self.emit(src, out)
        (out / "m.c").write_text('#include "int_satp.h"\nint main(void) { return (int)make_satp(1); }\n')
        r = sh([self.cc, *h.CFLAGS, str(c), str(out / "m.c"), "-o", str(out / "m")], out)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = sh([str(out / "m")], out)
        self.assertNotEqual(r.returncode, 0)

    def emit(self, src: Path, out: Path, *flags: str) -> Path:
        out.mkdir(parents=True, exist_ok=True)
        r = h.emit(src, out, *flags)
        self.assertEqual(r.returncode, 0, r.stderr)
        return out / (src.stem + ".c")

    def test_int_behaviour_unchanged(self) -> None:
        src = self.work / "ints.aura"
        src.write_text(
            HEAD + "(c-sig f (Int Int) -> Int)\n(define (f a b) (+ (shift-left a b) (shift-right a b)))\n(c-export f)\n"
        )
        out = self.work / "ints"
        c = self.emit(src, out)
        text = c.read_text()
        self.assertIn("aura_sub_shl(", text)
        self.assertNotIn("aura_sub_u64_", text)
        (out / "m.c").write_text(
            '#include <stdio.h>\n#include "ints.h"\n'
            'int main(void) { printf("%lld\\n", (long long)f(3, 4)); return 0; }\n'
        )
        r = sh([self.cc, *h.CFLAGS, str(c), str(out / "m.c"), "-o", str(out / "m")], out)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = sh([str(out / "m")], out)
        self.assertEqual(r.stdout.strip(), str((3 << 4) + (3 >> 4)))

    def test_wide_ffi_round_trip(self) -> None:
        src = self.work / "fb.aura"
        src.write_text(
            HEAD + "(c-sig echo (U64) -> U64)\n(define (echo x) x)\n"
            "(c-sig add1 (U64) -> U64)\n(define (add1 x) (+ x 1))\n"
            "(c-sig secho (I64) -> I64)\n(define (secho x) x)\n"
            "(c-sig satp (U64) -> U64)\n(define (satp ppn) (bitwise-ior (shift-left 8 60) ppn))\n"
            "(c-export-runtime echo add1 secho satp)\n"
        )
        lib = self.work / "libfb.so"
        c = self.emit(src, self.work, "--bridge", "./libfb.so")
        bridge = (self.work / "fb.bridge.aura").read_text()
        self.assertIn('"(U64) -> U64"', bridge)
        self.assertIn('"(I64) -> I64"', bridge)
        r = sh([self.cc, "-std=c17", "-O2", "-fPIC", "-shared", str(c), "-o", str(lib)], self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        call = self.work / "call.aura"
        call.write_text(
            '(require "fb.bridge")\n'
            "(define (show v) (display v) (newline))\n"
            "(show (echo 5))\n"
            '(show (echo "0x8000000000081FCA"))\n'
            '(show (echo "18446744073709551615"))\n'
            '(show (add1 "18446744073709551615"))\n'
            '(show (secho "-9223372036854775808"))\n'
            "(show (secho -3))\n"
            "(show (satp 532426))\n"
        )
        env = h.env()
        env["AURA_PATH"] = f"{h.LIB}:{self.work}"
        env.pop("AURA_SANDBOX", None)
        want = ["5", str(0x8000000000081FCA), str(2**64 - 1), "0", str(-(2**63)), "-3", str(0x8000000000081FCA)]
        for extra in ([], ["--jit"]):
            r = subprocess.run([str(h.AURA_BIN), *extra, "--grant", "ffi", "call.aura"], cwd=self.work, env=env,
                               capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))  # fmt: skip
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.split(), want, r.stdout)


if __name__ == "__main__":
    unittest.main()
