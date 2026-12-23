"""Single-worker idle TCP fan-in and 20 ms heartbeat from #5716."""

import contextlib
import os
import resource
import socket
import subprocess
import tempfile
import time
from pathlib import Path

import wait_utils


def wait_for_file(path, proc, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"heartbeat server exited ({proc.returncode}): {proc.stdout.read()[-800:]}")
        if path.exists():
            value = path.read_text().strip()
            if value:
                return value
        wait_utils.pause_for(0.02)
    raise TimeoutError(f"timed out waiting for {path.name}")


def measure_heartbeat(target, aura):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    # Each parked connection owns a socket and a scheduler eventfd.
    needed = 2 * target + 128
    if hard != resource.RLIM_INFINITY and hard <= 2 * target:
        raise ValueError(f"{target} idle connections need RLIMIT_NOFILE >= {needed} (hard limit {hard})")
    if soft != resource.RLIM_INFINITY and soft < needed:
        resource.setrlimit(
            resource.RLIMIT_NOFILE, (needed if hard == resource.RLIM_INFINITY else min(needed, hard), hard)
        )
    with tempfile.TemporaryDirectory() as tmp:
        port_file = Path(tmp) / "srv.port"
        hb_file = Path(tmp) / "srv.hb"
        srv_file = Path(tmp) / "srv.aura"
        drain_seconds = max(10, target // 40)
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
(while (and (< closed target) (< (- (monotonic-ms) t0) {drain_seconds * 1000}))
  (fiber:sleep 20))
(display (format "DRAIN closed=~a active=~a\\n" closed active))
""")
        env = dict(os.environ, AURA_SANDBOX="off")
        with subprocess.Popen(
            [aura, "--serve-async-bench", str(srv_file), "--worker-threads=1"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        ) as proc:
            try:
                port = int(wait_for_file(port_file, proc, 15))
                with contextlib.ExitStack() as clients:
                    for _ in range(target):
                        clients.enter_context(
                            socket.create_connection(("127.0.0.1", port), timeout=wait_utils.scaled_timeout(15))
                        )
                    fields = wait_for_file(hb_file, proc, 60).split()
                    if fields[:2] != ["OK", f"active={target}"]:
                        raise ValueError(f"incomplete fan-in: {fields}")
                    jitter = int(fields[2].removeprefix("jitter="))
                    status = Path(f"/proc/{proc.pid}/status")
                    if status.exists():
                        threads = next(
                            int(x.split()[1]) for x in status.read_text().splitlines() if x.startswith("Threads:")
                        )
                        if threads > 8:
                            raise ValueError(f"too many OS threads: {threads}")
                output, _ = proc.communicate(timeout=drain_seconds + 10)
                if proc.returncode or f"DRAIN closed={target} active=0" not in output:
                    raise ValueError(f"incomplete drain ({proc.returncode}): {output[-800:]}")
                return jitter
            finally:
                if proc.poll() is None:
                    proc.kill()
