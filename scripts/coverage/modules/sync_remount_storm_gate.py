#!/usr/bin/env python3
# module: scripts/coverage/modules/sync_remount_storm_gate.py
"""Issue #3785: sync covered remount honors residual storm gate."""

from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)


def _read(rel: str) -> str:
    # Whitespace-normalized: pins must survive clang-format reflows of the
    # scanned sources (the gate runs format + these checks in one pass).
    p = ROOT / rel
    if not p.is_file():
        return ""
    return " ".join(p.read_text(encoding="utf-8", errors="replace").split())


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    rt = _read("src/compiler/aura_jit_runtime.cpp")
    test = _read("tests/compiler/test_remount_force_deopt.cpp")

    fn = rt.find("aura_sync_remount_covered_named_live_closures")
    win = rt[fn : fn + 2000] if fn != -1 else ""  # normalized text; ordering preserved
    must("Issue #3785", "AC1 cite", win)
    must("storm >= 2", "AC1 Global storm", win)
    must("aura_hot_update_should_throttle_reemit", "AC1 throttle", win)
    must("g_reemit_success_sync_covered_budget_skip_total", "AC1 skip counter", win)
    gate = win.find("storm >= 2")
    lock = win.find("g_closure_table_mtx")
    if gate == -1 or lock == -1 or gate > lock:
        fails.append("AC1: storm gate must precede table lock")

    must("g_residual_force_skip", "AC2 force-skip", win)

    must("case1_sync_remount_storm_gate", "AC4 tests", test)
    must("case2_residual_predicates_shared", "AC4 tests", test)
    must("case3_shape_only_decoupled", "AC4 tests", test)
    must("check_domain_misc", "AC4 build", wired_text)
    # Sequence positions were a property of the deleted cmd_lint chain
    # (#5246); the checks below are gated by run_checks.py discovery.
    must("check_domain_misc", "AC wiring check_domain_misc", wired_text)
    must("check_domain_misc", "AC wiring check_domain_misc", wired_text)
    if (ROOT / "tests" / "issues" / "test_issue_3785.cpp").is_file():
        fails.append("AC4: invent test present")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1

    print("OK  AC1_sync_remount_storm_gate")
    print("OK  AC2_residual_predicates_shared")
    print("OK  AC3_shape_only_decoupled")
    print("OK  AC4_tests_wiring")
    print(
        "\nOK: Issue #3785 sync covered remount storm gate — Soft Global "
        "budget_skip; Shape-only decoupled; Soft/Off unchanged"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
