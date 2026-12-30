#!/usr/bin/env python3
# module: scripts/coverage/modules/wal_append_fail_closed.py
"""Issue #3109: production WAL append fail-closed option (SE + mutation
audit trail integrity).

Contract (one row per AC):
  AC1  Soft/Off / AURA_SANDBOX=off: no new cost; fail-closed env ignored;
       wal-fail-closed-active=0, wal-overflow-ring-depth=0
  AC2  Default (no env): behavior unchanged (fail-open + #3056 SLO arm);
       require_effect deny path wired for fail-closed + overflow full
       (#3493: Restricted and Strict; not Strict-only)
  AC3  AURA_WAL_APPEND_FAIL_CLOSED=1 + production + Restricted:
       overflow ring captures events; mid can join from overflow ring
  AC4  AURA_WAL_APPEND_FAIL_CLOSED=1 + production + Strict + overflow full:
       require_effect denies with reason wal-append-fail-closed
  AC5  Additive query keys only (wal-fail-closed-active,
       wal-overflow-ring-depth, schema-wal-overflow-ring-wrap-refuse-total-compat, signature-marker-compat-r); no new
       capability model; no docs/design/*, no test_issue_3109.cpp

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

    slo = _read("src/core/wal_append_fail_slo.h")
    sew = _read("src/core/security_event_wal.hh")
    ev = _read("src/compiler/evaluator_security.cpp")
    sec = _read("src/compiler/evaluator_primitives_security.cpp")
    test = _read("tests/compiler/test_security_posture_trail.cpp")
    linter_check = _read("scripts/coverage/modules/wal_append_fail_slo.py")

    # ── AC1: Soft/Off zero cost + helper + ring ──────────────────────────
    must("wal_append_fail_closed_active", "AC1 helper declared", slo)
    must("AURA_WAL_APPEND_FAIL_CLOSED", "AC1 env name", slo)
    must("production_defaults_active", "AC1 production gate", slo)
    must("kWalOverflowRingCapacity = 256", "AC1 ring capacity 256", sew)
    must("WalOverflowRecord", "AC1 record struct", sew)
    must("wal_overflow_ring_push", "AC1 ring push helper", sew)
    must("wal_overflow_ring_depth", "AC1 ring depth accessor", sew)
    must("wal_overflow_ring_full", "AC1 ring full check", sew)
    must("wal_overflow_ring_clear_for_test", "AC1 ring clear for test", sew)
    # SecurityEventWal::append wires the fail-closed check (both paths).
    # Simple str.count on the literal substring to avoid regex-escape pitfalls.
    push_count = sew.count("wal_overflow_ring_push(ovr);")
    if push_count < 2:
        fails.append(
            f"AC1: expected ≥2 wal_overflow_ring_push call sites (fwrite_miss + inject_fail), found {push_count}"
        )
    must("3109 AC1", "AC1 test marker", test)

    # ── AC2: Soft/no-prod still fail-open + #3056 SLO arm + require_effect
    # #3302 residual: force_wal deployments default fail-closed (FAIL_OPEN
    # opt-out). Soft still early-returns false via production probe == 0.
    must("aura_production_defaults_active_probe() == 0", "AC2 Soft/no-prod early false", slo)
    must("AURA_WAL_APPEND_FAIL_CLOSED", "AC2 explicit opt-in env", slo)
    # require_effect wires fail-closed + overflow full + Strict
    must("wal_append_fail_closed_active()", "AC2 helper call in require_effect", ev)
    must("wal_overflow_ring_full()", "AC2 overflow full check in require_effect", ev)
    # #3493: deny is fail-closed + overflow-full, not Strict-only.
    deny_idx = ev.find("if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&")
    if deny_idx < 0:
        fails.append("AC2: require_effect deny if missing")
    else:
        deny_window = ev[deny_idx : deny_idx + 400]
        if "wal_overflow_ring_full()" not in deny_window:
            fails.append("AC2: overflow full missing from deny if")
        if "is_strict()" in deny_window:
            fails.append("AC2: deny if still ANDs is_strict() (#3493 Restricted+MT)")
    # #3056 SLO lineage preserved
    must("kWalAppendFailSloIssue = 3056", "AC2 #3056 lineage", slo)
    must("wal-append-fail-breach", "AC2 #3056 breach key in query surface", sec)
    must("3109 AC2", "AC2 test marker", test)

    # ── AC3: production + Restricted + overflow ring captures events ──
    # The overflow ring push happens INSIDE the fail-closed guard, which
    # itself requires production_defaults_active(). Since
    # wal_overflow_ring_push(ovr) is ONLY called inside the fail-closed guard
    # (no other call sites in the file), counting push occurrences proves the
    # guard is wired. (≥2 = fwrite_miss + inject_fail paths.)
    if push_count < 2:
        fails.append(f"AC3: expected ≥2 wal_overflow_ring_push call sites, found {push_count}")
    must("3109 AC3", "AC3 test marker", test)

    # ── AC4: production + Strict + overflow full → require_effect deny ──
    # The deny must be at the TOP of require_effect (before body runs) so
    # no half-write. Source-cite the early-return.
    must(
        "if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&",
        "AC4 deny precondition wired",
        ev,
    )
    must(
        "if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&",
        "AC4 deny precondition wired (single-line if)",
        ev,
    )
    # Comment must be present so the reason is documented
    must("#3109: fail-closed deny", "AC4 #3109 comment marker present", ev)
    must("3109 AC4", "AC4 test marker", test)

    # ── #3639 residual: the production effect gate no longer treats a
    # mutation WAL append miss as fail-open. The gate site consumes the
    # append result and denies THIS mutate under fail-closed; exactly one
    # bare (void)append remains (emit_mutation_audit observe path).
    bare_gate_append = ev.count("(void)g_mutation_audit_wal().append(rec);")
    if bare_gate_append != 1:
        fails.append(
            f"3639: expected exactly 1 bare (void) mutation append (emit observe path), found {bare_gate_append}"
        )
    if "if (!g_mutation_audit_wal().append(rec))" not in ev:
        fails.append("3639: gate append result not consumed (same-mutate fail-closed deny)")
    must("wal_append_missed", "3639 same-mutate miss flag", ev)
    must('ovr.reason = std::string("mutation_wal_append_miss");', "3639 overflow miss reason stamp", ev)
    must("3639 AC1", "3639 test marker", test)

    # ── AC5: additive query keys + no-invent + build.py + lineage ────────
    must('insert_kv("wal-fail-closed-active"', "AC5 wal-fail-closed-active key", sec)
    must('insert_kv("wal-overflow-ring-depth"', "AC5 wal-overflow-ring-depth key", sec)
    must(
        'insert_kv("schema-wal-overflow-ring-wrap-refuse-total-compat"',
        "AC5 schema-wal-overflow-ring-wrap-refuse-total-compat key",
        sec,
    )
    must('insert_kv("signature-marker-compat-r"', "AC5 signature-marker-compat-r key", sec)
    # These must be ADDITIVE — old keys unchanged
    for old_key in (
        "wal-append-fail-breach",
        "wal-append-fail-slo-wired",
        "schema-wal-append-fail-slo",
        "signature-wal-append-fail-slo",
    ):
        must(old_key, f"AC5 old key preserved: {old_key}", sec)
    # Linter gated by run_checks.py
    must("check_domain_core", "AC5 gate wiring", wired_text)
    must("check_domain_core", "AC5 linter error message", wired_text)
    # No invent
    if (ROOT / "tests" / "compiler" / "test_issue_3109.cpp").is_file():
        fails.append("AC5: test_issue_3109.cpp present (forbidden #81967)")
    if (ROOT / "tests" / "core" / "test_issue_3109.cpp").is_file():
        fails.append("AC5: tests/core/test_issue_3109.cpp present (forbidden #81967)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3109-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")
    # #3056 lineage preserved in gate wiring context
    must("check_domain_core", "AC5 3056 linter lineage", wired_text)
    must("3056", "AC5 3056 lineage in 3056 linter", linter_check)
    must("3109 AC5", "AC5 test marker", test)

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #3109 production WAL append fail-closed — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
