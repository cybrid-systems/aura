#!/usr/bin/env python3
"""Regressions for #5675, #5676, #5677.

#5675  --ir/--jit report an uncaught error with a located diagnostic and
       exit 1 instead of printing "<error>".
#5676  (if cond then else extra...) is a parse error, not a silent fold of
       the extras into the else branch.
#5677  --ir keeps set! on a local binding that shadows a stdlib name, and
       the shadowed stdlib function still works.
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

PROCESS_THEME = "ir-fixes"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (5675, "test_uncaught_raise_is_located", "TestIrFixes.test_uncaught_raise_is_located"),
    (5676, "test_if_extra_operands_is_an_error", "TestIrFixes.test_if_extra_operands_is_an_error"),
    (5676, "test_if_two_and_three_operands_stay_legal", "TestIrFixes.test_if_two_and_three_operands_stay_legal"),
    (5677, "test_shadowed_stdlib_set_is_local", "TestIrFixes.test_shadowed_stdlib_set_is_local"),
)

SHADOW = """(define (f) (let ((sum 0)) (set! sum 7) sum))
(write (f)) (newline)
(write (sum (list 1 2 3))) (newline)
"""


def run_aura(
    args: list[str],
    text: str = "",
    cwd: Path | None = None,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    if extra_env:
        env.update(extra_env)
    with tempfile.TemporaryDirectory() as tmp:
        work = cwd if cwd is not None else Path(tmp)
        return subprocess.run(
            [str(AURA_BIN), *args],
            input=text,
            cwd=work,
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(180),
            check=False,
        )


def emit_c_and_run(source: str, work: Path) -> subprocess.CompletedProcess[str]:
    (work / "prog.aura").write_text(source)
    out_c = work / "prog.c"
    out_bin = work / "prog"
    # Same module root the release launcher exports, so the std prelude
    # resolves from this temporary cwd (#5670).
    emitted = run_aura(
        ["--preset", "dev", "--emit-c", "prog.aura"],
        cwd=work,
        extra_env={"AURA_PATH": str(ROOT / "lib")},
    )
    if emitted.returncode != 0:
        return emitted
    cc = shutil.which("cc") or shutil.which("gcc")
    runtime = sorted(str(p) for p in (ROOT / "lib" / "rt").glob("*.c"))
    compiled = subprocess.run(
        [cc, "-std=c17", "-I", str(ROOT / "lib" / "rt"), str(out_c), *runtime, "-lm", "-o", str(out_bin)],
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(180),
    )
    if compiled.returncode != 0:
        raise AssertionError(compiled.stderr[-800:])
    return subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))


class TestIrFixes(unittest.TestCase):
    def test_uncaught_raise_is_located(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "raise.aura").write_text('(raise "boom")\n')
            for face, args in (
                ("interp", ["--preset", "dev", "raise.aura"]),
                ("ir", ["--ir", "--preset", "dev", "raise.aura"]),
                ("jit", ["--jit", "--preset", "dev", "raise.aura"]),
            ):
                got = run_aura(args, cwd=work)
                self.assertNotEqual(got.returncode, 0, (face, got.stdout, got.stderr[-400:]))
                self.assertEqual(got.stdout.strip(), "", (face, got.stdout))
                self.assertIn("boom", got.stderr, (face, got.stderr[-600:]))
                self.assertNotIn("<error>", got.stderr, (face, got.stderr[-600:]))
            ir = run_aura(["--ir", "--preset", "dev", "raise.aura"], cwd=work)
            self.assertIn("raise.aura:1:", ir.stderr, ir.stderr[-600:])

    def test_if_extra_operands_is_an_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "if4.aura").write_text("(write (if #t 1 2 3))\n")
            for face, args in (
                ("interp", ["--preset", "dev", "if4.aura"]),
                ("ir", ["--ir", "--preset", "dev", "if4.aura"]),
                ("jit", ["--jit", "--preset", "dev", "if4.aura"]),
            ):
                got = run_aura(args, cwd=work)
                self.assertNotEqual(got.returncode, 0, (face, got.stdout, got.stderr[-400:]))
                self.assertIn("2 or 3 operands", got.stderr, (face, got.stderr[-600:]))
                self.assertNotEqual(got.stdout.strip(), "1", (face, got.stdout))
            typed = run_aura(["--typecheck", "if4.aura"], cwd=work)
            self.assertNotEqual(typed.returncode, 0, typed.stdout + typed.stderr)

    def test_if_two_and_three_operands_stay_legal(self) -> None:
        cases = {
            "(write (if #t 1 2))": "1",
            "(write (if #f 1 2))": "2",
            "(write (if #f 1 (begin 2 3)))": "3",
            "(write (if #t 1))": "1",
        }
        for src, expected in cases.items():
            with tempfile.TemporaryDirectory() as td:
                work = Path(td)
                (work / "p.aura").write_text(src + "\n")
                got = run_aura(["--preset", "dev", "p.aura"], cwd=work)
                self.assertEqual(got.returncode, 0, (src, got.stderr[-400:]))
                self.assertEqual(got.stdout, expected, (src, got.stdout, got.stderr[-400:]))
                ir = run_aura(["--ir", "--preset", "dev", "p.aura"], cwd=work)
                self.assertEqual(ir.returncode, 0, (src, ir.stderr[-400:]))
                self.assertEqual(ir.stdout, expected, (src, ir.stdout, ir.stderr[-400:]))

    def test_shadowed_stdlib_set_is_local(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "shadow.aura").write_text(SHADOW)
            expected = "7\n6\n"
            for face, args in (
                ("interp", ["--preset", "dev", "shadow.aura"]),
                ("ir", ["--ir", "--preset", "dev", "shadow.aura"]),
                ("jit", ["--jit", "--preset", "dev", "shadow.aura"]),
            ):
                got = run_aura(args, cwd=work)
                self.assertEqual(got.returncode, 0, (face, got.stderr[-800:]))
                self.assertEqual(got.stdout, expected, (face, got.stdout, got.stderr[-600:]))
            if shutil.which("cc") or shutil.which("gcc"):
                aot = emit_c_and_run(SHADOW, work)
                self.assertEqual(aot.returncode, 0, aot.stderr[-800:])
                self.assertEqual(aot.stdout, expected, aot.stderr[-600:])
