#!/usr/bin/env python3
"""Issue #5820: A/B the two package-capability performance gates on one host.

Interleaves runs of two aura binaries (rotating order each round) so host
speed drift hits both sides alike (#5487), then prints per-binary medians
and p90s:

  multi4  max GC stop (gc_stw total, ms) per run, k0 = AURA_FIBER_PRIVATE_HEAP=0,
          k1 = AURA_FIBER_PRIVATE_HEAP=1   (tests/bench/pkgcaps/multi4.aura)
  ping    aura-redis server, 5 connections x --ping-rounds PINGs, ops/s
          (needs an aura-redis checkout; skipped without --redis)

Usage:
  python3 tests/bench/pkgcaps_ab.py --base /path/base/aura --head build/aura \
      [--rounds 6] [--redis /path/aura-redis] [--ping-rounds 1500]

Thresholds and rationale: docs/performance-gates.md (package capability).
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
MULTI4 = ROOT / "tests" / "bench" / "pkgcaps" / "multi4.aura"
sys.path.insert(0, str(ROOT / "tests" / "bench"))


def p90(values: list[float]) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(round(0.9 * (len(ordered) - 1))))]


def multi4_max_pause_ms(aura: Path, private_heap: str) -> float:
    with tempfile.TemporaryDirectory() as tmp:
        trace = Path(tmp) / "gc.jsonl"
        env = dict(os.environ, AURA_SANDBOX="off", AURA_GC_TRACE=str(trace), AURA_FIBER_PRIVATE_HEAP=private_heap)
        done = subprocess.run(
            [str(aura), "--quiet", str(MULTI4)],
            env=env,
            capture_output=True,
            text=True,
            timeout=wait_utils.scaled_timeout(600),
        )
        if done.returncode != 0:
            raise RuntimeError(f"{aura} multi4 failed: {done.stderr[-2000:]}")
        worst = 0.0
        if trace.exists():
            for line in trace.read_text(encoding="utf-8", errors="replace").splitlines():
                with contextlib.suppress(ValueError):
                    event = json.loads(line)
                    if event.get("event") == "gc_stw" and event.get("phase") == "total":
                        worst = max(worst, float(event.get("dur_us", 0)) / 1000.0)
        return worst


def ping_ops(aura: Path, redis: Path, rounds: int) -> float:
    import fiber_redis_rss  # noqa: PLC0415 (bench helper, same directory)

    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        fiber_redis_rss.run(redis, str(aura), rounds)
    last = buf.getvalue().strip().splitlines()[-1]
    return float(last.split(",")[-1])


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--base", type=Path, required=True)
    parser.add_argument("--head", type=Path, default=ROOT / "build" / "aura")
    parser.add_argument("--rounds", type=int, default=6)
    parser.add_argument("--redis", type=Path)
    parser.add_argument("--ping-rounds", type=int, default=1500)
    args = parser.parse_args()
    sides = {"base": args.base, "head": args.head}
    data: dict[str, dict[str, list[float]]] = {name: {"k0": [], "k1": [], "ping": []} for name in sides}
    for rnd in range(args.rounds):
        order = list(sides) if rnd % 2 == 0 else list(reversed(sides))
        for name in order:
            data[name]["k0"].append(multi4_max_pause_ms(sides[name], "0"))
            data[name]["k1"].append(multi4_max_pause_ms(sides[name], "1"))
            if args.redis:
                data[name]["ping"].append(ping_ops(sides[name], args.redis, args.ping_rounds))
        print(f"round {rnd + 1}/{args.rounds} done", file=sys.stderr, flush=True)
    print("| build | k0 median | k0 p90 | k1 median | k1 p90 | 5-conn PING ops/s (min–max) |")
    print("|---|---|---|---|---|---|")
    for name, series in data.items():
        ping = f"{min(series['ping']):.0f}–{max(series['ping']):.0f}" if series["ping"] else "skipped"
        print(
            f"| {name} (n={args.rounds}) | {statistics.median(series['k0']):.1f} | {p90(series['k0']):.1f} | "
            f"{statistics.median(series['k1']):.1f} | {p90(series['k1']):.1f} | {ping} |"
        )
    print(json.dumps(data))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
