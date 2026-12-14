#!/usr/bin/env python3
"""Issue #5951: file-mode non-recursive hot defines enter the TW tier.

The TW tier used to reject every body with self_calls == 0, so hot leaf
defines (the common service shape) stayed on the tree walker even though
the snapshot accepted their pure arithmetic body. The probe checks that
the tier compiles the non-recursive `f` and that the emitted native body
is registered in the perf map.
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
PROCESS_TIMEOUT = 60
PROCESS_TIER = "fast"
CASES = ((5951, "non-recursive hot define compiles", "TierJitNonRecursive.test_nonrecursive_define_compiles"),)

PROBE = """\
(define (f x) (+ x 1))
(define n 0)
(let loop ((i 0))
  (if (< i 20000)
      (begin (set! n (+ n (f i))) (loop (+ i 1)))
      #f))
(display n) (newline)
"""


class TierJitNonRecursive(unittest.TestCase):
    def test_nonrecursive_define_compiles(self) -> None:
        with tempfile.TemporaryDirectory() as workdir:
            probe = Path(workdir) / "probe.aura"
            probe.write_text(PROBE, encoding="utf-8")
            env = dict(os.environ)
            env["AURA_SANDBOX"] = "off"
            env["AURA_TIER_JIT"] = "1"
            env["AURA_TIER_JIT_HOT"] = "1"
            env["AURA_TIER_JIT_SYNC"] = "1"
            env["AURA_TIER_JIT_TRACE"] = "1"
            env["AURA_PERF_MAP"] = "1"
            env.pop("AURA_PIPELINE_STRICT", None)
            proc = subprocess.Popen(
                [str(AURA_BIN), str(probe), "--preset", "prod"],
                cwd=workdir,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                env=env,
            )
            stdout, stderr = proc.communicate(timeout=PROCESS_TIMEOUT)
            text = (stdout or "") + (stderr or "")
            self.assertEqual(proc.returncode, 0, text[-1200:])
            self.assertIn("200010000", stdout or "", text[-1200:])
            self.assertRegex(
                text,
                r"\[tier4682\] (?:tw f queued|__tier4682__f#\d+ compiled)",
                text[-1200:],
            )
            perf = Path("/tmp") / f"perf-{proc.pid}.map"
            perf_text = perf.read_text() if perf.exists() else ""
            perf.unlink(missing_ok=True)
            self.assertIn("Lisp:__tier4682__f#", perf_text)


if __name__ == "__main__":
    unittest.main()
