#!/usr/bin/env python3
"""Issue #5198: one contract per shared stdlib name, and a require-overwrite warning.

iota / sorted? / vector-map succeed in either require order. extract-code
stays the text extractor; llm:extract-code is the agent extractor. Requiring
two modules that still define find independently warns and still loads.
Requiring one module twice does not warn. A module that only re-requires
std/string does not count as the author of string-join.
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


def _run(source: str) -> subprocess.CompletedProcess[str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    env = dict(os.environ)
    env["AURA_PATH"] = str(ROOT / "lib")
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    try:
        return subprocess.run(
            [str(AURA_BIN), path],
            capture_output=True,
            text=True,
            env=env,
            timeout=wait_utils.scaled_timeout(90),
        )
    finally:
        os.unlink(path)


class TestExportContracts5198(unittest.TestCase):
    def test_iota_list_then_iter(self) -> None:
        p = _run(
            '(require "std/list" all:)\n'
            '(require "std/iter" all:)\n'
            "(display (iota 5 1)) (newline)\n"
            "(display (iota 5)) (newline)\n"
        )
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.splitlines(), ["(1 2 3 4 5)", "(0 1 2 3 4)"])
        self.assertNotIn("iota was already defined", p.stderr)

    def test_iota_iter_then_list(self) -> None:
        p = _run('(require "std/iter" all:)\n(require "std/list" all:)\n(display (iota 5 1)) (newline)\n')
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.strip(), "(1 2 3 4 5)")
        self.assertNotIn("iota was already defined", p.stderr)

    def test_sorted_both_orders(self) -> None:
        body = (
            "(display (sorted? (list 1 2 3))) (newline)\n"
            "(display (sorted? (list 1 2 3) <)) (newline)\n"
            "(display (sorted? (list 3 1) >)) (newline)\n"
            "(display (sorted? (list 3 1))) (newline)\n"
        )
        for first, second in (
            ("std/sort", "std/algorithm"),
            ("std/algorithm", "std/sort"),
        ):
            p = _run(f'(require "{first}" all:)\n(require "{second}" all:)\n' + body)
            self.assertEqual(p.returncode, 0, f"{first} then {second}: {p.stderr}")
            self.assertEqual(
                p.stdout.splitlines(),
                ["#t", "#t", "#t", "#f"],
                f"{first} then {second}: {p.stdout!r} {p.stderr!r}",
            )
            self.assertNotIn("sorted? was already defined", p.stderr)

    def test_vector_map_both_orders(self) -> None:
        # The issue repro: iter's old vector-map rejected the third argument.
        repro = (
            "(display (vector-map (lambda (x) x) (make-vector 2 0) (make-vector 3 1)))\n"
            "(newline)\n"
            "(display (vector-map + (vector 1 2) (vector 10 20 30))) (newline)\n"
        )
        for first, second in (
            ("std/list", "std/iter"),
            ("std/iter", "std/list"),
            ("std/vector", "std/iter"),
            ("std/iter", "std/vector"),
        ):
            p = _run(f'(require "{first}" all:)\n(require "{second}" all:)\n' + repro)
            self.assertEqual(p.returncode, 0, f"{first} then {second}: {p.stderr}")
            self.assertEqual(
                p.stdout.splitlines(),
                ["#(() ())", "#(11 22)"],
                f"{first} then {second}: {p.stdout!r} {p.stderr!r}",
            )
            self.assertNotIn("arity mismatch", p.stderr)
            self.assertNotIn("vector-map was already defined", p.stderr)

    def test_extract_code_both_orders(self) -> None:
        body = (
            '(display (extract-code "x")) (newline)\n'
            '(display (llm:extract-code "x")) (newline)\n'
            '(define fenced "{\\"error\\":false,\\"choices\\":[{\\"message\\":{\\"content\\":\\"(lambda (x) x)\\"}}]}")\n'
            "(display (llm:extract-code fenced)) (newline)\n"
        )
        for first, second in (("std/extract", "std/agent"), ("std/agent", "std/extract")):
            p = _run(f'(require "{first}" all:)\n(require "{second}" all:)\n' + body)
            self.assertEqual(p.returncode, 0, f"{first} then {second}: {p.stderr}")
            self.assertEqual(
                p.stdout.splitlines(),
                ["x", "x", "(lambda (x) x)"],
                f"{first} then {second}: {p.stdout!r} {p.stderr!r}",
            )
            self.assertNotIn("json-parse", p.stderr)
            self.assertNotIn("extract-code was already defined", p.stderr)

    def test_require_overwrite_warns_and_still_loads(self) -> None:
        p = _run(
            '(require "std/list" all:)\n'
            '(require "std/iter" all:)\n'
            "(display (find (lambda (x) (= x 2)) (list 1 2 3))) (newline)\n"
        )
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("2", p.stdout)
        self.assertIn(
            "find was already defined by std/list; std/iter's definition will overwrite it.",
            p.stderr,
        )
        self.assertIn("warning:", p.stderr)

    def test_nested_module_imports_do_not_warn_overwrite(self) -> None:
        # A module's own require of std/list then std/math must not surface
        # overwrite warnings for the user; only top-level requires warn.
        p = _run('(require "std/moead" all:)\n(display (moead:help)) (newline)\n')
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("std/moead", p.stdout)
        self.assertNotIn("sum was already defined", p.stderr)
        self.assertNotIn("product was already defined", p.stderr)

    def test_require_same_module_twice_does_not_warn(self) -> None:
        p = _run('(require "std/list" all:)\n(require "std/list" all:)\n(display (iota 5 1)) (newline)\n')
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.strip(), "(1 2 3 4 5)")
        self.assertNotIn("will overwrite", p.stderr)
        self.assertNotIn("warning:", p.stderr)

    def test_reexport_of_stdlib_does_not_warn(self) -> None:
        # Two require paths to std/string. lib/m does not define string-join.
        with tempfile.TemporaryDirectory() as tmp:
            lib = Path(tmp) / "lib"
            lib.mkdir()
            (lib / "m.aura").write_text('(require "std/string" all:)\n(define (wf-x) 1)\n')
            (lib / "m3.aura").write_text('(require "lib/m")\n(require "std/string" all:)\n(define (k) 1)\n')
            main = Path(tmp) / "main3.aura"
            main.write_text(
                '(require "lib/m3")\n(display (string-join (list "a" "b") ",")) (newline)\n(display (wf-x)) (newline)\n'
            )
            env = dict(os.environ)
            for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_PIPELINE_STRICT"):
                env.pop(key, None)
            env["AURA_PATH"] = os.pathsep.join((tmp, str(ROOT / "lib")))
            p = subprocess.run(
                [str(AURA_BIN), "--quiet", str(main)],
                capture_output=True,
                text=True,
                env=env,
                cwd=tmp,
                timeout=wait_utils.scaled_timeout(90),
            )
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stdout.splitlines(), ["a,b", "1"])
        self.assertNotIn("will overwrite", p.stderr)
        self.assertNotIn("lib/m", p.stderr)


if __name__ == "__main__":
    unittest.main()
