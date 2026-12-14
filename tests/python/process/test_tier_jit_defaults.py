#!/usr/bin/env python3
"""Issue #5965: layered JIT is the default and its switches work.

The tier is default-on for file/run/serve/prod. These probes drive the
real binary and check:
  * a named-let loop tiers with no AURA_TIER_* opt-in environment;
  * `--no-jit` and `AURA_JIT=0` keep the interpreter (no tier traces) and
    still produce the right answer;
  * `closure:stats` reports compiled native calls separately from the TW
    total.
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
    (5965, "default tier tiers named let", "TierJitDefaults.test_default_tier_named_let"),
    (5965, "--no-jit keeps interpreter", "TierJitDefaults.test_no_jit_flag"),
    (5965, "AURA_JIT=0 keeps interpreter", "TierJitDefaults.test_aura_jit_zero"),
    (5965, "closure:stats splits native calls", "TierJitDefaults.test_stats_split"),
)

NAMED_LET_DEFAULT = """\
(define (f n)
  (let loop ((i 0) (s 0))
    (if (< i n) (loop (+ i 1) (+ s 1)) s)))
(define (run k) (if (> k 0) (begin (f 60000) (run (- k 1))) #t))
(run 6)
(display (f 60000)) (newline)
"""

NO_JIT_PROBE = """\
(define (f n) (let loop ((i 0) (s 0)) (if (< i n) (loop (+ i 1) (+ s 1)) s)))
(display (f 20000)) (newline)
"""

STATS_PROBE = """\
(define (f x) (+ x 1))
(define (run k acc) (if (> k 0) (run (- k 1) (f acc)) acc))
(display (run 4000 0)) (newline)
(let ((s (stats:get "closure:stats")))
  (display (hash-ref s "tier-native-calls" 0)) (newline)
  (display (hash-ref s "tw-calls" 0)) (newline))
"""


def run_probe(
    probe: str, extra_env: dict[str, str] | None = None, extra_args: list[str] | None = None
) -> tuple[int, str, str]:
    with tempfile.TemporaryDirectory() as workdir:
        path = Path(workdir) / "probe.aura"
        path.write_text(probe, encoding="utf-8")
        env = dict(os.environ)
        env["AURA_SANDBOX"] = "off"
        env["AURA_TIER_JIT_TRACE"] = "1"
        env.pop("AURA_PIPELINE_STRICT", None)
        for key in ("AURA_TIER_JIT", "AURA_TIER_JIT_HOT", "AURA_TIER_JIT_SYNC", "AURA_JIT"):
            env.pop(key, None)
        if extra_env:
            env.update(extra_env)
        args = [str(AURA_BIN), "--quiet", "--preset", "dev", str(path)]
        if extra_args:
            args.extend(extra_args)
        proc = subprocess.Popen(
            args,
            cwd=workdir,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        stdout, stderr = proc.communicate(timeout=PROCESS_TIMEOUT)
        return proc.returncode, stdout or "", stderr or ""


class TierJitDefaults(unittest.TestCase):
    def test_default_tier_named_let(self) -> None:
        rc, out, err = run_probe(NAMED_LET_DEFAULT)
        self.assertEqual(rc, 0, (out + err)[-1600:])
        self.assertIn("60000", out, (out + err)[-1600:])
        self.assertRegex(err, r"\[tier4682\] loop \S+ prepared", err[-1600:])
        self.assertRegex(err, r"queued as \S*__tier5969__loop", err[-1600:])

    def test_no_jit_flag(self) -> None:
        rc, out, err = run_probe(NO_JIT_PROBE, extra_args=["--no-jit"])
        self.assertEqual(rc, 0, (out + err)[-1600:])
        self.assertIn("20000", out, (out + err)[-1600:])
        self.assertNotIn("[tier4682]", err, err[-1600:])
        self.assertNotIn("[tier5969]", err, err[-1600:])

    def test_aura_jit_zero(self) -> None:
        rc, out, err = run_probe(NO_JIT_PROBE, {"AURA_JIT": "0"})
        self.assertEqual(rc, 0, (out + err)[-1600:])
        self.assertIn("20000", out, (out + err)[-1600:])
        self.assertNotIn("[tier4682]", err, err[-1600:])

    def test_stats_split(self) -> None:
        rc, out, err = run_probe(
            STATS_PROBE,
            {"AURA_TIER_JIT": "1", "AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"},
        )
        self.assertEqual(rc, 0, (out + err)[-1600:])
        lines = out.strip().splitlines()
        self.assertGreaterEqual(len(lines), 3, (out + err)[-1600:])
        native = int(lines[1])
        total = int(lines[2])
        self.assertGreater(native, 0, (out + err)[-1600:])
        self.assertGreaterEqual(total, native, (out + err)[-1600:])


if __name__ == "__main__":
    unittest.main()
