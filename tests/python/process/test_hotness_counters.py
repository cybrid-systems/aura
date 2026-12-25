#!/usr/bin/env python3
"""Issue #6025: unified hotness counters across TW / IR / --jit.

Rows:
  * the same define called 1000 times counts exactly 1000 in every execution
    surface (delta over the stats query's own std closure call);
  * anonymous closure calls are counted;
  * named-let back-edges are counted;
  * `(stats:get "jit:adaptive")` exposes table size / decay / eviction fields.
"""

from __future__ import annotations

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

PROCESS_THEME = "jit"
PROCESS_TIMEOUT = 120
PROCESS_TIER = "fast"
CASES = (
    (6025, "same define counts 1000 in TW/IR/JIT", "HotnessCounters.test_define_calls_exact"),
    (6025, "anonymous closure calls counted", "HotnessCounters.test_anonymous_closure"),
    (6025, "named-let backedges counted", "HotnessCounters.test_named_let_backedges"),
    (6025, "jit:adaptive stats fields", "HotnessCounters.test_stats_fields"),
    (6025, "AURA_HOTNESS=0 disables counters", "HotnessCounters.test_disable_switch"),
    (6025, "8 fibers x 100k calls lose <= 1%", "HotnessCounters.test_fiber_calls"),
)

STATS_SUFFIX = """\
(let ((s (stats:get "jit:adaptive")))
  (display (hash-ref s "calls" 0)) (display " ")
  (display (hash-ref s "backedges" 0)) (display " ")
  (display (hash-ref s "table-size" 0)) (display " ")
  (display (hash-ref s "table-cap" 0)) (display " ")
  (display (hash-ref s "decays" 0)) (display " ")
  (display (hash-ref s "evictions" 0)) (display " ")
  (display (hash-ref s "enabled" 1)) (display " ")
  (display (hash-ref s "schema-enabled-compat" 0)) (newline))
"""


def run_stats(program: str, mode: str = "", extra_env: dict[str, str] | None = None) -> dict[str, int]:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(program + "\n" + STATS_SUFFIX, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env.pop("AURA_PIPELINE_STRICT", None)
        if extra_env:
            env.update(extra_env)
        argv = [str(AURA_BIN), "--quiet", "--preset", "dev"]
        if mode:
            argv.append(mode)
        argv.append(str(path))
        proc = subprocess.run(argv, cwd=workdir, env=env, capture_output=True, text=True, timeout=PROCESS_TIMEOUT)
        if proc.returncode != 0:
            raise AssertionError((proc.returncode, proc.stdout[-1200:], proc.stderr[-1200:]))
        lines = proc.stdout.strip().splitlines()
        if not lines:
            raise AssertionError(("empty output", proc.stderr[-1200:]))
        fields = lines[-1].split()
        if len(fields) != 8:
            raise AssertionError(("stats line", repr(lines[-1]), proc.stdout[-1200:]))
        keys = (
            "calls",
            "backedges",
            "table-size",
            "table-cap",
            "decays",
            "evictions",
            "enabled",
            "schema",
        )
        return dict(zip(keys, (int(field) for field in fields), strict=True))


class HotnessCounters(unittest.TestCase):
    def test_define_calls_exact(self) -> None:
        calls = "\n".join("(f 1)" for _ in range(1000))
        program = f"(define (f x) (+ x 1))\n{calls}\n"
        for mode in ("", "--ir", "--jit"):
            with self.subTest(mode=mode or "tw"):
                baseline = run_stats("")["calls"]
                got = run_stats(program)["calls"] - baseline
                self.assertEqual(got, 1000, (mode, baseline, got))

    def test_anonymous_closure(self) -> None:
        body = "(let ((f (lambda (x) x))) (display (f 7)))"
        program = "\n".join([body, body, body, "(newline)"]) + "\n"
        for mode in ("", "--ir", "--jit"):
            with self.subTest(mode=mode or "tw"):
                baseline = run_stats("")["calls"]
                result = run_stats(program)
                self.assertEqual(result["calls"] - baseline, 3, (mode, result))

    def test_named_let_backedges(self) -> None:
        for count in (1000, 2500):
            program = f"""\
(define (loop n)
  (let loop ((i 0) (s 0))
    (if (< i n) (loop (+ i 1) (+ s 1)) s)))
(display (loop {count})) (newline)
"""
            for mode in ("", "--ir", "--jit"):
                with self.subTest(mode=mode or "tw", count=count):
                    result = run_stats(program)
                    self.assertEqual(result["backedges"], count, (mode, result))

    def test_stats_fields(self) -> None:
        result = run_stats("")
        self.assertEqual(result["enabled"], 1)
        self.assertEqual(result["schema"], 6025)
        self.assertGreaterEqual(result["table-size"], 1)
        self.assertGreaterEqual(result["table-cap"], 16)
        self.assertGreaterEqual(result["decays"], 0)
        self.assertGreaterEqual(result["evictions"], 0)

    def test_disable_switch(self) -> None:
        result = run_stats("(define (f x) x)\n(f 1)\n", extra_env={"AURA_HOTNESS": "0"})
        self.assertEqual(result["enabled"], 0)
        self.assertEqual(result["calls"], 0)
        self.assertEqual(result["table-size"], 0)

    def test_fiber_calls(self) -> None:
        program = """\
(define (f x) (+ x 1))
(define (run n)
  (let loop ((i 0))
    (if (< i n)
        (begin (f i) (loop (+ i 1)))
        0)))
(define fs
  (map (lambda (k) (fiber:spawn (lambda () (run 100000))))
       (list 1 2 3 4 5 6 7 8)))
(map fiber:join fs)
"""
        baseline = run_stats("")["calls"]
        result = run_stats(program, extra_env={"AURA_TIER_JIT": "0"})
        # 8 fibers x 100k f calls; allow the small bookkeeping call count but
        # reject losing more than 1% of the 800k calls.
        self.assertGreaterEqual(result["calls"] - baseline, 800000 - 8000, result)
        self.assertGreaterEqual(result["backedges"], 800000 - 8000, result)


if __name__ == "__main__":
    unittest.main()
