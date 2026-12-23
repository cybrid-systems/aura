#!/usr/bin/env python3
# module: scripts/coverage/modules/apply_closure_densify_hard_refuse.py
"""Issue #3421: production apply_closure hard-refuses densify-stale closures.

#2569 restamp is not a remap. Under production + (window red OR remap
key OR LCP deny with tombstones), apply_closure returns nullopt and
must not restamp-and-eval_flat. Soft / Off never refuse. #3848 removed
the objects_moved==0 early return (tombstones may remain).

Contract:
  AC1 helper after needs_safe_fallback / must_deopt / race / happy-path (#3849)
  AC2 Soft / empty-remap+green-window fast-path (no objects_moved disarm)
  AC3 no invoke_closure_bridge_checked on densify hard-refuse
  AC4 reuse closure_stale_returns; no g_3421_* / no new query key
  AC5 tests in test_setcode_rebind_survive; linter after #3420;
      no docs/design/3421-*; no test_issue_3421.cpp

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

    flat = _read("src/compiler/evaluator_eval_flat.cpp")
    ev = _read("src/compiler/evaluator.ixx")
    survive = _read("tests/compiler/test_setcode_rebind_survive.cpp")

    must("kApplyClosureDensifyHardRefuseIssue = 3421", "AC1 stamp", flat)
    must("production_apply_closure_densify_hard_refuse", "AC1 helper", flat)
    must("Issue #3421", "AC1 eval_flat cite", flat)
    must("Issue #3421", "AC1 evaluator.ixx cite", ev)

    helper = flat.find("static bool production_apply_closure_densify_hard_refuse")
    helper_end = flat.find("static void note_apply_closure_densify_hard_refuse", helper)
    helper_win = flat[helper:helper_end] if helper >= 0 and helper_end > helper else flat[helper : helper + 800]
    must("production_defaults_active()", "AC2 production load", helper_win)
    must("window_would_allow_mutate", "AC2 window gate (#3648)", helper_win)
    must("object_remap_size", "AC2 empty-remap fast-path (#3848)", helper_win)
    must("last_lifetime_consistency_would_allow()", "AC1 LCP", helper_win)
    must("Issue #3634", "AC1 per-eval consult cite (#3634)", helper_win)
    must("Issue #3848", "AC2 #3848 cite", helper_win)
    must("resolve_object_remap", "AC1 remap key", helper_win)
    # #3848: no objects_moved==0 early return in the helper body.
    if "g_last_objects_moved" in helper_win:
        fails.append("AC2: g_last_objects_moved early return must be removed (#3848)")
    if "LifetimePin::pin" in helper_win or ".pin(" in helper_win:
        fails.append("AC2: extra pin walk on densify-refuse helper")
    if "invoke_closure_bridge_checked" in helper_win:
        fails.append("AC3: helper must not soft-migrate onto native bridge")

    # Issue #3634: apply sites pass the evaluator identity as a third arg
    # (clang-format may reflow args across lines — count the call prefix).
    calls = flat.count("production_apply_closure_densify_hard_refuse(")
    if calls < 5:  # 1 definition + 4 apply sites (#3849 happy path)
        fails.append(f"AC1: expected 4 apply-site helper calls, found {max(calls - 1, 0)}")
    # Recover sites: helper call must appear in the same window as the restamp cite.
    for label, needle, before in (
        ("must_deopt", "if (cl_copy.must_deopt_before_next_call)", False),
        ("pre-materialize #2569", "apply_closure_soft_recover_2569", True),
        ("race-window #2569", "apply_closure_race_soft_recover_2569", True),
    ):
        pos = flat.find(needle)
        if pos < 0:
            fails.append(f"AC1: missing {label} site {needle!r}")
            continue
        # Issue #3681: the production pre-reemit refuse legitimately sits
        # between the #3421 refuse and the recover (same arm, same probe),
        # so the lookback window accepts the wider ordering while the
        # refuse-before-recover contract stays asserted.
        win = flat[pos : pos + 1200] if not before else flat[max(0, pos - 4600) : pos + 80]
        if "production_apply_closure_densify_hard_refuse(" not in win:
            fails.append(f"AC1: {label} must consult densify hard-refuse before recover")
    # Issue #3849: happy-path (bridge-epoch green) consults before eval_flat.
    hit = flat.find("metrics->bridge_epoch_hit_count_.fetch_add")
    if hit < 0:
        fails.append("AC1: missing bridge_epoch_hit happy-path site")
    else:
        hwin = flat[max(0, hit - 700) : hit + 80]
        if "production_apply_closure_densify_hard_refuse(" not in hwin:
            fails.append("AC1: happy path must consult densify hard-refuse before eval_flat (#3849)")
        if "Issue #3849" not in hwin:
            fails.append("AC1: happy path must cite Issue #3849")

    must("closure_stale_returns.fetch_add", "AC4 reuse stale_returns", flat)
    if "g_3421_" in flat or "g_3421_" in ev:
        fails.append("AC4: invented g_3421_* counter")
    if "schema-3421" in flat or "schema-3421" in ev:
        fails.append("AC4: new schema-3421 query key")
    if "class DensifyClosurePinRegistry" in flat or "g_moving_pin_registry_3421" in flat:
        fails.append("AC4: second pin registry introduced")

    must("ac5_production_hard_refuse", "AC5 test", survive)
    must("ProdDensifyWindowGuard", "AC5 inject guard", survive)
    must("check_domain_gc", "AC5 wiring", wired_text)
    # Ordering was a property of the deleted sequential chain (#5246):
    # both checks are gated by run_checks.py discovery now.
    must("check_domain_misc", "AC5: #3421 linter must run (both gated)", wired_text)
    must("check_domain_gc", "AC5: #3421 linter must run (both gated)", wired_text)
    if (ROOT / "tests" / "issues" / "test_issue_3421.cpp").is_file():
        fails.append("AC5: forbidden tests/issues/test_issue_3421.cpp per #81967")
    if (ROOT / "tests" / "compiler" / "test_issue_3421.cpp").is_file():
        fails.append("AC5: forbidden tests/compiler/test_issue_3421.cpp per #81967")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3421-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")

    if fails:
        print("FAIL #3421 apply_closure_densify_hard_refuse:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3421 apply_closure_densify_hard_refuse: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
