#!/usr/bin/env python3
"""Regressions for #5751, #5752, #5755.

#5751  a parse error in a required module names that module (mod.aura:5:7),
       not the requiring file with the module's line and column.
#5752  the strict if arity of #5676 gets a migration: aura --migrate-if
       reports and rewrites (if C T E1 E2) as (if C T (begin E1 E2)), and
       AURA_COMPAT_IF_FOLD=1 reopens the old fold with a warning. The default
       stays the parse error.
#5755  a legacy defmacro argument that holds a binding form (let, let*,
       letrec, lambda, define, set!) expands to the same code: the identity
       macro around (let ((a 5)) (+ a 1)) is 6, not 1.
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

PROCESS_THEME = "reader-macro-fixes"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (
        5751,
        "test_required_module_parse_error_names_the_module",
        "TestModuleParseError.test_required_module_parse_error_names_the_module",
    ),
    (
        5751,
        "test_nested_require_names_the_deepest_module",
        "TestModuleParseError.test_nested_require_names_the_deepest_module",
    ),
    (5752, "test_default_is_still_a_parse_error", "TestIfMigration.test_default_is_still_a_parse_error"),
    (5752, "test_migrate_reports_and_rewrites", "TestIfMigration.test_migrate_reports_and_rewrites"),
    (
        5752,
        "test_migrate_keeps_data_comments_and_strings",
        "TestIfMigration.test_migrate_keeps_data_comments_and_strings",
    ),
    (
        5752,
        "test_compat_fold_warns_and_matches_migration",
        "TestIfMigration.test_compat_fold_warns_and_matches_migration",
    ),
    (5755, "test_binding_forms_as_macro_arguments", "TestMacroBindingArgs.test_binding_forms_as_macro_arguments"),
    (
        5755,
        "test_restricted_refuses_instead_of_wrong_value",
        "TestMacroBindingArgs.test_restricted_refuses_instead_of_wrong_value",
    ),
)


def run_aura(
    args: list[str],
    cwd: Path,
    extra_env: dict[str, str] | None = None,
    drop: tuple[str, ...] = (),
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT", "AURA_COMPAT_IF_FOLD", *drop):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    if extra_env:
        env.update(extra_env)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        env=env,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(120),
    )


MOD = '(define (f x)\n  (if (> x 0)\n      "pos"\n      "neg"\n      "EXTRA"))\n'


class TestModuleParseError(unittest.TestCase):
    def test_required_module_parse_error_names_the_module(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "mod.aura").write_text(MOD)
            (work / "main.aura").write_text('(require "mod" all:)\n(display (f 1))\n(newline)\n')
            (work / "sub").mkdir()
            (work / "sub" / "broken.aura").write_text('(define (broken x) (if (> x 0) "a" "b" "EXTRA"))\n')
            (work / "m2.aura").write_text('(require "sub/broken" all:)\n(display "loaded")\n')
            got = run_aura(["--preset", "dev", "main.aura"], work)
            self.assertNotEqual(got.returncode, 0, got.stdout)
            self.assertIn("mod.aura:5:7:", got.stderr, got.stderr)
            self.assertNotIn("main.aura:5:7", got.stderr, got.stderr)
            got = run_aura(["--preset", "dev", "m2.aura"], work)
            self.assertNotEqual(got.returncode, 0, got.stdout)
            self.assertIn("sub/broken.aura:1:40:", got.stderr, got.stderr)
            self.assertNotIn("m2.aura:1:40", got.stderr, got.stderr)

    def test_nested_require_names_the_deepest_module(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "deep.aura").write_text(MOD)
            (work / "mid.aura").write_text('(require "deep" all:)\n')
            (work / "top.aura").write_text('(require "mid" all:)\n')
            got = run_aura(["--preset", "dev", "top.aura"], work)
            self.assertNotEqual(got.returncode, 0, got.stdout)
            self.assertIn("deep.aura:5:7:", got.stderr, got.stderr)
            self.assertNotIn("top.aura:5:7", got.stderr, got.stderr)


LEGACY = """; (if a b c d) in a comment stays
(define (f x)
  (if (> x 0) "pos" "neg" ; trailing comment
      (display "side")   #| block (if 1 2 3 4) |#
      "EXTRA"))
