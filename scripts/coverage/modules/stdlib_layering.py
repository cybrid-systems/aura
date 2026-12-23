#!/usr/bin/env python3
# module: scripts/coverage/modules/stdlib_layering.py
"""Every lib/std module is registered in the layering table (#5693).

docs/stdlib/layering.md is the boundary between std and third-party packages.
A new lib/std/*.aura fails until it has a row. A row whose module is gone
fails too. A 迁出 row must match kStdLeaving in the module loader, which is
the process-wide require warning. The Retired table (#5710) must match
kStdRetired in std_retired.hh, and a retired name must not be back on disk
or in the module table.

A row whose removed_in is less than or equal to kStdProductVersion (#5814)
fails this check, and the failure names that row. --hh and --doc point the
same check at a fixture header and table.

Paths this check reads, so a later --changed run selects it:
  lib/std
  docs/stdlib/layering.md
  src/compiler/evaluator_module_loader.cpp
  src/compiler/std_retired.hh
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
LAYERING = ROOT / "docs" / "stdlib" / "layering.md"
STD = ROOT / "lib" / "std"
LOADER = ROOT / "src" / "compiler" / "evaluator_module_loader.cpp"
RETIRED_HH = ROOT / "src" / "compiler" / "std_retired.hh"

ROW_RE = re.compile(
    r"^\|\s*`([A-Za-z0-9_-]+)`\s*\|\s*(\d+)\s*\|\s*"
    r"(留|迁出|下沉|删除|移出)\s*\|\s*([^|]*)\|\s*([^|]*)\|\s*([^|]*)\|\s*$"
)
LEAVING_RE = re.compile(
    r'\{\s*"([a-z0-9-]+)"\s*,\s*"(aura-[a-z0-9-]+)"\s*,\s*"(#\d+)"\s*,\s*(true|false)\s*,\s*'
    r'"(\d+\.\d+\.\d+)"\s*,\s*"(\d+\.\d+\.\d+)"\s*\}'
)
ISSUE_RE = re.compile(r"^#\d+$")
RETIRED_ROW_RE = re.compile(
    r"^\|\s*`([A-Za-z0-9_-]+)`\s*\|\s*(forward|removed|package)\s*\|\s*"
    r"(\d+\.\d+\.\d+)\s*\|\s*(\d+\.\d+\.\d+)\s*\|\s*([^|]*)\|\s*$"
)
RETIRED_HH_RE = re.compile(
    r'\{\s*"([a-z0-9-]+)"\s*,\s*"([a-z0-9-]*)"\s*,\s*"(\d+\.\d+\.\d+)"\s*,\s*"(\d+\.\d+\.\d+)"\s*,'
)
PRODUCT_RE = re.compile(r'kStdProductVersion\s*=\s*"(\d+\.\d+\.\d+)"')
WARN_NEEDLE = "warning: std/{} is leaving the standard library for the {} package ({})"


def version_tuple(text: str) -> tuple[int, int, int]:
    major, minor, patch = text.split(".")
    return (int(major), int(minor), int(patch))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="std layering table check")
    parser.add_argument("--hh", type=Path, help="std_retired.hh fixture")
    parser.add_argument("--doc", type=Path, help="layering.md fixture")
    args = parser.parse_args(argv)
    layering = args.doc if args.doc is not None else LAYERING
    retired_hh = args.hh if args.hh is not None else RETIRED_HH

    fails: list[str] = []
    if not layering.is_file():
        print(f"FAIL: missing {layering}", file=sys.stderr)
        return 1
    text = layering.read_text(encoding="utf-8")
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
            fails.append(f"{layering.name}:{lineno}: duplicate module {name}")
            continue
        if not reason:
            fails.append(f"{layering.name}:{lineno}: {name} has an empty reason")
        if decision == "留":
            if issue not in {"—", "-"}:
                fails.append(f"{layering.name}:{lineno}: 留 {name} must not cite a remediation issue ({issue})")
            if dest != "std":
                fails.append(f"{layering.name}:{lineno}: 留 {name} destination is {dest!r}")
        else:
            if not ISSUE_RE.match(issue):
                fails.append(f"{layering.name}:{lineno}: {decision} {name} needs an issue, got {issue!r}")
            if not dest:
                fails.append(f"{layering.name}:{lineno}: {decision} {name} has an empty destination")
        rows[name] = (decision, dest, issue)

    disk = {p.stem for p in STD.glob("*.aura")}
    for name in sorted(disk - rows.keys()):
        fails.append(f"lib/std/{name}.aura has no row in docs/stdlib/layering.md")
    for name in sorted(rows.keys() - disk):
        fails.append(f"docs/stdlib/layering.md lists {name}, which is not lib/std/{name}.aura")

    loader = LOADER.read_text(encoding="utf-8") if LOADER.is_file() else ""
    if WARN_NEEDLE not in loader:
        fails.append("evaluator_module_loader.cpp is missing the leaving-std warning line")
    hh = retired_hh.read_text(encoding="utf-8") if retired_hh.is_file() else ""
    start = hh.find("kStdLeaving[]")
    end = hh.find("};", start) if start >= 0 else -1
    block = hh[start:end] if start >= 0 and end > start else ""
    if not block:
        fails.append("std_retired.hh has no kStdLeaving array")
    # #5707: a moved row lives in lib/contrib/<package>/ and has a Retired "package" row.
    all_leaving = {
        m.group(1): (m.group(2), m.group(3), m.group(4) == "true", m.group(5), m.group(6))
        for m in LEAVING_RE.finditer(block)
    }
    leaving = {k: (pkg, issue) for k, (pkg, issue, moved, _since, _removed) in all_leaving.items() if not moved}
    moved = {k: (pkg, issue) for k, (pkg, issue, mv, _since, _removed) in all_leaving.items() if mv}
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
    for name, (pkg, _issue) in sorted(moved.items()):
        contrib = ROOT / "lib" / "contrib" / pkg
        if not (contrib / f"{name}.aura").is_file():
            fails.append(f"moved std/{name} is not lib/contrib/{pkg}/{name}.aura")
        if not (contrib / "aura.toml").is_file():
            fails.append(f"lib/contrib/{pkg} has no aura.toml")
        elif f'name = "{pkg}"' not in (contrib / "aura.toml").read_text(encoding="utf-8"):
            fails.append(f"lib/contrib/{pkg}/aura.toml does not declare package {pkg}")

    # #5710: retired names. The table rows come after the "## Retired" heading.
    # kind, since, removed_in, now
    retired_doc: dict[str, tuple[str, str, str, str]] = {}
    at = text.find("## Retired")
    for line in text[at:].splitlines() if at >= 0 else []:
        m = RETIRED_ROW_RE.match(line)
        if m:
            retired_doc[m.group(1)] = (m.group(2), m.group(3), m.group(4), m.group(5).strip())
    start = hh.find("kStdRetired[]")
    end = hh.find("};", start) if start >= 0 else -1
    retired_slice = hh[start:end] if end > start else ""
    retired_src = {m.group(1): m.group(2) for m in RETIRED_HH_RE.finditer(retired_slice)}
    retired_ver = {m.group(1): (m.group(3), m.group(4)) for m in RETIRED_HH_RE.finditer(retired_slice)}
    retired_kind = {k: ("forward" if v else "removed") for k, v in retired_src.items()}
    for name in moved:
        retired_kind[name] = "package"
    if not retired_src:
        fails.append("std_retired.hh has no kStdRetired array")
    for name in sorted(set(retired_doc) ^ set(retired_kind)):
        where = "layering.md Retired table" if name in retired_doc else "std_retired.hh"
        fails.append(f"retired std/{name} is only in the {where}")
    for name, (pkg, issue) in sorted(moved.items()):
        doc = retired_doc.get(name)
        if name in disk:
            fails.append(f"moved std/{name} is back as lib/std/{name}.aura")
        if name in rows:
            fails.append(f"moved std/{name} still has a module row")
        if doc is not None and (doc[0] != "package" or f"`{pkg}`" not in doc[3] or issue not in doc[3]):
            fails.append(f"moved std/{name}: Retired row {doc} != package {pkg} ({issue})")
    for name, target in sorted(retired_src.items()):
        if name in disk:
            fails.append(f"retired std/{name} is back as lib/std/{name}.aura")
        if name in rows:
            fails.append(f"retired std/{name} still has a module row")
        doc = retired_doc.get(name)
        if doc is None:
            continue
        kind, _since, _removed, now = doc
        if (kind == "forward") != bool(target):
            fails.append(f"retired std/{name}: table kind {kind} disagrees with kStdRetired")
        if target:
            if target not in disk:
                fails.append(f"retired std/{name} forwards to std/{target}, which is not on disk")
            if f"`std/{target}`" not in now:
                fails.append(f"retired std/{name}: table target {now!r} != std/{target}")

    source_ver: dict[str, tuple[str, str]] = dict(retired_ver)
    for name, (_pkg, _issue, _moved, since, removed) in all_leaving.items():
        source_ver[name] = (since, removed)
    for name, (kind, since, removed, _now) in sorted(retired_doc.items()):
        src = source_ver.get(name)
        if src is not None and src != (since, removed):
            fails.append(f"std/{name}: table since/removed_in {since}/{removed} != {src[0]}/{src[1]} ({kind})")
    product = PRODUCT_RE.search(hh)
    if product is None:
        fails.append("std_retired.hh has no kStdProductVersion")
    else:
        current = product.group(1)
        due: dict[str, str] = {}
        for name, (_since, removed) in source_ver.items():
            if version_tuple(removed) <= version_tuple(current):
                due[name] = removed
        for name, (_kind, _since, removed, _now) in retired_doc.items():
            if version_tuple(removed) <= version_tuple(current):
                due.setdefault(name, removed)
        for name in sorted(due):
            fails.append(f"std/{name} removed_in {due[name]} is due (current {current}); delete the forward")

    if fails:
        for item in fails:
            print(f"FAIL: {item}", file=sys.stderr)
        return 1
    print(f"ok: {len(rows)} std modules, {len(leaving)} leaving, {len(moved)} moved, {len(retired_src)} retired")
    return 0


if __name__ == "__main__":
    sys.exit(main())
