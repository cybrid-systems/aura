#!/usr/bin/env python3
"""Regressions for #5678, #5679, #5680 (AOT-C emit path)."""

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

PROCESS_THEME = "aot-emit-fixes"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 600
CASES = (
    (5678, "test_nested_relative_require", "TestAotEmitFixes.test_nested_relative_require"),
    (5678, "test_missing_module_refuses_emit", "TestAotEmitFixes.test_missing_module_refuses_emit"),
    (5680, "test_primitive_prefix_variable_names", "TestAotEmitFixes.test_primitive_prefix_variable_names"),
    (5681, "test_long_list_primitives", "TestAotEmitFixes.test_long_list_primitives"),
    (5683, "test_std_inline_is_pruned", "TestAotEmitFixes.test_std_inline_is_pruned"),
    (5690, "test_time_primitives", "TestAotEmitFixes.test_time_primitives"),
    (5689, "test_growing_object_tables", "TestAotEmitFixes.test_growing_object_tables"),
    (5679, "test_long_string_append", "TestAotEmitFixes.test_long_string_append"),
    (5679, "test_many_dynamic_strings", "TestAotEmitFixes.test_many_dynamic_strings"),
)


def run_aura(
    args: list[str],
    text: str = "",
    cwd: Path | None = None,
) -> subprocess.CompletedProcess[str]:
    env = os.environ.copy()
    for key in ("AURA_SANDBOX", "AURA_PRESET", "AURA_KEEP_GOING", "AURA_PIPELINE_STRICT"):
        env.pop(key, None)
    env["AURA_RUNTIME_DIR"] = str(ROOT)
    # The release launcher exports the module root; the AOT prelude needs it
    # to find std from a temporary project directory (#5670).
    env["AURA_PATH"] = str(ROOT / "lib")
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


def emit_and_run(src_name: str, work: Path, out_name: str = "out") -> subprocess.CompletedProcess[str]:
    emitted = run_aura(["--emit-c", src_name, out_name + ".c"], cwd=work)
    if emitted.returncode != 0:
        return emitted
    cc = shutil.which("cc") or shutil.which("gcc")
    if cc is None:
        raise unittest.SkipTest("no C compiler")
    runtime = sorted(str(p) for p in (ROOT / "lib" / "rt").glob("*.c"))
    compiled = subprocess.run(
        [
            cc,
            "-std=c17",
            "-I",
            str(ROOT / "lib" / "rt"),
            str(work / (out_name + ".c")),
            *runtime,
            "-lm",
            "-o",
            str(work / out_name),
        ],
        capture_output=True,
        text=True,
        timeout=180,
    )
    if compiled.returncode != 0:
        raise AssertionError(compiled.stderr[-1000:])
    return subprocess.run([str(work / out_name)], capture_output=True, text=True, timeout=60)


