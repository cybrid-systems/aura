#!/usr/bin/env python3
"""Every lib/std module is registered in the layering table (#5693).

docs/stdlib/layering.md is the boundary between std and third-party packages.
A new lib/std/*.aura fails until it has a row. A row whose module is gone
fails too. A 迁出 row must match kStdLeaving in the module loader, which is
the process-wide require warning.

Paths this check reads, so a later --changed run selects it:
  lib/std
  docs/stdlib/layering.md
  src/compiler/evaluator_module_loader.cpp
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
LAYERING = ROOT / "docs" / "stdlib" / "layering.md"
STD = ROOT / "lib" / "std"
LOADER = ROOT / "src" / "compiler" / "evaluator_module_loader.cpp"

ROW_RE = re.compile(
    r"^\|\s*`([A-Za-z0-9_-]+)`\s*\|\s*(\d+)\s*\|\s*"
    r"(留|迁出|下沉|删除|移出)\s*\|\s*([^|]*)\|\s*([^|]*)\|\s*([^|]*)\|\s*$"
)
LEAVING_RE = re.compile(r'\{\s*"([a-z0-9-]+)"\s*,\s*"(aura-[a-z0-9-]+)"\s*,\s*"(#\d+)"\s*\}')
ISSUE_RE = re.compile(r"^#\d+$")
WARN_NEEDLE = "warning: std/{} is leaving the standard library for the {} package ({})"


def main() -> int:
    fails: list[str] = []
    if not LAYERING.is_file():
        print("FAIL: missing docs/stdlib/layering.md", file=sys.stderr)
        return 1
    text = LAYERING.read_text(encoding="utf-8")
    rows: dict[str, tuple[str, str, str]] = {}
    for lineno, line in enumerate(text.splitlines(), 1):
        m = ROW_RE.match(line)
        if not m:
            continue
        name, _lines, decision, reason, dest, issue = m.groups()
        reason = reason.strip()
        dest = dest.strip()
        issue = issue.strip()
        if name in rows:
            fails.append(f"{LAYERING.name}:{lineno}: duplicate module {name}")
            continue
        if not reason:
            fails.append(f"{LAYERING.name}:{lineno}: {name} has an empty reason")
        if decision == "留":
            if issue not in {"—", "-"}:
                fails.append(f"{LAYERING.name}:{lineno}: 留 {name} must not cite a remediation issue ({issue})")
            if dest != "std":
                fails.append(f"{LAYERING.name}:{lineno}: 留 {name} destination is {dest!r}")
        else:
            if not ISSUE_RE.match(issue):
                fails.append(f"{LAYERING.name}:{lineno}: {decision} {name} needs an issue, got {issue!r}")
            if not dest:
                fails.append(f"{LAYERING.name}:{lineno}: {decision} {name} has an empty destination")
        rows[name] = (decision, dest, issue)

    disk = {p.stem for p in STD.glob("*.aura")}
    for name in sorted(disk - rows.keys()):
        fails.append(f"lib/std/{name}.aura has no row in docs/stdlib/layering.md")
    for name in sorted(rows.keys() - disk):
        fails.append(f"docs/stdlib/layering.md lists {name}, which is not lib/std/{name}.aura")

    loader = LOADER.read_text(encoding="utf-8") if LOADER.is_file() else ""
    if WARN_NEEDLE not in loader:
        fails.append("evaluator_module_loader.cpp is missing the leaving-std warning line")
    start = loader.find("kStdLeaving[]")
    end = loader.find("};", start) if start >= 0 else -1
    block = loader[start:end] if start >= 0 and end > start else ""
    if not block:
        fails.append("evaluator_module_loader.cpp has no kStdLeaving array")
    leaving = {m.group(1): (m.group(2), m.group(3)) for m in LEAVING_RE.finditer(block)}
    for name, (decision, dest, issue) in sorted(rows.items()):
        if decision != "迁出":
            if name in leaving:
                fails.append(f"kStdLeaving warns for {name}, whose decision is {decision}")
            continue
        got = leaving.get(name)
        if got is None:
            fails.append(f"迁出 {name} is not in kStdLeaving")
            continue
        pkg, cited = got
        if dest != pkg:
            fails.append(f"{name}: table destination {dest!r} != warning package {pkg!r}")
        if issue != cited:
            fails.append(f"{name}: table issue {issue} != warning issue {cited}")
    for name in sorted(set(leaving) - set(rows)):
        fails.append(f"kStdLeaving names {name}, which has no layering row")

    if fails:
        for item in fails:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1
    print(f"ok: {len(rows)} std modules, {len(leaving)} leaving")
    return 0


if __name__ == "__main__":
    sys.exit(main())
