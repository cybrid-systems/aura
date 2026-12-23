"""Process checks for the aura_ext C ABI.

The case table is the runner contract. Issue numbers stay in the rows,
so this banner names no issue.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
import zlib
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "aura ext"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 240
CASES = (
    (
        5699,
        "adler32 agrees in the interpreter, jit, and AOT-C",
        "AuraExt.test_three_modes_agree",
    ),
    (
        5699,
        "jit call does not replay the program",
        "AuraExt.test_jit_does_not_replay",
    ),
    (
        5699,
        "abi, init, and duplicate failures are queryable",
        "AuraExt.test_load_errors_are_queryable",
    ),
    (
        5699,
        "c-func is visible on the shared table",
        "AuraExt.test_cfunc_is_on_the_shared_table",
    ),
    (
        5699,
        "interpreter id call is not slower than c-func",
        "AuraExt.test_call_overhead_versus_cfunc",
    ),
    (
        5699,
        "blocking sleep_ms waits on the caller",
        "AuraExt.test_sleep_ms_blocks_caller",
    ),
    (
        5699,
        "ungranted ffi refuses ext:load",
        "AuraExt.test_ungranted_refuses",
    ),
    (
        5903,
        "ext:func propagates an error argument and does not call C",
        "AuraExt.test_error_argument_propagates",
    ),
    (
        5994,
        "multiple String args keep independent buffers in interp/ir/jit",
        "AuraExt.test_multiple_string_args",
    ),
    (
        5995,
        "make_string honors length for embedded NUL / non-NUL-terminated bytes",
        "AuraExt.test_make_string_honors_len",
    ),
    (
        6184,
        "concurrent first ext load/function bind from fibers never calls a half-bound value",
        "AuraExt.test_concurrent_first_ext_load_fibers",
    ),
)

HELLO_ADLER = zlib.adler32(b"hello") & 0xFFFFFFFF


def _run(args: list[str], cwd: Path, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    merged = os.environ.copy()
    merged.pop("AURA_PKG_INDEX", None)
    if env:
        merged.update(env)
    return subprocess.run(
        [str(AURA_BIN), *args],
        cwd=cwd,
        env=merged,
        capture_output=True,
        text=True,
        timeout=wait_utils.scaled_timeout(120),
    )


def _cc(src: Path, dest: Path) -> None:
    cmd = [
        "gcc",
        "-shared",
        "-fPIC",
        "-O2",
        "-I",
        str(ROOT / "include"),
        str(src),
        "-o",
        str(dest),
    ]
    built = subprocess.run(cmd, capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))
    if built.returncode != 0:
        raise AssertionError(built.stderr)


def _write(path: Path, text: str) -> None:
    path.write_text(textwrap.dedent(text).lstrip("\n"))


class AuraExt(unittest.TestCase):
    def test_three_modes_agree(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            so = work / "demo.so"
            _cc(ROOT / "examples" / "aura-ext" / "demo.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                f'(define img (ext:load "{so}" "demo"))\n'
                '(define adler (ext:func img "adler32"))\n'
                '(define ident (ext:func img "id"))\n'
                '(display (adler "hello")) (newline)\n'
                "(display (ident 7)) (newline)\n"
                '(display (if (ext:registered? "demo:adler32") 1 0)) (newline)\n'
            )
            (work / "demo.aura").write_text(src)
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            interp = _run([*base, "demo.aura"], work)
            self.assertEqual(interp.returncode, 0, interp.stderr[-800:])
            jit = _run([*base, "--jit", "demo.aura"], work)
            self.assertEqual(jit.returncode, 0, jit.stderr[-800:])
            self.assertEqual(jit.stdout, interp.stdout)
            emitted = _run([*base, "--emit-binary", "demo.aura", "demob"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "demob")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, interp.stdout)
            self.assertEqual(interp.stdout, f"{HELLO_ADLER}\n7\n1\n")

    def test_jit_does_not_replay(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            so = work / "demo.so"
            _cc(ROOT / "examples" / "aura-ext" / "demo.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                f'(define img (ext:load "{so}" "demo"))\n'
                '(define ident (ext:func img "id"))\n'
                '(display "once") (newline)\n'
                "(define result (let loop ((i 0))\n"
                "  (if (>= i 1000) i (loop (ident (+ i 1))))))\n"
                "(display result) (newline)\n"
            )
            (work / "loop.aura").write_text(src)
            proc = _run(
                ["--quiet", "--preset", "dev", "--grant", "ffi", "--jit", "loop.aura"],
                work,
                env={"AURA_JIT_COMPILE_TRACE": "1"},
            )
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, "once\n1000\n")
            self.assertNotIn("refused primitive value", proc.stderr)

    def test_load_errors_are_queryable(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            _write(
                work / "bad_abi.c",
                """
                #include "aura_ext.h"
                const uint32_t aura_ext_abi = 99;
                const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
                int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
                    (void)host; (void)reg; return 0;
                }
                """,
            )
            _write(
                work / "no_init.c",
                """
                #include "aura_ext.h"
                const uint32_t aura_ext_abi = AURA_EXT_ABI;
                const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
                int aura_ext_ready(void) { return 1; }
                """,
            )
            _write(
                work / "dup.c",
                """
                #include "aura_ext.h"
                const uint32_t aura_ext_abi = AURA_EXT_ABI;
                const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;
                static aura_v same(const aura_v* args, size_t nargs) {
                    (void)args; (void)nargs; return 0;
                }
                int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
                    aura_prim_desc desc;
                    (void)host;
                    desc.name = "same";
                    desc.sig = "() -> Int";
                    desc.effects = 0;
                    desc.flags = 0;
                    desc.fn = same;
                    reg(&desc);
                    reg(&desc);
                    return 0;
                }
                """,
            )
            _cc(work / "bad_abi.c", work / "bad_abi.so")
            _cc(work / "no_init.c", work / "no_init.so")
            _cc(work / "dup.c", work / "dup.so")
            src = (
                '(require "std/ffi" all:)\n'
                f'(display (if (error? (ext:load "{work / "bad_abi.so"}" "demo")) 1 0)) (newline)\n'
                f'(display (if (error? (ext:load "{work / "no_init.so"}" "demo")) 1 0)) (newline)\n'
                f'(display (if (error? (ext:load "{work / "dup.so"}" "demo")) 1 0)) (newline)\n'
            )
            (work / "err.aura").write_text(src)
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "err.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            self.assertEqual(proc.stdout, "1\n1\n1\n")
            self.assertIn("error: abi 99 does not match 1", proc.stderr)
            self.assertIn("error: missing aura_ext_init", proc.stderr)
            self.assertIn('error: duplicate primitive "demo:same"', proc.stderr)
            self.assertNotIn("Segmentation", proc.stderr)

    def test_cfunc_is_on_the_shared_table(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src = (
                '(require "std/ffi" all:)\n'
                '(define libc (c-load "libc.so.6"))\n'
                '(define once (c-func libc "labs" "(Int) -> Int"))\n'
                '(define twice (c-func libc "labs" "(Int) -> Int"))\n'
                '(display (if (ext:registered? "c:labs") 1 0)) (newline)\n'
                "(display (twice -4)) (newline)\n"
            )
            (work / "cfn.aura").write_text(src)
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "cfn.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-600:])
            self.assertEqual(proc.stdout, "1\n4\n")

    def test_call_overhead_versus_cfunc(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            so = work / "demo.so"
            _cc(ROOT / "examples" / "aura-ext" / "demo.c", so)
            _write(
                work / "plain.c",
                """
                long plain_id(long value) { return value; }
                """,
            )
            _cc(work / "plain.c", work / "plain.so")
            count = 100000
            rounds = 3
            # Time both calls in the same round, alternating, and keep the
            # fastest round for each: the process runner runs files in
            # parallel, so a single wall-clock sample can catch a scheduler
            # spike or the loop's first-round tier-up and blame the ext call
            # for it.
            src = (
                '(require "std/ffi" all:)\n'
                f'(define img (ext:load "{so}" "demo"))\n'
                '(define eid (ext:func img "id"))\n'
                f'(define clib (c-load "{work / "plain.so"}"))\n'
                '(define cid (c-func clib "plain_id" "(Int) -> Int"))\n'
                "(define (bench fn n)\n"
                "  (let ((t0 (current-time-ms)))\n"
                "    (let loop ((i 0) (acc 0))\n"
                "      (if (>= i n) acc (loop (+ i 1) (fn acc))))\n"
                "    (- (current-time-ms) t0)))\n"
                f"(define (rounds eid cid n k)\n"
                "  (let loop ((i 0) (best-e 1000000000) (best-c 1000000000))\n"
                "    (if (>= i k) (list best-e best-c)\n"
                "        (let ((a (bench eid n)) (b (bench cid n)))\n"
                "          (loop (+ i 1)\n"
                "                (if (< a best-e) a best-e)\n"
                "                (if (< b best-c) b best-c))))))\n"
                f"(define r (rounds eid cid {count} {rounds}))\n"
                "(display (car r)) (newline)\n"
                "(display (car (cdr r))) (newline)\n"
                "(display (eid 3)) (newline)\n"
            )
            (work / "bench.aura").write_text(src)
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "bench.aura"], work)
            self.assertEqual(proc.returncode, 0, proc.stderr[-800:])
            lines = [line for line in proc.stdout.splitlines() if line]
            self.assertEqual(len(lines), 3, proc.stdout)
            ext_ms = int(lines[0])
            c_ms = int(lines[1])
            self.assertEqual(lines[2], "3")
            ext_us = (ext_ms * 1000.0) / count
            c_us = (c_ms * 1000.0) / count
            print(f"ext_us={ext_us:.4f} cfunc_us={c_us:.4f} ext_ms={ext_ms} c_ms={c_ms}")
            # Same interpreter loop. Allow a little timer noise.
            self.assertLessEqual(ext_ms, max(c_ms * 1.35, c_ms + 30), proc.stdout)

    def test_sleep_ms_blocks_caller(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            so = work / "demo.so"
            _cc(ROOT / "examples" / "aura-ext" / "demo.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                f'(define img (ext:load "{so}" "demo"))\n'
                '(define sleeper (ext:func img "sleep_ms"))\n'
                "(display (sleeper 40)) (newline)\n"
            )
            (work / "sleep.aura").write_text(src)
            started = time.perf_counter()
            proc = _run(["--quiet", "--preset", "dev", "--grant", "ffi", "sleep.aura"], work)
            elapsed = time.perf_counter() - started
            self.assertEqual(proc.returncode, 0, proc.stderr[-400:])
            self.assertEqual(proc.stdout.strip(), "0")
            self.assertGreaterEqual(elapsed, 0.03)

    def test_error_argument_propagates(self) -> None:
        # Issue #5903: an Error in argument position is the result. The C
        # function is not entered (its own message must not replace the
        # cause), later arguments are not evaluated, and a zero-arity call
        # given an error does not report an arity mismatch. Interpreter,
        # --ir, --jit, and --emit-binary agree. need is PURE so the
        # matching-arity case can take the inline path; the others are not.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            _write(
                work / "probe.c",
                """
                #include "aura_ext.h"

                #include <stdatomic.h>

                const uint32_t aura_ext_abi = AURA_EXT_ABI;
                const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

                static const aura_host_api* g_host;
                static atomic_int g_hits;

                static aura_v live(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    atomic_fetch_add(&g_hits, 1);
                    return g_host->make_error("native-live");
                }

                static aura_v need(const aura_v* args, size_t nargs) {
                    const char* data = 0;
                    size_t len = 0;
                    atomic_fetch_add(&g_hits, 1);
                    if (nargs != 1 || g_host->string_data(args[0], &data, &len) != 0 || data == 0)
                        return g_host->make_error("native-need");
                    return g_host->make_int((int64_t)len);
                }

                static aura_v two(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    atomic_fetch_add(&g_hits, 1);
                    return g_host->make_error("native-two");
                }

                static aura_v block_need(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    atomic_fetch_add(&g_hits, 1);
                    return g_host->make_error("native-block");
                }

                static aura_v hits_fn(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    return g_host->make_int((int64_t)atomic_load(&g_hits));
                }

                static aura_v reset_fn(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    atomic_store(&g_hits, 0);
                    return g_host->make_int(0);
                }

                int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
                    aura_prim_desc row;
                    g_host = host;
                    row.effects = 0;
                    row.flags = AURA_EXT_PURE;
                    row.name = "need";
                    row.sig = "(String) -> Int";
                    row.fn = need;
                    reg(&row);
                    row.flags = 0;
                    row.name = "live";
                    row.sig = "() -> Int";
                    row.fn = live;
                    reg(&row);
                    row.name = "two";
                    row.sig = "(String String) -> Int";
                    row.fn = two;
                    reg(&row);
                    row.flags = AURA_EXT_BLOCKING;
                    row.name = "block_need";
                    row.sig = "(String) -> Int";
                    row.fn = block_need;
                    reg(&row);
                    row.flags = 0;
                    row.name = "hits";
                    row.sig = "() -> Int";
                    row.fn = hits_fn;
                    reg(&row);
                    row.name = "reset";
                    row.sig = "() -> Int";
                    row.fn = reset_fn;
                    reg(&row);
                    return 0;
                }
                """,
            )
            so = work / "probe.so"
            _cc(work / "probe.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                f'(define img (ext:load "{so}" "probe"))\n'
                '(define live (ext:func img "live"))\n'
                '(define need (ext:func img "need"))\n'
                '(define two (ext:func img "two"))\n'
                '(define block-need (ext:func img "block_need"))\n'
                '(define hits (ext:func img "hits"))\n'
                '(define reset (ext:func img "reset"))\n'
                '(define (bad) (error "inner-msg"))\n'
                '(define (second) (display "SECOND") (newline) (error "second-msg"))\n'
                "(define (outer) (need (bad)))\n"
                "(reset)\n"
                "(display (try (need (bad)) (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(reset)\n"
                '(display (try (two "ok" (bad) (begin (display "TICK") (newline) "z"))\n'
                "              (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(reset)\n"
                "(display (try (live (bad)) (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(reset)\n"
                "(display (try (block-need (bad)) (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(reset)\n"
                "(display (try (two (bad) (second)) (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(reset)\n"
                '(display (need "hi")) (newline)\n'
                "(display (hits)) (newline)\n"
                "(reset)\n"
                "(display (try (outer) (catch (e) e))) (newline)\n"
                "(display (hits)) (newline)\n"
                "(display (try (string-length (bad)) (catch (e) e))) (newline)\n"
            )
            (work / "probe.aura").write_text(src)
            expected = (
                "inner-msg\n0\ninner-msg\n0\ninner-msg\n0\ninner-msg\n0\ninner-msg\n0\n2\n1\ninner-msg\n0\ninner-msg\n"
            )
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            for face, extra in (
                ("interp", []),
                ("ir", ["--ir"]),
                ("jit", ["--jit"]),
            ):
                proc = _run([*base, *extra, "probe.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{face}\n{proc.stderr[-800:]}")
                self.assertEqual(proc.stdout, expected, f"{face}\n{proc.stdout!r}")
                self.assertNotIn("TICK", proc.stdout)
                self.assertNotIn("SECOND", proc.stdout)
                self.assertNotIn("native-", proc.stdout)
                self.assertNotIn("arity mismatch", proc.stdout + proc.stderr)
            emitted = _run([*base, "--emit-binary", "probe.aura", "probebin"], work)
            self.assertEqual(emitted.returncode, 0, emitted.stdout + emitted.stderr[-800:])
            aot = subprocess.run(
                [str(work / "probebin")], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
            )
            self.assertEqual(aot.returncode, 0, aot.stdout + aot.stderr[-800:])
            self.assertEqual(aot.stdout, expected, aot.stdout)
            self.assertNotIn("TICK", aot.stdout)
            self.assertNotIn("SECOND", aot.stdout)
            self.assertNotIn("native-", aot.stdout)
            self.assertNotIn("arity mismatch", aot.stdout + aot.stderr)

    def test_multiple_string_args(self) -> None:
        # Issue #5994: JIT FFI fast-path String arguments must not share one
        # TLS buffer; 2/3/4-String C calls must read each argument intact in
        # the interpreter, --ir, and --jit.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            _write(
                work / "sargs.c",
                """
                #include <stddef.h>
                #include <string.h>

                static long sgn(int v) { return v < 0 ? -1 : (v > 0 ? 1 : 0); }

                long lens2(const char* a, const char* b) {
                    return (long)strlen(a) * 100 + (long)strlen(b);
                }
                long cmp3(const char* a, const char* b, const char* c) {
                    return sgn(strcmp(a, b)) * 1000 + sgn(strcmp(b, c));
                }
                long mix4(const char* a, const char* b, const char* c, const char* d) {
                    return (long)strlen(a) * 1000000 + (long)strlen(b) * 10000 +
                           (long)strlen(c) * 100 + (long)strlen(d) +
                           (long)(strcmp(a, d) == 0 ? 9 : 0);
                }
                """,
            )
            so = work / "sargs.so"
            _cc(work / "sargs.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                '(define libc (c-load "libc.so.6"))\n'
                '(define c-strcmp (c-func libc "strcmp" "(String String) -> Int"))\n'
                f'(define lib (c-load "{so}"))\n'
                '(define lens2 (c-func lib "lens2" "(String String) -> Int"))\n'
                '(define cmp3 (c-func lib "cmp3" "(String String String) -> Int"))\n'
                '(define mix4 (c-func lib "mix4" "(String String String String) -> Int"))\n'
                "(define (wrap2 a b)\n"
                "  (let ((r (modulo (c-strcmp a b) 4294967296)))\n"
                "    (if (> r 2147483647) (- r 4294967296) r)))\n"
                "(define (sgn x) (if (< x 0) -1 (if (> x 0) 1 0)))\n"
                '(display (list (sgn (wrap2 "a" "b")) (sgn (wrap2 "b" "a"))\n'
                '               (sgn (wrap2 "a" "aa")) (sgn (wrap2 "aa" "a")))) (newline)\n'
                '(display (lens2 "a" "bbb")) (newline)\n'
                '(display (cmp3 "alpha" "alpha" "beta")) (newline)\n'
                '(display (cmp3 "beta" "alpha" "alpha")) (newline)\n'
                '(display (mix4 "a" "bb" "ccc" "a")) (newline)\n'
                '(display (mix4 "x" "yy" "zzz" "wwww")) (newline)\n'
            )
            (work / "sargs.aura").write_text(src)
            expected = "(-1 1 -1 1)\n103\n-1\n1000\n1020310\n1020304\n"
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            outputs: dict[str, str] = {}
            for face, extra in (
                ("interp", []),
                ("ir", ["--ir"]),
                ("jit", ["--jit"]),
            ):
                proc = _run([*base, *extra, "sargs.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{face}\n{proc.stderr[-800:]}")
                outputs[face] = proc.stdout
            self.assertEqual(outputs["interp"], expected)
            self.assertEqual(outputs["ir"], outputs["interp"])
            self.assertEqual(outputs["jit"], outputs["interp"])

    def test_make_string_honors_len(self) -> None:
        # Issue #5995: host->make_string(buf, len) must copy exactly len bytes
        # in the JIT string pool too (embedded NUL and non-NUL-terminated
        # buffers), matching the interpreter and --ir byte views.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            _write(
                work / "zerolen.c",
                """
                #include "aura_ext.h"

                const uint32_t aura_ext_abi = AURA_EXT_ABI;
                const uint32_t aura_ext_value_abi = AURA_VALUE_ABI;

                static const aura_host_api* g_host;

                static aura_v zlen(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    static const char buf[4] = {'a', 0, 'b', 0};
                    return g_host->make_string(buf, 3);
                }

                static aura_v raw8(const aura_v* args, size_t nargs) {
                    (void)args;
                    (void)nargs;
                    static const char pad[64] = {
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                        'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',
                    };
                    return g_host->make_string(pad, 8);
                }

                int aura_ext_init(const aura_host_api* host, void (*reg)(const aura_prim_desc*)) {
                    aura_prim_desc row;
                    g_host = host;
                    row.effects = 0;
                    row.flags = AURA_EXT_PURE;
                    row.name = "zlen";
                    row.sig = "() -> String";
                    row.fn = zlen;
                    reg(&row);
                    row.name = "raw8";
                    row.fn = raw8;
                    reg(&row);
                    return 0;
                }
                """,
            )
            so = work / "zerolen.so"
            _cc(work / "zerolen.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                '(require "std/bytes" all:)\n'
                f'(define img (ext:load "{so}" "zerolen"))\n'
                '(define zlen (ext:func img "zlen"))\n'
                '(define raw8 (ext:func img "raw8"))\n'
                "(define (show-bytes s)\n"
                "  (let* ((b (string->bytes s)) (n (bytes-length b)))\n"
                '    (display n) (display ":")\n'
                "    (let loop ((i 0))\n"
                "      (if (>= i n) #f\n"
                '          (begin (if (> i 0) (display ","))\n'
                "                 (display (bytes-ref b i)) (loop (+ i 1)))))\n"
                "    (newline)))\n"
                "(define s3 (zlen))\n"
                "(display (string-length s3)) (newline)\n"
                "(show-bytes s3)\n"
                "(define s8 (raw8))\n"
                "(display (string-length s8)) (newline)\n"
                "(show-bytes s8)\n"
            )
            (work / "zerolen.aura").write_text(src)
            expected = "3\n3:97,0,98\n8\n8:113,119,101,114,116,121,117,105\n"
            base = ["--quiet", "--preset", "dev", "--grant", "ffi"]
            for face, extra in (
                ("interp", []),
                ("ir", ["--ir"]),
                ("jit", ["--jit"]),
            ):
                proc = _run([*base, *extra, "zerolen.aura"], work)
                self.assertEqual(proc.returncode, 0, f"{face}\n{proc.stderr[-800:]}")
                self.assertEqual(proc.stdout, expected, f"{face}\n{proc.stdout!r}")

    def test_concurrent_first_ext_load_fibers(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            so = work / "demo.so"
            _cc(ROOT / "examples" / "aura-ext" / "demo.c", so)
            src = (
                '(require "std/ffi" all:)\n'
                "(define (work k)\n"
                '  (let* ((img (ext:load "' + str(so) + '" "demo"))\n'
                '         (adler (ext:func img "adler32"))\n'
                '         (ident (ext:func img "id")))\n'
                f'    (if (and (= (adler "hello") {HELLO_ADLER}) (= (ident k) k)) 1 0)))\n'
                "(define fs (map (lambda (k) (fiber:spawn (lambda () (work k)))) (iota 40 1)))\n"
                "(define total (apply + (map fiber:join fs)))\n"
                "(display total) (newline)\n"
            )
            (work / "concurrent_ext.aura").write_text(src)
            args = ["--quiet", "--preset", "dev", "--grant", "ffi", "concurrent_ext.aura"]
            env = {"AURA_SANDBOX": "off", "AURA_PIPELINE_STRICT": "0"}
            for run in range(5):
                with self.subTest(run=run):
                    proc = _run(args, work, env=env)
                    self.assertEqual(proc.returncode, 0, proc.stderr[-1200:])
                    lines = proc.stdout.strip().splitlines()
                    self.assertEqual(lines[-1] if lines else "", "40", proc.stdout[-400:])

    def test_ungranted_refuses(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "no.aura").write_text('(require "std/ffi" all:)\n(display (ext:load "x" "demo"))\n')
            proc = _run(["--quiet", "--preset", "dev", "no.aura"], work)
            self.assertEqual(proc.returncode, 4, proc.stderr[-400:])
            self.assertIn("ffi not granted", proc.stderr)


if __name__ == "__main__":
    unittest.main()