class TestAotEmitFixes(unittest.TestCase):
    def test_nested_relative_require(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "lib").mkdir()
            (work / "main.aura").write_text('(require "./lib/a" all:)\n(write (a-fn))\n(newline)\n')
            (work / "lib" / "a.aura").write_text('(require "./b" all:)\n(define (a-fn) (b-fn))\n')
            (work / "lib" / "b.aura").write_text("(define (b-fn) 42)\n")
            interp = run_aura(["main.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, "42\n")
            aot = emit_and_run("main.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, "42\n")
            self.assertNotIn("cannot open module", aot.stderr)

    def test_missing_module_refuses_emit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "bad.aura").write_text('(require "./nope")\n(write 1)\n')
            emitted = run_aura(["--emit-c", "bad.aura", "bad.c"], cwd=work)
            self.assertNotEqual(emitted.returncode, 0, emitted.stdout)
            self.assertIn("could not be inlined", emitted.stderr)
            self.assertFalse((work / "bad.c").exists(), "a refused emit must not leave a C file")

    def test_primitive_prefix_variable_names(self) -> None:
        names = (
            "hash-rows",
            "string-rows",
            "vector-rows",
            "char-rows",
            "bytes-total",
            "read-buffer",
            "workspace-name",
            "query-cache",
            "bus-count",
            "llm-model",
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name in names:
                (work / "p.aura").write_text(f"(define {name} 100)\n(write {name})\n(newline)\n")
                emitted = run_aura(["--emit-c", "p.aura", "p.c"], cwd=work)
                self.assertEqual(emitted.returncode, 0, (name, emitted.stderr[-600:]))
                self.assertNotIn("cannot emit", emitted.stderr, name)

    def test_long_list_primitives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                "(define (build n acc) (if (= n 0) acc (build (- n 1) (cons n acc))))\n"
                "(define xs (build 200 (list)))\n"
                "(write (length xs)) (newline)\n"
                "(write (length (reverse xs))) (newline)\n"
                "(write (length (map (lambda (x) x) xs))) (newline)\n"
                "(write (length (filter (lambda (x) #t) xs))) (newline)\n"
                "(write (length (take xs 100))) (newline)\n"
                "(write (length (append xs (list 1 2)))) (newline)\n"
                "(write (length (list-sort < xs))) (newline)\n"
            )
            (work / "lists.aura").write_text(src)
            interp = run_aura(["lists.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, "200\n200\n200\n200\n100\n202\n200\n")
            aot = emit_and_run("lists.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)

    def test_std_inline_is_pruned(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = '(require "std/list" all:)\n(write (sort < (list 3 1 2)))\n(newline)\n'
            (work / "small.aura").write_text(src)
            interp = run_aura(["small.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, "(1 2 3)\n")
            emitted = run_aura(["--emit-c", "small.aura", "small.c"], cwd=work)
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-1000:])
            size = (work / "small.c").stat().st_size
            # Before #5683 the whole std/list module was inlined: ~4.9 MB.
            self.assertLess(size, 400_000, f"emitted C is {size} bytes")
            aot = emit_and_run("small.aura", work, out_name="small2")
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)

    def test_time_primitives(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                "(write (if (> (current-time-ms) 0) 1 0)) (newline)\n"
                "(write (if (> (current-time) 0) 1 0)) (newline)\n"
                "(write (if (>= (monotonic-ms) 0) 1 0)) (newline)\n"
            )
            (work / "time.aura").write_text(src)
            interp = run_aura(["time.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, "1\n1\n1\n")
            aot = emit_and_run("time.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)

    def test_growing_object_tables(self) -> None:
        # Issue #5689: cells/closures/vectors used to cap at 4096/4096/256
        # with no reclaim, so a long-running image died with a bare
        # "runtime error" once a let/closure/vector loop crossed the cap.
        cell_src = (
            "(define (g x) (let ((y x)) (+ y 1)))\n"
            "(define (loop i acc) (if (= i 0) acc (loop (- i 1) (+ acc (g 1)))))\n"
            "(display (loop 20000 0)) (newline)\n"
        )
        closure_src = (
            "(define (mk x) (lambda (y) (+ x y)))\n"
            "(define (loop i acc) (if (= i 0) acc (loop (- i 1) (+ acc ((mk i) 1)))))\n"
            "(display (loop 20000 0)) (newline)\n"
        )
        vector_src = (
            "(define (loop i acc) (if (= i 0) acc (let ((v (make-vector 3 i))) "
            "(loop (- i 1) (+ acc (vector-ref v 0))))))\n"
            "(display (loop 10000 0)) (newline)\n"
        )
        for name, src in (
            ("cells.aura", cell_src),
            ("closures.aura", closure_src),
            ("vectors.aura", vector_src),
        ):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                work = Path(td)
                (work / name).write_text(src)
                interp = run_aura([name], cwd=work)
                self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
                aot = emit_and_run(name, work)
                self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
                self.assertEqual(aot.stdout, interp.stdout)

    def test_long_string_append(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                "(define (repeat-chars n ch)\n"
                '  (let loop ((i 0) (out ""))\n'
                "    (if (>= i n) out (loop (+ i 1) (string-append out ch)))))\n"
                '(write (string-length (repeat-chars 4096 "x")))\n'
                "(newline)\n"
            )
            (work / "big.aura").write_text(src)
            interp = run_aura(["big.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            aot = emit_and_run("big.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)
            self.assertEqual(aot.stdout.strip(), "4096")

    def test_many_dynamic_strings(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                "(define (make-strings n)\n"
                "  (let loop ((i 0) (acc '()))\n"
                "    (if (>= i n) (length acc)\n"
                '        (loop (+ i 1) (cons (string-append "s" (number->string i)) acc)))))\n'
                "(write (make-strings 200))\n"
                "(newline)\n"
            )
            (work / "many.aura").write_text(src)
            interp = run_aura(["many.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            aot = emit_and_run("many.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)
            self.assertEqual(aot.stdout.strip(), "200")
