#!/usr/bin/env python3
# module: scripts/coverage/modules/atomic_batch_move_noop.py
"""Issue #2794: atomic-batch bool-false is soft no-op; move-node same-pos commits.

Contract (one row per AC):
  AC1 atomic-batch cites #2794; #f → sub_op_noop_total + continue (not fail)
  AC2 lockless + EDSL move-node have already-at-destination no-op
  AC3 tests/compiler/test_atomic_batch_move_noop.cpp + no test_issue_2794.cpp
  AC4 this linter wired; no docs/design/2794-*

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
    if not p.is_file():
        return ""
    return p.read_text(encoding="utf-8", errors="replace")


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    mut = _read("src/compiler/evaluator_primitives_mutate.cpp")
    flat = _read("src/compiler/evaluator_eval_flat.cpp")
    evh = _read("src/compiler/evaluator.ixx")
    test = _read("tests/compiler/test_atomic_batch_move_noop.cpp")
    cmake = _read("CMakeLists.txt")

    pos = mut.find('add_mutate("mutate:atomic-batch"')
    if pos < 0:
        # Issue #4392 lengthened the capture list, so clang-format wraps
        # the name: add_mutate(\n        "mutate:atomic-batch".
        pos = mut.find('"mutate:atomic-batch"')
    if pos < 0:
        fails.append("AC1: mutate:atomic-batch not found")
        ab_win = ""
    else:
        # Body spans pre-batch setup + full sub-op loop (~16KB+).
        # Issue #3301: batch-level MacroIntroduced audit added ~1.6KB to
        # the pre-batch setup (target walk table + deny block), pushing
        # the #2794 no-op path past 22000; bump to 26000.
        # Issue #3652: the pre-audit opt-out arm gained the #3542 MSE gate
        # (~1.5KB more) — bump to 30000 so the no-op path stays in-window.
        # Issue #4392: the production spine walk sits before the sub-op
        # loop, so the bool-false no-op is past 30000. 50000 covers it.
        ab_win = mut[pos : pos + 50000]

    # AC1: soft no-op path
    must("Issue #2794", "AC1", ab_win)
    must("sub_op_noop_total", "AC1", ab_win)
    must("continue", "AC1", ab_win)
    # Must NOT mark_sub_op_failed on the bool-false branch.
    bf = ab_win.find("is_bool(*sub_result)")
    if bf < 0:
        fails.append("AC1: bool sub_result check missing")
    else:
        bf_win = ab_win[max(0, bf - 100) : bf + 600]
        if "mark_sub_op_failed" in bf_win:
            fails.append("AC1: bool-false path still calls mark_sub_op_failed")
        if "sub_op_noop_total" not in bf_win:
            fails.append("AC1: bool-false path missing sub_op_noop_total bump")

    must("sub_op_noop_total", "AC1", evh)

    # AC2: move-node no-op both paths
    must("Issue #2794", "AC2", flat)
    if "cur_parent == new_parent" not in flat and "already at" not in flat.lower():
        fails.append("AC2: lockless move-node missing same-position no-op")
    # EDSL path. #3399 wraps add_mutate(\n        "mutate:move-node"
    # so a one-line add_mutate("…") search misses and falls through to
    # the dispatch-table cite.
    mpos = mut.find('add_mutate("mutate:move-node"')
    if mpos < 0:
        mpos = mut.find('add_mutate(\n        "mutate:move-node"')
    if mpos < 0:
        mpos = mut.find("── mutate:move-node")
    if mpos < 0:
        mpos = mut.find("mutate:move-node")
    mwin = mut[mpos : mpos + 12000] if mpos >= 0 else ""
    must("Issue #2794", "AC2", mwin)
    if "cur_parent == new_parent" not in mwin:
        fails.append("AC2: EDSL move-node missing same-position no-op")

    # AC3
    must("ac2794", "AC3", test)
    must("2794", "AC3", test)
    must("move-node", "AC3", test)
    must("atomic-batch", "AC3", test)
    if not (ROOT / "tests" / "compiler" / "test_atomic_batch_move_noop.cpp").is_file():
        fails.append("AC3: missing test_atomic_batch_move_noop.cpp")
    if (ROOT / "tests" / "compiler" / "test_issue_2794.cpp").is_file():
        fails.append("AC3: test_issue_2794.cpp present (forbidden per #81967)")
    must("test_atomic_batch_move_noop", "AC3", cmake)

    # AC4
    must("check_domain_misc", "AC4", wired_text)
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("2794-*")):
            fails.append(f"AC4: docs/design/{f.name} present (forbidden per #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #2794 atomic-batch move-node no-op — #f soft no-op + same-position commit")
    return 0


if __name__ == "__main__":
    sys.exit(main())
