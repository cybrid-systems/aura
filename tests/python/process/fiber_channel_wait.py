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

import wait_utils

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


class FiberChannelWaitTests(unittest.TestCase):
    def _run(self, src: str, flags: list[str]) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "chan.aura"
            path.write_text(src)
            return subprocess.run(
                [str(AURA_BIN), "--quiet", *flags, str(path)],
                capture_output=True,
                text=True,
                timeout=wait_utils.scaled_timeout(60),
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


FLOAT_PAYLOAD_SRC = r"""
(define ch (channel:create 256))
(define (worker)
  (lambda ()
    (let loop ((i 0))
      (if (< i 200)
        (begin
          (channel:send ch (list i (+ 5000.5 i) (+ 0.25 i) (* -1.0 i)))
          (loop (+ i 1)))
        #t))))
(define f (fiber:spawn (worker)))
(fiber:join f)
(let churn ((i 0) (x 0.0))
  (if (< i 300000)
    (churn (+ i 1) (+ x 1.25))
    #f))
(let loop ((i 0) (bad 0))
  (if (< i 200)
    (let ((row (channel:recv ch)))
      (let ((ok (and (= (car (cdr row)) (+ 5000.5 (car row)))
                     (= (car (cdr (cdr row))) (+ 0.25 (car row)))
                     (= (car (cdr (cdr (cdr row)))) (* -1.0 (car row))))))
        (loop (+ i 1) (+ bad (if ok 0 1)))))
    (begin (display "bad=") (display bad) (newline))))
"""


CHANNEL_STRING_GC_SRC = r"""
(define ch (channel:create 256))
(define n 120)
(define (payload i)
  (string-append "payload-" (number->string i) "-suffix-abcdef"))
(define sender
  (fiber:spawn (lambda ()
    (let loop ((i 0))
      (if (< i n)
          (begin (channel:send ch (payload i))
                 (loop (+ i 1)))
          #t)))))
(define churn
  (fiber:spawn (lambda ()
    (let loop ((i 0) (acc (list)))
      (if (< i 60000)
          (loop (+ i 1) (cons (string-append "g" (number->string (modulo i 251))) acc))
          #t)))))
(define (recv-loop i bad)
  (if (< i n)
      (let ((s (channel:recv ch 5000)))
        (if (string=? s (payload i))
            (recv-loop (+ i 1) bad)
            (recv-loop (+ i 1) (+ bad 1))))
      bad))
(define bad (recv-loop 0 0))
(fiber:join sender)
(fiber:join churn)
(display "BAD=") (display bad) (newline)
"""


class FiberChannelStringTests(unittest.TestCase):
    def test_pure_string_recv_survives_concurrent_incremental_gc(self) -> None:
        """Issue #6004: pure-string channel recv mint is guarded through
        publish_result so a concurrent sweep cannot reclaim the new string."""
        env = _env()
        env.update(
            {
                "AURA_GC_INCREMENTAL": "1",
                "AURA_GC_SLICE_US": "250",
                "AURA_SANDBOX": "off",
            }
        )
        r = subprocess.run(
            [
                str(AURA_BIN),
                "--quiet",
                "--fiber-backend=scheduler",
                "--worker-threads=2",
                "-e",
                CHANNEL_STRING_GC_SRC,
            ],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(120),
            env=env,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-1200:])
        self.assertIn("BAD=0", r.stdout)


class FiberChannelFloatTests(unittest.TestCase):
    def test_channel_list_boxed_floats_survive_sender_exit_and_gc(self) -> None:
        """Issue #5993: channel:send deep-copies boxed float values, not their
        sender-pool slot indexes (a queued list kept 5027.0's old index after
        the worker exited and GC reused the float slot)."""
        r = subprocess.run(
            [str(AURA_BIN), "--quiet", "-e", FLOAT_PAYLOAD_SRC],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
            env=_env(),
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("bad=0", r.stdout)


if __name__ == "__main__":
    unittest.main()
