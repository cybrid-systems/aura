#!/usr/bin/env python3
# module: scripts/coverage/modules/agent_decision_facade_headroom.py
"""Issue #3339 / #3807 / Issue #3882: Agent decision facade planned_keys headroom.

Agent single-hash decision facades must keep
planned_keys >= actual insert_kv count + 8. Additive insert_kv must
raise planned_keys. hash-overflow on these facades is a hard fail
(non-Agent catalogs may still stamp #3020 overflow). Prefer
query_hash_capacity_for over a magic FlatHashTable::create(N).

Issue #3807: query:orch-module-stats (~390 live insert_kv, planned=512)
joins the same headroom CI so orch growth cannot silently drop Agent keys.

Issue #3882: CI fails when live keys + 8 > planned for posture / playbook /
evolution-snapshot / orch-module (same pin list as AC1). No new check file.

Issue #4140: query:arena-moving-densify-health (obs jit) joins the same
headroom CI — live 79 (+2 #4140 stamps) sat under planned 84 < live+8;
planned raised to 96 via kArenaMovingDensifyHealthPlannedKeys. The densify
handler checks overflow via its bounded local insert_kv lambda (overflowed
flag into query_hash_finish), not insert_kv_checked — same hash-overflow
contract.

Issue #4284: re-count at the current tip is 81 live insert_kv
(live+8 = 89 <= planned 96). The #4140 raise already closed the
underheadroom this issue reported against tip 3534bec (capacity_for(84),
densify missing from this pin list). The pin stays; do not bump planned
and do not add a query key.

Issue #4141: query:capability-effect-stats (Agent security stats facade)
joins the same headroom CI — live 177 (+2 #4141 stamps) against planned
186 left headroom 9, one additive key from the live+8=185 breach; planned
raised to 192 via kCapabilityEffectStatsPlannedKeys. Same bounded local
insert_kv lambda / overflowed flag contract as densify (#4140).

Issue #4285: re-count at the current tip is 179 live insert_kv.
live+16 = 195, so planned 192 was short of the requested buffer.
Planned is 208. No new query key. The +8 gate above still applies.

Contract (one row per AC):
  AC1  planned >= actual + 8 on evolution-audit-decision /
       security-posture / type-linear-commit-health /
       type-linear-evolution-snapshot / reload-recovery-playbook /
       reload-recovery-state (#3846) / orch-module-stats (#3807) /
       arena-moving-densify-health (#4140) /
       capability-effect-stats (#4141)
  AC2  tests under production_defaults assert hash-overflow is absent
  AC3  +20 dummy keys without raising planned would fail AC1 on
       evolution-audit-decision
  AC4  Soft / no new query key names; #3020 linter retained
  AC5  linter after #3020; tests in test_engine_metrics_facade;
       no invent / no docs/design

Exit 0 = all rows satisfied.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

HEADROOM = 8
INSERT_RE = re.compile(r'insert_kv(?:_str)?\(\s*"([^"]+)"')
PLANNED_RE = re.compile(r"constexpr std::size_t (\w+PlannedKeys)\s*=\s*(\d+)")


def _read(rel: str) -> str:
    p = ROOT / rel
    return p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""


def _block(src: str, query: str) -> str:
    """Slice handler body for *query*.

    Prefer the registration that defines PlannedKeys + insert_kv so
    comment mentions (e.g. orch-module-stats docs near parallel-intend)
    do not win over the live query_hash_finish facade (#3807).

    Issue #3846: also consider a window *before* the registration string
    when the builder is a shared named lambda registered after its body
    (query:reload-recovery-state).
    """
    needle = f'"{query}"'
    candidates: list[str] = []
    start = 0
    while True:
        i = src.find(needle, start)
        if i < 0:
            break
        ends: list[int] = []
        # Issue #5244: the handler may end through the shared emitter
        # (primitives_detail::StatsKvTable::finish / stats_hash_from_pairs)
        # instead of an open-coded query_hash_finish.
        for tok in (
            "return query_hash_finish",
            "return make_hash",
            "return insert_kv.finish()",
            "return stats_hash_from_pairs(",
        ):
            j = src.find(tok, i + 20)
            if j > i:
                ends.append(j)
        end = min(ends) + 40 if ends else min(len(src), i + 25000)
        # Issue #5033: the handler may be peeled into ordered RegSplitParts
        # insert phases; their insert_kv keys then live after the delegating
        # registration. Widen the window to the TU tail so the key count and
        # the tail sentinels stay in the block.
        if "RegSplitParts::orch_module_stats_part1(" in src[i:end]:
            end = len(src)
        candidates.append(src[i:end])
        # Backward window: shared named-lambda body registered after builder.
        for tok in (
            "return query_hash_finish",
            "return make_hash",
            "return insert_kv.finish()",
            "return stats_hash_from_pairs(",
        ):
            j = src.rfind(tok, max(0, i - 30000), i)
            if j <= 0:
                continue
            k = max(0, j - 25000)
            for marker in (
                "constexpr std::size_t k",  # full PlannedKeys line (#3846)
                "query_hash_capacity_for",
                "reload_recovery_builder",
            ):
                m = src.rfind(marker, k, j)
                if m > 0:
                    k = m
                    break
            candidates.append(src[k : j + 40])
        start = i + 1
    if not candidates:
        return ""
    # Prefer candidate whose PlannedKeys name matches the facade (avoid
    # picking the next handler's PlannedKeys when looking forward).
    for c in candidates:
        m = PLANNED_RE.search(c)
        if m and ("insert_kv" in c or "insert_kv_checked" in c):
            # Prefer reload-recovery-state's own constant when that is query.
            if query.endswith("reload-recovery-state"):
                if m.group(1) == "kReloadRecoveryStatePlannedKeys":
                    return c
                continue
            if query.endswith("reload-recovery-playbook"):
                if m.group(1) == "kReloadRecoveryPlaybookPlannedKeys":
                    return c
                continue
            return c
    for c in candidates:
        if PLANNED_RE.search(c) and ("insert_kv" in c or "insert_kv_checked" in c):
            return c
    for c in candidates:
        if "insert_kv" in c or "insert_kv_checked" in c:
            return c
    return candidates[0]


def _actual(block: str) -> list[str]:
    return INSERT_RE.findall(block)


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    ev = _read("src/compiler/evaluator.ixx")
    sec = _read("src/compiler/evaluator_primitives_security.cpp")
    ref = _read("src/compiler/evaluator_primitives_query_reflect.cpp")
    mut = _read("src/compiler/evaluator_primitives_mutate.cpp")
    agent = _read("src/compiler/evaluator_primitives_agent.cpp")
    obsjit = _read("src/compiler/evaluator_primitives_obs_jit.cpp")
    test = _read("tests/compiler/test_engine_metrics_facade.cpp")
    linter_check = _read("scripts/coverage/modules/query_hash_overflow.py")

    must("kAgentDecisionFacadeHeadroom = 8", "AC1 headroom constant", ev)
    must("kAgentDecisionFacadeHeadroomIssue = 3339", "AC1 stamp", ev)
    must("Additive insert_kv must raise planned_keys", "AC1 comment", ev)
    must("Issue #3882", "AC1/#3882 live-vs-planned pin stamp", ev)

    facades = [
        ("query:evolution-audit-decision", sec, "kEvolutionAuditDecisionPlannedKeys"),
        ("query:security-posture", sec, "kSecurityPosturePlannedKeys"),
        ("query:type-linear-commit-health", ref, "kTypeLinearCommitHealthPlannedKeys"),
        ("query:type-linear-evolution-snapshot", ref, "kTypeLinearEvolutionSnapshotPlannedKeys"),
        ("query:reload-recovery-playbook", mut, "kReloadRecoveryPlaybookPlannedKeys"),
        # Issue #3846: reload-recovery-state joins Agent decision headroom gate
        ("query:reload-recovery-state", mut, "kReloadRecoveryStatePlannedKeys"),
        # Issue #3807: primary Agent soak surface (~390 live / planned 512)
        ("query:orch-module-stats", agent, "kOrchModuleStatsPlannedKeys"),
        # Issue #4140 / #4284: densify-health joins the Agent decision
        # headroom gate. Re-count holds at planned 96 (81 live, live+8
        # = 89); do not bump further until a later batch needs it.
        ("query:arena-moving-densify-health", obsjit, "kArenaMovingDensifyHealthPlannedKeys"),
        # Issue #4141 / #4285: capability-effect-stats joins the Agent
        # decision headroom gate. Re-count is 179 live; planned 208
        # covers live+16 = 195. No new key.
        ("query:capability-effect-stats", sec, "kCapabilityEffectStatsPlannedKeys"),
    ]

    evo_planned = 0
    evo_actual = 0
    for query, src, planned_name in facades:
        block = _block(src, query)
        if not block:
            fails.append(f"AC1: {query} handler not found")
            continue
        keys = _actual(block)
        actual = len(keys)
        m = PLANNED_RE.search(block)
        if not m or m.group(1) != planned_name:
            fails.append(f"AC1: {query} missing {planned_name}")
            continue
        planned = int(m.group(2))
        if planned < actual:
            fails.append(f"AC1: {query} planned {planned} < actual {actual}")
        elif planned < actual + HEADROOM:
            fails.append(f"AC1: {query} planned {planned} < actual {actual} + {HEADROOM} headroom")
        must("query_hash_capacity_for", f"AC1 {query} capacity helper", block)
        if query in ("query:arena-moving-densify-health", "query:capability-effect-stats"):
            # Issues #4140/#4141 + #5244: densify + capability-effect need a
            # bounded probe whose miss stamps overflow (hash-overflow contract)
            # instead of returning void for capacity. Since #5244 that probe is
            # primitives_detail::StatsKvTable (one copy); the handler must route
            # its keys through it, or keep the local probe + overflowed flag.
            routed = "primitives_detail::StatsKvTable" in block or (
                "bool overflowed = false" in block and "overflowed = true" in block
            )
            if not routed:
                fails.append(f"AC1 {query} bounded probe / overflow routing")
        else:
            must("insert_kv_checked", f"AC1 {query} checked insert", block)
        if "query_hash_finish" not in block and ".finish()" not in block:
            fails.append(f"AC1 {query} finish")
        if query == "query:evolution-audit-decision":
            evo_planned = planned
            evo_actual = actual
            must('insert_kv("schema-evolution-audit-decision"', "AC1 evolution schema-evolution-audit-decision", block)
            must('insert_kv("suggested-next-code"', "AC1 suggested-next-code", block)
            must('insert_kv("last-audit-mid"', "AC1 last-audit-mid", block)
        if query == "query:security-posture":
            must('insert_kv("schema-epoch-fence-hits-compat"', "AC1 posture schema-epoch-fence-hits-compat", block)
            # Issue #4016: additive PDA on primary posture (capability/evolution parity)
            must('insert_kv("production-defaults-active"', "AC1/#4016 posture PDA", block)
        if query == "query:reload-recovery-state":
            must("insert_kv_checked", "AC1/#3846 state insert_kv_checked", block)
            must('insert_kv("residual-force-auto-heal-total"', "AC1/#3846/#3847 heal total", block)
            must('insert_kv("residual-force-auto-heal-wired"', "AC1/#3846/#3847 heal wired", block)
            must('insert_kv("schema-schema-v"', "AC1/#3846/#3847 schema-schema-v", block)
            must('insert_kv("signature-case-q"', "AC1/#3846/#3847 signature-case-q", block)
        if query == "query:arena-moving-densify-health":
            must(
                'insert_kv("schema-pin-or-guard-soft-gate-wired-compat"',
                "AC1/#4140 densify schema-pin-or-guard-soft-gate-wired-compat",
                block,
            )
            must(
                'insert_kv("signature-pin-or-guard-soft-gate-wired-compat"',
                "AC1/#4140 densify signature-pin-or-guard-soft-gate-wired-compat",
                block,
            )
        if query == "query:capability-effect-stats":
            must(
                'insert_kv("schema-mid-join-fail-closed-armed-compat"',
                "AC1/#4141 legacy schema-mid-join-fail-closed-armed-compat",
                block,
            )
            must(
                'insert_kv("schema-process-se-tenant-unset-total-compat"',
                "AC1/#4141 capability-effect schema-process-se-tenant-unset-total-compat",
                block,
            )
            must(
                'insert_kv("signature-process-se-tenant-unset-total-compat"',
                "AC1/#4141 capability-effect signature-process-se-tenant-unset-total-compat",
                block,
            )
        if query == "query:orch-module-stats":
            must("insert_kv_checked", "AC1 orch insert_kv_checked", block)
            must("query_hash_finish", "AC1 orch query_hash_finish", block)
            must('insert_kv("orch-module-stats-overflow-wired"', "AC1 orch overflow-wired", block)
            # Soft/Off: no second metrics bus / no query key rename (#3807 AC2/AC3)
            if "query:orch-module-stats-v2" in agent or "query:orch-module-stats2" in agent:
                fails.append("AC4: orch-module-stats renamed (forbidden)")

    # Issue #3881: obs_eval no longer dual-registers security-posture.
    # Headroom is pinned on the security SSOT above.

    must("ac3339_2_no_overflow", "AC2 test", test)
    must("hash-overflow", "AC2 test overflow key", test)
    must("apply_production_audit_defaults", "AC2 production", test)
    must("query:orch-module-stats", "AC2/#3807 orch in production overflow hard-fail", test)
    must("3882 AC1: CI pins posture", "AC1/#3882 posture pin test", test)
    must("3882 AC1: CI pins playbook", "AC1/#3882 playbook pin test", test)
    must("3882 AC1: CI pins evolution", "AC1/#3882 evolution pin test", test)
    must("3882 AC1: CI pins orch", "AC1/#3882 orch pin test", test)
    must("ac4140_2_no_overflow", "AC2/#4140 densify production overflow test", test)
    must("ac4141_2_no_overflow", "AC2/#4141 capability-effect production overflow test", test)

    if evo_actual > 0 and evo_planned >= (evo_actual + 20) + HEADROOM:
        fails.append(
            f"AC3: evolution planned {evo_planned} absorbs +20 dummy keys "
            f"(actual {evo_actual}); keep slack < 20+{HEADROOM}"
        )
    must("ac3339_3_plus20", "AC3 test cite", test)

    must("check_domain_observability", "AC4 #3020 linter retained", wired_text)
    must("Issue #3020", "AC4 #3020 linter body", linter_check)
    must("engine:metrics", "AC4 facade unchanged", test)
    must("ac3339_4_soft", "AC4 Soft test", test)

    must("check_domain_orch", "AC5 wiring", wired_text)
    # Ordering was a property of the deleted sequential chain (#5246):
    # both checks are gated by run_checks.py discovery now.
    must("check_domain_observability", "AC5: linter must be gated by run_checks.py (both gated)", wired_text)
    must(
        "agent_decision_facade_headroom",
        "AC5: linter must be gated by run_checks.py (both gated)",
        wired_text,
    )
    must("ac3339_5_no_invent", "AC5 test", test)
    if (ROOT / "tests" / "compiler" / "test_issue_3339.cpp").is_file():
        fails.append("AC5: tests/compiler/test_issue_3339.cpp present (forbidden #81967)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3339-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #3339/#3807/#3846/#3882/#4140/#4141 Agent decision facade headroom — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
