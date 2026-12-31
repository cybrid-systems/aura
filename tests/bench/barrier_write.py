#!/usr/bin/env python3
"""Issue #5736: write-barrier cost, measured on one binary.

The flag word (g_aura_gc_barrier_flags) is the only difference between an
idle write and a write under marking: the same primitive loads it once and
takes the SATB slow path when the bit is set. AURA_GC_BARRIER_FORCE_SATB sets
that bit with no marking cycle (the recorder early-returns while inactive), so
the two runs differ only in the barrier's own dispatch.

Reported:
  ns/set idle            loop + load + store, flag clear
  ns/set flag-set        the same, slow path taken every write
  dispatch delta         flag-set minus idle, per write
  dispatch share         delta / idle (the write-heavy reference target is 15%)
  ns/ref                 loop + dispatch with no store and no barrier

The idle fast path itself (one acquire load + test) is inside both runs; the
published idle figure is therefore an upper bound of "flag load + branch",
which is what the AC means by <1% on compiled writes.

Usage:
  python3 tests/bench/barrier_write.py
  python3 tests/bench/barrier_write.py --verbose
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

import wait_utils

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent / "barrier_write.aura"
AURA = Path(os.environ.get("AURA_BIN") or ROOT / "build" / "aura")

ITERS = int(os.environ.get("BW_ITERS", "2000000"))
MAX_DISPATCH_SHARE = 15.0


def run(force_satb: bool, iters: int = ITERS) -> dict:
    env = dict(os.environ)
    env["BW_ITERS"] = str(iters)
    env.setdefault("AURA_SANDBOX", "off")
    env.setdefault("AURA_PIPELINE_STRICT", "0")
    env.pop("AURA_GC_VERIFY", None)
    if force_satb:
        env["AURA_GC_BARRIER_FORCE_SATB"] = "1"
    else:
        env.pop("AURA_GC_BARRIER_FORCE_SATB", None)
    proc = subprocess.run(
        [str(AURA), "--grant", "mutate", str(BENCH)],
        capture_output=True,
        text=True,
        env=env,
        timeout=wait_utils.scaled_timeout(600),
    )
    if proc.returncode != 0:
        raise SystemExit(f"bench failed ({proc.returncode})\n{proc.stderr[-2000:]}")
    for line in reversed(proc.stdout.splitlines()):
        line = line.strip()
        if line.startswith("BW {"):
            return json.loads(line[3:])
    raise SystemExit(f"no BW line\n{proc.stdout[-1000:]}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()
    if not AURA.exists():
        print(f"missing {AURA}; build first", file=sys.stderr)
        return 2

    idle = run(False)
    satb = run(True)
    if idle["barrier_flags"] & 1:
        print("FAIL: the idle run has the SATB bit set", file=sys.stderr)
        return 2
    if not (satb["barrier_flags"] & 1):
        print("FAIL: AURA_GC_BARRIER_FORCE_SATB did not set the bit", file=sys.stderr)
        return 2

    delta = satb["ns_per_set"] - idle["ns_per_set"]
    share = 100.0 * delta / idle["ns_per_set"] if idle["ns_per_set"] > 0 else 0.0
    ok = share <= MAX_DISPATCH_SHARE
    print(
        f"write: idle {idle['ns_per_set']:.2f} ns  flag-set {satb['ns_per_set']:.2f} ns  "
        f"dispatch {delta:+.2f} ns ({share:+.1f}% of a write)"
    )
    print(
        f"reference (no store, no barrier): {idle['ns_per_ref']:.2f} ns  "
        f"store+barrier share {100.0 * (idle['ns_per_set'] - idle['ns_per_ref']) / idle['ns_per_set']:.1f}%"
    )
    if not ok:
        print(
            f"FAIL: barrier dispatch is {share:.1f}% of a write, above the {MAX_DISPATCH_SHARE:.0f}% "
            "write-heavy reference target",
            file=sys.stderr,
        )
    if args.verbose:
        print(json.dumps({"idle": idle, "satb": satb}, indent=2))
    print("GATE OK" if ok else "GATE FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
