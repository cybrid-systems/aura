#!/usr/bin/env python3
"""Issue #5741: allocation gate for persistent (structural-sharing) state.

Runs tests/bench/imm_shared_state.aura in three modes and checks the two
acceptance numbers from the issue:

  AC "the #5732 reproduction allocates at least 50% less per loop":
      the rebuild-a-fresh-hash path vs the ihash-set-the-one-changed-entry
      path (the #5732 runner changes one field per tick, so the other 59
      entries stay shared). The worst case where all 60 entries change is
      also measured and reported, not gated. The persistent path's bill
      includes the native arena bytes it owns
      (gc-immutable-hash-arena-bytes), because those are real allocations
      even though they are not on the tracing heap.

  AC "a single-key update on a 1,000,000-key hash allocates like a
     1,000-key one": allocation is a function of path depth, not map size.
     The check allows up to MAX_UPDATE_SCALE because 1M keys is one trie
     level deeper than 1k, which the AC explicitly permits.

Usage:
  python3 tests/bench/imm_shared_state.py
  python3 tests/bench/imm_shared_state.py --verbose
  AURA_BIN=build/aura python3 tests/bench/imm_shared_state.py
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent / "imm_shared_state.aura"
AURA = Path(os.environ.get("AURA_BIN") or ROOT / "build" / "aura")

KEYS = 60
TICKS = 300
SMALL_KEYS = 1_000
BIG_KEYS = 1_000_000
MAX_RATIO = 0.5
# One update allocates the path: leaf + one branch per trie level. 32-way
# branching means 1k keys is 2 levels and 1,000,000 is 4, so a constant
# result is not expected — a result that follows log32(n) is. Measured
# 464 B (1k) vs 844 B (1M); 3x leaves room for an extra level plus slack.
MAX_UPDATE_SCALE = 3.0


def run(mode: str, keys: int, ticks: int, timeout: float = 600.0) -> dict:
    env = dict(os.environ)
    env["ISS_MODE"] = mode
    env["ISS_KEYS"] = str(keys)
    env["ISS_TICKS"] = str(ticks)
    env.setdefault("AURA_SANDBOX", "off")
    env.setdefault("AURA_PIPELINE_STRICT", "0")
    proc = subprocess.run(
        [str(AURA), str(BENCH)],
        capture_output=True,
        text=True,
        env=env,
        timeout=timeout,
    )
    if proc.returncode != 0:
        raise SystemExit(f"{mode}: exit {proc.returncode}\n{proc.stderr[-2000:]}")
    for line in reversed(proc.stdout.splitlines()):
        line = line.strip()
        if line.startswith("ISS {") and line.endswith("}"):
            doc = json.loads(line[4:])
            doc.setdefault("mode", mode)
            return doc
    raise SystemExit(f"{mode}: no ISS line in stdout\n{proc.stdout[-2000:]}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not AURA.exists():
        print(f"missing {AURA}; build first", file=sys.stderr)
        return 2

    mutable = run("mutable", KEYS, TICKS)
    persistent = run("persistent-one", KEYS, TICKS)
    persistent_all = run("persistent", KEYS, TICKS)

    # The mutable path never touches the persistent arena, so its bill is
    # the cumulative allocation delta alone. The persistent path's bill is
    # its own allocation delta plus the native arena bytes it grew.
    mutable_bytes = max(0, mutable["alloc_bytes"])
    persistent_bytes = max(0, persistent["alloc_bytes"]) + max(0, persistent["imm_bytes"])
    persistent_all_bytes = max(0, persistent_all["alloc_bytes"]) + max(0, persistent_all["imm_bytes"])
    if mutable_bytes <= 0:
        print(f"mutable path reported no allocation: {mutable}", file=sys.stderr)
        return 2
    ratio = persistent_bytes / mutable_bytes

    small = run("update-cost", SMALL_KEYS, 1)
    big = run("update-cost", BIG_KEYS, 1)
    update_scale = big["update_bytes"] / max(1, small["update_bytes"])

    ok = True
    print(
        f"state update: rebuild {mutable_bytes} B "
        f"({mutable_bytes / TICKS:.0f} B/tick) vs persistent {persistent_bytes} B "
        f"({persistent_bytes / TICKS:.0f} B/tick) -> ratio {ratio:.2f}"
    )
    if ratio > MAX_RATIO:
        print(f"FAIL: persistent path must allocate <= {MAX_RATIO:.0%} of the rebuild path", file=sys.stderr)
        ok = False
    print(
        f"all-entries-worst-case: {persistent_all_bytes} B "
        f"({persistent_all_bytes / TICKS:.0f} B/tick), ratio {persistent_all_bytes / mutable_bytes:.2f}"
    )
    print(f"gc cycles in window: rebuild {mutable['gc_cycles']} vs persistent {persistent['gc_cycles']}")
    if persistent["gc_cycles"] > mutable["gc_cycles"]:
        print("FAIL: the persistent path must not collect more often than the rebuild path", file=sys.stderr)
        ok = False
    print(
        f"single-key update: {SMALL_KEYS} keys {small['update_bytes']} B vs "
        f"{BIG_KEYS} keys {big['update_bytes']} B -> scale {update_scale:.2f}"
    )
    if update_scale > MAX_UPDATE_SCALE:
        print(
            f"FAIL: one update must not scale with key count "
            f"(>{MAX_UPDATE_SCALE:.1f}x from {SMALL_KEYS} to {BIG_KEYS} keys)",
            file=sys.stderr,
        )
        ok = False
    if args.verbose:
        print(
            json.dumps(
                {
                    "mutable": mutable,
                    "persistent_one": persistent,
                    "persistent_all": persistent_all,
                    "small": small,
                    "big": big,
                },
                indent=2,
            )
        )
    print("GATE OK" if ok else "GATE FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
