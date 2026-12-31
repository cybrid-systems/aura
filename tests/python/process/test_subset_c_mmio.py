#!/usr/bin/env python3
"""#5770 step 3: device registers (mmio-read/mmio-write) and callbacks.

examples/subset_c/mmio/uart.aura is a UART driver on memory-mapped
registers. It exports functions that take a (Fn ...) callback (the header
declares the function-pointer typedef), passes one of its own functions to
the board's C through a c-extern, and the board calls it back. In C the
registers are a host array (each access one volatile load or store); in the
interpreter they are the simulated byte memory of std/csub. Both sides must
print the same values, and both trap on a bad address (2) and on a value
that does not fit the register (1).
"""

from __future__ import annotations

import json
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
sys.path.insert(0, str(ROOT / "tests" / "subset_c"))

import harness as h  # noqa: E402
from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "subset-c-mmio"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PROCESS_GATE = "subset-c"
CASES = (
    (5770, "test_mmio_driver_matches", "TestSubsetMmio.test_mmio_driver_matches"),
    (5770, "test_mmio_traps", "TestSubsetMmio.test_mmio_traps"),
    (5770, "test_mmio_misra_and_freestanding", "TestSubsetMmio.test_mmio_misra_and_freestanding"),
)

EXAMPLE = ROOT / "examples" / "subset_c" / "mmio"
MISRA = ROOT / "scripts" / "subset_c_misra.py"

DRIVER_C = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "uart.h"
#include "board.h"

static uint32_t regs[8];
static int64_t got = 0;

void aura_sub_trap(int32_t code)
{
    printf("trap %d\n", (int)code);
    fflush(stdout);
    exit(0);
}

static void c_handler(int64_t base, int64_t b)
{
    (void)base;
    got = got * 1000 + b;
}

