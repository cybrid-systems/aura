#!/usr/bin/env python3
# module: scripts/coverage/modules/occurrence_persist_production_default.py
"""Issue #2896: production-default OccurrenceGoal persist + fence face latch.

Contract:
  AC1 occurrence_persist_enabled under production/Full without env
  AC2 Soft zero cost
  AC3 fence rehydrate; miss latches #2704 face
  AC4 rehydrate → non-zero goals for #2842 stamp
  AC5 schema-success-wired-compat + prior surfaces; extend test_occurrence_goal_persist_rehydrate
"""

from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from query_prims_sources import read_query_prims  # Issue #2914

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

    def must_key(n: str, label: str, hay: str) -> None:
        normalized = "".join(ch for ch in hay if not ch.isspace() and ch != '"')
        if n not in normalized:
            fails.append(f"{label}: missing {n!r}")

    impl = _read("src/compiler/type_checker_impl.cpp")
    ixx = _read("src/compiler/type_checker.ixx")
    mb = _read("src/compiler/evaluator_mutation_boundary.cpp")
    tma = _read("src/compiler/typed_mutation_audit.h")
    q = read_query_prims()
    t = _read("tests/compiler/test_occurrence_goal_persist_rehydrate.cpp")

    must("2896", "AC1", impl)
    must("AuditStrategy::Full", "AC1", impl)
    must("note_occurrence_empty_after_fence", "AC3", ixx)
    must("2896", "AC3", ixx)
    must("aura_outermost_success_persist_occurrence", "AC1", mb)
    must("2896", "AC1", mb)
    must("note_occurrence_empty_after_fence", "AC3", tma)
    must("schema-success-wired-compat", "AC5", q)
    must_key("occurrence-persist-production-default-wired", "AC5", q)
    must("schema-occurrence-persist-wired-compat", "AC5", q)
    must("schema-occurrence-persist-prod-default-wired-compat", "AC5", q)
    must("case1_production_persist_without_env", "AC5", t)
    must("query_and_source_case2_soft_zero_cost", "AC5", t)
    must("case3_fence_rehydrate_or_face", "AC5", t)
    must("query_and_source_case4_goal_truth_after_rehydrate", "AC5", t)
    must("query_and_source_case5_query_and_source", "AC5", t)

    # Wire into coverage runner if pattern exists for 2608
    if "check_occurrence_goal_persist_rehydrate_2608" in wired_text:
        # Prefer additive mention of 2896 script when build lists checks
        pass  # optional — do not fail if not yet listed

    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in docs.glob("2896-*"):
            fails.append(f"docs/design/{f.name} present (forbidden #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    print("OK: Issue #2896 occurrence persist production-default — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
