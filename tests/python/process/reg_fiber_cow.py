#!/usr/bin/env python3
"""Regression tests for issues #4838-#4846 (fiber join/cancel, COW, macros, bench).

#4838 fiber inline lambda try/catch keeps the raised payload.
#4839 a second fiber:join is idempotent instead of hanging / returning ().
#4840 cancel of a fiber parked in channel:recv lets the following join return.
#4841 (covered separately: cancellation memory safety).
#4844 --serve-async-bench runs fiber lambdas under the default policy and
       returns a nonzero exit code when a form fails.
#4845 overlay-set!/overlay-commit without an open overlay are rejected.
#4846 defmacro works under the default (production) pipeline policy.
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


def _env() -> dict[str, str]:
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    # Exercise the default policy: a stale inherited override would hide #4844/#4846.
    env.pop("AURA_PIPELINE_STRICT", None)
    return env


def _run(
    source: str,
    *args: str,
    timeout: float = 30.0,
    extra_env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    env = _env()
    if extra_env:
        env.update(extra_env)
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    try:
        return subprocess.run(
            [str(AURA_BIN), *args, path, "--quiet", "--preset", "ci"]
            if args[:1] == ("--serve-async-bench",)
            else [str(AURA_BIN), *([] if "--preset" in args else ["--quiet", "--preset", "ci"]), *args, path],
            capture_output=True,
            text=True,
            env=env,
            timeout=timeout,
        )
    finally:
        os.unlink(path)


class TestIssueBatchTo(unittest.TestCase):
    def test_fiber_inline_lambda_keeps_payload(self) -> None:
        proc = _run(
            """
