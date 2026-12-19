#!/usr/bin/env python3
"""Issue #6026: type/value feedback across TW / IR / --jit.

Rows:
  * fixnum/constant parameter profile widens fixnum -> {fixnum,float} -> Other;
  * call-target profile carries UnitKey + DefineVersion metadata;
  * 8 fibers widen the lattice monotonically and never downgrade Other;
  * profile has no heap references: survives gc-heap with values intact.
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
    (6026, "value profile transitions TW/IR/JIT", "FeedbackProfile.test_value_transitions"),
    (6026, "call target UnitKey/DefineVersion", "FeedbackProfile.test_call_target_profile"),
    (6026, "8-fiber profile monotonic widening", "FeedbackProfile.test_multifiber_monotonic"),
    (6026, "profile survives gc-heap", "FeedbackProfile.test_gc_profile_no_roots"),
)


def run_probe(program: str, mode: str = "", extra_env: dict[str, str] | None = None) -> str:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(program, encoding="utf-8")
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
        return proc.stdout


def section(out: str, mark: str) -> str:
    key = f"==={mark}===\n"
    start = out.find(key)
    if start < 0:
        raise AssertionError(("missing section", mark, out[-1600:]))
    start += len(key)
    nxt = out.find("===", start)
    return out[start : nxt if nxt >= 0 else len(out)]


VALUE_PROBE = """\
(define (f x k) (begin x k))
(let loop ((i 0))
  (if (< i 1000)
      (begin (f 1 8) (loop (+ i 1)))
      0))
(display "===A===\\n")
(display (query :type-feedback "f"))
(f 1.5 8)
(display "===B===\\n")
(display (query :type-feedback "f"))
(f "s" 8)
(display "===C===\\n")
(display (query :type-feedback "f"))
(f 0.25 8)
(display "===D===\\n")
(display (query :type-feedback "f"))
"""


class FeedbackProfile(unittest.TestCase):
    def test_value_transitions(self) -> None:
        for mode in ("", "--ir", "--jit"):
            with self.subTest(mode=mode or "tw"):
                out = run_probe(VALUE_PROBE, mode=mode)
                a = section(out, "A")
                self.assertIn("arg0=fixnum", a)
                self.assertIn("arg0-value=1", a)
                self.assertIn("arg1=fixnum", a)
                self.assertIn("arg1-value=8", a)
                b = section(out, "B")
                self.assertIn("arg0={fixnum,float}", b)
                self.assertIn("arg0-value=multi", b)
                self.assertIn("arg1=fixnum", b)
                self.assertIn("arg1-value=8", b)
                c = section(out, "C")
                self.assertIn("arg0=other", c)
                self.assertIn("arg1-value=8", c)
                d = section(out, "D")
                self.assertIn("arg0=other", d)
                self.assertIn("arg1-value=8", d)

    def test_call_target_profile(self) -> None:
        out = run_probe(
            """\
(define (inc x) (+ x 1))
(define (caller x) (inc x))
(caller 1)
(display "===A===\\n")
(display (query :type-feedback "caller"))
"""
        )
        a = section(out, "A")
        self.assertIn("call-targets=1", a)
        self.assertIn("call-target-versions=1:1", a)
        self.assertIn("call-target-stale=0", a)

    def test_multifiber_monotonic(self) -> None:
        out = run_probe(
            """\
(define (f x) (begin x 0))
(define (worker i)
  (let loop ((n 0))
    (if (< n 500)
        (begin
          (if (= (modulo i 3) 0)
              (f 1)
              (if (= (modulo i 3) 1) (f 1.5) (f "s")))
          (loop (+ n 1)))
        0)))
(define fs
  (map (lambda (i) (fiber:spawn (lambda () (worker i))))
       (list 0 1 2 3 4 5 6 7)))
(map fiber:join fs)
(display "===A===\\n")
(display (query :type-feedback "f"))
(f 1)
(display "===B===\\n")
(display (query :type-feedback "f"))
""",
            extra_env={"AURA_TIER_JIT": "0"},
        )
        a = section(out, "A")
        self.assertIn("arg0=other", a)
        b = section(out, "B")
        self.assertIn("arg0=other", b)

    def test_gc_profile_no_roots(self) -> None:
        out = run_probe(
            """\
(define (f x k) (begin x k))
(let loop ((i 0))
  (if (< i 200)
      (begin (f 1 8) (loop (+ i 1)))
      0))
(let loop ((i 0))
  (if (< i 2000)
      (begin (cons i i) (loop (+ i 1)))
      0))
(gc-heap)
(display "===A===\\n")
(display (query :type-feedback "f"))
""",
            extra_env={"AURA_GC_INCREMENTAL": "0", "AURA_GC_VERIFY": "1"},
        )
        a = section(out, "A")
        self.assertIn("arg0=fixnum", a)
        self.assertIn("arg0-value=1", a)
        self.assertIn("arg1-value=8", a)


if __name__ == "__main__":
    unittest.main()
