#!/usr/bin/env python3

"""Measure Linux RSS and throughput with five long-lived aura-redis client fibers.

Usage: python3 tests/bench/fiber_redis_rss.py /path/to/aura-redis [--aura build/aura]
The comparison for #5761 used aura-redis c66ba65 and 1,500 PINGs per connection.
"""

import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]


def rss_kib(pid):
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    raise RuntimeError(f"VmRSS unavailable for server {pid}")


def run(repo, aura, rounds):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    address = ("127.0.0.1", port)
    env = dict(
        os.environ,
        AURA_REDIS_PORT=str(port),
        AURA_PATH=str(ROOT / "lib"),
        AURA_RUNTIME_DIR=str(ROOT),
        AURA_SANDBOX="off",
        AURA_PIPELINE_STRICT="0",
    )
    env.pop("AURA_REDIS_SYNC", None)
    with tempfile.TemporaryFile(mode="w+") as log, ExitStack() as stack:
        server = subprocess.Popen([aura, "src/redis/server.aura"], cwd=repo, env=env, stdout=log, stderr=log)
        stack.callback(server.wait)
        stack.callback(server.kill)
        deadline = time.monotonic() + 10
        while True:
            try:
                first = stack.enter_context(socket.create_connection(address, timeout=wait_utils.scaled_timeout(10)))
                break
            except ConnectionRefusedError:
                if server.poll() is not None or time.monotonic() >= deadline:
                    log.seek(0)
                    raise RuntimeError(f"Server failed to start\n{log.read()}") from None
                wait_utils.pause_for(0.05)
        clients = [first]
        for _ in range(4):
            clients.append(
                stack.enter_context(socket.create_connection(address, timeout=wait_utils.scaled_timeout(10)))
            )
        readers = [stack.enter_context(s.makefile("rb")) for s in clients]
        base = rss_kib(server.pid)
        start = time.monotonic()
        print("commands,rss_kib,growth_kib_per_command,commands_per_second")
        print(f"0,{base},0,0")
        for i in range(1, rounds + 1):
            for s in clients:
                s.sendall(b"*1\r\n$4\r\nPING\r\n")
            for reader in readers:
                if reader.readline() != b"+PONG\r\n":
                    raise RuntimeError(f"Invalid PONG at round {i}")
            if i % 500 == 0 or i == rounds:
                n = i * len(clients)
                rss = rss_kib(server.pid)
                print(f"{n},{rss},{(rss - base) / n:.2f},{n / (time.monotonic() - start):.0f}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("repo", type=Path, help="aura-redis checkout")
    parser.add_argument("--aura", type=Path, default=ROOT / "build/aura")
    parser.add_argument("--rounds", type=int, default=1500)
    args = parser.parse_args()
    if not sys.platform.startswith("linux") or args.rounds < 1:
        parser.error("Linux and a positive round count are required")
    run(args.repo, args.aura.resolve(), args.rounds)
