#!/usr/bin/env python3
"""Measure closed-state (AURA_LIFECYCLE=0) vs enabled lifecycle overhead.

Rows:
* interpreter hot loop (AURA_TIER_JIT=0) and --jit hot loop, ns/iteration;
* mutate:rebind steady-state ms/rebind on the fan-in probe (target <= 5 ms);
* process startup median (ms) on an empty program.
"""

from __future__ import annotations

import argparse
import os
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
AURA = Path(os.environ.get("AURA_BIN") or ROOT / "build" / "aura")
LOOP = Path(__file__).resolve().parent / "lifecycle_overhead.aura"
REBIND = Path(__file__).resolve().parent / "rebind_fanin.aura"


def run_once(args: list[str], env_extra: dict[str, str], timeout: int = 120) -> tuple[float, str]:
    env = dict(os.environ)
    env["AURA_SANDBOX"] = "off"
    env.update(env_extra)
    start = time.perf_counter()
    proc = subprocess.run(
        [str(AURA), "--quiet", "--preset", "dev", *args],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    elapsed = time.perf_counter() - start
    if proc.returncode != 0:
        raise RuntimeError(f"aura failed rc={proc.returncode}: {proc.stderr[-400:]}")
    return elapsed, proc.stdout


def measure_loop(iterations: int, env_extra: dict[str, str], mode_args: list[str], reps: int) -> tuple[float, float]:
    off: list[float] = []
    on: list[float] = []
    for i in range(reps):
        order = ("0", "1") if i % 2 == 0 else ("1", "0")
        for sw in order:
            elapsed, _ = run_once(
                [*mode_args, str(LOOP)], {**env_extra, "LIFE_ITERS": str(iterations), "AURA_LIFECYCLE": sw}, timeout=180
            )
            (off if sw == "0" else on).append(elapsed)
    return statistics.median(off), statistics.median(on)


def measure_rebind(reps: int) -> tuple[float, float]:
    vals: dict[str, float] = {}
    for sw in ("0", "1"):
        env = dict(os.environ, AURA_SANDBOX="off", AURA_LIFECYCLE=sw, RF_N="200", RF_REP=str(reps))
        proc = subprocess.run(
            [str(AURA), "--quiet", "--preset", "dev", str(REBIND)],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=180,
        )
        out = proc.stdout + proc.stderr
        if proc.returncode != 0:
            raise RuntimeError(f"rebind probe failed: {out[-400:]}")
        match = re.search(r"rebind-ms-per=([0-9.]+)", out)
        if not match:
            raise RuntimeError(f"rebind-ms-per missing: {out[-300:]}")
        vals[sw] = float(match.group(1))
    return vals["0"], vals["1"]


def measure_startup(reps: int) -> tuple[float, float]:
    with tempfile.NamedTemporaryFile("w", suffix=".aura", delete=False) as fh:
        fh.write("(display 0) (newline)\n")
        empty = fh.name
    try:
        samples: dict[str, list[float]] = {"0": [], "1": []}
        for i in range(reps):
            for sw in ("0", "1") if i % 2 == 0 else ("1", "0"):
                elapsed, _ = run_once([empty], {"AURA_LIFECYCLE": sw}, timeout=60)
                samples[sw].append(elapsed)
        return statistics.median(samples["0"]) * 1000.0, statistics.median(samples["1"]) * 1000.0
    finally:
        Path(empty).unlink(missing_ok=True)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--iters", type=int, default=1_000_000)
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--rebind-reps", type=int, default=300)
    args = parser.parse_args()
    if not AURA.is_file():
        print(f"skip: {AURA} not built", file=sys.stderr)
        return 0

    interp_off, interp_on = measure_loop(args.iters, {"AURA_TIER_JIT": "0"}, [], args.reps)
    jit_off, jit_on = measure_loop(
        args.iters, {"AURA_TIER_JIT_HOT": "2", "AURA_TIER_JIT_SYNC": "1"}, ["--jit"], args.reps
    )
    rebind_off, rebind_on = measure_rebind(args.rebind_reps)
    start_off, start_on = measure_startup(args.reps)
    ns = 1.0e9 / args.iters
    print(f"lifecycle off/on: iters={args.iters} reps={args.reps} rebind_reps={args.rebind_reps}")
    print(
        f"interp: off={interp_off:.3f}s ({interp_off * ns:.1f} ns/iter) on={interp_on:.3f}s ({interp_on * ns:.1f} ns/iter) delta={((interp_on / interp_off) - 1) * 100:+.2f}%"
    )
    print(
        f"jit:    off={jit_off:.3f}s ({jit_off * ns:.1f} ns/iter) on={jit_on:.3f}s ({jit_on * ns:.1f} ns/iter) delta={((jit_on / jit_off) - 1) * 100:+.2f}%"
    )
    print(f"rebind: off={rebind_off:.1f} ms/rebind on={rebind_on:.1f} ms/rebind (target <=5 ms)")
    print(f"startup: off={start_off:.2f} ms on={start_on:.2f} ms delta={((start_on / start_off) - 1) * 100:+.2f}%")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
