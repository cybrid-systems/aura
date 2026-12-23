#!/usr/bin/env python3
"""Issue #6037: adaptive cold-start warmup benchmark.

Runs the same compute script twice with a private AURA_JIT_CACHE_DIR and
reports process wall time plus the persistent-cache hit/miss counters.
"""

from __future__ import annotations

import json
import os
import resource
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
AURA = ROOT / "build" / "aura"
WORKLOAD = ROOT / "tests" / "bench" / "adaptive_coldstart.aura"


def child_cpu_s() -> float:
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def run_once(cache_dir: Path) -> tuple[float, float, dict[str, int]]:
    env = os.environ.copy()
    env["AURA_SANDBOX"] = "off"
    env["AURA_JIT_CACHE_DIR"] = str(cache_dir)
    source = WORKLOAD.read_text(encoding="utf-8")
    source += '\n(let ((s (stats:get "jit:adaptive")))\n'
    source += '  (display "|") (display (hash-ref s "adaptive-disk-hits" 0))\n'
    source += '  (display " ") (display (hash-ref s "adaptive-disk-misses" 0)) (newline))\n'
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
        fh.write(source)
        path = fh.name
    try:
        cpu0 = child_cpu_s()
        t0 = time.perf_counter()
        proc = subprocess.run(
            [str(AURA), "--quiet", "--preset", "dev", path],
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(60),
            env=env,
        )
        elapsed = time.perf_counter() - t0
        cpu = max(0.0, child_cpu_s() - cpu0)
    finally:
        os.unlink(path)
    if proc.returncode != 0:
        raise SystemExit(f"aura failed rc={proc.returncode}: {proc.stderr[-400:]}")
    stats = {"hits": 0, "misses": 0}
    for line in proc.stdout.splitlines():
        if line.startswith("|"):
            parts = line[1:].split()
            if len(parts) == 2:
                stats["hits"] = int(parts[0])
                stats["misses"] = int(parts[1])
    return elapsed, cpu, stats


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        cache_dir = Path(td) / "jit-cache"
        cold, cold_cpu, cold_stats = run_once(cache_dir)
        warm, warm_cpu, warm_stats = run_once(cache_dir)
    report = {
        "cold_ms": round(cold * 1000, 1),
        "warm_ms": round(warm * 1000, 1),
        "ratio": round(warm / cold, 3) if cold > 0 else 0.0,
        "cold_cpu_ms": round(cold_cpu * 1000, 1),
        "warm_cpu_ms": round(warm_cpu * 1000, 1),
        "cpu_ratio": round(warm_cpu / cold_cpu, 3) if cold_cpu > 0 else 0.0,
        "cold_stats": cold_stats,
        "warm_stats": warm_stats,
    }
    print(json.dumps(report, sort_keys=True))
    # Gate on child CPU time: shared CI runners make wall time jittery when
    # other jobs contend for the CPU, while the compile-vs-object-load work
    # ratio stays stable.
    if "--gate" in sys.argv and not (warm_stats["hits"] > 0 and report["cpu_ratio"] <= 0.5):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
