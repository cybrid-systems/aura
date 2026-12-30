#!/usr/bin/env python3
# module: scripts/coverage/modules/set_child_locked_dense_inplace.py
"""Issue #3453: set_child_locked equal-length patches dense children in-place.

#3402 closed the read-path layout. Equal-length set_child writes the
synced slot in O(1). Issue #3665 closed insert/remove full rebuild:
those splice one dense slot when !dense_dirty_. No new query key.

Contract:
  AC1 equal-length set on synced tree leaves dense_dirty_ false
  AC2 insert/remove splice when !dense_dirty_ (#3665); fallback dirties
  AC3 copy/restore still force dirty; compact remaps dense in place (#4008)
  AC4 no new query key; exclusive/COW counters unchanged
  AC5 no docs/design/3453-*; no test_issue_3453.cpp

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)


def _read(rel: str) -> str:
    p = ROOT / rel
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    ast = _read("src/core/ast.ixx")
    t = _read("tests/core/test_arena_required_cover_no_value_only.cpp")
    linter_src = _read("scripts/coverage_dense_children_columns.py")

    set_idx = ast.find("void set_child_locked(")
    set_end = ast.find("void insert_child_locked(", set_idx)
    swin = ast[set_idx:set_end] if set_idx >= 0 and set_end > set_idx else ""
    must("Issue #3453", "AC1 cite", swin)
    must("!dense_dirty_", "AC1 in-place gate", swin)
    must("child_data_[", "AC1 slot write", swin)
    brace = swin.find("{")
    head = swin[brace : brace + 200] if brace >= 0 else ""
    if "dense_dirty_ = true" in head:
        fails.append("AC1: set_child_locked still unconditionally dirties at entry")
    must("ac3453_equal_length_set_inplace", "AC1 test", t)
    must("AC3453: set_child_locked", "AC1 extend 3402 linter", linter_src)

    ins = ast.find("void insert_child_locked(")
    rem = ast.find("void remove_child_locked(")
    pub = ast.find("void set_child(NodeId", rem if rem >= 0 else 0)
    iwin = ast[ins:rem] if ins >= 0 and rem > ins else ""
    rwin = ast[rem:pub] if rem >= 0 and pub > rem else ""
    must("!dense_dirty_", "AC2 insert splice gate", iwin)
    must("child_data_.insert", "AC2 insert splice", iwin)
    must("dense_dirty_ = true", "AC2 insert fallback dirty", iwin)
    must("!dense_dirty_", "AC2 remove splice gate", rwin)
    must("child_data_.erase", "AC2 remove splice", rwin)
    must("dense_dirty_ = true", "AC2 remove fallback dirty", rwin)
    must("ac3665_insert_remove_dense_splice", "AC2 #3665 test", t)

    must("Issue #6195: dense snapshot belongs to the source FlatAST", "AC3 copy/move", ast)
    must("kCompactDenseRemapIssue = 4008", "AC3 compact stamp", ast)
    must("Issue #4008", "AC3 compact in-place remap", ast)
    must("Issue #3402: PCV snapshot is the source of truth", "AC3 restore", ast)
    if "dense_dirty_ = true; // Issue #3402: compact remaps NodeIds" in ast:
        fails.append("AC3: compact still unconditionally dirties dense columns")

    must("flatast_locked_move_out_exclusive_total", "AC4 exclusive counter", swin)
    must("flatast_locked_move_out_cow_total", "AC4 cow counter", swin)
    if "schema-3453" in ast or "schema-3453" in t:
        fails.append("AC4: new schema-3453 query key")
    must("kSetChildLockedDenseInplaceIssue = 3453", "AC4 stamp", ast)

    must("check_domain_misc", "AC5 wiring", wired_text)
    must("check_domain_misc", "AC5 #3402 retained", wired_text)
    if (ROOT / "tests" / "core" / "test_issue_3453.cpp").is_file():
        fails.append("AC5: forbidden tests/core/test_issue_3453.cpp")
    if (ROOT / "tests" / "compiler" / "test_issue_3453.cpp").is_file():
        fails.append("AC5: forbidden tests/compiler/test_issue_3453.cpp")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3453-*")):
            fails.append(f"AC5: docs/design/{f.name}")

    if fails:
        print("FAIL #3453 set_child_locked_dense_inplace:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3453 set_child_locked_dense_inplace: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
