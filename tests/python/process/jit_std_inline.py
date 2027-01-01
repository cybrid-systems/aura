#!/usr/bin/env python3
"""Regression for std source inlining on the --jit face (#5687).

run_cli_jit used to eval the std prelude into the evaluator, so every std
binding was an unresolved global to the JIT lowerer and #4607 sent the
whole program to the tree walker. The face now inlines the reachable std
defines (pruned, #5683), so std/list's sort compiles and runs natively;
programs that call a primitive the native frame cannot dispatch still run
the IR once (never a replay).

The inlined std prefix also must not leak its type warnings to the user.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

SORT_SRC = '(require "std/list" all:)\n(write (sort < (list 3 1 2))) (newline)\n'


def run_aura(
    args: list[str], timeout: float = 60, extra_env: dict[str, str] | None = None
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    if extra_env:
        env.update(extra_env)
    with tempfile.TemporaryDirectory() as tmp:
        return subprocess.run(
            [str(AURA_BIN), *args],
            cwd=tmp,
            env=env,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )


class TestJitStdInlining(unittest.TestCase):
    def test_std_sort_compiles_and_matches(self) -> None:
        interp = run_aura(["-e", SORT_SRC])
        jit = run_aura(["--jit", SORT_SRC])
        self.assertEqual(interp.returncode, 0, interp.stderr)
        self.assertEqual(interp.stdout, "(1 2 3)\n")
        self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
        self.assertEqual(jit.stdout, interp.stdout)
        # The prelude's own type diagnostics stay out of the user's stderr.
        self.assertNotIn("type warning", jit.stderr)

    def test_std_sort_is_native(self) -> None:
        jit = run_aura(["--jit", SORT_SRC], extra_env={"AURA_JIT_COMPILE_TRACE": "1"})
        self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
        self.assertIn("[jit] fn=sort", jit.stderr)

    def test_diamond_require_preserves_mutable_state(self) -> None:
        """Issue #6369: diamond require must inline shared module A once under --jit."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "a.aura").write_text(
                "(export a:tbl a:set! a:get)\n"
                "(define a:tbl (make-hash))\n"
                "(define (a:set! k v) (hash-set! a:tbl k v))\n"
                "(define (a:get k) (hash-ref a:tbl k #f))\n",
                encoding="utf-8",
            )
            (root / "b.aura").write_text(
                '(require "a" all:)\n(a:set! \'from-b 42)\n',
                encoding="utf-8",
            )
            (root / "c.aura").write_text(
                '(require "a" all:)\n(export c:ping)\n(define (c:ping) \'ok)\n',
                encoding="utf-8",
            )
            main_file = root / "main.aura"
            main_file.write_text(
                '(require "a" all:)\n'
                '(require "b" all:)\n'
                '(require "c" all:)\n'
                "(display (list 'val (a:get 'from-b))) (newline)\n",
                encoding="utf-8",
            )
            env = os.environ.copy()
            for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
                env.pop(key, None)
            env["AURA_RUNTIME_DIR"] = str(ROOT)

            interp = subprocess.run(
                [str(AURA_BIN), "--preset", "dev", str(main_file)],
                cwd=tmp,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            self.assertEqual(interp.returncode, 0, interp.stderr + interp.stdout)
            self.assertEqual(interp.stdout, "(val 42)\n")

            jit_env = env | {"AURA_JIT_COMPILE_TRACE": "1"}
            jit = subprocess.run(
                [str(AURA_BIN), "--jit", "--preset", "dev", str(main_file)],
                cwd=tmp,
                env=jit_env,
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
            self.assertEqual(jit.stdout, "(val 42)\n")
            self.assertEqual(jit.stderr.count("[jit] fn=a:set!"), 1, jit.stderr)
            self.assertEqual(jit.stderr.count("[jit] fn=a:get"), 1, jit.stderr)

    def test_diamond_require_relative_subdir_path(self) -> None:
        """Issue #6369: subdir requiring ../a shares visited key with main requiring a."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "sub").mkdir()
            (root / "a.aura").write_text(
                "(export a:tbl a:set! a:get)\n"
                "(define a:tbl (make-hash))\n"
                "(define (a:set! k v) (hash-set! a:tbl k v))\n"
                "(define (a:get k) (hash-ref a:tbl k #f))\n",
                encoding="utf-8",
            )
            (root / "sub" / "b.aura").write_text(
                '(require "../a" all:)\n(a:set! \'from-sub 99)\n',
                encoding="utf-8",
            )
            (root / "c.aura").write_text(
                '(require "a" all:)\n(export c:ping)\n(define (c:ping) \'ok)\n',
                encoding="utf-8",
            )
            main_file = root / "main.aura"
            main_file.write_text(
                '(require "a" all:)\n'
                '(require "sub/b" all:)\n'
                '(require "c" all:)\n'
                "(display (list 'val (a:get 'from-sub))) (newline)\n",
                encoding="utf-8",
            )
            env = os.environ.copy()
            for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
                env.pop(key, None)
            env["AURA_RUNTIME_DIR"] = str(ROOT)

            jit = subprocess.run(
                [str(AURA_BIN), "--jit", "--preset", "dev", str(main_file)],
                cwd=tmp,
                env=env,
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            self.assertEqual(jit.returncode, 0, jit.stderr + jit.stdout)
            self.assertEqual(jit.stdout, "(val 99)\n")


if __name__ == "__main__":
    unittest.main()
