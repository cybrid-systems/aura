#!/usr/bin/env python3
# module: scripts/coverage/modules/type_export_full_audit_gate.py
"""Issue #3237: query:type gates on Full audit + no residual dirty/TIMEOUT.

#3004 persist grant + #3031 drain + #3203 TIMEOUT refuse still left a
window: query:type / type_export_is_authoritative could hand Agent a
type computed under Soft observation or before the Full residual face
closed (concurrent densify / nested abort). Production refuses residual;
Soft unchanged; quiet two loads. Reuses force_reason 16. No new query key.

Issue #3316 extends this linter: grant / query resample the residual
face under the #3225 persist seqlock (acquire fence); outermost persist
clears a stale grant BEFORE TypeLinearCommitProof when residual is
observed mid-stamp. No new query key / g_3316_* counter.

Contract:
  AC1 Production + residual dirty/TIMEOUT → not-authoritative; no green proof
  AC2 Soft unchanged; quiet residual-clear is one face load
  AC3 lineage #3004/#3031/#3203/#3225
  AC4 extend test_solve_delta_unresolved_export; this linter; no invent / docs
  #3316 AC1 Production + concurrent densify residual after drain SOLVED
        → not-authoritative until next outermost green
  #3316 AC2 Soft unchanged (face never latches)
  #3316 AC3 no new query schema key; reuse force_reason 16
  #3316 AC4 this linter + test_solve_delta_unresolved_export; no invent / docs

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

    ixx = _read("src/compiler/type_checker.ixx")
    ev = _read("src/compiler/evaluator.ixx")
    aud = _read("src/compiler/typed_mutation_audit.h")
    mb = _read("src/compiler/evaluator_mutation_boundary.cpp")
    prim = _read("src/compiler/evaluator_primitives_eval.cpp")
    tc = _read("src/compiler/evaluator_typecheck.cpp")
    t = _read("tests/compiler/test_solve_delta_unresolved_export.cpp")
    q = _read("src/compiler/evaluator_primitives_query.cpp") + _read(
        "src/compiler/evaluator_primitives_query_type_stats.cpp"
    )

    must("kTypeExportFullAuditGateIssue = 3237", "AC1 stamp", ixx)
    must("type_export_residual_faces_clear", "AC1 helper", aud)
    must("type_export_residual_faces_clear", "AC1 Evaluator", ev)
    must("pending_full_solve_residual_face_hit", "AC1 persist skip", mb)
    must("force_reason=*/16", "AC1 reused force_reason", mb)
    must("ac3237_1_production_residual_not_authoritative", "AC1 test", t)

    must("ac3237_2_soft_quiet", "AC2 test", t)
    must("type_export_residual_faces_clear", "AC2 helper", aud)
    h = ev.find("bool type_export_is_authoritative() const noexcept")
    if h < 0:
        fails.append("AC2: Evaluator type_export_is_authoritative missing")
    else:
        end = ev.find("}", h)
        body = ev[h:end] if end > h else ""
        if "production_defaults_active" in body:
            fails.append("AC2: production_defaults_active on quiet helper")
        if "if (!last_type_solve_solved_)" not in body:
            fails.append("AC2: helper must consult last_type_solve_solved_ first")

    must("grant_type_export_authority", "AC3 #3004 persist", mb)
    must("drain_pending_full_solve_before_commit", "AC3 #3031", mb)
    must("if (!last_type_solve_solved_", "AC3 #3203 grant", ev)
    must("Issue #3225", "AC3 #3225 seqlock", mb)
    must("ac3237_3_lineage", "AC3 test", t)
    if "schema-3237" in q:
        fails.append("AC3: new schema-3237 query key")
    if "g_3237_" in ev or "g_3237_" in aud:
        fails.append("AC3: new g_3237_* counter")

    must("check_domain_compiler", "AC4 wiring", wired_text)
    must("ac3237_4_source_linter", "AC4 test", t)
    must("Issue #3237", "AC4 prim", prim)
    must("Issue #3237", "AC4 typecheck", tc)
    if (ROOT / "tests" / "compiler" / "test_issue_3237.cpp").is_file():
        fails.append("AC4: tests/compiler/test_issue_3237.cpp")
    if (ROOT / "tests" / "issues" / "test_issue_3237.cpp").is_file():
        fails.append("AC4: tests/issues/test_issue_3237.cpp")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3237-*")):
            fails.append(f"AC4: docs/design/{f.name}")

    # ── Issue #3316: seqlock resample + clear stale grant before proof ──
    must("kTypeExportAuthorityRaceIssue = 3316", "3316 stamp", aud)
    must("type_export_residual_faces_stable", "3316 helper", aud)
    must("type_export_residual_faces_stable", "3316 Evaluator grant", ev)
    must("type_export_residual_faces_stable", "3316 Evaluator query", ev)
    must("pending_full_solve_residual_face_hit", "3316 grant explicit residual", ev)
    hs = aud.find("bool type_export_residual_faces_stable()")
    if hs < 0:
        fails.append("3316: type_export_residual_faces_stable missing")
    else:
        end = aud.find("}", hs)
        body = aud[hs:end] if end > hs else ""
        if "g_occurrence_persist_seq" not in body:
            fails.append("3316: stable helper must sample g_occurrence_persist_seq")
        if "thread_fence" not in body:  # ported call: aura::util::thread_fence (#2931)
            fails.append("3316: stable helper must acquire-fence before resample")
        if "g_pending_full_solve_residual_face" not in body:
            fails.append("3316: stable helper must re-sample residual face")
    must("Issue #3316", "3316 persist cite", mb)
    must("clear_type_export_authority", "3316 persist clear", mb)
    cite = mb.find("Issue #3237: concurrent densify")
    if cite < 0:
        fails.append("3316: persist residual cite missing")
    else:
        block = mb[cite : cite + 2200]
        cpos = block.find("clear_type_export_authority")
        bpos = block.find("build_type_linear_commit_proof")
        if cpos < 0:
            fails.append("3316: residual persist path must clear_type_export_authority")
        elif bpos < 0 or cpos > bpos:
            fails.append("3316: clear stale grant BEFORE TypeLinearCommitProof")
    must("ac3316_1_production_densify_residual_after_drain", "3316 AC1 test", t)
    must("ac3316_2_soft_unchanged", "3316 AC2 test", t)
    must("ac3316_3_no_new_schema", "3316 AC3 test", t)
    must("ac3316_4_source_linter", "3316 AC4 test", t)
    if "schema-3316" in q:
        fails.append("3316 AC3: new schema-3316 query key")
    if "g_3316_" in ev or "g_3316_" in aud:
        fails.append("3316 AC3: new g_3316_* counter")
    if (ROOT / "tests" / "compiler" / "test_issue_3316.cpp").is_file():
        fails.append("3316 AC4: tests/compiler/test_issue_3316.cpp")
    if (ROOT / "tests" / "issues" / "test_issue_3316.cpp").is_file():
        fails.append("3316 AC4: tests/issues/test_issue_3316.cpp")
    if docs.is_dir():
        for f in sorted(docs.glob("3316-*")):
            fails.append(f"3316 AC4: docs/design/{f.name}")

    if fails:
        print("FAIL #3237 type_export_full_audit_gate:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3237 type_export_full_audit_gate: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
