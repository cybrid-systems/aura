#!/usr/bin/env python3
# module: scripts/coverage/modules/steal_residual_rearm_race.py
"""Issue #2901: residual re-arm race window inside steal_safety_transaction.

Contract:
  AC1 inject residual re-arm between clear and stamp → RejectHard; no ticket stamp
  AC2 happy path single on_steal_complete + hard-AND; quiet rearm_race
  AC3 existing residual_* + transaction counters additive
  AC4 RejectHard never enqueues (worker Ok gate)
  AC5 source-cite + extend test_steal_complete_restamp_txn; no docs/design/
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

    hdr = _read("src/serve/steal_safety.h")
    cpp = _read("src/serve/steal_safety.cpp")
    wc = _read("src/serve/worker.cpp")
    t = _read("tests/serve/test_steal_complete_restamp_txn.cpp")

    must("2901", "AC1", hdr)
    must("g_steal_safety_residual_rearm_race_total", "AC1", hdr)
    must("g_steal_safety_between_clear_and_hard_and_hook", "AC1", hdr)
    # Issue #2954: decision window is per-Fiber CAS (not process-wide mutex).
    if "std::mutex g_steal_safety_decision_mu" in cpp or "lock_guard" in cpp:
        fails.append("AC1: process-wide decision mutex / lock_guard still present (#2954)")
    if "try_begin_steal_decision" not in cpp and "StealDecisionGuard" not in cpp:
        fails.append("AC1: missing per-Fiber decision window (try_begin / StealDecisionGuard)")
    must("evaluate_residual_hard_and", "AC1", cpp)
    must("residual_rearm_race", "AC1", cpp)

    must("aura_evaluator_on_steal_complete", "AC2", cpp)
    must("bump_counters", "AC2", cpp)

    must("g_steal_safety_transaction_ok_total", "AC3", hdr)
    must("g_steal_safety_residual_boundary_unsafe_total", "AC3", hdr)
    must("g_steal_safety_residual_ticket_mismatch_total", "AC3", hdr)

    must("StealSafetyDecision::Ok", "AC4", wc)
    must("steal_safety_transaction", "AC4", wc)

    must("case1_inject_rearm_rejects_no_ticket", "AC5", t)
    must("case2_happy_path_single_complete", "AC5", t)
    must("inject_rearm_reject_case3_counters_additive", "AC5", t)
    must("case4_chaos_contract_source", "AC5", t)
    must("case5_source_cite", "AC5", t)
    must("check_domain_compiler", "AC5", wired_text)

    # No post-transaction residual path that can stamp after reject:
    # stamp must only appear once after residual_ok path.
    if "set_resume_safety_ticket" in cpp and cpp.count("set_resume_safety_ticket(snap.ticket)") != 1:
        fails.append("AC4: expected single set_resume_safety_ticket(snap.ticket) site")

    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in docs.glob("2901-*"):
            fails.append(f"docs/design/{f.name} present (forbidden #1655)")
    if (ROOT / "tests" / "serve" / "test_issue_2901.cpp").is_file():
        fails.append("tests/serve/test_issue_2901.cpp present (forbidden #81967)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("OK: Issue #2901 steal residual re-arm race — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
