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

  * #5761: the server reclaims while it serves. The main thread parked in
    accept takes the collection its bodies defer to it (#4758), and a walking
    body no longer stands that collection down. 1000 heavy requests grew RSS
    by ~310 MB before, ~60 MB after.

#5754 itself stays covered by test_fiber_plain_reclaim.py (a busy plain
walker next to a churning fiber still reclaims).

Issue #5915: std/webhook on the same thread backend. A keep-alive connection
used to answer in ~42 ms (split headers/body held by Nagle until the client's
delayed ACK) instead of ~1 ms, and every elapsed millisecond grew the heap:
the accept loop allocated a `(range 0 256)` list per turn and the sleeping
main thread never took the collection the connection fibers defer to it. An
idle server grew ~9 MB/s and 500 keep-alive requests added ~320 MB RSS. The
rows below assert low latency, flat idle RSS, and a bounded per-request slope.
"""

from __future__ import annotations

import http.client
import os
import shutil
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import wait_utils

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
        5761,
        "test_server_reclaims_while_serving",
        "TestFiberServerLatency.test_server_reclaims_while_serving",
    ),
    (
        5776,
        "test_heavy_requests_do_not_stall",
        "TestFiberServerLatency.test_heavy_requests_do_not_stall",
    ),
    (
        5915,
        "test_webhook_keepalive_answers_fast",
        "TestFiberServerLatency.test_webhook_keepalive_answers_fast",
    ),
    (
        5915,
        "test_webhook_idle_and_keepalive_rss",
        "TestFiberServerLatency.test_webhook_idle_and_keepalive_rss",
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


def _rss_kb(pid: int) -> int:
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    return 0


def _run(
    trace: bool, junk: int = 64, requests: int = REQUESTS, rss: list[int] | None = None
) -> tuple[list[float], str]:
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
            proc = subprocess.Popen(
                [str(AURA_BIN), "--grant", "network", str(src)], env=env, stdout=subprocess.DEVNULL, stderr=ef
            )
            try:
                deadline = time.time() + 30
                while True:
                    try:
                        socket.create_connection(("127.0.0.1", port), 0.2).close()
                        break
                    except OSError:
                        if time.time() > deadline or proc.poll() is not None:
                            raise AssertionError(f"server did not start: {err.read_text()[-500:]}") from None
                        wait_utils.pause_for(0.1)
                lat: list[float] = []
                with socket.create_connection(("127.0.0.1", port)) as s:
                    s.settimeout(10)
                    for _ in range(requests):
                        t = time.monotonic()
                        s.sendall(b"PING\r\n")
                        if not s.recv(100):
                            raise AssertionError("server closed the connection")
                        lat.append((time.monotonic() - t) * 1000)
                        if rss is not None and len(lat) in (requests // 10, requests):
                            rss.append(_rss_kb(proc.pid))
            finally:
                proc.kill()
                proc.wait(10)
        return lat, err.read_text()


WEBHOOK_SRC = r"""(require "std/webhook" all:)
(define s (webhook:make (hash "port" (string->number (getenv "PORT"))
                              "keep-alive" #t "host" "127.0.0.1")))
(webhook:route! s "/api/v1/health" (list "GET")
  (lambda (req)
    (hash "status" 200 "body" "{\"ok\":true}"
          "headers" (hash "Content-Type" "application/json"))))
(webhook:start! s)
(display "READY\n")
(while (lambda () #t) (lambda () (fiber:sleep 1000)))
"""


def _start_webhook() -> tuple[subprocess.Popen[str], int, Path]:
    td = Path(tempfile.mkdtemp())
    src = td / "webhook.aura"
    src.write_text(WEBHOOK_SRC)
    err = td / "err.txt"
    port = _free_port()
    env = dict(os.environ, AURA_SANDBOX="off", AURA_PIPELINE_STRICT="0", PORT=str(port))
    with open(err, "w") as ef:
        proc = subprocess.Popen(
            [str(AURA_BIN), "--grant", "network", str(src)],
            env=env,
            stdout=subprocess.PIPE,
            stderr=ef,
            text=True,
        )
    ready = proc.stdout.readline() if proc.stdout else ""
    if ready.strip() != "READY":
        proc.kill()
        proc.wait(10)
        raise AssertionError(f"webhook server did not start: {err.read_text()[-500:]}")
    return proc, port, td


def _keepalive(port: int, requests: int) -> list[float]:
    lat: list[float] = []
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=wait_utils.scaled_timeout(20))
    try:
        for _ in range(requests):
            t = time.monotonic()
            conn.request("GET", "/api/v1/health")
            resp = conn.getresponse()
            resp.read()
            lat.append((time.monotonic() - t) * 1000)
    finally:
        conn.close()
    return lat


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

    def test_webhook_keepalive_answers_fast(self) -> None:
        proc, port, td = _start_webhook()
        try:
            lat = _keepalive(port, 30)
        finally:
            proc.kill()
            proc.wait(10)
            if proc.stdout:
                proc.stdout.close()
            shutil.rmtree(td, ignore_errors=True)
        med = statistics.median(lat)
        # Broken: headers and body are two writes and Nagle waits ~42 ms for
        # the delayed ACK. Fixed: the accepted socket has TCP_NODELAY, ~1 ms.
        self.assertLess(med, 15.0, f"median {med:.1f} ms, latencies {[round(x) for x in lat]}")

    def test_webhook_idle_and_keepalive_rss(self) -> None:
        proc, port, td = _start_webhook()
        try:
            wait_utils.pause_for(0.3)
            idle0 = _rss_kb(proc.pid)
            wait_utils.pause_for(2.0)
            idle1 = _rss_kb(proc.pid)
            # Broken: the accept loop's per-turn (range 0 256) list, never
            # collected, grew RSS ~18 MB in 2 s.
            self.assertLess(
                idle1 - idle0,
                8 * 1024,
                f"idle RSS grew {idle1 - idle0} KB in 2 s",
            )
            _keepalive(port, 500)
            after = _rss_kb(proc.pid)
        finally:
            proc.kill()
            proc.wait(10)
            if proc.stdout:
                proc.stdout.close()
            shutil.rmtree(td, ignore_errors=True)
        # Broken: 500 keep-alive requests added ~320 MB. Fixed: allocator
        # high-water only, and a collection runs between server turns.
        self.assertLess(
            after - idle1,
            96 * 1024,
            f"RSS grew {after - idle1} KB over 500 keep-alive requests",
        )

    def test_server_reclaims_while_serving(self) -> None:
        rss: list[int] = []
        _, err = _run(trace=True, junk=2000, requests=1000, rss=rss)
        done = err.count('"phase":"total"')
        grew_mb = (rss[-1] - rss[0]) / 1024
        self.assertGreaterEqual(done, 5, f"only {done} completed collections while serving")
        # Before: +310 MB (no collection ran while the bodies served). After: ~+60 MB.
        self.assertLess(grew_mb, 160.0, f"RSS grew {grew_mb:.0f} MB over 900 requests ({rss} kB)")


if __name__ == "__main__":
    unittest.main()