int main(int argc, char **argv)
{
    int64_t base = (int64_t)(uintptr_t)regs;
    int64_t n;
    if (argc > 1 && strcmp(argv[1], "unaligned") == 0) {
        uart_init(base + 2, 1);
        return 1;
    }
    if (argc > 1 && strcmp(argv[1], "wide") == 0) {
        regs[0] = 128u;
        (void)uart_put(base, 300);
        return 1;
    }
    uart_init(base, 139);
    printf("%u %u\n", (unsigned)regs[3], (unsigned)regs[2]);
    regs[0] = 128u;
    n = uart_hello(base);
    printf("%lld %u\n", (long long)n, (unsigned)regs[1]);
    regs[0] = 0u;
    printf("%d\n", uart_put(base, 7) ? 1 : 0);
    regs[4] = 3u;
    regs[1] = 65u;
    n = uart_drain_echo(base);
    printf("%lld %u\n", (long long)n, (unsigned)regs[5]);
    regs[4] = 2u;
    n = uart_drain(base, c_handler);
    printf("%lld %lld\n", (long long)n, (long long)got);
    uart_attach(base);
    board_fire(7);
    printf("%u\n", (unsigned)regs[5]);
    return 0;
}
"""

DRIVE_AURA = """(require "std/csub" all:)
(require "./uart")
(define base 1073741824)
(define (r32 off) (mmio-read32 (+ base off)))
(define (show . xs) (for-each (lambda (x) (display x) (display " ")) xs) (newline))
(init base 139)
(show (r32 12) (r32 8))
(mmio-write32! base 128)
(let ((n (hello base))) (show n (r32 4)))
(mmio-write32! base 0)
(show (if (put base 7) 1 0))
(mmio-write32! (+ base 16) 3)
(mmio-write32! (+ base 4) 65)
(let ((n (drain-echo base))) (show n (r32 20)))
(mmio-write32! (+ base 16) 2)
(define got 0)
(let ((n (drain base (lambda (b x) (set! got (+ (* got 1000) x)))))) (show n got))
(define fire #f)
(csub-bind-extern! 'board-attach-rx (lambda (b f) (set! fire (lambda (x) (f b x)))))
(attach base)
(fire 7)
(show (r32 20))
"""

EXPECTED = ["13", "139", "3", "33", "0", "3", "195", "2", "65065", "202"]


class TestSubsetMmio(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.work = Path(self._tmp.name)
        for f in EXAMPLE.iterdir():
            shutil.copy(f, self.work / f.name)
        self.cc = h.find_cc()

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def build(self) -> Path:
        r = h.emit(self.work / "uart.aura", self.work)
        self.assertEqual(r.returncode, 0, r.stderr)
        if self.cc is None:
            self.skipTest("no C compiler")
        (self.work / "driver.c").write_text(DRIVER_C)
        exe = self.work / "uart_test"
        built = subprocess.run(
            [self.cc, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O2", "-I.",
             "-DAURA_SUB_USER_TRAP", "uart.c", "board.c", "driver.c", "-o", str(exe)],
            cwd=self.work, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120),
        )  # fmt: skip
        self.assertEqual(built.returncode, 0, built.stderr)
        return exe

    def test_mmio_driver_matches(self) -> None:
        exe = self.build()
        header = (self.work / "uart.h").read_text()
        # the callback type is declared where the exported prototype needs it
        m = re.search(r"typedef void \(\*(aura_sub_fn_\w+)\)\(int64_t, int64_t\);", header)
        self.assertIsNotNone(m, header)
        self.assertIn(f"uart_drain(int64_t, {m.group(1)});", header)
        c = (self.work / "uart.c").read_text()
        self.assertIn('#include "board.h"', c)
        self.assertIn("volatile", c)
        ran = subprocess.run(
            [str(exe)], cwd=self.work, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
        )
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.split(), EXPECTED)
        (self.work / "drive.aura").write_text(DRIVE_AURA)
        interp = h.run([str(AURA_BIN), "--grant", "read,mutate", str(self.work / "drive.aura")], cwd=self.work)
        self.assertEqual(interp.returncode, 0, interp.stdout + interp.stderr)
        self.assertEqual(interp.stdout.split(), EXPECTED)

    def test_mmio_traps(self) -> None:
        exe = self.build()
        for mode, code in (("unaligned", 2), ("wide", 1)):
            ran = subprocess.run(
                [str(exe), mode], cwd=self.work, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual((ran.returncode, ran.stdout.strip()), (0, f"trap {code}"), mode)
        for body, needle in (
            ("(init (+ base 2) 1)", "(trap 2)"),
            ("(mmio-write32! base 128) (put base 300)", "(trap 1)"),
            ("(mmio-read16 -2)", "(trap 2)"),
        ):
            drive = self.work / "bad.aura"
            drive.write_text('(require "std/csub" all:)\n(require "./uart")\n(define base 4096)\n' + body + "\n")
            r = h.run([str(AURA_BIN), "--grant", "read,mutate", str(drive)], cwd=self.work)
            self.assertNotEqual(r.returncode, 0, body)
            self.assertIn(needle, r.stdout + r.stderr, body)
        # a register read hook models a device that changes on its own
        drive = self.work / "hook.aura"
        drive.write_text(
            '(require "std/csub" all:)\n(require "./uart")\n'
            "(define polls 0)\n"
            "(csub-mmio-on-read! 4096 (lambda () (set! polls (+ polls 1)) (if (> polls 4) 128 0)))\n"
            "(display (if (put 4096 65) polls -1))\n(newline)\n(display (mmio-read8 4100))\n"
        )
        r = h.run([str(AURA_BIN), "--grant", "read,mutate", str(drive)], cwd=self.work)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(r.stdout.split(), ["5", "65"])

    def test_mmio_misra_and_freestanding(self) -> None:
        if self.cc is None:
            self.skipTest("no C compiler")
        files: list[str] = []
        for mode in ((), ("--freestanding",)):
            out = self.work / ("fs" if mode else "hosted")
            out.mkdir()
            shutil.copy(self.work / "board.h", out / "board.h")
            r = h.emit(self.work / "uart.aura", out, *mode)
            self.assertEqual(r.returncode, 0, r.stderr)
            files += [str(out / "uart.c"), str(out / "uart.h")]
        fs = self.work / "fs"
        built = subprocess.run(
            [self.cc, "-std=c17", "-ffreestanding", "-Wall", "-Wextra", "-Werror", "-I.", "-c", "uart.c"],
            cwd=fs, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120),
        )  # fmt: skip
        self.assertEqual(built.returncode, 0, built.stderr)
        undefined = h.nm_undefined(fs / "uart.o")
        self.assertLessEqual(undefined, {"aura_sub_trap", "board_attach_rx"}, undefined)
        r = subprocess.run([sys.executable, str(MISRA), "--json", "--cc", self.cc, *files],
                           capture_output=True, text=True, timeout=wait_utils.scaled_timeout(300))  # fmt: skip
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr)
        self.assertEqual(json.loads(r.stdout)["undocumented"], [])


if __name__ == "__main__":
    unittest.main()
