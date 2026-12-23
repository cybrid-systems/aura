#!/usr/bin/env python3
# module: scripts/coverage/modules/dead_metric_fields.py
"""Review 2026-12-10: a CompilerMetrics field must have a writer.

The grouped `engine:metrics` dump is the surface an agent reads to decide what
to evolve next. A field that is declared but never written is worse than a
missing one: `jit_consistency_violations_total = 0` cannot be told apart from
"nothing counts violations", and a `*_wired` flag that is always 0 claims a
surface is connected when it is not.

The check is the WRITE shape, not a mention: the dump emitters take
`&m->field`, so an address-of alone proves nothing. A field counts as wired
only when some translation unit writes it — `->field.fetch_add(...)`,
`->field.store(...)`, `->field = ...`, `->field++` and friends.

  AC1  every field in the generated .inc has a writer somewhere in src/, tests/
       or scripts/ (the declaration file and the .inc do not count)
  AC2  a field declared ahead of its writer must be listed in ALLOW with a
       reason, so the omission is a decision and not an accident
  AC3  a stale ALLOW entry (field no longer dead) fails too
  AC4  exit 1 lists offenders with their family

108 dead fields (scaffold/tui_/render_/terminal_ plus 27 semantic ones such as
jit_consistency_*) were removed when this check was introduced, so the allow
list starts empty and anything new is a hard failure.

Exit 0 = clean.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
INC = ROOT / "src" / "compiler" / "compiler_metrics_fields.inc"
DECL = ROOT / "src" / "compiler" / "observability_metrics.h"

# (field, reason) pairs. Add only when a field is intentionally declared before
# its writer lands; every entry is a promise that the writer is coming.
ALLOW: dict[str, str] = {}

SCAN_GLOBS = (
    "src/**/*.cpp",
    "src/**/*.ixx",
    "src/**/*.hh",
    "src/**/*.h",
    "tests/**/*.cpp",
    "tests/**/*.hpp",
    "tests/**/*.py",
    "scripts/**/*.py",
)

# ->field.<atomic op>(  |  ->field = ...  |  ->field++ / --field
WRITE = re.compile(
    r"(?:->|\.)\s*([A-Za-z_][A-Za-z0-9_]*)\s*"
    r"(?:\.\s*(?:fetch_add|fetch_sub|fetch_or|fetch_and|store|exchange)\s*\(|"
    r"[+\-*/|&^]?=(?!=)|\+\+|--|\b)"
)


def fields() -> list[str]:
    text = INC.read_text(encoding="utf-8", errors="replace")
    return re.findall(r"AURA_COMPILER_METRICS_FIELD\((\w+)\)", text)


def written_members() -> set[str]:
    written: set[str] = set()
    for pattern in SCAN_GLOBS:
        for path in ROOT.glob(pattern):
            if path in (INC, DECL):
                continue
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            for m in WRITE.finditer(text):
                written.add(m.group(1))
    return written


def family(name: str) -> str:
    if name.endswith("_scaffold"):
        return "scaffold"
    for prefix in ("tui_", "render_", "terminal_"):
        if name.startswith(prefix):
            return prefix.rstrip("_")
    return "other"


def main(argv: list[str]) -> int:
    names = fields()
    if not names:
        print("dead-metric-fields: no fields found in the .inc — generator broken?")
        return 1
    written = written_members()
    dead = [n for n in names if n not in written]
    unexplained = [n for n in dead if n not in ALLOW]
    stale_allow = [n for n in ALLOW if n not in dead]

    if stale_allow:
        print("dead-metric-fields: ALLOW lists fields that are no longer dead:")
        for n in stale_allow:
            print(f"  {n}  ({ALLOW[n]})")
        return 1
    if unexplained:
        print(f"dead-metric-fields: {len(unexplained)} declared field(s) have no writer:")
        for n in unexplained:
            print(f"  [{family(n)}] {n}")
        print("fix: wire the counter/flag, or delete the field; declare it ahead")
        print("of its writer only by adding it to ALLOW with a reason.")
        return 1
    print(f"dead-metric-fields OK ({len(names)} fields, {len(dead)} allow-listed)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
