#!/usr/bin/env python3
"""Issue #5876: fan-in rebind cost.

A same-signature mutate:rebind of a define referenced by N callers must not
re-lower the caller fan-in. The probe builds N callers and times REPS rebinds
in one process; the ceiling is deliberately loose (CI hosts vary) but far
below the 4.3 s / 2000-caller regression this bench was added for.

Usage:
  python3 tests/bench/rebind_fanin.py
  RF_N=4000 RF_REP=2 python3 tests/bench/rebind_fanin.py --max-ms 500
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BENCH = Path(__file__).resolve().parent / "rebind_fanin.aura"
AURA = Path(os.environ.get("AURA_BIN") or ROOT / "build" / "aura")

N = int(os.environ.get("RF_N", "2000"))
REPS = int(os.environ.get("RF_REP", "3"))
DEFAULT_MAX_MS = 150.0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--max-ms", type=float, default=float(os.environ.get("RF_MAX_MS", DEFAULT_MAX_MS)))
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not AURA.is_file():
        print(f"skip: {AURA} not built", file=sys.stderr)
        return 0

    env = dict(os.environ, RF_N=str(N), RF_REP=str(REPS))
    proc = subprocess.run(
        [str(AURA), "--preset", "dev", str(BENCH)],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
    )
    out = proc.stdout + proc.stderr
    if args.verbose:
        print(out)
    if proc.returncode != 0:
        print(f"FAIL: aura exited {proc.returncode}", file=sys.stderr)
        return 1

    m = re.search(r"rebind-ms-per=([0-9.]+)", out)
    if not m:
        print("FAIL: rebind-ms-per not found", file=sys.stderr)
        return 1
    per = float(m.group(1))
    print(f"rebind fan-in: callers={N} reps={REPS} ms/rebind={per:.1f} (max {args.max_ms:.1f})")
    if per > args.max_ms:
        print("FAIL: fan-in rebind exceeded the ceiling", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
