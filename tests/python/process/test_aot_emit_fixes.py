#!/usr/bin/env python3
"""Regressions for #5678, #5679, #5680, #6364, #6365, #6366 (AOT-C emit path)."""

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
    (5891, "test_prim_call_dispatch_is_by_index", "TestAotEmitFixes.test_prim_call_dispatch_is_by_index"),
    (5719, "test_aot_ffi_c_load_and_three_way_diff", "TestAotEmitFixes.test_aot_ffi_c_load_and_three_way_diff"),
    (
        5719,
        "test_aot_ffi_ungranted_refuses_like_interpreter",
        "TestAotEmitFixes.test_aot_ffi_ungranted_refuses_like_interpreter",
    ),
    (
        6361,
        "test_aot_deep_nested_if_let_tail_call_eliminated",
        "TestAotEmitFixes.test_aot_deep_nested_if_let_tail_call_eliminated",
    ),
    (
        6364,
        "test_aot_vector_set_pair_and_hash_survive_return",
        "TestAotEmitFixes.test_aot_vector_set_pair_and_hash_survive_return",
    ),
    (
        6365,
        "test_aot_reverse_repeated_317_element_lists",
        "TestAotEmitFixes.test_aot_reverse_repeated_317_element_lists",
    ),
    (
        6366,
        "test_aot_json_encode_parse_and_local_hashes_name",
        "TestAotEmitFixes.test_aot_json_encode_parse_and_local_hashes_name",
    ),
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
            timeout=wait_utils.scaled_timeout(180),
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
        timeout=wait_utils.scaled_timeout(180),
    )
    if compiled.returncode != 0:
        raise AssertionError(compiled.stderr[-1000:])
    return subprocess.run([str(work / out_name)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))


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

    def test_prim_call_dispatch_is_by_index(self) -> None:
        # Issue #5891: a prim value call used to re-scan the runtime name
        # table on every call, so a hot prim loop ran ~6x slower than the
        # JIT. The driver now dispatches by the compile-time prim index, and
        # abs has an inline fixnum case (saturating like the runtime).
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                "(define (sums i acc) (if (= i 0) acc (sums (- i 1) (+ acc (abs (- 0 i))))))\n"
                "(write (sums 200000 0)) (newline)\n"
            )
            (work / "prim.aura").write_text(src)
            emitted = run_aura(["--emit-c", "prim.aura", "prim.c"], cwd=work)
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-600:])
            c_text = (work / "prim.c").read_text()
            self.assertIn("aura_c_prim_apply_idx", c_text)
            self.assertIn("AURA_C_PT_ABS", c_text)
            self.assertNotIn(
                "aura_c_prim_name(aura_c_prim_at(",
                c_text,
                "a prim call must not re-scan the runtime name table",
            )
            interp = run_aura(["prim.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            aot = emit_and_run("prim.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)
            # The inline abs keeps the runtime's fixnum-minimum saturation.
            sat = "(write (abs -4611686018427387904)) (newline)\n"
            (work / "sat.aura").write_text(sat)
            sat_interp = run_aura(["sat.aura"], cwd=work)
            self.assertEqual(sat_interp.returncode, 0, sat_interp.stderr[-600:])
            sat_aot = emit_and_run("sat.aura", work, out_name="sat")
            self.assertEqual(sat_aot.returncode, 0, sat_aot.stderr[-1000:])
            self.assertEqual(sat_aot.stdout, sat_interp.stdout)

    def test_aot_ffi_c_load_and_three_way_diff(self) -> None:
        """Issue #5719: --emit-binary supports c-load/c-func/c-view/c-handle with three-way parity."""
        src = (
            '(require "std/ffi" all:)\n'
            '(define libc (c-load "libc.so.6"))\n'
            '(define c-abs (c-func libc "labs" "(Int) -> Int"))\n'
            '(define c-strlen (c-func libc "strlen" "(String) -> Int"))\n'
            '(define libm (c-load "libm.so.6"))\n'
            '(define c-fabs (c-func libm "fabs" "(Float) -> Float"))\n'
            "(display (c-abs -7)) (newline)\n"
            '(display (c-strlen "aura-ffi")) (newline)\n'
            "(display (c-fabs -3.5)) (newline)\n"
            "(define buf (c-alloc 32))\n"
            '(define vw (c-view buf 0 4 "i64"))\n'
            "(c-view-set! vw 0 11)\n"
            "(c-view-set! vw 3 42)\n"
            "(display (list (c-view? vw) (c-view-length vw) (c-view-ref vw 0) (c-view-ref vw 3))) (newline)\n"
            '(define h (c-handle buf #f "demo"))\n'
            "(define h-live1 (c-handle-live? h))\n"
            "(define h-tag (c-handle-tag h))\n"
            "(define h-close1 (c-close! h))\n"
            "(define h-live2 (c-handle-live? h))\n"
            "(define h-close2 (c-close! h))\n"
            "(display (list h-live1 h-tag h-close1 h-live2 h-close2)) (newline)\n"
            "(c-free buf)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "fl.aura").write_text(src)
            interp = run_aura(["--quiet", "--preset", "dev", "--grant", "ffi", "fl.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            ir = run_aura(["--ir", "--quiet", "--preset", "dev", "--grant", "ffi", "fl.aura"], cwd=work)
            self.assertEqual(ir.returncode, 0, ir.stderr[-800:])
            self.assertEqual(ir.stdout, interp.stdout)
            emitted = run_aura(
                ["--preset", "dev", "--grant", "ffi", "--emit-binary", "fl.aura", "flb"],
                cwd=work,
            )
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "flb")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, interp.stdout)
            self.assertTrue(aot.stdout.startswith("7\n8\n3.5\n"), aot.stdout)

    def test_aot_ffi_ungranted_refuses_like_interpreter(self) -> None:
        """Issue #5719: without --grant ffi, --emit-binary refuses like interpreter."""
        src = (
            '(require "std/ffi" all:)\n'
            '(define libc (c-load "libc.so.6"))\n'
            '(define c-abs (c-func libc "labs" "(Int) -> Int"))\n'
            "(display (c-abs -7)) (newline)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "fl.aura").write_text(src)
            interp = run_aura(["--quiet", "--preset", "dev", "fl.aura"], cwd=work)
            self.assertEqual(interp.returncode, 4, interp.stderr[-800:])
            self.assertIn("ffi not granted", interp.stderr)
            emitted = run_aura(["--quiet", "--preset", "dev", "--emit-binary", "fl.aura", "flb"], cwd=work)
            self.assertEqual(emitted.returncode, 4, emitted.stdout + emitted.stderr[-800:])
            self.assertIn("ffi not granted", emitted.stderr)
            self.assertFalse((work / "flb").exists())

    def test_aot_deep_nested_if_let_tail_call_eliminated(self) -> None:
        """Issue #6361: deeply nested if/let self-tail calls must still be eliminated in AOT."""
        src = (
            "(define (deep-loop n acc)\n"
            "  (if (<= n 0) acc\n"
            "      (let ((r (modulo n 8)))\n"
            "        (if (= r 0) (deep-loop (- n 1) (+ acc 1))\n"
            "            (if (= r 1) (let ((a (+ acc 2))) (deep-loop (- n 1) a))\n"
            "                (if (= r 2) (let ((b (+ acc 3))) (deep-loop (- n 1) b))\n"
            "                    (if (= r 3) (let ((c (+ acc 4))) (deep-loop (- n 1) c))\n"
            "                        (if (= r 4) (let ((d (+ acc 5))) (deep-loop (- n 1) d))\n"
            "                            (if (= r 5) (let ((e (+ acc 6))) (deep-loop (- n 1) e))\n"
            "                                (if (= r 6) (let ((f (+ acc 7))) (deep-loop (- n 1) f))\n"
            "                                    (begin (let ((g (+ acc 8)))\n"
            "                                             (deep-loop (- n 1) g)))))))))))))\n"
            "(display (deep-loop 50000 0)) (newline)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "deep_tco.aura").write_text(src)
            emitted_c = run_aura(["--emit-c", "deep_tco.aura"], cwd=work)
            self.assertEqual(emitted_c.returncode, 0, emitted_c.stderr[-800:])
            c_text = (work / "deep_tco.c").read_text()
            self.assertGreaterEqual(
                c_text.count("aura_c_arm_tail("),
                8,
                "all 8 nested tail calls in deep-loop must arm AOT tail-call dispatch",
            )
            interp = run_aura(["deep_tco.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            aot = emit_and_run("deep_tco.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)
            self.assertEqual(aot.stdout.strip(), "225000")


    def test_aot_vector_set_pair_and_hash_survive_return(self) -> None:
        """Issue #6364: vector-set! of a pair/hash inside a function must survive return."""
        pair_src = (
            "(define (mk)\n"
            "  (let ((v (make-vector 2 #f)))\n"
            "    (let ((lst (list 1 2)))\n"
            "      (vector-set! v 0 lst)\n"
            "      v)))\n"
            "(display (car (vector-ref (mk) 0))) (newline)\n"
        )
        hash_src = (
            "(define (mk) (let ((v (make-vector 2 #f))) (vector-set! v 0 (hash)) v))\n"
            "(define k (mk))\n"
            "(define t (vector-ref k 0))\n"
            "(display (hash? t)) (newline)\n"
            "(hash-set! t 2 #t)\n"
            "(display (hash-ref t 2 #f)) (newline)\n"
        )
        for name, src, expected in (
            ("pair.aura", pair_src, "1\n"),
            ("hash.aura", hash_src, "#t\n#t\n"),
        ):
            with self.subTest(name=name), tempfile.TemporaryDirectory() as td:
                work = Path(td)
                (work / name).write_text(src)
                # vector-set! / hash-set! need mutate; match the issue repro with --preset ci.
                interp = run_aura(["--preset", "ci", name], cwd=work)
                self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
                self.assertEqual(interp.stdout, expected)
                out = work / "out"
                emitted = run_aura(
                    ["--preset", "ci", "--emit-binary", name, str(out)],
                    cwd=work,
                )
                self.assertEqual(emitted.returncode, 0, emitted.stderr[-1000:])
                aot = subprocess.run(
                    [str(out)],
                    capture_output=True,
                    text=True,
                    timeout=wait_utils.scaled_timeout(60),
                )
                self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
                self.assertEqual(aot.stdout, expected)

    def test_aot_reverse_repeated_317_element_lists(self) -> None:
        """Issue #6365: reverse of a 317-element list must stay complete across GC stress."""
        src = (
            "(define (build i n acc)\n"
            "  (if (>= i n) acc (build (+ i 1) n (cons i acc))))\n"
            "(define r 0)\n"
            "(while (< r 12)\n"
            "  (let ((lst (build 0 317 '())))\n"
            "    (let ((rv (reverse lst)))\n"
            '      (display "r ") (display r) (display " len ") (display (length lst))\n'
            '      (display " rev ") (display (length rv)) (display " head ") (display (car rv))\n'
            "      (newline)))\n"
            "  (set! r (+ r 1)))\n"
        )
        expected = "".join(f"r {i} len 317 rev 317 head 0\n" for i in range(12))
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "rev.aura").write_text(src)
            interp = run_aura(["rev.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, expected)
            aot = emit_and_run("rev.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, expected)

    def test_aot_json_encode_parse_and_local_hashes_name(self) -> None:
        """Issue #6366: json-encode/json-parse emit natively; local `hashes` is not a prim refusal."""
        json_src = (
            '(display (json-encode (list 1 2))) (newline)\n'
            '(display (car (json-parse "[1,2]"))) (newline)\n'
        )
        hashes_src = (
            "(define (f)\n"
            "  (let ((hashes (list 1 2 3 4)))\n"
            "    (length hashes)))\n"
            "(display (f)) (newline)\n"
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "json.aura").write_text(json_src)
            interp = run_aura(["json.aura"], cwd=work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-600:])
            self.assertEqual(interp.stdout, "[1,2]\n1\n")
            aot = emit_and_run("json.aura", work)
            self.assertEqual(aot.returncode, 0, aot.stderr[-1000:])
            self.assertEqual(aot.stdout, interp.stdout)
            (work / "hashes.aura").write_text(hashes_src)
            emitted = run_aura(["--emit-c", "hashes.aura", "hashes.c"], cwd=work)
            self.assertEqual(emitted.returncode, 0, emitted.stderr[-800:])
            self.assertNotIn("cannot emit C: hashes", emitted.stderr)
            aot_h = emit_and_run("hashes.aura", work, out_name="hashes2")
            self.assertEqual(aot_h.returncode, 0, aot_h.stderr[-1000:])
            self.assertEqual(aot_h.stdout, "4\n")


if __name__ == "__main__":
    unittest.main()
