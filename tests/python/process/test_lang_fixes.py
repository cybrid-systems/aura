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

import wait_utils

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
    (
        5718,
        "test_jit_grants_and_denies_match_interpreter",
        "TestLangFixes.test_jit_grants_and_denies_match_interpreter",
    ),
    (
        5723,
        "test_hot_native_prims_four_mode_and_ref_parity",
        "TestLangFixes.test_hot_native_prims_four_mode_and_ref_parity",
    ),
    (
        5723,
        "test_hot_native_prims_perf_and_fiber_sharing",
        "TestLangFixes.test_hot_native_prims_perf_and_fiber_sharing",
    ),
    (
        5996,
        "test_remainder_guards_face_parity",
        "TestLangFixes.test_remainder_guards_face_parity",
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


def with_ci_preset(args: list[str]) -> list[str]:
    # Explicit ci preset replaces the ignored AURA_SANDBOX=off. --emit-binary
    # is dispatched only as argv[1], so the preset follows it.
    if "--preset" in args:
        return args
    if args and args[0] == "--emit-binary":
        return [args[0], "--quiet", "--preset", "ci", *args[1:]]
    return ["--quiet", "--preset", "ci", *args]


def run_aura(
    args: list[str],
    text: str = "",
    cwd: Path | None = None,
    extra_env: dict[str, str] | None = None,
    apply_preset: bool = True,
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
            [str(AURA_BIN), *(with_ci_preset(args) if apply_preset else args)],
            input=text,
            cwd=work,
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(180),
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
        timeout=wait_utils.scaled_timeout(180),
    )
    if compiled.returncode != 0:
        raise AssertionError(compiled.stderr[-800:])
    return subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60))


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

    def test_jit_grants_and_denies_match_interpreter(self) -> None:
        """Issue #5718: --jit honours --preset / --grant / --deny identically to interpreter."""
        cases = [
            (
                "ffi",
                "ffi",
                '(require "std/ffi" all:)\n'
                '(define libc (c-load "libc.so.6"))\n'
                '(define c-abs (c-func libc "labs" "(Int) -> Int"))\n'
                "(display (c-abs -7)) (newline)\n",
                "7\n",
                "ffi not granted",
            ),
            (
                "exec",
                "exec",
                '(require "std/process" all:)\n(display (sh-ok? "true")) (newline)\n',
                "#t\n",
                "exec not granted",
            ),
            (
                "network",
                "network",
                '(require "std/socket" all:)\n'
                '(define l (tcp-listen 0 "127.0.0.1"))\n'
                "(define p (tcp-local-port l))\n"
                "(tcp-close l)\n"
                "(display (> p 0)) (newline)\n",
                "#t\n",
                "network not granted",
            ),
            (
                "io-write",
                "write",
                '(write-file "out.txt" "ok")\n(display "wrote") (newline)\n',
                "wrote\n",
                "write not granted",
            ),
        ]
        for label, grant_tok, src, expected_out, deny_needle in cases:
            with self.subTest(capability=label), tempfile.TemporaryDirectory() as td:
                work = Path(td)
                prog = work / f"{label}.aura"
                prog.write_text(src)

                # Denied without grant in both interpreter and --jit.
                for face, args in (
                    ("interp-deny", ["--quiet", prog.name]),
                    ("jit-deny", ["--jit", "--quiet", prog.name]),
                    ("jit-trail-deny", ["--quiet", "--jit", prog.name]),
                ):
                    got = run_aura(args, cwd=work, apply_preset=False)
                    self.assertEqual(got.returncode, 4, (label, face, got.stdout, got.stderr[-800:]))
                    self.assertIn(deny_needle, got.stderr, (label, face, got.stderr[-800:]))

                # Granted with --grant <tok> in interpreter, leading --jit, and trailing --jit.
                for face, args in (
                    ("interp-grant", ["--quiet", "--preset", "dev", "--grant", grant_tok, prog.name]),
                    ("jit-grant", ["--jit", "--quiet", "--preset", "dev", "--grant", grant_tok, prog.name]),
                    ("jit-trail-grant", ["--quiet", "--preset", "dev", "--grant", grant_tok, "--jit", prog.name]),
                ):
                    out_file = work / "out.txt"
                    if out_file.exists():
                        out_file.unlink()
                    got = run_aura(args, cwd=work)
                    self.assertEqual(got.returncode, 0, (label, face, got.stdout, got.stderr[-800:]))
                    self.assertEqual(got.stdout, expected_out, (label, face, got.stdout, got.stderr[-800:]))

        # --preset prod accepts --grant ffi under --jit, matching interpreter.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "p.aura").write_text("(display 1)\n")
            got = run_aura(["--jit", "--preset", "prod", "--grant", "ffi", "p.aura"], cwd=work)
            self.assertEqual(got.returncode, 0, (got.stdout, got.stderr[-800:]))
            self.assertEqual(got.stdout.strip(), "1")
            mixed = run_aura(["--jit", "--preset", "prod", "--grant", "ffi,write", "p.aura"], cwd=work)
            self.assertNotEqual(mixed.returncode, 0)
            self.assertIn("takes no --grant", mixed.stderr)
            # The emit faces share the same prod grant parser (#5904).
            emit = run_aura(["--emit-c", "--preset", "prod", "--grant", "ffi", "p.aura", "p.c"], cwd=work)
            self.assertEqual(emit.returncode, 0, (emit.stdout, emit.stderr[-800:]))
            self.assertTrue((work / "p.c").exists())
            emit_mixed = run_aura(
                ["--emit-c", "--preset", "prod", "--grant", "ffi,write", "p.aura", "p.c"],
                cwd=work,
            )
            self.assertNotEqual(emit_mixed.returncode, 0)
            self.assertIn("takes no --grant", emit_mixed.stderr)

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

    def test_hot_native_prims_four_mode_and_ref_parity(self) -> None:
        """Issue #5723: Aho-Corasick & f32/f64 batch top-k match reference and all 4 faces."""
        src = r"""
(require "std/text")
(require "std/vector-math")

(define pats (list "he" "she" "his" "hers" "告警" "严重告警" "告警" "系统"))
(define txt "ushers 触发严重告警: 系统告警!")
(define h1 (ac:build pats))
(define m-nat (ac:find-all h1 txt))
(define m-ref (ac:find-all-ref pats txt))
(display (list "AC_EQ" (equal? m-nat m-ref) "CNT" (ac:pattern-count h1) "MATCHES" m-nat))
(newline)

(define h2 (ac:build (list "error" "alert" "abc123") (list 'case-fold 'fullwidth)))
(display (list "AC_FOLD" (ac:find-all h2 "ＡＢＣ１２３ Error ALERT")))
(newline)
(ac:release! h1)
(ac:release! h2)

(define q (vector 1.0 2.0 3.0 4.0))
(define corpus
  (vector (vector 1.0 2.0 3.0 4.0)
          (vector -1.0 -2.0 -3.0 -4.0)
          (vector 2.0 4.0 6.0 8.0)
          (vector 1.0 2.0 3.0 3.5)
          (vector 0.0 0.0 0.0 1.0)
          (vector 4.0 3.0 2.0 1.0)))
(define m64 (vec:f64-matrix corpus))
(define m32 (vec:f32-matrix corpus))
(define q32 (vec:f32-pack q))
(define (idx-list res) (map car res))
(define t-cos-nat (vec:top-k q m64 3 'cosine))
(define t-cos-ref (vec:top-k-ref q corpus 3 'cosine))
(define t-cos-f32 (vec:top-k q32 m32 3 'cosine))
(define t-dot-nat (vec:top-k q m64 3 'dot))
(define t-dot-ref (vec:top-k-ref q corpus 3 'dot))
(define t-l2-nat  (vec:top-k q m64 3 'l2))
(define t-l2-ref  (vec:top-k-ref q corpus 3 'l2))
(define t-l2-f32  (vec:top-k q32 m32 3 'l2))
(display (list "COS" (idx-list t-cos-nat)
               (equal? (idx-list t-cos-nat) (idx-list t-cos-ref))
               (equal? (idx-list t-cos-nat) (idx-list t-cos-f32))))
(newline)
(display (list "DOT" (idx-list t-dot-nat)
               (equal? (idx-list t-dot-nat) (idx-list t-dot-ref))))
(newline)
(display (list "L2" (idx-list t-l2-nat)
               (equal? (idx-list t-l2-nat) (idx-list t-l2-ref))
               (equal? (idx-list t-l2-nat) (idx-list t-l2-f32))))
(newline)
(vec:release! m64)
(vec:release! m32)
(vec:release! q32)
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            prog = work / "hot.aura"
            prog.write_text(src)
            outs: dict[str, str] = {}
            for face, args in (
                ("interp", ["--load", str(prog)]),
                ("ir", ["--ir", str(prog)]),
                ("jit", ["--jit", str(prog)]),
            ):
                p = run_aura(args, cwd=work, extra_env={"AURA_SANDBOX": "off"})
                self.assertEqual(p.returncode, 0, (face, p.stdout, p.stderr[-1200:]))
                outs[face] = p.stdout
            if shutil.which("cc") or shutil.which("gcc"):
                out_bin = work / "hot_aot"
                em = run_aura(
                    ["--emit-binary", str(prog), str(out_bin)],
                    cwd=work,
                    extra_env={"AURA_SANDBOX": "off"},
                )
                self.assertEqual(em.returncode, 0, (em.stdout, em.stderr[-1200:]))
                run_aot = subprocess.run(
                    [str(out_bin)], capture_output=True, text=True, timeout=wait_utils.scaled_timeout(60)
                )
                self.assertEqual(run_aot.returncode, 0, run_aot.stderr[-800:])
                outs["aot"] = run_aot.stdout
            self.assertIn("(AC_EQ #t CNT 8", outs["interp"])
            self.assertIn("(AC_FOLD ((0 . 2) (7 . 0) (13 . 1)))", outs["interp"])
            self.assertIn("(COS (0 2 3) #t #t)", outs["interp"])
            self.assertIn("(DOT (2 0 3) #t)", outs["interp"])
            self.assertIn("(L2 (0 3 5) #t #t)", outs["interp"])
            for face, txt in outs.items():
                self.assertEqual(txt, outs["interp"], f"{face} diverged from interp")

    def test_hot_native_prims_perf_and_fiber_sharing(self) -> None:
        """Issue #5723: 10k-pattern AC build/match, fiber handle sharing, and 512d top-10."""
        src = r"""
(require "std/text")
(require "std/vector-math")

;; 10,000 patterns build + 60-codepoint match
(define npats 10000)
(define pats (make-vector npats ""))
(define i 0)
(while (< i npats)
  (vector-set! pats i (string-append "pat" (number->string i) "关键词"))
  (set! i (+ i 1)))
(vector-set! pats 4242 "严重告警")
(vector-set! pats 7777 "延迟尖峰")
(vector-set! pats 9999 "内存溢出")

(define t0 (monotonic-ms))
(define ach (ac:build pats))
(define build-ms (- (monotonic-ms) t0))

(define sent "系统监控报告：今日节点A触发严重告警并且出现延迟尖峰，同时后台任务检测到疑似内存溢出情况，请值班工程师立即排查处理！")
(define t1 (monotonic-ms))
(define j 0)
(define last-m ())
(while (< j 2000)
  (set! last-m (ac:find-all ach sent))
  (set! j (+ j 1)))
(define match-ms (- (monotonic-ms) t1))

;; Share immutable AC handle concurrently across fibers
(define f1 (fiber:spawn (lambda () (ac:find-all ach sent))))
(define f2 (fiber:spawn (lambda () (ac:find-all ach sent))))
(define shared-ok (and (equal? (fiber:join f1) last-m) (equal? (fiber:join f2) last-m)))
(ac:release! ach)

;; 512-dim x 2000 f32 vectors top-10
(define rows 2000)
(define dim 512)
(define flat (make-vector (* rows dim) 0.0))
(define q (make-vector dim 0.0))
(define d 0)
(while (< d dim)
  (vector-set! q d (* 0.01 (+ 1 (modulo d 17))))
  (set! d (+ d 1)))
(define r 0)
(define base 0)
(while (< r rows)
  (set! base (* r dim))
  (set! d 0)
  (while (< d dim)
    (vector-set! flat (+ base d) (* 0.01 (+ 1 (modulo (+ r d) 23))))
    (set! d (+ d 1)))
  (set! r (+ r 1)))
(define m32 (vec:f32-matrix rows dim flat))
(define q32 (vec:f32-pack q))
(define t2 (monotonic-ms))
(define k 0)
(define top ())
(while (< k 20)
  (set! top (vec:top-k q32 m32 10 'cosine))
  (set! k (+ k 1)))
(define vec-ms (- (monotonic-ms) t2))
(vec:release! m32)
(vec:release! q32)

(display (list "PERF_OK" "build_ms=" build-ms "match2k_ms=" match-ms
               "shared_ok=" shared-ok "vec20_ms=" vec-ms "top_len=" (length top)
               "matches=" last-m))
(newline)
"""
        with tempfile.TemporaryDirectory() as td:
            prog = Path(td) / "perf.aura"
            prog.write_text(src)
            p = run_aura(["--load", str(prog)], cwd=Path(td), extra_env={"AURA_SANDBOX": "off"})
            self.assertEqual(p.returncode, 0, (p.stdout, p.stderr[-1200:]))
            self.assertIn("PERF_OK", p.stdout)
            self.assertIn("shared_ok= #t", p.stdout)
            self.assertIn("top_len= 10", p.stdout)
            self.assertIn("((14 . 4242) (22 . 7777) (38 . 9999))", p.stdout)

    def test_remainder_guards_face_parity(self) -> None:
        # Issue #5996: PrimRemainder JIT inline must guard fixnum/zero/type
        # like the interpreter/IR (no SIGFPE, no float-as-tagged-word math).
        probe = (
            "(define (show v) (display v) (newline))\n"
            "(show (remainder 10 3))\n"
            "(show (remainder -7 3))\n"
            "(show (remainder 7 -3))\n"
            "(show (remainder 5.5 2.0))\n"
            "(show (remainder -4611686018427387904 3))\n"
            "(show (remainder 4611686018427387903 2))\n"
            "(show (try (remainder 5 0) (catch e e)))\n"
            '(show (try (remainder "x" 2) (catch e e)))\n'
            '(show (try (remainder 5 "x") (catch e e)))\n'
            "(show (remainder 5 2))\n"
        )
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "rem.aura").write_text(probe)
            faces = {}
            for face, extra in (("direct", []), ("ir", ["--ir"]), ("jit", ["--jit"])):
                proc = run_aura(["--quiet", "--preset", "dev", *extra, "rem.aura"], cwd=work)
                self.assertEqual(proc.returncode, 0, f"{face}\n{proc.stderr[-800:]}")
                faces[face] = proc
            expected = faces["direct"].stdout
            self.assertIn("remainder: division by zero", expected)
            self.assertIn("remainder: expected number", expected)
            for face in ("ir", "jit"):
                self.assertEqual(faces[face].stdout, expected, face)
                self.assertEqual(faces[face].returncode, faces["direct"].returncode, face)

            # Uncaught divide-by-zero must be the canonical error, not SIGFPE
            # and not a silent 0.
            (work / "zero.aura").write_text("(display (remainder 5 0))\n(newline)\n")
            zero = {}
            for face, extra in (("direct", []), ("ir", ["--ir"]), ("jit", ["--jit"])):
                proc = run_aura(["--quiet", "--preset", "dev", *extra, "zero.aura"], cwd=work)
                zero[face] = proc
                self.assertGreater(proc.returncode, 0, f"{face} crashed rc={proc.returncode}")
                self.assertIn("division by zero", proc.stderr, face)
            self.assertEqual(zero["jit"].returncode, zero["direct"].returncode)
            self.assertEqual(zero["jit"].stdout, zero["direct"].stdout)


def load_tests(loader, tests, pattern):
    import importlib
    import sys

    suite = unittest.TestSuite()
    for _issue, _title, spec in CASES:
        bits = spec.split(".")
        if len(bits) == 3:
            mod = importlib.import_module(bits[0])
            suite.addTest(getattr(mod, bits[1])(bits[2]))
        else:
            suite.addTest(getattr(sys.modules[__name__], bits[0])(bits[1]))
    return suite


if __name__ == "__main__":
    unittest.main()
