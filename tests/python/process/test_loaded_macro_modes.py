#!/usr/bin/env python3
"""Regression for #5766: macros a program gets from load or require expand the
same way under the interpreter, --jit and --ir.

--jit inlines the std prelude and keeps only the defines the program text
reaches, so a std function called only by a loaded or required macro body
(string->symbol, symbol->string) was pruned and the expansion read it as
unbound. --ir lowered a call to a macro registered by a required module, or
defined by a file loaded at run time, as a call to a value ("cannot call").
A no-runtime subset file (std/csub is a defmacro library) is the production
case: it must give the interpreter's values in every mode.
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
sys.path.insert(0, str(ROOT / "tests" / "subset_c"))

import harness as h  # noqa: E402
from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "loaded-macro-modes"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
PROCESS_GATE = "subset-c"  # --emit-binary needs the C compiler of that gate
CASES = (
    (5766, "test_loaded_macro_all_modes", "TestLoadedMacroModes.test_loaded_macro_all_modes"),
    (5766, "test_subset_files_all_modes", "TestLoadedMacroModes.test_subset_files_all_modes"),
)

MODES = ((), ("--jit",), ("--ir",))

MACROS = (
    "(defmacro (mk name)\n"
    '  (list (quote define) (string->symbol (string-append (symbol->string name) "-x")) 7))\n'
    "(defmacro (mk-len name) (list (quote define) name (string-length (symbol->string name))))\n"
)


def run_aura(args: list[str], cwd: Path, sandbox_off: bool = False) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    if sandbox_off:
        # load needs mutate and user macros need MacroSelfEvo in every mode
        env["AURA_SANDBOX"] = "off"
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    env["AURA_PATH"] = str(ROOT / "lib")
    # MacroSelfEvo is host-granted only; the ci preset preserves the original
    # sandbox-off behavior for this user-macro test.
    grants = ["--preset", "ci"] if sandbox_off else []
    return subprocess.run(
        [str(AURA_BIN), *grants, *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(120),
    )


class TestLoadedMacroModes(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.work = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_loaded_macro_all_modes(self) -> None:
        """The issue's mac7.aura: 7 in every mode, by load and by require."""
        (self.work / "lib").mkdir()
        (self.work / "lib" / "mm.aura").write_text(MACROS)
        use = "(mk foo)\n(mk-len abcd)\n(display foo-x)\n(newline)\n(display abcd)\n(newline)\n"
        (self.work / "by_load.aura").write_text('(load "lib/mm.aura")\n' + use)
        (self.work / "by_require.aura").write_text('(require "lib/mm")\n' + use)
        for prog in ("by_load.aura", "by_require.aura"):
            for mode in MODES:
                r = run_aura([*mode, prog], self.work, sandbox_off=True)
                self.assertEqual((r.returncode, r.stdout.split()), (0, ["7", "4"]), (prog, mode, r.stderr))

    def test_subset_files_all_modes(self) -> None:
        """Every subset corpus file answers its calls with the interpreter's
        values under --jit and --ir; --emit-c / --emit-binary with the runtime
        refuse with a readable error (the no-runtime path is test_subset_c).
        The default sandbox stays on: std/csub's macros are stdlib-owned
        (#5195) in every mode, including the inlined --jit / --emit-c text."""
        corpus = sorted(h.POS.glob("*.aura")) + [
            ROOT / "examples" / "subset_c" / "ringbuf" / "ringbuf.aura",
            ROOT / "examples" / "subset_c" / "checksum" / "checksum.aura",
        ]
        checked = 0
        for src in corpus:
            calls = [c for c in h.calls(src) if not c.trap]
            if not calls:
                continue
            prog = self.work / src.name
            prog.write_text(src.read_text() + "".join(f"\n(display {c.text})\n(newline)" for c in calls) + "\n")
            want = run_aura([str(prog)], self.work)
            self.assertEqual(want.returncode, 0, (src.name, want.stderr))
            self.assertEqual(len(want.stdout.split()), len(calls), (src.name, want.stdout))
            for mode in MODES[1:]:
                got = run_aura([*mode, str(prog)], self.work)
                self.assertEqual((got.returncode, got.stdout), (0, want.stdout), (src.name, mode, got.stderr))
            # AOT-C with the runtime cannot lower a legacy defmacro: it says so
            # before running anything (it used to run the program, then fail
            # with "no IR module generated" or exit 1 silently).
            for emit in (["--emit-c", str(prog)], ["--emit-binary", str(prog), str(self.work / "x.bin")]):
                got = run_aura(emit, self.work)
                self.assertNotEqual(got.returncode, 0, (src.name, emit))
                self.assertEqual(got.stdout, "", (src.name, emit))
                self.assertIn("is a defmacro", got.stderr, (src.name, emit))
                self.assertIn("--no-runtime", got.stderr, (src.name, emit))
            checked += 1
        self.assertGreaterEqual(checked, 5)


if __name__ == "__main__":
    unittest.main()
