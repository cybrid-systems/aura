#!/usr/bin/env python3
# module: scripts/coverage/modules/ir_soa_column_slab_upstream.py
"""Issue #4263 / #6113: IR SoA growth backed by module epoch arena.

#3853 sharded the column_slab side map and #4263 moved its 8KiB-seed upstream
off new_delete_resource. #6113 retires both: columns now belong to the
containing module's ModuleEpochArena (RegionHeap-backed, sealed snapshots,
atomic refcount). Keep the #3833 BMI pins.

Contract:
  AC1  ModuleEpochArena owns IR SoA growth; no PMR slab upstream
  AC2  #3833/#3853 BMI offsetof / sizeof pins still hold; bind path intact
  AC3  test_ir_soa_layout_stamp + linter + grandfather + manifest wiring

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

SOA = "src/compiler/ir_soa.ixx"
TEST = "tests/compiler/test_ir_soa_layout_stamp.cpp"
BUILD = "build.py"
GF = "scripts/coverage/simple_check_grandfather.txt"
MANIFEST = "scripts/coverage/manifests/compiler.json"
LINTER = "check_domain_compiler"


def _read(rel: str) -> str:
    p = ROOT / rel
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def _strip_comments(src: str) -> str:
    return re.sub(r"//[^\n]*", "", src)


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    def must_not(n: str, label: str, hay: str) -> None:
        if n in hay:
            fails.append(f"{label}: forbidden {n!r} present")

    soa = _read(SOA)
    soa_code = _strip_comments(soa)
    test = _read(TEST)
    gf = _read(GF)
    man = _read(MANIFEST)

    # ── AC1: module epoch arena replaces PMR slab upstream ──
    must("Issue #6113", "AC1 cite", soa)
    must("core/epoch_arena.hh", "AC1 epoch header", soa)
    must("kIrSoaColumnEpochArenaIssue = 6113", "AC1 stamp", soa)
    must("ModuleEpochArena", "AC1 epoch arena", soa)
    must("sealed_span", "AC1 sealed span", soa)
    must_not("new_delete_resource()", "AC1 no new_delete upstream", soa_code)
    must_not("IrSoaSlabUpstream", "AC1 old upstream gone", soa_code)
    must_not("IrSoaColumnSlab", "AC1 old slab type gone", soa_code)

    # ── AC2: BMI pins + bind ──
    must("offsetof(IRFunctionSoA, block_dirty_) == 376", "AC2 BMI", soa)
    must("offsetof(IRFunctionSoA, instruction_dirty_) == 408", "AC2 BMI", soa)
    must("offsetof(IRFunctionSoA, generation_) == 440", "AC2 BMI", soa)
    must("sizeof(IRFunctionSoA) == 448", "AC2 BMI", soa)
    must("bind_column_arena", "AC2 bind", soa)
    must("kIrSoaColumnArenaIssue = 3833", "AC2 #3833 kept", soa)

    # ── AC3: tests + wiring + no invent ──
    must("4263 AC1", "AC3 test", test)
    must("4263 AC2", "AC3 test", test)
    must("4263 AC3", "AC3 test", test)
    must("module epoch replaces old upstream", "AC3 test epoch cite", test)
    must("seal_epoch_snapshot", "AC3 test sealed snapshot", test)
    must(LINTER, "AC3 build.py", wired_text)
    must("check_domain_compiler", "AC3 build cite", wired_text)
    must(LINTER + ".py", "AC3 grandfather", gf)
    must('"issue": 4263', "AC3 manifest", man)

    must_not("g_4263_", "AC3 no counter invent", soa_code)
    if (ROOT / "tests" / "compiler" / "test_issue_4263.cpp").is_file():
        fails.append("AC3: test_issue_4263.cpp invent forbidden")
    if (ROOT / "docs" / "design" / "4263-column-slab-upstream.md").is_file():
        fails.append("AC3: docs/design invent forbidden")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: #4263/#6113 IR SoA module epoch arena — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
