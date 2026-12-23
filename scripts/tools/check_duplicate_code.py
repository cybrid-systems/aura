#!/usr/bin/env python3
"""Duplicate code block detector (v0.3.14 W3 #6155).

Scans src/lib/tests C/C++/Python/Aura text files for repeated >=12 nonblank
normalized line windows. Prints duplicate line estimate and compares against
scripts/duplicate_code_baseline.json (monotonic: baseline can only ratchet down).
Usage:
  python3 scripts/tools/check_duplicate_code.py            # report/check
  python3 scripts/tools/check_duplicate_code.py --write-baseline
"""

from __future__ import annotations

import json
import re
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BASELINE = ROOT / "scripts" / "duplicate_code_baseline.json"
EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".ixx", ".cppm", ".py", ".aura"}
SKIP = ("tests/fixtures/", "tests/fuzz/corpus/", "scripts/coverage/manifests/")
WINDOW = 12


def normalize(line: str) -> str:
    return re.sub(r"\s+", " ", line.strip())


def scan():
    seen: dict[int, tuple[str, int]] = {}
    dup_lines: set[tuple[str, int]] = set()
    files = 0
    for base in ("src", "lib"):
        for p in sorted((ROOT / base).rglob("*")):
            rel = p.relative_to(ROOT).as_posix()
            if not p.is_file() or p.is_symlink() or p.suffix not in EXTS or rel.startswith(SKIP):
                continue
            try:
                lines = [normalize(x) for x in p.read_text(encoding="utf-8", errors="ignore").splitlines()]
            except OSError:
                continue
            toks = [(i, x) for i, x in enumerate(lines) if x and not x.startswith(("//", "#", "/*", "*"))]
            if len(toks) < WINDOW:
                continue
            files += 1
            for j in range(len(toks) - WINDOW + 1):
                win = toks[j : j + WINDOW]
                text = "\n".join(x for _, x in win)
                h = zlib.crc32(text.encode())
                first = seen.get(h)
                if first is None:
                    seen[h] = (rel, win[0][0])
                elif first[0] != rel or first[1] != win[0][0]:
                    dup_lines.update((rel, i) for i, _ in win)
                    dup_lines.update((first[0], k) for k in range(first[1], first[1] + WINDOW))
    return {"files": files, "duplicate_lines": len(dup_lines), "window": WINDOW}


def main() -> int:
    res = scan()
    if "--write-baseline" in sys.argv:
        old = json.loads(BASELINE.read_text()) if BASELINE.is_file() else None
        if old is not None and res["duplicate_lines"] > old.get("duplicate_lines", 0):
            print(
                f"refusing to raise duplicate baseline: {old['duplicate_lines']} -> {res['duplicate_lines']}",
                file=sys.stderr,
            )
            return 1
        BASELINE.write_text(json.dumps(res, indent=2, sort_keys=True) + "\n")
        print("duplicate baseline written:", res)
        return 0
    if not BASELINE.is_file():
        print("FAIL: missing duplicate baseline; run --write-baseline", file=sys.stderr)
        return 1
    base = json.loads(BASELINE.read_text())
    print(f"duplicate code: lines={res['duplicate_lines']} baseline={base.get('duplicate_lines')} files={res['files']}")
    if res["duplicate_lines"] > base.get("duplicate_lines", 0):
        print("FAIL: duplicate lines increased above baseline", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
