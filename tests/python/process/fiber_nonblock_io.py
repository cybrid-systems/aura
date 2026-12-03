#!/usr/bin/env python3
"""Issue #5716: non-blocking socket IO integrated with the M:N fiber scheduler epoll loop.

Verifies:
1. Single-worker scheduler (`--serve-async-bench --worker-threads=1`): fibers waiting
   in tcp-accept-timeout-ms / tcp-recv-timeout / tcp-recv / wait-fd park on epoll
   without occupying the worker thread, so a sibling heartbeat fiber keeps ticking;
   tcp-send-bytes / tcp-recv-bytes-timeout preserve arbitrary binary payloads (including
   NUL 0 and 0xFF); and (fiber:cancel) wakes fibers parked in tcp-accept, tcp-recv,
   and wait-fd promptly with a catchable 'fiber-cancelled condition.
2. CLI script mode (`--load`): preserves blocking top-level socket semantics and
   cancellable thread-fiber IO semantics.
3. Single-worker fan-in with many simultaneous idle TCP connections held on epoll:
   heartbeat jitter stays low, OS thread count stays constant (not per-connection),
   and closing the connections drains cleanly to 0.
4. Sandbox capability gate: wait-fd requires the network effect just like tcp-*.
"""

from __future__ import annotations

import os
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
AURA_BIN = ROOT / "build" / "aura"

_FUNC_SUITE_SRC = r"""
(require "std/socket")

(define (assert-eq label got expected)
  (if (equal? got expected)
      (display (string-append "PASS " label "\n"))
      (begin
        (display (string-append "FAIL " label ": got=" (format "~a" got)
                                " expected=" (format "~a" expected) "\n"))
        (error (string-append "assertion failed: " label)))))

(define lfd (tcp-listen 0 "127.0.0.1"))
(define port (tcp-local-port lfd))
(assert-eq "listen-ok" (> port 0) #t)

(define hb-ticks 0)
(define hb-stop #f)
(define hb-f (fiber:spawn (lambda ()
  (while (not hb-stop)
    (fiber:sleep 15)
    (set! hb-ticks (+ hb-ticks 1)))
  hb-ticks)))

;; 1. tcp-accept-timeout-ms returns () while heartbeat fiber runs on the same worker
(define acc-to (tcp-accept-timeout-ms lfd 120))
(assert-eq "accept-timeout-ms-void" (null? acc-to) #t)
(assert-eq "accept-timeout-ms-ran-hb" (>= hb-ticks 2) #t)

;; 2. tcp-recv-timeout returns 'timeout; binary bytevector round-trip preserves NUL & 0xFF
(define ch-srv (channel:create 4))
(define srv-f (fiber:spawn (lambda ()
  (define cfd (tcp-accept-timeout-ms lfd 2000))
  (define r1 (tcp-recv-timeout cfd 64 100))
  (channel:send ch-srv r1)
  (define b1 (tcp-recv-bytes-timeout cfd 64 2000))
  (channel:send ch-srv b1)
  (tcp-send-bytes cfd b1)
  (define wto (wait-fd cfd 'read 80))
  (channel:send ch-srv wto)
  (tcp-close cfd))))

(define cli-fd (tcp-connect "127.0.0.1" port))
(assert-eq "connect-ok" (> cli-fd 0) #t)
(assert-eq "recv-timeout-sym" (channel:recv ch-srv) 'timeout)

(define bin-msg (vector 'bytevector 0 1 65 0 255 128 42))
(assert-eq "send-bytes-len" (tcp-send-bytes cli-fd bin-msg) 7)
(assert-eq "srv-recv-bytes" (channel:recv ch-srv) bin-msg)
(assert-eq "cli-recv-bytes" (tcp-recv-bytes-timeout cli-fd 64 2000) bin-msg)
(assert-eq "wait-fd-timeout" (channel:recv ch-srv) 'timeout)
(fiber:join srv-f)
(tcp-close cli-fd)

;; 3. fiber:cancel wakes parked tcp-accept, tcp-recv, and wait-fd immediately
;;    with the queryable 'cancelled symbol (#5716 / #5727)
(define ch-cancel (channel:create 4))
(define acc-cancel-f (fiber:spawn (lambda ()
  (channel:send ch-cancel (tcp-accept lfd)))))
(fiber:sleep 30)
(define t0 (monotonic-ms))
(assert-eq "cancel-accept-ok" (fiber:cancel acc-cancel-f) #t)
(define r-acc (channel:recv ch-cancel))
(assert-eq "cancel-accept-fast" (< (- (monotonic-ms) t0) 500) #t)
(assert-eq "cancel-accept-sym" r-acc 'cancelled)
(fiber:join acc-cancel-f)

(define cli2-f (fiber:spawn (lambda ()
  (define c (tcp-connect "127.0.0.1" port))
  (fiber:sleep 300)
  (tcp-close c))))
(define srv2-fd (tcp-accept-timeout-ms lfd 2000))

(define recv-cancel-f (fiber:spawn (lambda ()
  (channel:send ch-cancel (tcp-recv srv2-fd 64)))))
(fiber:sleep 30)
(define t1 (monotonic-ms))
(assert-eq "cancel-recv-ok" (fiber:cancel recv-cancel-f) #t)
(define r-recv (channel:recv ch-cancel))
(assert-eq "cancel-recv-fast" (< (- (monotonic-ms) t1) 500) #t)
(assert-eq "cancel-recv-sym" r-recv 'cancelled)
(fiber:join recv-cancel-f)

(define wfd-cancel-f (fiber:spawn (lambda ()
  (channel:send ch-cancel (wait-fd srv2-fd 'read -1)))))
(fiber:sleep 30)
(define t2 (monotonic-ms))
(assert-eq "cancel-wait-fd-ok" (fiber:cancel wfd-cancel-f) #t)
(define r-wfd (channel:recv ch-cancel))
(assert-eq "cancel-wait-fd-fast" (< (- (monotonic-ms) t2) 500) #t)
(assert-eq "cancel-wait-fd-sym" r-wfd 'cancelled)
(fiber:join wfd-cancel-f)

(tcp-close srv2-fd)
(fiber:join cli2-f)
(tcp-close lfd)

(set! hb-stop #t)
(fiber:join hb-f)
(display "NONBLOCK_IO_SUITE_OK\n")
"""


