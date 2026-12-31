#!/usr/bin/env python3
# module: scripts/coverage/modules/bare_nodeid_foreign_stamp.py
"""Issue #3415: occupancy NodeId must not restamp a foreign owner as caller.

Residual of #3365 / #2942: require_effect_for_node_id always
make_stamped_ref(caller) so Restricted+MT occupancy int on a shared
workspace_flat_ passes cur==target. require_effect isolation target
was always capability_tenant_id_ (unlike resolve_stamped).

Contract:
  AC1 Restricted+MT: existing foreign stamp on NodeId → IsolationDeny
  AC2 stamped foreign on_ref still denies (#2658)
  AC3 same-tenant stamped ref still allows
  AC4 Soft / single-tenant Restricted occupancy unchanged
  AC5 no Mutate grant → deny, body zero side-effect
  AC6 extend test_require_effect_auto_isolation +
      test_tenant_isolation_enforcement; no invent / docs/design;
      no new query key
  AC7 resolve_mutate_node_arg packed path keeps stamp (no occupancy
      restamp)
  AC1b(#3629) the stamp store is a direct-mapped occupancy ring
      (per-slot seqlock) — the evictable single slot is gone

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


def _brace_body(src: str, anchor: str) -> str:
    """Body of the first { ... } block after anchor.

    Issue #5190 grew the bodies this script pins past the fixed character
    budgets it used, so a window truncated and reported a live gate as
    missing. Match braces instead (skipping literals and comments).
    """
    at = src.find(anchor)
    if at < 0:
        return ""
    i = src.find("{", at)
    if i < 0:
        return ""
    depth = 0
    n = len(src)
    while i < n:
        c = src[i]
        if c in ('"', "'"):
            q = c
            i += 1
            while i < n and src[i] != q:
                if src[i] == "\\":
                    i += 1
                i += 1
        elif c == "/" and i + 1 < n and src[i + 1] == "/":
            j = src.find("\n", i)
            i = n if j < 0 else j
            continue
        elif c == "/" and i + 1 < n and src[i + 1] == "*":
            j = src.find("*/", i + 2)
            i = n if j < 0 else j + 1
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return src[at : i + 1]
        i += 1
    return src[at:]


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    sec = _read("src/compiler/evaluator_security.cpp")
    mut = _read("src/compiler/evaluator_primitives_mutate.cpp")
    ixx = _read("src/compiler/evaluator.ixx")
    prov = _read("src/core/provenance_tracker.hh")
    test_req = _read("tests/compiler/test_require_effect_auto_isolation.cpp")
    test_iso = _read("tests/core/test_tenant_isolation_enforcement.cpp")
    q = _read("src/compiler/evaluator_primitives_query.cpp")
    qws = _read("src/compiler/evaluator_primitives_query_workspace.cpp")
    posture = _read("src/compiler/evaluator_primitives_security.cpp")

    # AC1 — for_node_id consults existing stamp; require_effect target
    # uses foreign ref_tenant.
    must("Issue #3415", "AC1", sec)
    must("existing_stamp_for_node", "AC1", sec)
    must("note_stamped_node", "AC1", sec)
    must("kBareNodeIdIsolationIssue = 3415", "AC1", ixx)
    must("node_occupancy_ring", "AC1", prov)
    must("kNodeOccupancyRingSlots = 256", "AC1(#3629) ring size", prov)
    must("kNodeOccupancyRingIssue = 3629", "AC1(#3629) stamp", prov)
    must("kNodeOccupancyRingIssue", "AC1(#3629) ixx re-export", ixx)
    must(
        "slot.seq.compare_exchange_weak(s, s + 1u, std::memory_order_acq_rel",
        "AC1(#3629/#6349) seqlock multi-writer odd claim",
        prov,
    )
    must(
        "aura::util::thread_fence(std::memory_order_release)",
        "AC1(#6349) seqlock write fence",
        prov,
    )
    must("slot.seq.load(std::memory_order_acquire)", "AC1(#3629) seqlock read fence", prov)
    must("case1_interleaved_stamp_keeps_occupancy", "AC1(#3629) auto-isolation suite", test_req)
    sec.find("bool Evaluator::require_effect_for_node_id")
    # Issue #3641: the consult now carries the same-slot collision-borrow
    # block (occupant tenant → foreign deny) before the on_ref call — the
    # window must span the whole function body.
    # Issue #4039: the borrow is tracked (collision_borrow) and a
    # same-tenant/untenanted occupant collision denies via the shared
    # unstamped-ref face before any caller-stamp — window extended again.
    # Issue #4051: the consult now opens with the seqlock Uncertain
    # fail-closed arm (odd-seq / torn read is not an empty slot) — window
    # extended to span the whole function body again.
    fn_body = _brace_body(sec, "bool Evaluator::require_effect_for_node_id")
    must("existing_stamp_for_node", "AC1 for_node_id", fn_body)
    must("require_effect_on_ref", "AC1 for_node_id", fn_body)
    must("make_stamped_ref", "AC1 for_node_id same-tenant", fn_body)
    must("Issue #3641", "AC1(#3641) collision borrow cite", fn_body)
    must("Issue #4039", "AC1(#4039) collision deny cite", fn_body)
    must("collision_borrow", "AC1(#4039) borrow tracked", fn_body)
    must(
        "collision_borrow && (existing == 0 || existing == caller)",
        "AC1(#4039) same-tenant collision deny branch",
        fn_body,
    )
    must(
        "check_workspace_isolation(caller, /*ref_tenant=*/0",
        "AC1(#4039) unstamped-ref deny face",
        fn_body,
    )
    must("occupying_stamp_for_node", "AC1(#3641) slot borrow", fn_body)
    if "make_stamped_ref(node_id)" in fn_body.split("existing_stamp_for_node")[0]:
        fails.append("AC1: for_node_id must consult existing stamp before restamping caller")

    # Issue #5190: the 2500-char budget truncated this window once the
    # hash-set! local-table arm was prepended; bracket the real body.
    req_body = _brace_body(sec, "bool Evaluator::require_effect(")
    must("iso_target", "AC1 require_effect", req_body)
    must("/*ref_tenant=*/ref_tenant", "AC1 require_effect", req_body)
    must("/*target=*/iso_target", "AC1 require_effect", req_body)

    must("Issue #3415", "AC1 mutate", mut)
    must("existing_stamp_for_node", "AC1 mutate occupancy", mut)

    # AC2 — on_ref foreign still the stamped path.
    must("require_effect_on_ref", "AC2", sec)
    must("Issue #2658", "AC2 lineage", sec)

    # AC3 — same-tenant still stamps caller.
    must("ref = make_stamped_ref(node_id)", "AC3", fn_body)

    # AC4 — Soft / single-tenant skip consult.
    must("restricted && mt", "AC4", fn_body)
    stamp = sec.find("void Evaluator::stamp_stable_ref")
    # Issue #3641: the note call now carries the consult-regime refuse
    # predicate — the window must span to the refuse flag at the call.
    stamp_body = sec[stamp : stamp + 2800] if stamp >= 0 else ""
    must("sandbox_mode_ || effect_sandbox_mode() != 0", "AC4 Soft skip note", stamp_body)
    must("refuse_foreign_owner", "AC4(#3641) refuse wiring", stamp_body)

    # AC5/AC6 — existing suites + no invent / no new query key.
    must("case1_occupancy_foreign_stamp_denies", "AC6 auto-isolation", test_req)
    must("Issue #3415", "AC6 auto-isolation", test_req)
    must("ac3415", "AC6 tenant-isolation", test_iso)
    must("Issue #3415", "AC6 tenant-isolation", test_iso)
    must("check_domain_misc", "AC6 build", wired_text)
    if "schema-3415" in mut or "schema-3415" in q or "schema-3415" in qws or "schema-3415" in posture:
        fails.append("AC6: new schema-3415 query key (forbidden)")
    if (ROOT / "tests" / "issues" / "test_issue_3415.cpp").is_file():
        fails.append("AC6: tests/issues/test_issue_3415.cpp present (forbidden)")
    if (ROOT / "tests" / "compiler" / "test_issue_3415.cpp").is_file():
        fails.append("AC6: tests/compiler/test_issue_3415.cpp present (forbidden)")
    if (ROOT / "tests" / "core" / "test_issue_3415.cpp").is_file():
        fails.append("AC6: tests/core/test_issue_3415.cpp present (forbidden)")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3415-*")):
            fails.append(f"AC6: docs/design/{f.name} present (forbidden #1655)")

    # AC7 — packed resolve keeps stamp; no occupancy restamp.
    # Issue #5033: the resolver body moved into RegSplitParts::mutate_resolve_node_arg
    # (the local lambda is now a thin delegation), so anchor on the helper.
    resolve = mut.find("RegSplitParts::mutate_resolve_node_arg(")
    if resolve < 0:
        resolve = mut.find("auto resolve_mutate_node_arg")
    packed = mut.find("if (auto packed = RegSplitParts::mutate_unpack_stable_ref_arg", resolve) if resolve >= 0 else -1
    int_br = mut.find("if (is_int(arg))", packed) if packed >= 0 else -1
    packed_body = mut[packed:int_br] if packed >= 0 and int_br > packed else ""
    must("Issue #3415", "AC7 packed", packed_body)
    if "make_stamped_ref(" in packed_body:
        fails.append("AC7: packed resolve_mutate_node_arg must not make_stamped_ref")
    must("require_effect_on_ref", "AC7 add_mutate on_ref", mut)

    if fails:
        print("bare_nodeid_foreign_stamp: FAIL")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK: Issue #3415/#3629 occupancy NodeId foreign-stamp isolation — all AC rows satisfied")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
