#!/usr/bin/env python3
# module: scripts/coverage/modules/wal_fail_closed_force_wal.py
"""Issue #3302: force_wal production path default-arms WAL fail-closed.

#3109 added AURA_WAL_APPEND_FAIL_CLOSED opt-in. Production already
force_wal (Restricted / Strict / multi_tenant) but fail-closed stayed
fail-open unless env was set — durable write + evidence capture unpaired.

Contract (one row per AC):
  AC1  Soft / AURA_SANDBOX=off / production_defaults_active()==0:
       fail-closed inactive; defaulted-by-force-wal=0; no overflow write
  AC2  Restricted or Strict or multi_tenant force_wal (no FAIL_OPEN):
       wal_append_fail_closed_active()==true; inject fail → overflow ring
  AC3  AURA_WAL_APPEND_FAIL_OPEN=1 + force_wal: fail-open + #3056 SLO;
       no overflow push
  AC4  AURA_WAL_APPEND_FAIL_CLOSED=1 still forces on (without FAIL_OPEN)
  AC5  fail-closed + overflow full: require_effect deny (Restricted and
       Strict; #3493 drops the extra is_strict() conjunct)
  AC6  Additive query keys; #3109/#3056/#3211 linters still wired;
       no invent test_issue_3302.cpp; no docs/design/3302-*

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
    sd = _read("src/compiler/security_defaults.hh")
    sew = _read("src/core/security_event_wal.hh")
    ev = _read("src/compiler/evaluator_security.cpp")
    sec = _read("src/compiler/evaluator_primitives_security.cpp")
    test = _read("tests/compiler/test_security_posture_trail.cpp")
    tdev = _read("src/compiler/typed_mutation_audit.h")
    linter_check_b = _read("scripts/coverage/modules/wal_append_fail_closed.py")
    linter_check = _read("scripts/coverage/modules/wal_append_fail_slo.py")
    linter_check_c = _read("scripts/coverage/modules/wal_append_fail_schedule.py")

    # ── AC1 Soft zero cost ──────────────────────────────────────────────
    must("aura_production_defaults_active_probe() == 0", "AC1 Soft probe gate", slo)
    must("set_wal_fail_closed_defaulted_by_force_wal(false)", "AC1 Soft clears flag", tdev)
    must("3302 AC1", "AC1 test marker", test)

    # ── AC2 force_wal default pair ──────────────────────────────────────
    must("set_wal_fail_closed_defaulted_by_force_wal(true)", "AC2 arm on force_wal enable", sd)
    must("wal_fail_closed_defaulted_by_force_wal()", "AC2 helper reads flag", slo)
    must("kWalAppendFailClosedForceWalIssue = 3302", "AC2 issue stamp", slo)
    must("3302 AC2", "AC2 test marker", test)

    # ── AC3 explicit opt-out ────────────────────────────────────────────
    must("AURA_WAL_APPEND_FAIL_OPEN", "AC3 opt-out env", slo)
    must("wal_env_flag_truthy(::aura::config::Key::AURA_WAL_APPEND_FAIL_OPEN)", "AC3 OPEN check", slo)
    must("3302 AC3", "AC3 test marker", test)

    # ── AC4 explicit opt-in ─────────────────────────────────────────────
    must("wal_env_flag_truthy(::aura::config::Key::AURA_WAL_APPEND_FAIL_CLOSED)", "AC4 CLOSED check", slo)
    must("3302 AC4", "AC4 test marker", test)

    # ── AC5 overflow full deny (reuse #3109 path; #3493 not Strict-only) ─
    must(
        "if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&",
        "AC5 deny precondition",
        ev,
    )
    must("wal_overflow_ring_full()", "AC5 overflow full", ev)
    deny_idx = ev.find("if (req_bits != 0 && ::aura::core::wal_slo::wal_append_fail_closed_active() &&")
    if deny_idx < 0:
        fails.append("AC5: require_effect deny if missing")
    elif "is_strict()" in ev[deny_idx : deny_idx + 400]:
        fails.append("AC5: deny if still ANDs is_strict() (#3493 Restricted+MT)")
    must("3302 AC5", "AC5 test marker", test)
    must("3493", "AC5 #3493 Restricted overflow deny", test)
    must("kWalOverflowRingCapacity = 256", "AC5 ring capacity", sew)

    # ── #3639 residual: same-mutate append-miss fail-closed ─────────────
    # The force_wal default-armed fail-closed face now extends to THIS
    # mutate: the gate consumes the append result; exactly one bare
    # (void)append remains (emit_mutation_audit observe path).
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

    # ── AC6 query + lineage + no-invent ─────────────────────────────────
    must('insert_kv("wal-fail-closed-defaulted-by-force-wal"', "AC6 additive key", sec)
    must(
        'insert_kv("schema-aura-core-wal-slo-k-wal-append-fail-closed-force-wal"',
        "AC6 schema-aura-core-wal-slo-k-wal-append-fail-closed-force-wal",
        sec,
    )
    must(
        'insert_kv("signature-aura-core-wal-slo-k-wal-append-fail-closed-force-wal"',
        "AC6 signature-aura-core-wal-slo-k-wal-append-fail-closed-force-wal",
        sec,
    )
    must('insert_kv("wal-fail-closed-active"', "AC6 3109 key preserved", sec)
    must("check_domain_core", "AC6 gate wiring", wired_text)
    must("check_domain_core", "AC6 3109 linter still wired", wired_text)
    must("check_domain_core", "AC6 3056 linter still wired", wired_text)
    must("check_domain_core", "AC6 3211 linter still wired", wired_text)
    must("3109", "AC6 3109 lineage", linter_check_b)
    must("3056", "AC6 3056 lineage", linter_check)
    must("3211", "AC6 3211 lineage", linter_check_c)
    must("3302 AC6", "AC6 test marker", test)
    if (ROOT / "tests" / "compiler" / "test_issue_3302.cpp").is_file():
        fails.append("AC6: test_issue_3302.cpp present (forbidden #81967)")
    if (ROOT / "tests" / "core" / "test_issue_3302.cpp").is_file():
        fails.append("AC6: tests/core/test_issue_3302.cpp present (forbidden #81967)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3302-*")):
            fails.append(f"AC6: docs/design/{f.name} present (forbidden #1655)")

    if fails:
        for f in fails:
            print(f"FAIL: {f}", file=sys.stderr)
        print(f"\n{len(fails)} contract row(s) failed", file=sys.stderr)
        return 1
    print("OK: Issue #3302 force_wal default fail-closed — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
