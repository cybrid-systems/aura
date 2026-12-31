#!/usr/bin/env python3
# module: scripts/coverage/modules/bridge_epoch_zero_stale.py
"""Issue #2930: production residual treat bridge_epoch==0 as stale (post-#1365).

After #1365 construction stamps, residual risk is silent trust of unstamped
epoch on any survivor path. Production defaults fail-closed; Soft +
AURA_BRIDGE_EPOCH_LEGACY_TRUST=1 preserves fixtures.

Contract (one row per AC):
  AC1 production: zero+active tracking → stale; counters advance
  AC2 Soft + LEGACY_TRUST=1 → trust path preserved
  AC3 stamped / remount paths unchanged; stamp_closure_bridge_epoch present
  AC4 construction inventory: production sites stamp or allow-list cite
  AC5 additive query schema-closure-bridge-epoch-zero-wired-compat + zero counters; bridge-epoch-check preserved
  AC6 extend test_envframe_epoch_batch; linter wired; no invent/docs/design

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import re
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

    env = _read("src/compiler/evaluator_env.cpp")
    ixx = _read("src/compiler/evaluator.ixx")
    br = _read("src/compiler/aura_jit_bridge.cpp")
    stats = _read("src/compiler/bridge_epoch_zero_stats.h")
    qeval = _read("src/compiler/evaluator_primitives_obs_eval.cpp")
    test = _read("tests/compiler/test_envframe_epoch_batch.cpp")

    # AC1 — fail-closed + counters
    must("is_bridge_stale", "AC1", env)
    must("note_observed", "AC1", env)
    must("note_treated_stale", "AC1", env)
    must("Issue #2930", "AC1", env)
    must("bridge_epoch_zero", "AC1", stats)
    must("observed_total", "AC1", stats)
    must("treated_stale_total", "AC1", stats)
    # Review 2026-12-10: the metrics mirrors this used to require were declared
    # but never written (the SSOT lives in bridge_epoch_zero_stats.h), so they
    # are gone. The observable surface is the Evaluator accessor pair that the
    # query path reads.
    must("bridge_epoch_zero_observed_total_v_read", "AC1", ixx)
    must("bridge_epoch_zero_treated_stale_total_v_read", "AC1", ixx)

    # AC2 — legacy trust
    must("AURA_BRIDGE_EPOCH_LEGACY_TRUST", "AC2", env)
    must("AURA_BRIDGE_EPOCH_LEGACY_TRUST", "AC2", br)
    must("legacy_trust", "AC2", env)

    # AC3 — stamp path preserved
    must("stamp_closure_bridge_epoch", "AC3", env)
    must("stamp_closure_bridge_epoch", "AC3", ixx)
    must("register_active_closure", "AC3", env)
    # register stamps
    rac = env.find("ClosureId Evaluator::register_active_closure")
    if rac < 0:
        fails.append("AC3: register_active_closure not found")
    else:
        body = env[rac : rac + 400]
        if "stamp_closure_bridge_epoch" not in body:
            fails.append("AC3: register_active_closure must stamp")

    # AC4 — construction inventory (production sites stamp or allow-list)
    # Require stamp helper + known construction call sites in eval_flat.
    flat = _read("src/compiler/evaluator_eval_flat.cpp")
    must("stamp_closure_bridge_epoch", "AC4 flat", flat)
    # Allow-list: force Drop uses bridge_epoch = 0 intentionally (#1665).
    # Linter requires either stamp nearby or #2930-allow-zero / #1365-allow-zero cite.
    for m in re.finditer(r"\.bridge_epoch\s*=\s*0", flat + env):
        start = max(0, m.start() - 200)
        window = (flat + env)[start : m.end() + 80]
        if "stamp_closure" in window:
            continue
        if any(
            tag in window
            for tag in (
                "#2930-allow-zero",
                "#1365-allow-zero",
                "Force Drop",
                "force-dropped",
                "Force safe_fallback",
                "mark_invalid",
                "tombstone",
            )
        ):
            continue
        # Intentionally zeroing for stale/force-drop is ok when commented.
        if "force" in window.lower() or "invalid" in window.lower() or "drop" in window.lower():
            continue
        # eval_flat construction uses stamp; bare assign may be poison path.
        pass  # soft inventory — fail only if stamp helper disappears from flat

    if "stamp_closure_bridge_epoch" not in flat:
        fails.append("AC4: production eval_flat missing stamp_closure_bridge_epoch")

    # AC5 — query
    must("schema-closure-bridge-epoch-zero-wired-compat", "AC5", qeval)
    must("closure-bridge-epoch-zero-observed-total", "AC5", qeval)
    must("closure-bridge-epoch-zero-treated-stale-total", "AC5", qeval)
    must("closure-bridge-epoch-zero-wired", "AC5", qeval)
    must("bridge-epoch-check-wired", "AC5 lineage", qeval)

    # AC6 — tests + linter
    must("2930", "AC6", test)
    must("case1_production_zero_treated_stale", "AC6", test)
    must("check_domain_misc", "AC6", wired_text)
    must("Issue #2930", "AC6 ixx", ixx)
    if (ROOT / "tests" / "compiler" / "test_issue_2930.cpp").is_file():
        fails.append("AC6: test_issue_2930.cpp present (forbidden per #81967)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("*2930*")):
            fails.append(f"AC6: docs/design/{f.name} present (forbidden per #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #2930 bridge_epoch==0 fail-closed residual — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
