"""Regression for #5776: a fiber-per-client server must not pay the STW budget
on every collection.

#5759 (#5754) lets a tree-walker collection run while a PLAIN thread walks,
certifying that segment through the STW epoch. The main thread of a
fiber-per-client server is such a walker, but it spends its life blocked in
tcp-accept, so it never reaches a safepoint: every collection on a client
fiber waited out the whole 60 ms budget, gave up, and tried again at the next
trigger. aura-redis stalled for seconds after 10-30 PINGs; the small echo
server below paid ~61 ms on every request (0-2 ms before #5759). The blocking
poll is now a certified park (TwPlainPark), like the CLI-fiber poll slices.

Rows:
  * sequential requests on one connection answer fast (median and max);
  * a heavier per-request allocation (more collection triggers per request)
    still answers every request without a stall (main hung after ~4 here).

#5754 itself stays covered by test_fiber_plain_reclaim.py (a busy plain
walker next to a churning fiber still reclaims).
"""

from __future__ import annotations

import os
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "tests" / "python"))

from _aura_harness import AURA_BIN  # noqa: E402

PROCESS_THEME = "fiber-server-latency"
PROCESS_TIER = "fast"
PROCESS_TIMEOUT = 180
PROCESS_GATE = "memory"
CASES = (
    (5776, "test_requests_answer_fast", "TestFiberServerLatency.test_requests_answer_fast"),
    (
        5776,
        "test_heavy_requests_do_not_stall",
        "TestFiberServerLatency.test_heavy_requests_do_not_stall",
    ),
)

SERVER_SRC = r"""(require "std/socket" all:)
(define (reply sock chunk)
  (let ((junk (map (lambda (i) (string-append "x" (number->string i))) (iota 64))))
    (tcp-send sock "+PONG\r\n")))
(define (serve sock)
  (let ((alive #t))
    (while (lambda () alive)
      (lambda ()
        (let ((chunk (tcp-recv sock 65536)))
          (if (and (string? chunk) (> (string-length chunk) 0))
            (reply sock chunk)
            (set! alive #f)))))
    (tcp-close sock)))
(define L (tcp-listen (string->number (getenv "PORT"))))
(display "listening\n")
(while (lambda () #t)
  (lambda ()
    (let ((c (tcp-accept L)))
      (fiber:spawn (lambda () (serve c))))))
"""

REQUESTS = 60


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _run(trace: bool, junk: int = 64, requests: int = REQUESTS) -> tuple[list[float], str]:
    """Start the server, send `requests` sequential PINGs, return (latencies ms, stderr)."""
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "echo_fiber.aura"
        src.write_text(SERVER_SRC.replace("(iota 64)", f"(iota {junk})"))
        err = Path(td) / "err.txt"
        port = _free_port()
        env = dict(os.environ, AURA_SANDBOX="off", AURA_PIPELINE_STRICT="0", PORT=str(port))
        if trace:
            env["AURA_GC_TRACE"] = "1"
        with open(err, "w") as ef:
            proc = subprocess.Popen([str(AURA_BIN), str(src)], env=env, stdout=subprocess.DEVNULL, stderr=ef)
            try:
                deadline = time.time() + 30
                while True:
                    try:
                        socket.create_connection(("127.0.0.1", port), 0.2).close()
                        break
                    except OSError:
                        if time.time() > deadline or proc.poll() is not None:
                            raise AssertionError(f"server did not start: {err.read_text()[-500:]}") from None
                        time.sleep(0.1)
                lat: list[float] = []
                with socket.create_connection(("127.0.0.1", port)) as s:
                    s.settimeout(10)
                    for _ in range(requests):
                        t = time.monotonic()
                        s.sendall(b"PING\r\n")
                        if not s.recv(100):
                            raise AssertionError("server closed the connection")
                        lat.append((time.monotonic() - t) * 1000)
            finally:
                proc.kill()
                proc.wait(10)
        return lat, err.read_text()


class TestFiberServerLatency(unittest.TestCase):
    def test_requests_answer_fast(self) -> None:
        lat, _ = _run(trace=False)
        med = statistics.median(lat)
        # Broken: every request ~61 ms (one timed-out STW wait each). Fixed: ~1 ms.
        self.assertLess(med, 20.0, f"median {med:.1f} ms, latencies {[round(x) for x in lat]}")
        self.assertLess(max(lat), 1000.0, f"max {max(lat):.0f} ms, latencies {[round(x) for x in lat]}")

    def test_heavy_requests_do_not_stall(self) -> None:
        lat, _ = _run(trace=False, junk=2000, requests=200)
        # Broken: main answered 4 of 1000 such requests (p50 ~1.8 s) before the
        # 10 s client timeout. Fixed: p50 ~11 ms, max ~40 ms.
        self.assertLess(max(lat), 2000.0, f"max {max(lat):.0f} ms over {len(lat)} requests")


if __name__ == "__main__":
    unittest.main()
