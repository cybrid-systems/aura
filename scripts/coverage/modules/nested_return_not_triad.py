#!/usr/bin/env python3
# module: scripts/coverage/modules/nested_return_not_triad.py
"""Issue #3312: nested Guard success is never triad-complete.

Production nested success still publishes the #3196 authority-gap face
(outermost owns unified_restamp + LayoutStamp + Phase-5). When the nested
mutation_log delta fits the #3259 hot-cone cap, nested-touched nodes get a
thin restamp_hot_cone_after_budget so query:*-stable can export those nodes
only. Soft / Off: zero extra. No docs/design / invent.

Contract:
  AC1  production nested-touched → eager + exportable; outside cone gap
  AC2  Soft / Off → zero extra beyond #3166 observe
  AC3  outermost triad + nested abort unchanged
  AC4  never green pre-mutate gen
  AC5  extend hygiene_mutate_closed_loop + mutation_boundary_batch;
       linter after #3196; no invent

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

    mb = _read("src/compiler/evaluator_mutation_boundary.cpp")
    sec = _read("src/compiler/evaluator_security.cpp")
    ast = _read("src/core/ast.ixx")
    met = _read("src/compiler/observability_metrics.h")
    hyg = _read("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
    batch = _read("tests/compiler/test_mutation_boundary_batch.cpp")
    linter_src = _read("scripts/coverage/modules/nested_guard_authority_gap.py")

    must("Issue #3312", "AC1 boundary", mb)
    must("restamp_hot_cone_after_budget", "AC1 reuse collector", mb)
    must("clear_restamp_eager_bits", "AC1 drop full-tree eager", mb)
    must("nested_return_not_triad_complete", "AC1 last-authority", mb)
    must("node_eagerly_restamped", "AC1 export eager", sec)
    must("case1_nested_hot_cone_or_gap", "AC1 test", hyg)

    nest = mb.find("Issue #3312: production nested success may thin-hot-cone")
    nwin = mb[nest : nest + 2400] if nest >= 0 else ""
    if nest >= 0 and "unified_restamp_after_boundary(" in nwin:
        fails.append("AC1: nested #3312 block calls unified_restamp_after_boundary")
    # Residual #3451: nested success poisons last QueryEpoch (held QR).
    must("force_query_epoch_stale_from_restamp_budget", "3451 nested poison", nwin)

    must("nested_hot_cone_case2_soft_zero_extra", "AC2 test", hyg)
    must("Soft / Off: zero extra", "AC2 comment", mb)

    must("clear_nested_authority_gap", "AC3 outermost clear", mb)
    must("unified_restamp_after_boundary", "AC3 outermost triad", mb)
    must("case3_outermost_and_abort_unchanged", "AC3 test", hyg)

    must("case4_never_green_pre_mutate", "AC4 test", hyg)
    must("never green a pre-mutate gen", "AC4 fail-closed", sec)

    must("kNestedReturnNotTriadIssue = 3312", "AC5 stamp", met)
    must("nested_hot_cone_restamp_total", "AC5 hot-cone total", met)
    must("nested_authority_gap_last_window_ns", "AC5 window", met)
    must("nested_authority_gap_open_ns", "AC5 open stamp", ast)
    must("nested_hot_cone_case5_source_and_linter", "AC5 hygiene source", hyg)
    must("check_domain_misc", "AC5 wiring", wired_text)
    must("run_nested_authority_gap", "AC5 batch", batch)
    # Ordering was a property of the deleted sequential chain (#5246):
    # both checks are gated by run_checks.py discovery now.
    must("check_domain_misc", "AC5: linter must be gated by run_checks.py (both gated)", wired_text)
    must("check_domain_misc", "AC5: linter must be gated by run_checks.py (both gated)", wired_text)
    if "schema-3312" in hyg or "schema-3312" in met:
        fails.append("AC5: new schema-3312 query key (SlimSurface)")
    if "g_3312_" in mb or "g_3312_" in met or "g_3312_" in ast:
        fails.append("AC5: new g_3312_* counter")
    if (ROOT / "tests" / "issues" / "test_issue_3312.cpp").is_file():
        fails.append("AC5: forbidden tests/issues/test_issue_3312.cpp per #81967")
    if (ROOT / "tests" / "compiler" / "test_issue_3312.cpp").is_file():
        fails.append("AC5: forbidden tests/compiler/test_issue_3312.cpp per #81967")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3312-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")
    must("3312", "AC5 extend 3196 linter", linter_src)

    if fails:
        print("FAIL #3312 nested_return_not_triad:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3312 nested_return_not_triad: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
