#!/usr/bin/env python3
"""Per-define lifecycle activation observation (engine:metrics lifecycle:bindings)."""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "lifecycle"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (6202, "lifecycle:bindings default off is empty", "LifecycleBindings.test_disabled_empty"),
    (6202, "enabled counts activations and last hit", "LifecycleBindings.test_enabled_counts"),
    (6202, "name filter narrows rows", "LifecycleBindings.test_filter"),
    (6202, "rebind resets hits-since-bind", "LifecycleBindings.test_rebind_resets"),
    (6202, "jit hook records define activations", "LifecycleBindings.test_jit_mode"),
    (6203, "cone query matches dependency graph", "LifecycleBindings.test_cone_query"),
    (6203, "rebind budget rejects unchanged workspace", "LifecycleBindings.test_rebind_budget_gate"),
    (6203, "concurrent budget rejects no partial write", "LifecycleBindings.test_rebind_budget_concurrent"),
)


def run_program(program: str, *, extra_env: dict[str, str] | None = None, mode: str = "") -> str:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(program, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env.pop("AURA_LIFECYCLE", None)
        env.pop("AURA_PIPELINE_STRICT", None)
        if extra_env:
            env.update(extra_env)
        argv = [str(AURA_BIN), "--quiet", "--preset", "dev"]
        if mode:
            argv.append(mode)
        argv.append(str(path))
        proc = subprocess.run(
            argv,
            cwd=workdir,
            env=env,
            capture_output=True,
            text=True,
            timeout=PROCESS_TIMEOUT,
        )
        if proc.returncode != 0:
            raise AssertionError((proc.returncode, proc.stdout[-1200:], proc.stderr[-1200:]))
        return proc.stdout


def last_fields(out: str) -> list[int]:
    lines = [ln for ln in out.strip().splitlines() if ln.strip()]
    if not lines:
        raise AssertionError(("empty output", out))
    return [int(f) for f in lines[-1].split()]


class LifecycleBindings(unittest.TestCase):
    def test_disabled_empty(self) -> None:
        program = """\
(define (f x) (+ x 1))
(f 1) (f 2)
(display (hash-length (engine:metrics "lifecycle:bindings"))) (newline)
"""
        self.assertEqual(last_fields(run_program(program)), [0])

    def test_enabled_counts(self) -> None:
        program = """\
(define (f x) (+ x 1))
(f 1) (f 2) (f 3)
(define b (engine:metrics "lifecycle:bindings"))
(define e (hash-ref b "f" (hash)))
(display (hash-ref e "activations" -1)) (display " ")
(display (hash-ref e "hits-since-bind" -1)) (display " ")
(display (hash-ref e "last-hit-tick" -1)) (display " ")
(display (hash-ref e "last-hit-ms" -1)) (display " ")
(display (hash-ref e "bound-epoch" -1)) (newline)
"""
        activations, hits, tick, last_ms, bound = last_fields(run_program(program, extra_env={"AURA_LIFECYCLE": "1"}))
        self.assertGreaterEqual(activations, 3)
        self.assertGreaterEqual(hits, 3)
        self.assertGreaterEqual(tick, 0)
        self.assertGreaterEqual(last_ms, 0)
        self.assertGreaterEqual(bound, 0)

    def test_filter(self) -> None:
        program = """\
(define (f x) (+ x 1))
(define (g x) (+ x 2))
(f 1) (g 1)
(display (hash-length (engine:metrics "lifecycle:bindings" "f"))) (display " ")
(display (hash-length (engine:metrics "lifecycle:bindings" "missing"))) (display " ")
(display (hash-length (engine:metrics "lifecycle:bindings"))) (newline)
"""
        fields = last_fields(run_program(program, extra_env={"AURA_LIFECYCLE": "1"}))
        self.assertEqual(fields[0], 1)
        self.assertEqual(fields[1], 0)
        self.assertGreaterEqual(fields[2], 2)

    def test_rebind_resets(self) -> None:
        program = """\
(set-code "(define (f x) (+ x 1))")
(eval-current)
(f 1) (f 2)
(define before (hash-ref (engine:metrics "lifecycle:bindings") "f" (hash)))
(display (hash-ref before "activations" -1)) (display " ")
(display (hash-ref before "hits-since-bind" -1)) (display " ")
(define ok (mutate :rebind "f" "(lambda (x) (* x 2))"))
(display (if ok 1 0)) (display " ")
(f 3) (f 4) (f 5) (f 6)
(define after (hash-ref (engine:metrics "lifecycle:bindings") "f" (hash)))
(display (hash-ref after "activations" -1)) (display " ")
(display (hash-ref after "hits-since-bind" -1)) (display " ")
(display (f 5)) (newline)
"""
        fields = last_fields(run_program(program, extra_env={"AURA_LIFECYCLE": "1"}))
        self.assertEqual(fields[0], 2)
        self.assertEqual(fields[1], 2)
        self.assertEqual(fields[2], 1)
        self.assertEqual(fields[3], 6)
        self.assertEqual(fields[4], 4)
        self.assertEqual(fields[5], 10)

    def test_cone_query(self) -> None:
        program = """\
(set-code "(define (f x) (+ x 1))\\n(define (g x) (f x))\\n(define (h x) (g x))")
(eval-current)
(define c (engine:metrics "lifecycle:cone" "f"))
(display (if (hash-ref c "found" #f) 1 0)) (display " ")
(display (hash-ref c "size" 0)) (display " ")
(display (hash-ref c "radius" 0)) (display " ")
(display (length (hash-ref c "dependents" (list)))) (display " ")
(mutate :rebind "g" "(lambda (x) (+ x 10))")
(define cg (engine:metrics "lifecycle:cone" "g"))
(define cf (engine:metrics "lifecycle:cone" "f"))
(display (hash-ref cg "size" 0)) (display " ")
(display (hash-ref cf "size" 0)) (display " ")
(display (length (hash-ref cf "dependents" (list)))) (newline)
"""
        fields = run_program(program, extra_env={"AURA_LIFECYCLE": "1"})
        values = last_fields(fields)
        self.assertEqual(values[0], 1)
        self.assertEqual(values[1], 3)
        self.assertEqual(values[2], 2)
        self.assertEqual(values[3], 2)
        self.assertEqual(values[4], 2)
        self.assertEqual(values[5], 1)
        self.assertEqual(values[6], 0)

    def test_rebind_budget_gate(self) -> None:
        program = """\
(set-code "(define (f x) (+ x 1))\\n(define (g x) (f x))")
(eval-current)
(define ok (mutate :rebind "f" "(lambda (x) (* x 2))" :budget 4))
(display (if (equal? ok #t) 1 0)) (display " ")
(display (f 2)) (display " ")
(define before (query :code))
(define refused (try (mutate :rebind "f" "(lambda (x) (- x 1))" :budget 1) (catch (e) #f)))
(display (if (and (pair? refused) (equal? (car refused) "rebind-budget-exceeded")) 1 0))
(display " ")
(display (if (equal? before (query :code)) 1 0)) (display " ")
(display (f 2)) (newline)
(display "trace=") (display (query "qr:evo-trace")) (newline)
"""
        out = run_program(program, extra_env={"AURA_LIFECYCLE": "1"})
        values = last_fields(out.split("trace=")[0])
        self.assertEqual(values[0], 1)
        self.assertEqual(values[1], 4)
        self.assertEqual(values[2], 1)
        self.assertEqual(values[3], 1)
        self.assertEqual(values[4], 4)
        self.assertIn("rebind-budget-exceeded", out)

    def test_rebind_budget_concurrent(self) -> None:
        program = """\
(set-code "(define (f x) (+ x 1))\\n(define (g x) (f x))")
(eval-current)
(define (attempt k)
  (let loop ((n 0))
    (if (< n 20)
        (begin
          (try (mutate :rebind "f" "(lambda (x) (* x 3))" :budget 0) (catch (e) #f))
          (loop (+ n 1)))
        0)))
(define fs (map (lambda (k) (fiber:spawn (lambda () (attempt k))))
                (list 1 2 3 4)))
(map fiber:join fs)
(display (if (and (equal? (f 5) 6) (equal? (g 5) 6)) 1 0)) (newline)
"""
        values = last_fields(run_program(program, extra_env={"AURA_LIFECYCLE": "1"}))
        self.assertEqual(values[0], 1)

    def test_jit_mode(self) -> None:
        program = """\
(define (f x) (+ x 1))
(define acc 0)
(let loop ((i 0))
  (if (< i 200)
      (begin (set! acc (+ acc (f i))) (loop (+ i 1)))
      #f))
(display (hash-ref (hash-ref (engine:metrics "lifecycle:bindings") "f" (hash))
                   "activations" -1))
(newline)
"""
        fields = last_fields(run_program(program, extra_env={"AURA_LIFECYCLE": "1"}, mode="--jit"))
        self.assertGreaterEqual(fields[0], 200)


if __name__ == "__main__":
    unittest.main()
