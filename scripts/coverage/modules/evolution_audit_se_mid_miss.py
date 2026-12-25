#!/usr/bin/env python3
# module: scripts/coverage/modules/evolution_audit_se_mid_miss.py
"""Issue #3284 linter — evolution-audit-decision SE match discipline.

Residual of #3114/#3280 (Agent decision correctness, P1): the
query:evolution-audit-decision SE walk only filtered by mid when the
explicit-mid arg (filt_mid) was present — on the default last-stamped path
it bound the LATEST SE row of ANY mid beside a typed hit for mid M, so a
typed Error/Rollback for M could be published with mid N's SE reason /
denied (cross-mid SE bleed). Fix: SE match discipline — when join_mid != 0
(explicit arg or default last_stamped path), only accept SE rows with
e.mutation_id == join_mid; if none, publish additive se-mid-miss=1 (mirror
typed-trail-miss) and leave last-se-reason-code=0 / empty reason /
last-se-denied=0. Schema additive only (AC4); Soft / no :durable stays zero
disk I/O (AC3).

Gate rows:
  G1  evaluator_primitives_security.cpp cites Issue #3284.
  G2  SE walk filters by join_mid (not filt_mid): se_filter_by_mid
      (`filt_mid || join_mid != 0`) so explicit 0 (#3738 refuse class)
      and default last-stamped both refuse a different mid's SE.
  G3  se_mid_miss computed from a same-mid SE hit:
      `se_mid_miss = (se_filter_by_mid && !se_mid_hit) ? 1 : 0`.
  G4  additive se-mid-miss key inserted (`insert_kv("se-mid-miss", ...)`).
  G5  additive schema/issue sentinels schema-marker-compat-u + signature-marker-compat-w present;
      existing schema/issue sentinels unchanged (no renames).
  G6  durable WAL path still gated on want_durable + production
      (AC3: Soft / no :durable zero disk I/O).
  G7  test ACs in tests/compiler/test_evolution_audit_decision_forensic.cpp
      (#3152 suite home, #81967) citing #3284.
  G8  run_checks.py gates this linter.
  G9  no docs/design/3284-* (per #1655), no tests/issue*/test_issue_3284.cpp
      (per #81967).

Exit 0 = all rows satisfied.
"""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "checks"))  # noqa: E402  (_wiring sibling)
from _wiring import WIRED_TEXT as wired_text  # noqa: E402  (sibling helper)

failures: list[str] = []


def must(ok: bool, label: str) -> None:
    if ok:
        print(f"  OK: {label}")
    else:
        failures.append(label)
        print(f"  FAIL: {label}")


def read(rel: str) -> str:
    p = ROOT / rel
    try:
        return p.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return ""


def main() -> int:
    print("=== #3284 evolution-audit-decision SE match discipline linter ===")
    src = read("src/compiler/evaluator_primitives_security.cpp")
    test = read("tests/compiler/test_evolution_audit_decision_forensic.cpp")

    must("Issue #3284" in src, "G1: evaluator_primitives_security.cpp cites Issue #3284")
    must(
        "se_filter_by_mid = filt_mid || join_mid != 0" in src
        and "se_filter_by_mid && e.mutation_id != join_mid" in src,
        "G2: SE walk filters by join_mid (not filt_mid)",
    )
    must(
        "se_mid_miss = (se_filter_by_mid && !se_mid_hit) ? 1 : 0" in src,
        "G3: se_mid_miss computed from same-mid SE hit",
    )
    must('insert_kv("se-mid-miss", se_mid_miss)' in src, "G4: additive se-mid-miss key")
    must(
        'insert_kv("schema-marker-compat-u", 3284)' in src and 'insert_kv("signature-marker-compat-w", 3284)' in src,
        "G5: schema-marker-compat-u + signature-marker-compat-w sentinels additive",
    )
    # Issue #3298: durable read-back gate aligned to the Full hard face —
    # production_defaults_active() || get_strategy() == AuditStrategy::Full.
    # Soft / Sampled (non-production, non-Full) still skip disk I/O (AC3).
    # Issue #3674: the gate admits the auto_durable arm beside the explicit
    # force — auto_durable carries its own production/Full + both-rings-miss
    # + WAL-enabled terms, so the Soft contract below is unchanged.
    must(
        "(want_durable || auto_durable) && join_mid != 0" in src
        and "production_defaults_active() || get_strategy() == AuditStrategy::Full" in src,
        "G6: durable WAL path gated on production/Full (AC3 zero disk I/O for Soft)",
    )
    must(
        "ac8_se_mid_miss" in test and "Issue #3284" in test,
        "G7: test ACs in test_evolution_audit_decision_forensic.cpp cite #3284",
    )
    must("check_domain_core.py" in wired_text, "G8: run_checks.py gates linter")

    docs_ok = True
    if (ROOT / "docs/design").exists():
        docs_ok = not any(p.name.startswith("3284-") for p in (ROOT / "docs/design").glob("3284-*"))
    must(docs_ok, "G9a: no docs/design/3284-* per #1655")
    must(
        not (ROOT / "tests" / "issues" / "test_issue_3284.cpp").exists(),
        "G9b: no tests/issues/test_issue_3284.cpp per #81967",
    )

    print()
    if failures:
        print(f"#3284 linter FAILED: {len(failures)} gate(s) — {failures}")
        return 1
    print("#3284 linter: all gates OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
