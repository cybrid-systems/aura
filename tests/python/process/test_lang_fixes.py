#!/usr/bin/env python3
"""Regressions for #5672, #5673, #5674.

#5672  a catch clause runs every body form, not just the first.
#5673  --jit accepts leading --preset/--grant/--quiet like --ir does.
#5674  the four faces agree on the verdict of a program whose result is
       an error value, and a recursive hash lambda passed to foldl no
       longer gets a spurious "argument 0: expected" type error.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "lang-fixes"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (5672, "test_catch_runs_every_body_form", "TestLangFixes.test_catch_runs_every_body_form"),
    (5673, "test_jit_accepts_leading_options", "TestLangFixes.test_jit_accepts_leading_options"),
    (
        5674,
        "test_type_verdict_matches_across_faces",
        "TestLangFixes.test_type_verdict_matches_across_faces",
    ),
    (
        5674,
        "test_recursive_hash_lambda_has_no_spurious_type_error",
        "TestLangFixes.test_recursive_hash_lambda_has_no_spurious_type_error",
    ),
)

CATCH_PROGRAM = """(display (try (raise "boom")
                     (catch e (display "A") (display "B") "C")))
(newline)
"""

WRONG_FOLDL = """(define (count-nodes v)
  (cond
    ((hash? v)
     (+ 1 (foldl (lambda (k acc) (+ acc (count-nodes (hash-ref v k #f))))
                 0 (hash-keys v))))
    (else 1)))
(define h (hash))
(hash-set! h "a" 1)
(write (count-nodes h))
(newline)
"""

RIGHT_FOLDL = WRONG_FOLDL.replace("(lambda (k acc)", "(lambda (acc k)")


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
            timeout=180,
            check=False,
        )


def emit_c_and_run(source: str, work: Path) -> subprocess.CompletedProcess[str]:
    src = work / "prog.aura"
    src.write_text(source)
    out_c = work / "prog.c"
    out_bin = work / "prog"
    emitted = run_aura(["--preset", "dev", "--emit-c", "prog.aura"], cwd=work)
    if emitted.returncode != 0:
        return emitted
    cc = shutil.which("cc") or shutil.which("gcc")
    runtime = sorted(str(p) for p in (ROOT / "lib" / "rt").glob("*.c"))
    compiled = subprocess.run(
        [cc, "-std=c17", "-I", str(ROOT / "lib" / "rt"), str(out_c), *runtime, "-lm", "-o", str(out_bin)],
        capture_output=True,
        text=True,
        timeout=180,
    )
    if compiled.returncode != 0:
        raise AssertionError(compiled.stderr[-800:])
    return subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=60)


class TestLangFixes(unittest.TestCase):
    def test_catch_runs_every_body_form(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "catch.aura").write_text(CATCH_PROGRAM)
            expected = "ABC\n"
            interp = run_aura(["--preset", "dev", "catch.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            self.assertEqual(interp.stdout, expected)
            ir = run_aura(["--ir", "--preset", "dev", "catch.aura"], cwd=work)
            self.assertEqual(ir.returncode, 0, ir.stderr[-800:])
            self.assertEqual(ir.stdout, expected, ir.stderr[-800:])
            jit = run_aura(["--jit", "--preset", "dev", "catch.aura"], cwd=work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, expected, jit.stderr[-800:])
            if shutil.which("cc") or shutil.which("gcc"):
                aot = emit_c_and_run(CATCH_PROGRAM, work)
                self.assertEqual(aot.returncode, 0, aot.stderr[-800:])
                self.assertEqual(aot.stdout, expected, aot.stderr[-800:])

    def test_jit_accepts_leading_options(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "prog.aura").write_text("(display 3)\n")
            for args in (
                ["--preset", "dev", "--jit", "prog.aura"],
                ["--quiet", "--jit", "prog.aura"],
                ["--grant", "mutate", "--jit", "prog.aura"],
                ["--jit", "--preset", "dev", "prog.aura"],
            ):
                got = run_aura(args, cwd=work)
                self.assertEqual(got.returncode, 0, (args, got.stderr[-800:]))
                self.assertEqual(got.stdout.strip(), "3", (args, got.stdout, got.stderr[-400:]))

    def test_type_verdict_matches_across_faces(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "wrong.aura").write_text(WRONG_FOLDL)
            rc = {}
            for face, args in (
                ("interp", ["--preset", "dev", "wrong.aura"]),
                ("ir", ["--ir", "--preset", "dev", "wrong.aura"]),
                ("jit", ["--jit", "--preset", "dev", "wrong.aura"]),
            ):
                got = run_aura(args, cwd=work)
                rc[face] = got.returncode
                self.assertNotEqual(got.returncode, 0, (face, got.stdout, got.stderr[-800:]))
            if shutil.which("cc") or shutil.which("gcc"):
                aot = emit_c_and_run(WRONG_FOLDL, work)
                rc["aot"] = aot.returncode
                self.assertNotEqual(aot.returncode, 0, (aot.stdout, aot.stderr[-800:]))
            self.assertEqual(len(set(rc.values())), 1, rc)

    def test_recursive_hash_lambda_has_no_spurious_type_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "right.aura").write_text(RIGHT_FOLDL)
            for face, args in (
                ("interp", ["--preset", "dev", "right.aura"]),
                ("ir", ["--ir", "--preset", "dev", "right.aura"]),
                ("jit", ["--jit", "--preset", "dev", "right.aura"]),
            ):
                got = run_aura(args, cwd=work)
                self.assertEqual(got.returncode, 0, (face, got.stderr[-1200:]))
                self.assertEqual(got.stdout, "2\n", (face, got.stdout, got.stderr[-800:]))
                self.assertNotIn("argument 0: expected", got.stderr, (face, got.stderr[-1200:]))
            if shutil.which("cc") or shutil.which("gcc"):
                aot = emit_c_and_run(RIGHT_FOLDL, work)
                self.assertEqual(aot.returncode, 0, aot.stderr[-800:])
                self.assertEqual(aot.stdout, "2\n")
