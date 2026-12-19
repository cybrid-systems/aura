#!/usr/bin/env python3
"""Issue #6037: adaptive cold-start warmup benchmark.

Runs the same compute script twice with a private AURA_JIT_CACHE_DIR and
reports process wall time plus the persistent-cache hit/miss counters.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
AURA = ROOT / "build" / "aura"
WORKLOAD = ROOT / "tests" / "bench" / "adaptive_coldstart.aura"


def run_once(cache_dir: Path) -> tuple[float, dict[str, int]]:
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
        t0 = time.perf_counter()
        proc = subprocess.run(
            [str(AURA), "--quiet", "--preset", "dev", path],
            capture_output=True,
            text=True,
            timeout=60,
            env=env,
        )
        elapsed = time.perf_counter() - t0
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
    return elapsed, stats


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        cache_dir = Path(td) / "jit-cache"
        cold, cold_stats = run_once(cache_dir)
        warm, warm_stats = run_once(cache_dir)
    report = {
        "cold_ms": round(cold * 1000, 1),
        "warm_ms": round(warm * 1000, 1),
        "ratio": round(warm / cold, 3) if cold > 0 else 0.0,
        "cold_stats": cold_stats,
        "warm_stats": warm_stats,
    }
    print(json.dumps(report, sort_keys=True))
    if "--gate" in sys.argv and not (warm_stats["hits"] > 0 and report["ratio"] <= 0.5):
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
