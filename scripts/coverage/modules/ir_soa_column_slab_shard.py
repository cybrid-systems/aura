#!/usr/bin/env python3
# module: scripts/coverage/modules/ir_soa_column_slab_shard.py
"""Issue #3853 / #6113: IR SoA global column_slab map retired.

#3853 sharded the process-wide side map; #6113 retires it entirely. Columns
now point at the containing module's ModuleEpochArena, moves transfer the
pointer with the 24-byte column (no rekey), and sealed snapshots expose plain
std::span views. Keep #3833 BMI pins.

Contract:
  AC1  no global slab map / shard / rekey; module epoch arena + sealed spans
  AC2  #3833 24B BMI offsetof / sizeof pins still hold; bind path intact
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
    # Drop // line comments so forbid checks ignore cites.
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

    # ── AC1: global slab side-map retired; module epoch owns columns ──
    must("Issue #6113", "AC1 cite", soa)
    must("kIrSoaColumnEpochArenaIssue = 6113", "AC1 stamp", soa)
    must("ModuleEpochArena", "AC1 epoch arena", soa)
    must("bind_epoch_arena", "AC1 bind epoch", soa)
    must("sealed_span", "AC1 sealed span", soa)
    must("sealed_column_span", "AC1 function sealed view", soa)
    must_not("column_slab_shards()", "AC1 shards() gone", soa_code)
    must_not("column_slab_for(", "AC1 slab lookup gone", soa_code)
    must_not("drop_column_slab", "AC1 drop lookup gone", soa_code)
    must_not("rekey_column_slab", "AC1 rekey gone", soa_code)
    must_not("IrSoaColumnSlab", "AC1 slab side-map type gone", soa_code)
    must_not("IrSoaSlabUpstream", "AC1 PMR upstream gone", soa_code)
    must_not("kIrSoaColumnSlabShardCount", "AC1 shard count gone", soa_code)

    # ── AC2: BMI pins + bind intact ──
    must("offsetof(IRFunctionSoA, block_dirty_) == 376", "AC2 BMI block_dirty_", soa)
    must("offsetof(IRFunctionSoA, instruction_dirty_) == 408", "AC2 BMI instruction_dirty_", soa)
    must("offsetof(IRFunctionSoA, generation_) == 440", "AC2 BMI generation_", soa)
    must("sizeof(IRFunctionSoA) == 448", "AC2 BMI sizeof", soa)
    must(
        "sizeof(IrSoaArenaColumn<std::uint32_t>) == sizeof(std::vector<std::uint32_t>)",
        "AC2 24B column BMI",
        soa,
    )
    must("bind_column_arena", "AC2 bind retained", soa)
    must("kIrSoaColumnArenaIssue = 3833", "AC2 #3833 stamp kept", soa)
    must("IrSoaArenaColumn", "AC2 column type kept", soa)

    # ── AC3: tests + wiring ──
    must("6113 AC1", "AC3 test AC1", test)
    must("6113 AC2", "AC3 test AC2", test)
    must("6113 AC3", "AC3 test AC3", test)
    must("6113 AC4", "AC3 test microbench", test)
    must("kIrSoaColumnEpochArenaIssue", "AC3 test constant", test)
    must("seal_epoch_snapshot", "AC3 test snapshot", test)
    must("uses_arena_resource()", "AC3 post-bind arena", test)

    must(LINTER, "AC3 build registration", wired_text)
    must("check_domain_compiler", "AC3 build cite", wired_text)
    must(f"{LINTER}.py", "AC3 grandfather basename", gf)
    must(f"scripts/coverage/checks/{LINTER}.py", "AC3 grandfather path", gf)
    must('"issue": 3853', "AC3 manifest issue", man)
    if not (ROOT / MANIFEST).is_file():
        fails.append(f"AC3: {MANIFEST} missing")

    must_not("g_6113_", "AC3 no invented counter", soa_code)
    must_not("schema-6113", "AC3 no query key", soa_code)
    must_not("test_issue_6113", "AC3 no issue test file", test)

    for rel in (
        "tests/compiler/test_issue_3853.cpp",
        "tests/issues/test_issue_3853.cpp",
        "docs/design/3853-column-slab-shard.md",
    ):
        if (ROOT / rel).is_file():
            fails.append(f"AC3: forbidden invent {rel}")
    design = ROOT / "docs" / "design"
    if design.is_dir():
        for p in design.glob("3853*"):
            fails.append(f"AC3: docs/design/{p.name} exists")

    if fails:
        print("FAIL #3853 ir_soa_column_slab_shard:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3853 ir_soa_column_slab_shard: global map retired; module epoch; BMI pins kept")
    return 0


if __name__ == "__main__":
    sys.exit(main())