def _run_aura(args: list[str], source: str, env_extra: dict[str, str] | None = None,
              timeout: float = 30.0) -> subprocess.CompletedProcess[str]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
        f.write(source)
        path = f.name
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env["AURA_PIPELINE_STRICT"] = "0"
    if env_extra:
        env.update(env_extra)
    try:
        cmd = [str(AURA_BIN)] + [a.replace("{PATH}", path) for a in args]
        return subprocess.run(cmd, capture_output=True, text=True, env=env, timeout=timeout)
    finally:
        os.unlink(path)


class TestNonBlockingSchedulerIO5716(unittest.TestCase):
    def test_scheduler_io_timeout_binary_and_cancel(self) -> None:
        p = _run_aura(["--serve-async-bench", "{PATH}", "--worker-threads=1"], _FUNC_SUITE_SRC)
        self.assertEqual(p.returncode, 0, f"stdout:\n{p.stdout}\nstderr:\n{p.stderr}")
        self.assertIn("NONBLOCK_IO_SUITE_OK", p.stdout)

    def test_cli_script_mode_socket_semantics(self) -> None:
        p = _run_aura(["--load", "{PATH}"], _FUNC_SUITE_SRC)
        self.assertEqual(p.returncode, 0, f"stdout:\n{p.stdout}\nstderr:\n{p.stderr}")
        self.assertIn("NONBLOCK_IO_SUITE_OK", p.stdout)

        # Also verify top-level (non-fiber) script socket round-trip works.
        top_src = r"""
(require "std/socket")
(define lfd (tcp-listen 0 "127.0.0.1"))
(define port (tcp-local-port lfd))
(define c (tcp-connect "127.0.0.1" port))
(define s (tcp-accept-timeout-ms lfd 1000))
(tcp-send c "hello-top")
(define got (tcp-recv-timeout s 64 1000))
(tcp-close s)
(tcp-close c)
(tcp-close lfd)
(display (string-append "TOP=" got "\n"))
"""
        p2 = _run_aura(["--load", "{PATH}"], top_src)
        self.assertEqual(p2.returncode, 0, f"stdout:\n{p2.stdout}\nstderr:\n{p2.stderr}")
        self.assertIn("TOP=hello-top", p2.stdout)

    def test_single_worker_idle_connections_heartbeat_jitter(self) -> None:
        target = 500
        with tempfile.TemporaryDirectory() as tmp:
            port_file = Path(tmp) / "srv.port"
            hb_file = Path(tmp) / "srv.hb"
            srv_file = Path(tmp) / "srv.aura"
            srv_file.write_text(f"""
(require "std/socket")
(require "std/fs")
(define target {target})
(define lfd (tcp-listen 0 "127.0.0.1"))
(define port (tcp-local-port lfd))
(write-file "{port_file}" (format "~a" port))
(define accepted 0)
(define active 0)
(define closed 0)
(define max-jitter 0)
(define samples 0)
(define (spawn-conn cfd)
  (fiber:spawn (lambda ()
    (set! active (+ active 1))
    (wait-fd cfd 'read -1)
    (tcp-recv-timeout cfd 64 100)
    (tcp-close cfd)
    (set! active (- active 1))
    (set! closed (+ closed 1)))))
(define hb-f (fiber:spawn (lambda ()
  (while (< active target) (fiber:sleep 15))
  (fiber:sleep 50)
  (define prev (monotonic-ms))
  (define now 0)
  (define dt 0)
  (define diff 0)
  (while (< samples 15)
    (fiber:sleep 20)
    (set! now (monotonic-ms))
    (set! dt (- now prev))
    (set! prev now)
    (set! diff (if (>= dt 20) (- dt 20) (- 20 dt)))
    (if (> diff max-jitter) (set! max-jitter diff))
    (set! samples (+ samples 1)))
  (write-file "{hb_file}" (format "OK active=~a jitter=~a" active max-jitter)))))
(define cfd ())
(while (< accepted target)
  (set! cfd (tcp-accept-timeout-ms lfd 10000))
  (if (not (null? cfd))
      (begin (set! accepted (+ accepted 1)) (spawn-conn cfd))
      (error "accept timeout")))
(fiber:join hb-f)
(tcp-close lfd)
(define t0 (monotonic-ms))
(while (and (< closed target) (< (- (monotonic-ms) t0) 10000))
  (fiber:sleep 20))
(display (format "DRAIN closed=~a active=~a\\n" closed active))
""")
            env = dict(os.environ)
            env["AURA_SANDBOX"] = "off"
            proc = subprocess.Popen(
                [str(AURA_BIN), "--serve-async-bench", str(srv_file), "--worker-threads=1"],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
            )
            socks: list[socket.socket] = []
            try:
                deadline = time.monotonic() + 10.0
                port = None
                while time.monotonic() < deadline:
                    if proc.poll() is not None:
                        self.fail(f"server exited early: {proc.stdout.read()}")
                    if port_file.exists() and port_file.read_text().strip().isdigit():
                        port = int(port_file.read_text().strip())
                        break
                    time.sleep(0.02)
                self.assertIsNotNone(port, "server did not publish port")

                for _ in range(target):
                    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    s.connect(("127.0.0.1", port))
                    socks.append(s)

                hb_deadline = time.monotonic() + 15.0
                hb_txt = ""
                while time.monotonic() < hb_deadline:
                    if proc.poll() is not None:
                        self.fail(f"server exited before heartbeat: {proc.stdout.read()}")
                    if hb_file.exists():
                        hb_txt = hb_file.read_text().strip()
                        if hb_txt:
                            break
                    time.sleep(0.02)

                # Verify single-worker thread count (not per-connection OS threads).
                status_path = Path(f"/proc/{proc.pid}/status")
                if status_path.exists():
                    for ln in status_path.read_text().splitlines():
                        if ln.startswith("Threads:"):
                            threads = int(ln.split()[1])
                            self.assertLessEqual(threads, 8, f"too many OS threads: {threads}")
                            break

                self.assertIn(f"active={target}", hb_txt, f"bad heartbeat: {hb_txt}")
                jitter = int(hb_txt.split("jitter=")[1])
                self.assertLessEqual(jitter, 15, f"excessive heartbeat jitter: {jitter}ms")
            finally:
                for s in socks:
                    try:
                        s.close()
                    except OSError:
                        pass

            out, _ = proc.communicate(timeout=15)
            self.assertEqual(proc.returncode, 0, f"server output:\n{out}")
            self.assertIn(f"DRAIN closed={target} active=0", out)

    def test_wait_fd_requires_network_capability(self) -> None:
        src = '(require "std/socket")\n(display (wait-fd 0 \'read 0))\n'
        with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as f:
            f.write(src)
            path = f.name
        try:
            env = dict(os.environ)
            env.pop("AURA_SANDBOX", None)
            p = subprocess.run(
                [str(AURA_BIN), "--load", path],
                capture_output=True,
                text=True,
                env=env,
                timeout=15,
            )
            combined = p.stdout + p.stderr
            self.assertTrue(
                p.returncode != 0 or "effect-denied" in combined or "network" in combined,
                f"expected network capability denial, got rc={p.returncode}: {combined}",
            )
        finally:
            os.unlink(path)


if __name__ == "__main__":
    unittest.main()
