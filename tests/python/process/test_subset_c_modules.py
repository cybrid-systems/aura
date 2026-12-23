#!/usr/bin/env python3
"""#5770 step 2: a subset file calls C functions declared with c-extern and
uses another subset file through (require "./geom").

examples/subset_c/modules: geom.aura (a struct and two exports), track.aura
(requires geom, calls hal_ticks / hal_log from hal.h). Each file compiles to
its own .c/.h; track.h includes geom.h; the three objects link with the
board's hal.c. The interpreter runs the same track.aura with an Aura
stand-in for the C functions (csub-bind-extern!), and the two sides must
print the same values.
"""

from __future__ import annotations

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

PROCESS_THEME = "subset-c-modules"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PROCESS_GATE = "subset-c"
CASES = (
    (5770, "test_modules_link_and_match", "TestSubsetModules.test_modules_link_and_match"),
    (5770, "test_module_errors", "TestSubsetModules.test_module_errors"),
)

EXAMPLE = ROOT / "examples" / "subset_c" / "modules"
WALKS = (0, 1, 5, 40)

DRIVER_C = """#include <stdio.h>
#include "track.h"
int main(void) {
%s    return 0;
}
"""


class TestSubsetModules(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.work = Path(self._tmp.name)
        for f in EXAMPLE.iterdir():
            shutil.copy(f, self.work / f.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_modules_link_and_match(self) -> None:
        for name in ("geom", "track"):
            r = h.emit(self.work / f"{name}.aura", self.work)
            self.assertEqual(r.returncode, 0, r.stderr)
        header = (self.work / "track.h").read_text()
        self.assertIn('#include "geom.h"', header)
        self.assertNotIn("struct geom_Vec {", header)  # geom.h owns it
        self.assertIn('#include "hal.h"', (self.work / "track.c").read_text())
        # the interpreter, with a stand-in that counts like hal.c does
        drive = self.work / "drive.aura"
        drive.write_text(
            '(require "std/csub" all:)\n(require "./track")\n'
            "(define ticks 1000)\n"
            "(csub-bind-extern! 'hal-ticks (lambda () (set! ticks (+ ticks 1)) (- ticks 1)))\n"
            "(csub-bind-extern! 'hal-log (lambda (d dt) (void)))\n"
            + "".join(f"(display (walk {n}))\n(newline)\n" for n in WALKS)
        )
        interp = h.run([str(AURA_BIN), str(drive)], cwd=self.work)
        self.assertEqual(interp.returncode, 0, interp.stderr)
        cc = h.find_cc()
        if cc is None:
            self.skipTest("no C compiler")
        prints = "".join(f'    printf("%lld\\n", (long long)track_walk({n}));\n' for n in WALKS)
        (self.work / "driver.c").write_text(DRIVER_C % prints)
        exe = self.work / "walk"
        built = subprocess.run(
            [cc, "-std=c17", "-Wall", "-Wextra", "-Werror", "-pedantic", "-O2", "-I.",
             "geom.c", "track.c", "hal.c", "driver.c", "-o", str(exe)],
            cwd=self.work, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(120),
        )  # fmt: skip
        self.assertEqual(built.returncode, 0, built.stderr)
        ran = subprocess.run(
            [str(exe)], cwd=self.work, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
        )
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(ran.stdout.split(), interp.stdout.split())

    def test_module_errors(self) -> None:
        cases = {
            "missing.aura": ('(require "./nowhere")\n', "cannot read subset module"),
            "stdmod.aura": ('(require "std/list")\n', "requires std/csub and other subset files"),
            "cycle_a.aura": ('(require "./cycle_b")\n', "require cycle"),
            "broken_user.aura": ('(require "./broken")\n', "does not compile"),
            "unbound.aura": (
                "(c-extern ext-f (Int) -> Int)\n(c-sig g (Int) -> Int)\n(define (g x) (ext-f x))\n(c-export g)\n",
                None,
            ),
        }
        (self.work / "cycle_b.aura").write_text('(require "std/csub" all:)\n(require "./cycle_a")\n')
        (self.work / "broken.aura").write_text(
            '(require "std/csub" all:)\n(c-sig f (Int) -> Int)\n(define (f x) (eval x))\n(c-export f)\n'
        )
        for name, (body, needle) in cases.items():
            src = self.work / name
            src.write_text('(require "std/csub" all:)\n' + body)
            r = h.emit(src, self.work / "out")
            if needle is None:
                # a c-extern without a header compiles, with a prototype in the .c
                self.assertEqual(r.returncode, 0, (name, r.stderr))
                self.assertIn("extern int64_t ext_f(int64_t);", (self.work / "out" / "unbound.c").read_text())
                # the interpreter names the missing stand-in
                i = h.run([str(AURA_BIN), str(src)], cwd=self.work)
                self.assertEqual(i.returncode, 0, (name, i.stderr))
                drive = self.work / "d.aura"
                drive.write_text('(require "std/csub" all:)\n(require "./unbound")\n(display (g 1))\n')
                d = h.run([str(AURA_BIN), str(drive)], cwd=self.work)
                self.assertNotEqual(d.returncode, 0)
                self.assertIn("csub-bind-extern!", d.stdout + d.stderr)
                continue
            self.assertNotEqual(r.returncode, 0, name)
            self.assertIn("S018", r.stderr, name)
            self.assertIn(needle, r.stderr, name)


if __name__ == "__main__":
    unittest.main()
