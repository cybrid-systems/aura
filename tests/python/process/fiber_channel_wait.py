"""Issue #5921: a channel wait must not pin the scheduler worker.

`channel:recv` parks the calling fiber when a scheduler is live. A long wait
therefore leaves sibling fibers runnable; a timed recv also bounds the host
(non-parkable) wait instead of holding the worker for the whole reply.
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

TIMEOUT_SRC = """
(define ch (channel:create 2))
(define t0 (monotonic-ms))
(define r (channel:recv ch 60))
(display "timeout=") (display r) (display " dt=") (display (- (monotonic-ms) t0)) (newline)
(channel:send ch "hello")
(display "msg=") (display (channel:recv ch 1000)) (newline)
(channel:send ch "zero")
(display "zero=") (display (channel:recv ch 0)) (newline)
(channel:close ch)
(display "closed=") (display (channel:recv ch 10)) (newline)
"""

PARK_SRC = """
(define ch (channel:create 1))
(define stop #f)
(define ticks 0)
(define w (fiber:spawn (lambda () (channel:recv ch))))
(define t (fiber:spawn (lambda ()
  (let loop ()
    (if stop #f
        (begin (set! ticks (+ ticks 1)) (fiber:sleep 5) (loop)))))))
(fiber:sleep 200)
(display "ticks=") (display ticks) (newline)
(channel:send ch "go")
(display "msg=") (display (fiber:join w)) (newline)
(set! stop #t)
(fiber:join t)
"""


def _env() -> dict[str, str]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    env["AURA_PATH"] = str(ROOT / "lib")
    return env


class FiberChannelWait5921(unittest.TestCase):
    def _run(self, src: str, flags: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "chan.aura"
            path.write_text(src)
            return subprocess.run(
                [str(AURA_BIN), "--quiet", *flags, str(path)],
                capture_output=True,
                text=True,
                timeout=60,
                env=_env(),
            )

    def test_recv_timeout_returns_false_at_the_deadline(self) -> None:
        r = self._run(TIMEOUT_SRC, [])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"timeout=#f dt=(\d+)", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreaterEqual(int(m.group(1)), 50)
        self.assertLess(int(m.group(1)), 2000)
        self.assertIn("msg=hello", r.stdout)
        self.assertIn("zero=zero", r.stdout)
        self.assertIn("closed=", r.stdout)

    def test_long_recv_leaves_sibling_fibers_running(self) -> None:
        # One scheduler worker: if recv holds the worker, the ticker cannot
        # advance at all while the receive waits.
        r = self._run(PARK_SRC, ["--fiber-backend=scheduler", "--worker-threads=1"])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        m = re.search(r"ticks=(\d+)", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertGreater(int(m.group(1)), 10, r.stdout)
        self.assertIn("msg=go", r.stdout)


if __name__ == "__main__":
    unittest.main()