(display (list 'fiber-inline (fiber:join (fiber:spawn (lambda () (try (car 5) (catch (e) e))))))) (newline)
(display (list 'fiber-inline-raise (fiber:join (fiber:spawn (lambda () (try (raise 'oops) (catch (e) e))))))) (newline)
(display (list 'fiber-inline-error (fiber:join (fiber:spawn (lambda () (try (error "boom") (catch (e) e))))))) (newline)
""",
            "--load",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("(fiber-inline car: not a pair)", proc.stdout)
        self.assertIn("(fiber-inline-raise oops)", proc.stdout)
        self.assertIn("(fiber-inline-error boom)", proc.stdout)
        self.assertNotIn("type error:", proc.stdout)

    def test_second_join_returns_same_value(self) -> None:
        proc = _run(
            """
(define f (fiber:spawn (lambda () 7)))
(display (list 'first (fiber:join f))) (newline)
(display (list 'second (fiber:join f))) (newline)
""",
            "--load",
            timeout=wait_utils.scaled_timeout(20.0),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("(first 7)", proc.stdout)
        self.assertIn("(second 7)", proc.stdout)

    def test_cancel_parked_recv_then_join(self) -> None:
        proc = _run(
            """
(define ch (channel:create 4))
(define f (fiber:spawn (lambda () (channel:recv ch))))
(fiber:yield)
(display (list 'cancel (fiber:cancel f))) (newline)
(display (list 'join (try (fiber:join f) (catch (e) (list 'err e))))) (newline)
""",
            "--load",
            timeout=wait_utils.scaled_timeout(20.0),
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("(cancel #t)", proc.stdout)
        self.assertIn("fiber-cancelled", proc.stdout)

    def test_overlay_misuse_is_not_silent(self) -> None:
        proc = _run(
            """
(display (list 'set-no-tx (try (mutate :overlay-set! "k" 5) (catch (e) (list 'err e))))) (newline)
(display (list 'commit-no-tx (mutate :overlay-commit))) (newline)
(display (list 'rollback-no-tx (mutate :overlay-rollback))) (newline)
""",
            "--load",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("no open overlay", proc.stdout)
        self.assertIn("(commit-no-tx #f)", proc.stdout)
        self.assertIn("(rollback-no-tx #f)", proc.stdout)

    def test_defmacro_works_under_default_policy(self) -> None:
        proc = _run(
            """
(defmacro (sw a b) (list (quote list) b a))
(display (sw 1 2))
""",
            "--load",
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), "(2 1)")

    def test_bench_fiber_default_policy_and_exit_code(self) -> None:
        ok = _run(
            """
(define f (fiber:spawn (lambda () 42)))
(display (fiber:join f)) (newline)
""",
            "--serve-async-bench",
            timeout=wait_utils.scaled_timeout(30.0),
        )
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("42", ok.stdout)

        bad = _run("(car 5)\n", "--serve-async-bench", timeout=wait_utils.scaled_timeout(30.0))
        self.assertNotEqual(bad.returncode, 0, "eval failure must not exit 0")
        self.assertIn("eval error", bad.stderr)


class TestDefaultPipelineForms(unittest.TestCase):
    """#4848: the default policy must run ordinary language forms."""

    def _assert_program(self, source: str, expected: list[str]) -> None:
        proc = _run(source, "--load")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        for line in expected:
            self.assertIn(line, proc.stdout)

    def test_let_and_lambda_args(self) -> None:
        self._assert_program(
            """
(display (let ((a 1) (b 2)) (+ a b))) (newline)
(display (map (lambda (x) (* x 2)) (list 1 2 3))) (newline)
(display (let loop ((i 0)) (if (< i 3) (loop (+ i 1)) i))) (newline)
""",
            ["3", "(2 4 6)"],
        )

    def test_set_do_try_and_internal_define(self) -> None:
        self._assert_program(
            """
(define x 0) (set! x 5) (display x) (newline)
(display (do ((i 0 (+ i 1))) ((= i 3) i))) (newline)
(display (try (raise 'x) (catch (e) e))) (newline)
(define (f n) (define (g x) (* x 2)) (g n)) (display (f 4)) (newline)
""",
            ["5", "3", "x", "8"],
        )

    def test_fiber_lambda_under_load(self) -> None:
        self._assert_program(
            """
(display (fiber:join (fiber:spawn (lambda () 5)))) (newline)
(define (body) 5) (display (fiber:join (fiber:spawn body))) (newline)
""",
            ["5"],
        )

    def test_operator_override_still_wins(self) -> None:
        proc = _run("(display (let ((a 1)) a)) (newline)", "--load")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_PIPELINE_STRICT"] = "1"
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
            f.write('(display (set-code "(define (f x) x)")) (newline)')
            path = f.name
        try:
            strict = subprocess.run(
                [str(AURA_BIN), "--quiet", "--preset", "ci", "--load", path],
                capture_output=True,
                text=True,
                env=env,
                timeout=wait_utils.scaled_timeout(30.0),
            )
        finally:
            os.unlink(path)
        self.assertEqual(strict.returncode, 1)
        self.assertIn("tree-walker fallback forbidden", strict.stderr)


class TestTypeErrorNamesOperation(unittest.TestCase):
    """#4855: a type error names the operation and the failing argument."""

    def test_arith_error_names_op_and_argument(self) -> None:
        proc = _run(
            """
(define (add-cost total item)
  (+ total item))
(add-cost 1 "two")
""",
            "--load",
        )
        self.assertEqual(proc.returncode, 1)
        self.assertIn("type mismatch", proc.stderr)
        self.assertIn("in +, argument 2", proc.stderr)
        self.assertIn("got String 'two'", proc.stderr)


class TestAndRequestArenaCellPublish(unittest.TestCase):
    """#5997 / #5998: overlay commit and atomic:update! publish through store_cell_value."""

    def test_overlay_commit_promotes_request_arena_and_tracks_nil(self) -> None:
        source = r"""
(set-code "(define x 0)\n(define s \"\")\n(define v (vector))\n(define items (list 1 2))\n#t")
(eval-current)
(display (with-request-arena (lambda ()
  (mutate :overlay-begin)
  (mutate :overlay-set! "x" (list 11 22 33))
  (mutate :overlay-set! "s" (string-append "hello-" "5997"))
  (mutate :overlay-set! "v" (vector 7 8 9))
  (mutate :overlay-set! "items" '())
  (mutate :overlay-define "fresh_5997" (list 1 2 3))
  (mutate :overlay-commit))))
(newline)
(display (list 'pre x s (vector->list v) (null? items) items fresh_5997)) (newline)
(gc-heap)
(display (list 'post x s (vector->list v) (null? items) items fresh_5997)) (newline)
"""
        for poison in ("0", "1"):
            with self.subTest(poison=poison):
                proc = _run(source, "--preset", "dev", extra_env={"AURA_ARENA_POISON": poison})
                self.assertEqual(proc.returncode, 0, proc.stderr)
                expected = "(pre (11 22 33) hello-5997 (7 8 9) #t () (1 2 3))"
                expected_post = "(post (11 22 33) hello-5997 (7 8 9) #t () (1 2 3))"
                self.assertIn(expected, proc.stdout, proc.stdout)
                self.assertIn(expected_post, proc.stdout, proc.stdout)

    def test_atomic_update_promotes_request_arena_and_tracks_nil(self) -> None:
        source = r"""
(set-code "(define x 0)\n(define s \"\")\n(define v (vector))\n(define items (list 1 2))\n#t")
(eval-current)
(with-request-arena (lambda ()
  (atomic:update! "x" (lambda (old) (list 44 55)))
  (atomic:update! "s" (lambda (old) (string-append "atom-" "5998")))
  (atomic:update! "v" (lambda (old) (vector 9 10)))
  (atomic:update! "items" (lambda (old) '()))
  #t))
(display (list 'pre x s (vector->list v) (null? items) items)) (newline)
(gc-heap)
(display (list 'post x s (vector->list v) (null? items) items)) (newline)
"""
        for poison in ("0", "1"):
            with self.subTest(poison=poison):
                proc = _run(source, "--preset", "dev", extra_env={"AURA_ARENA_POISON": poison})
                self.assertEqual(proc.returncode, 0, proc.stderr)
                expected = "(pre (44 55) atom-5998 (9 10) #t ())"
                expected_post = "(post (44 55) atom-5998 (9 10) #t ())"
                self.assertIn(expected, proc.stdout, proc.stdout)
                self.assertIn(expected_post, proc.stdout, proc.stdout)


class TestRequestArenaEscapeAndLifecycle(unittest.TestCase):
    """#6085 (G1): RequestArena escape promotion across interpreter/IR/JIT, async fibers, and exception balance."""

    def test_escape_sites_interpreter_ir_jit(self) -> None:
        source = r"""
(define g-val #f)
(define g-fn #f)
(define g-hash (hash))
(define g-vec (vector #f #f))
(define g-pair (cons #f #f))

(define (jit-hot-build n)
  (let loop ((i 0) (acc '()))
    (if (= i n)
        acc
        (loop (+ i 1) (cons (string-append "k-" (number->string i)) acc)))))

(define (jit-hot-closure tag)
  (let ((msg (string-append "cap-" tag)))
    (lambda (x) (list msg x))))

;; Warm up hot functions so JIT compiles them under default config
(let warm ((i 0))
  (when (< i 80)
    (jit-hot-build 4)
    ((jit-hot-closure "w") i)
    (warm (+ i 1))))

(define ret-val
  (with-request-arena (lambda ()
    (define root-def-val (list (string-append "def-" "6085") 42))
    (define (root-def-fn y) (list root-def-val y))
    (set! g-val (jit-hot-build 3))
    (set! g-fn (jit-hot-closure "jit"))
    (hash-set! g-hash "payload" (list (string-append "h-" "val") (vector 1 2 3)))
    (vector-set! g-vec 0 (string-append "v-" "0"))
    (vector-set! g-vec 1 (jit-hot-closure "vec"))
    (set-car! g-pair (string-append "p-" "car"))
    (set-cdr! g-pair (list (string-append "p-" "cdr")))
    (gc-heap)
    (list (string-append "ret-" "ok") (root-def-fn 99)))))

(gc-heap)
(define st (engine:metrics "query:gc-pause-stats"))
(display (list 'ret ret-val
               'g-val g-val
               'g-fn (g-fn 7)
               'g-hash (hash-ref g-hash "payload")
               'g-vec0 (vector-ref g-vec 0)
               'g-vec1 ((vector-ref g-vec 1) 8)
               'g-pair g-pair
               'balanced (= (hash-ref st "arenas-entered") (hash-ref st "arenas-exited"))
               'entered-pos (> (hash-ref st "arenas-entered") 0)
               'verify-zero (= (hash-ref st "gc-verify-shared-to-private") 0)))
(newline)
"""
        proc = _run(
            source,
            "--preset",
            "dev",
            extra_env={"AURA_ARENA_POISON": "1", "AURA_GC_VERIFY": "1"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("AURA_GC_VERIFY:", proc.stderr)
        self.assertIn("ret (ret-ok ((def-6085 42) 99))", proc.stdout, proc.stdout)
        self.assertIn("g-val (k-2 k-1 k-0)", proc.stdout, proc.stdout)
        self.assertIn("g-fn (cap-jit 7)", proc.stdout, proc.stdout)
        self.assertIn("g-vec0 v-0", proc.stdout, proc.stdout)
        self.assertIn("g-vec1 (cap-vec 8)", proc.stdout, proc.stdout)
        self.assertIn("g-pair (p-car p-cdr)", proc.stdout, proc.stdout)
        self.assertIn("balanced #t entered-pos #t verify-zero #t", proc.stdout, proc.stdout)

    def test_async_fiber_channel_and_ws_push_pattern(self) -> None:
        source = r"""
(define ws-ch (channel:create 16))
(define kb-log (vector #f #f #f #f))

;; Long-lived WS push consumer fiber
(define ws-consumer
  (fiber:spawn (lambda ()
    (let loop ((i 0) (acc '()))
      (if (= i 4)
          acc
          (let ((msg (channel:recv ws-ch)))
            (loop (+ i 1) (cons msg acc))))))))

;; Simulate 4 requests entering RequestArena, pushing to WS channel & spawning async KB writers
(define bg-fibers '())
(let req-loop ((i 0))
  (when (< i 4)
    (with-request-arena (lambda ()
      (let* ((req-id (string-append "req-" (number->string i)))
             (ws-payload (hash "type" "push" "id" req-id "items" (list i (+ i 10))))
             (kb-entry (list req-id (string-append "kb-body-" (number->string i)))))
        (channel:send ws-ch ws-payload)
        (let ((f (fiber:spawn (lambda ()
                   (fiber:sleep 5)
                   (vector-set! kb-log i kb-entry)
                   kb-entry))))
          (set! bg-fibers (cons f bg-fibers)))
        #t)))
    (gc-heap)
    (req-loop (+ i 1))))

(define bg-joined (map (lambda (f) (fiber:join f)) bg-fibers))
(define ws-msgs (fiber:join ws-consumer))
(gc-heap)
(define st (engine:metrics "query:gc-pause-stats"))
(display (list 'ws-count (length ws-msgs)
               'ws-ok (and (= (length ws-msgs) 4)
                           (string=? (hash-ref (car ws-msgs) "type") "push"))
               'kb0 (vector-ref kb-log 0)
               'kb3 (vector-ref kb-log 3)
               'balanced (= (hash-ref st "arenas-entered") (hash-ref st "arenas-exited"))
               'verify-zero (= (hash-ref st "gc-verify-shared-to-private") 0)))
(newline)
"""
        proc = _run(
            source,
            "--preset",
            "dev",
            extra_env={"AURA_ARENA_POISON": "1", "AURA_GC_VERIFY": "1"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("AURA_GC_VERIFY:", proc.stderr)
        self.assertIn("ws-count 4 ws-ok #t", proc.stdout, proc.stdout)
        self.assertIn("kb0 (req-0 kb-body-0)", proc.stdout, proc.stdout)
        self.assertIn("kb3 (req-3 kb-body-3)", proc.stdout, proc.stdout)
        self.assertIn("balanced #t verify-zero #t", proc.stdout, proc.stdout)

    def test_keepalive_exception_and_arena_balance(self) -> None:
        source = r"""
(define results '())
(let loop ((i 0))
  (when (< i 24)
    (let ((r (try
               (with-request-arena (lambda ()
                 (let ((tmp (list (string-append "req-" (number->string i)) (hash "n" i))))
                   (when (= (modulo i 3) 0)
                     (raise (string-append "boom-" (number->string i))))
                   (when (= (modulo i 5) 0)
                     (raise 'timeout))
                   (list 'ok i (car tmp)))))
               (catch (e)
                 (list 'caught i e)))))
      (set! results (cons r results)))
    (when (= (modulo i 4) 0)
      (gc-heap))
    (loop (+ i 1))))

(gc-heap)
(define st (engine:metrics "query:gc-pause-stats"))
(display (list 'count (length results)
               'entered (hash-ref st "arenas-entered")
               'exited (hash-ref st "arenas-exited")
               'balanced (= (hash-ref st "arenas-entered") (hash-ref st "arenas-exited"))
               'reclaimed-pos (> (hash-ref st "arena-reclaimed") 0)
               'verify-zero (= (hash-ref st "gc-verify-shared-to-private") 0)))
(newline)
"""
        proc = _run(
            source,
            "--preset",
            "dev",
            extra_env={"AURA_ARENA_POISON": "1", "AURA_GC_VERIFY": "1"},
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("AURA_GC_VERIFY:", proc.stderr)
        self.assertIn("count 24 entered 24 exited 24 balanced #t", proc.stdout, proc.stdout)
        self.assertIn("reclaimed-pos #t verify-zero #t", proc.stdout, proc.stdout)


if __name__ == "__main__":
    unittest.main()
