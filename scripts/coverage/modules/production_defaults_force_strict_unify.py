#!/usr/bin/env python3
# module: scripts/coverage/modules/production_defaults_force_strict_unify.py
"""Issue #3430: production_defaults forces Strict unify without set_strict.

#3202 hard-rejects Int~String only when unify_gradual_mode_ is Strict AND
production_defaults_active(). Default gradual is Balanced; set_strict
ran only on the Hard full recheck after infer_flat_partial. Production
first-pass infer was still Balanced. effective_gradual_permissiveness()
now returns Strict under production_defaults (both InferenceEngine and
TypeChecker). Soft / Off / env Balanced unchanged.

Contract:
  AC1 Production + no set_strict + Int~String → unify false; error
      counter; no CastOp
  AC2 infer_flat_partial first pass uses Strict (not only later Hard)
  AC3 Soft / Off / Balanced env: #2992 Warning path + Int↔Float
  AC4 Dynamic ~ T and Linear+Dynamic reject (#117) unchanged
  AC5 no docs/design/*; no test_issue_*.cpp; linter after #3202;
      no new query key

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


def _function_body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        return ""
    i = text.find("{", start)
    if i < 0:
        return ""
    depth = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            i = text.find("\n", i)
            if i < 0:
                break
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            continue
        if c in "\"'":
            q = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == q:
                    i += 1
                    break
                i += 1
            continue
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[start : i + 1]
        i += 1
    return ""


def _partial_plumb_ok(bind_body: str, orch_body: str) -> str | None:
    """First-pass partial engine must receive the knob before any re-infer."""
    plumb = "engine.set_gradual_permissiveness(st.gradual_permissiveness)"
    if plumb not in bind_body:
        return f"partial_bind_partial_engine missing {plumb}"
    if "engine.set_strict(st.strict)" not in bind_body:
        return "partial_bind_partial_engine dropped set_strict(st.strict)"
    bind_at = orch_body.find("partial_bind_partial_engine(st, engine)")
    reinfer_at = orch_body.find("partial_reinfer_affected_roots(st, engine)")
    if bind_at < 0 or reinfer_at < 0 or not (bind_at < reinfer_at):
        return "infer_flat_partial must bind the engine before partial_reinfer_affected_roots"
    return None


def main() -> int:
    fails: list[str] = []

    def must(n: str, label: str, hay: str) -> None:
        if n not in hay:
            fails.append(f"{label}: missing {n!r}")

    tix = _read("src/compiler/type_checker.ixx")
    impl = _read("src/compiler/type_checker_impl.cpp")
    ta = _read("tests/compiler/test_bidirectional_annotation.cpp")
    tir = _read("tests/compiler/test_ir.cpp")
    linter_check = _read("scripts/coverage/modules/production_strict_ground_unify.py")

    must("kProductionDefaultsForceStrictUnifyIssue = 3430", "AC1 stamp", tix)
    must("Issue #3430", "AC1 cite ixx", tix)
    must("ac3430_1_effective_strict_without_set_strict", "AC1 test", ta)
    must("ac3430_1_no_castop", "AC1 no CastOp", ta)
    must("ac3430_1_error_counter", "AC1 counter", ta)
    must("ac3430_1_effective_strict_without_set_strict", "AC1 live test_ir", tir)

    ie = tix.find("[[nodiscard]] GradualPermissiveness effective_gradual_permissiveness()")
    if ie < 0:
        fails.append("AC1: InferenceEngine effective_gradual_permissiveness missing")
    else:
        ie_win = tix[ie : ie + 700]
        if "production_defaults_active()" not in ie_win:
            fails.append("AC1: InferenceEngine effective() must consult production_defaults")
        if "return GradualPermissiveness::Strict;" not in ie_win:
            fails.append("AC1: InferenceEngine effective() must return Strict under production")

    tc = tix.rfind("[[nodiscard]] GradualPermissiveness effective_gradual_permissiveness()")
    if tc < 0 or tc == ie:
        fails.append("AC1: TypeChecker effective_gradual_permissiveness copy missing")
    else:
        tc_win = tix[tc : tc + 700]
        if "production_defaults_active()" not in tc_win:
            fails.append("AC1: TypeChecker effective() must consult production_defaults")

    must("ac3430_2_partial_entry", "AC2 test", ta)
    must("ac3430_2_live_effective_strict", "AC2 live", ta)
    must("ac3430_2_live_effective_strict", "AC2 live test_ir", tir)
    # The pre-split `set_gradual_permissiveness(gradual_permissiveness_)` string
    # is not accepted on its own. The knob has to be applied inside
    # partial_bind_partial_engine, and infer_flat_partial must call that
    # helper before the first re-infer. type_check_flat_pure's own plumb
    # does not cover this path.
    bind = _function_body(impl, "void partial_bind_partial_engine(")
    orch = _function_body(impl, "std::span<const aura::ast::MutationRecord> extra_recs)")
    why = _partial_plumb_ok(bind, orch)
    if why:
        fails.append(f"AC2 partial plumb: {why}")
    must("TypeChecker::infer_flat_partial", "AC2 partial", impl)
    late_only = bind.replace(
        "engine.set_gradual_permissiveness(st.gradual_permissiveness)",
        "/* plumb removed */",
        1,
    )
    if bind and _partial_plumb_ok(late_only, orch) is None:
        fails.append("AC2 negative: bind helper without the knob was accepted")
    bind_tok = "partial_bind_partial_engine(st, engine)"
    reinfer_tok = "partial_reinfer_affected_roots(st, engine)"
    bind_at = orch.find(bind_tok)
    reinfer_at = orch.find(reinfer_tok)
    swapped = ""
    if bind_at >= 0 and reinfer_at > bind_at:
        swapped = (
            orch[:bind_at]
            + reinfer_tok
            + orch[bind_at + len(bind_tok) : reinfer_at]
            + bind_tok
            + orch[reinfer_at + len(reinfer_tok) :]
        )
    if not swapped or _partial_plumb_ok(bind, swapped) is None:
        fails.append("AC2 negative: reinfer-before-bind orchestration was accepted")

    must("ac3430_3_soft_balanced_unify_true", "AC3 Soft Balanced", ta)
    must("ac3430_3_numeric_int_float", "AC3 Int↔Float", ta)
    must("ac3430_3_soft_balanced_unify_true", "AC3 live test_ir", tir)
    must("ac2992_4_permissive_silent", "AC3 2992 retained", ta)

    must("ac3430_4_dynamic_permissive", "AC4 Dynamic", ta)
    must("ac3430_4_linear_dynamic_reject", "AC4 Linear+Dynamic", ta)
    must("Issue #117", "AC4 #117 cite", impl)
    must("ac3430_4_dynamic_and_linear", "AC4 live test_ir", tir)

    must("check_domain_misc", "AC5 wiring", wired_text)

    # Issue #3592: effective Strict unify joins the production bootstrap gate.
    gate = _read("tests/serve/chaos_soak_production_gate.cpp")
    sweep = _read("tests/serve/test_production_sweep.cpp")
    must("effective Strict unify must be armed under production defaults", "AC3592 gate armed", gate)
    must("unbootstrapped process must not silently report Strict", "AC3592 gate unarmed", gate)
    must("AURA_GRADUAL_PERMISSIVENESS", "AC3592 override", gate)
    must('fail_if_prod("effective Strict unify"', "AC3592 joins 6 hard-fail", gate)
    must("production explicit downgrade stays Strict", "AC3592 fail-closed", gate)
    must("unify_strict_bootstrap_bootstrap_order_matrix", "AC3592 sweep matrix", sweep)
    qws = _read("src/compiler/evaluator_primitives_obs_jit.cpp")
    if "schema-3592" in qws:
        fails.append("AC3592: schema-3592 present (forbidden new query key)")
    must("ac3430_5_no_docs", "AC5 test", ta)
    must("3202", "AC5 3202 linter kept", linter_check)
    # Ordering was a property of the deleted sequential chain (#5246):
    # both checks are gated by run_checks.py discovery now.
    must("check_domain_misc", "AC5: #3430 linter must run (both gated)", wired_text)
    must("check_domain_misc", "AC5: #3430 linter must run (both gated)", wired_text)
    if "schema-3430" in tix or "schema-3430" in impl:
        fails.append("AC5: new schema-3430 query key")
    if "g_3430_" in tix or "g_3430_" in impl:
        fails.append("AC5: new g_3430_* counter")
    if (ROOT / "tests" / "compiler" / "test_issue_3430.cpp").is_file():
        fails.append("AC5: forbidden tests/compiler/test_issue_3430.cpp")
    if (ROOT / "tests" / "issues" / "test_issue_3430.cpp").is_file():
        fails.append("AC5: forbidden tests/issues/test_issue_3430.cpp")
    docs = ROOT / "docs" / "design"
    if docs.is_dir():
        for f in sorted(docs.glob("3430-*")):
            fails.append(f"AC5: docs/design/{f.name} present (forbidden #1655)")

    if fails:
        print("FAIL #3430 production_defaults_force_strict_unify:")
        for f in fails:
            print(f"  - {f}")
        return 1
    print("OK #3430 production_defaults_force_strict_unify: all rows satisfied")
    return 0


if __name__ == "__main__":
    sys.exit(main())