(define q '(if a b c d))
(define qq `(if a b c ,(if #f 1 2 3)))
(define s "(if 1 2 3 4)")
(define (g y) (if y (if #t 1 2 3) 4 5))
(display (f 1)) (display (f -1)) (display (g #f)) (display (g #t))
(display q) (display qq) (display s)
(newline)
"""

LEGACY_OUT = "possideEXTRA51(if a b c d)(if a b c 3)(if 1 2 3 4)"

MIGRATED = """; (if a b c d) in a comment stays
(define (f x)
  (if (> x 0) "pos" (begin "neg" ; trailing comment
      (display "side")   #| block (if 1 2 3 4) |#
      "EXTRA")))
(define q '(if a b c d))
(define qq `(if a b c ,(if #f 1 (begin 2 3))))
(define s "(if 1 2 3 4)")
(define (g y) (if y (if #t 1 (begin 2 3)) (begin 4 5)))
(display (f 1)) (display (f -1)) (display (g #f)) (display (g #t))
(display q) (display qq) (display s)
(newline)
"""


class TestIfMigration(unittest.TestCase):
    def test_default_is_still_a_parse_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "p.aura").write_text('(display (if #t "then" "else" "extra"))\n')
            got = run_aura(["--preset", "dev", "p.aura"], work)
            self.assertNotEqual(got.returncode, 0, got.stdout)
            self.assertIn("2 or 3 operands", got.stderr)
            self.assertIn("--migrate-if", got.stderr)

    def test_migrate_reports_and_rewrites(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "lib").mkdir()
            (work / "lib" / "a.aura").write_text(MOD)
            (work / "ok.aura").write_text("(display (if #t 1 2))\n")
            report = run_aura(["--migrate-if", "."], work)
            self.assertEqual(report.returncode, 1, report.stderr)
            self.assertIn("lib/a.aura:5:7: (if ...) has 4 operands", report.stdout)
            self.assertNotIn("ok.aura", report.stdout)
            self.assertEqual((work / "lib" / "a.aura").read_text(), MOD, "report must not write")
            wrote = run_aura(["--migrate-if", "--write", "."], work)
            self.assertEqual(wrote.returncode, 0, wrote.stderr)
            self.assertIn('(begin "neg"', (work / "lib" / "a.aura").read_text())
            again = run_aura(["--migrate-if", "."], work)
            self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
            self.assertEqual(again.stdout, "")
            (work / "main.aura").write_text('(require "lib/a" all:)\n(display (f -1))\n')
            ran = run_aura(["--preset", "dev", "main.aura"], work)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertTrue(ran.stdout.endswith("EXTRA"), ran.stdout)

    def test_migrate_keeps_data_comments_and_strings(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "t.aura").write_text(LEGACY)
            wrote = run_aura(["--migrate-if", "--write", "t.aura"], work)
            self.assertEqual(wrote.returncode, 0, wrote.stderr)
            self.assertEqual(wrote.stdout.count("(if ...) has"), 4, wrote.stdout)
            self.assertEqual((work / "t.aura").read_text(), MIGRATED)
            ran = run_aura(["--preset", "dev", "t.aura"], work)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertEqual(ran.stdout.strip(), LEGACY_OUT)
            # A file that would still not parse is reported and left alone.
            bad = "(display (if 1 2 3 4))\n(display (\n"
            (work / "bad.aura").write_text(bad)
            refused = run_aura(["--migrate-if", "--write", "bad.aura"], work)
            self.assertNotEqual(refused.returncode, 0)
            self.assertEqual((work / "bad.aura").read_text(), bad)

    def test_compat_fold_warns_and_matches_migration(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "t.aura").write_text(LEGACY)
            for strict in ("", "force-soa"):
                env = {"AURA_COMPAT_IF_FOLD": "1"}
                if strict:
                    env["AURA_PIPELINE_STRICT"] = strict
                got = run_aura(["--preset", "dev", "t.aura"], work, extra_env=env)
                self.assertEqual(got.returncode, 0, (strict, got.stderr))
                self.assertEqual(got.stdout.strip(), LEGACY_OUT, strict)
                self.assertIn("AURA_COMPAT_IF_FOLD=1, deprecated", got.stderr)


MACRO = """(defmacro (id x) x)
(defmacro (twice x) (list 'begin x x))
(defmacro (show x) (list 'quote x))
(define z 0)
(write (id (let ((a 5)) (+ a 1)))) (newline)
(write (id ((lambda (a) (+ a 1)) 5))) (newline)
(write (id (let* ((a 5) (b a)) (+ a b)))) (newline)
(write (id (let ((a 1)) (let ((a 2) (b 3)) (+ a b))))) (newline)
(write (id (let () 7))) (newline)
(write (id (let loop ((i 0)) (if (< i 3) (loop (+ i 1)) i)))) (newline)
(write (id (letrec ((ev? (lambda (n) (if (= n 0) #t (od? (- n 1)))))
                    (od? (lambda (n) (if (= n 0) #f (ev? (- n 1))))))
             (ev? 10)))) (newline)
(write (id ((lambda args (length args)) 1 2 3))) (newline)
(write (id ((lambda (a . r) (+ a (length r))) 1 2 3))) (newline)
(write (twice (let ((a 2)) (set! z (+ z a)) z))) (newline)
(id (set! z 40)) (write z) (newline)
(id (define (sq x) (* x x))) (write (sq 4)) (newline)
(write (show (let ((a 5)) (+ a 1)))) (newline)
(write (show (lambda (a . r) r))) (newline)
"""

MACRO_OUT = [
    "6",
    "6",
    "10",
    "5",
    "7",
    "3",
    "#t",
    "3",
    "3",
    "4",
    "40",
    "16",
    "(let ((a 5)) (+ a 1))",
    "(lambda (a . r) r)",
]


class TestMacroBindingArgs(unittest.TestCase):
    def test_binding_forms_as_macro_arguments(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "m.aura").write_text(MACRO)
            for strict in ("", "0", "force-soa"):
                for load in (False, True):
                    env = {"AURA_SANDBOX": "off"}
                    if strict:
                        env["AURA_PIPELINE_STRICT"] = strict
                    # Explicit ci preset replaces the ignored AURA_SANDBOX=off;
                    # it goes before --load, which ignores trailing options.
                    args = ["--quiet", "--preset", "ci"] + (["--load"] if load else []) + ["m.aura"]
                    got = run_aura(args, work, extra_env=env)
                    tag = f"strict={strict or 'default'} load={load}"
                    self.assertEqual(got.returncode, 0, (tag, got.stderr[-600:]))
                    self.assertEqual(got.stdout.strip().splitlines(), MACRO_OUT, tag)

    def test_restricted_refuses_instead_of_wrong_value(self) -> None:
        # The production default (Restricted) never grants MacroSelfEvo to a
        # user macro (#4912): the call is refused, it does not run a wrong
        # expansion.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "m.aura").write_text("(defmacro (id x) x)\n(write (id (let ((a 5)) (+ a 1))))\n")
            got = run_aura(["--preset", "prod", "m.aura"], work)
            self.assertNotEqual(got.returncode, 0, got.stdout)
            self.assertIn("macro-self-evo", got.stderr)
            self.assertNotEqual(got.stdout.strip(), "1")


if __name__ == "__main__":
    unittest.main()
