#!/usr/bin/env python3
"""Regressions for #5669, #5670, #5671: the emit CLI on an installed tree.

#5669  a release bundle has no docs/, so the AOT-C coverage table must be
       found beside the runtime under lib/.
#5670  the AOT prelude must honour AURA_PATH (the launcher exports it);
       only AURA_STDLIB_DIR and cwd relatives were consulted.
#5671  a lone positional naming a .aura file is the INPUT; --emit-c used
       to read stdin, treat it as the output, and unlink it on failure.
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

PROCESS_THEME = "emit-cli"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (5671, "test_single_positional_is_the_source", "TestEmitPaths.test_single_positional_is_the_source"),
    (5671, "test_stdin_output_form_still_works", "TestEmitPaths.test_stdin_output_form_still_works"),
    (5671, "test_existing_output_survives_failure", "TestEmitPaths.test_existing_output_survives_failure"),
    (5671, "test_emit_binary_single_source", "TestEmitPaths.test_emit_binary_single_source"),
    (5670, "test_aura_path_resolves_stdlib", "TestEmitPaths.test_aura_path_resolves_stdlib"),
    (5669, "test_release_layout_finds_coverage_table", "TestEmitPaths.test_release_layout_finds_coverage_table"),
    (5669, "test_missing_coverage_names_the_fix", "TestEmitPaths.test_missing_coverage_names_the_fix"),
)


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


class TestEmitPaths(unittest.TestCase):
    def test_single_positional_is_the_source(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = work / "prog.aura"
            body = "(define (f x) (* x 2))\n(write (f 21))\n"
            src.write_text(body)
            ran = run_aura(["--emit-c", "prog.aura"], cwd=work)
            self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
            self.assertEqual(src.read_text(), body, "source must not be rewritten")
            out = work / "prog.c"
            self.assertTrue(out.is_file(), ran.stdout + ran.stderr)
            self.assertIn("aura_c_", out.read_text())

    def test_stdin_output_form_still_works(self) -> None:
        ran = run_aura(["--emit-c", "out.c"], text="(+ 1 2)\n")
        self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
        self.assertIn("emitted C: out.c", ran.stdout)

    def test_existing_output_survives_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            out = work / "keep.c"
            out.write_text("KEEP\n")
            bad = work / "bad.aura"
            bad.write_text("(display (nosuch 1))\n")
            ran = run_aura(["--emit-c", "bad.aura", "keep.c"], cwd=work)
            self.assertNotEqual(ran.returncode, 0)
            self.assertEqual(out.read_text(), "KEEP\n", "failed emit must not delete the output")
            self.assertTrue(bad.is_file())
            # Empty stdin with a named output is an error, not a delete.
            empty = run_aura(["--emit-c", "keep.c"], text="", cwd=work)
            self.assertNotEqual(empty.returncode, 0)
            self.assertEqual(out.read_text(), "KEEP\n")

    def test_emit_binary_single_source(self) -> None:
        if shutil.which("cc") is None and shutil.which("gcc") is None:
            self.skipTest("no C compiler")
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = work / "prog.aura"
            body = "(write (+ 1 2))\n"
            src.write_text(body)
            ran = run_aura(["--emit-binary", "prog.aura"], cwd=work)
            self.assertEqual(ran.returncode, 0, ran.stderr[-800:])
            self.assertEqual(src.read_text(), body)
            binary = work / "prog"
            self.assertTrue(binary.is_file(), ran.stdout + ran.stderr)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
            self.assertEqual(run.returncode, 0, run.stderr[-400:])
            self.assertEqual(run.stdout.strip(), "3")

    def test_aura_path_resolves_stdlib(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            prog = work / "std_user.aura"
            prog.write_text('(require "std/list")\n(display (sort (list 5 3 1 4 2)))\n(newline)\n')
            env = {"AURA_PATH": str(ROOT / "lib")}
            env.pop("AURA_STDLIB_DIR", None)
            ran = run_aura(["--emit-c", "std_user.aura"], cwd=work, extra_env=env)
            self.assertEqual(ran.returncode, 0, ran.stderr[-1200:])
            self.assertNotIn("cannot open module", ran.stderr)
            self.assertTrue((work / "std_user.c").is_file())

    def test_release_layout_finds_coverage_table(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "aura"
            (root / "libexec").mkdir(parents=True)
            (root / "lib").mkdir()
            shutil.copy2(AURA_BIN, root / "libexec" / "aura")
            shutil.copy2(
                ROOT / "docs" / "generated" / "aot-c-coverage.json",
                root / "lib" / "aot-c-coverage.json",
            )
            work = Path(td) / "work"
            work.mkdir()
            (work / "prog.aura").write_text("(display (+ 1 2))\n")
            env = {"AURA_STDLIB_DIR": str(ROOT / "lib" / "std")}
            ran = subprocess.run(
                [str(root / "libexec" / "aura"), "--emit-c", "prog.aura"],
                cwd=work,
                env={**os.environ, **env},
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(180),
            )
            self.assertEqual(ran.returncode, 0, ran.stderr[-1200:])
            self.assertNotIn("coverage table not found", ran.stderr)
            self.assertTrue((work / "prog.c").is_file())

    def test_missing_coverage_names_the_fix(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "aura"
            (root / "libexec").mkdir(parents=True)
            shutil.copy2(AURA_BIN, root / "libexec" / "aura")
            work = Path(td) / "work"
            work.mkdir()
            (work / "prog.aura").write_text("(display (+ 1 2))\n")
            env = {"AURA_STDLIB_DIR": str(ROOT / "lib" / "std")}
            ran = subprocess.run(
                [str(root / "libexec" / "aura"), "--emit-c", "prog.aura"],
                cwd=work,
                env={**os.environ, **env},
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(180),
            )
            self.assertNotEqual(ran.returncode, 0)
            self.assertIn("coverage table not found", ran.stderr)
            self.assertIn("lib/aot-c-coverage.json", ran.stderr)
            self.assertIn("AURA_AOT_C_COVERAGE", ran.stderr)
            self.assertFalse((work / "prog.c").exists())
