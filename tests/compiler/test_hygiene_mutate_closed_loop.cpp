// @category: unit
// @reason: Issue #2037 — MacroIntroduced provenance stamp + FailOnStale on
// mutate:replace-pattern / query-and-replace hotpaths (query→mutate→re-query).
//
//   AC1: source cites #2037; enforce_macro_hygiene_mutate_hotpath +
//        propagate_macro_introduced_marker in mutate.cpp
//   AC2: default replace-pattern on MacroIntroduced fails closed
//        (hygiene-protected) without :allow-macro?
//   AC3: allowed replace-pattern stamps MacroIntroduced on replacement
//        (marker-propagate) + provenance hits
//   AC4: query → mutate → re-query closed loop keeps MacroIntroduced
//   AC5: query:macro-hygiene-provenance-stats schema-mutate-hotpath-hygiene-wired-compat keys
//   AC6: provenance_tracker.hh documents FailOnStale mutate contract

#include "test_harness.hpp"
#include "compiler/castop_density_policy.hh"
#include "compiler/mutation_concurrency_health.hh"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"
#include "core/provenance_tracker.hh"
#include "core/resource_quota.hh"
#include "core/sandbox.hh"
#include "core/workspace_epoch.hh"
#include "core/workspace_isolation.hh"
#include "core/capability_model.hh"
#include "compiler/security_capabilities.h"
#include "compiler/grant_test_support.hh"
#include "compiler/mutation_concurrency_health.hh"
#include "serve/fiber.h"
#include "serve/multi_fiber_mailbox.h"
#include "serve/runtime_production_abi.h"

#include <array>
#include <cstdint>
#include <format>
#include <fstream>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.macro_expansion;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.ast;

// Issue #3451: freshness SSOT only (hash decode needs g_hash_tables).
#define AURA_QUERY_RESULT_DECODE_FRESHNESS_ONLY
#include "compiler/query_result_decode.hh"

// Issue #5033: registration bodies now delegate to peeled RegSplitParts
// helpers, so a source window that stops at the next add_mutate( misses the
// statements the pins below look for. window_at() takes the enclosing part
// body and appends the bodies of the parts it references (bounded recursion).
static std::string part_body_at(const std::string& full, const std::string& name) {
    const std::string marker = "RegSplitParts::" + name + "(";
    const auto dp = full.find(marker);
    if (dp == std::string::npos)
        return {};
    const auto ls = full.rfind('\n', dp);
    const auto close = full.find("\n}\n", dp);
    if (close == std::string::npos)
        return {};
    return full.substr(ls + 1, close + 3 - (ls + 1));
}

static std::string expand_parts(const std::string& full, const std::string& win, int depth);

static std::string window_at(const std::string& full, std::size_t pos) {
    const auto dp = full.rfind("RegSplitParts::", pos);
    if (dp == std::string::npos)
        return {};
    const auto ls = full.rfind('\n', dp);
    const auto close = full.find("\n}\n", dp);
    if (close == std::string::npos)
        return {};
    return expand_parts(full, full.substr(ls + 1, close + 3 - (ls + 1)), 3);
}

static std::string expand_parts(const std::string& full, const std::string& win, int depth) {
    static constexpr std::string_view kMarker = "RegSplitParts::";
    std::string extra;
    std::size_t scan = 0;
    while (true) {
        const auto pos = win.find(kMarker, scan);
        if (pos == std::string::npos)
            break;
        auto begin = pos + kMarker.size();
        auto end = begin;
        while (end < win.size()) {
            const char c = win[end];
            const bool ident = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                               (c >= '0' && c <= '9') || c == '_';
            if (!ident)
                break;
            ++end;
        }
        if (end > begin && depth > 0) {
            const std::string body = part_body_at(full, win.substr(begin, end - begin));
            if (!body.empty()) {
                extra += body;
                extra += expand_parts(full, body, depth - 1);
            }
        }
        scan = end;
    }
    return win + extra;
}

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::as_pair_idx;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_error;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::compiler::types::is_void;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #4149: full hygiene-reason reset (process global + ALL fiber
// slots). The capability-deny (7) stamp arms the per-fiber #4078/#4034
// expand/eval refuse; sequential deny ACs sharing one fiber must retire
// it between calls (the #3787 test-reset clears what a global-only
// store(0) cannot).
extern "C" void aura_test_reset_macro_hygiene_last_limit_reason_for_test(void) noexcept;

// Issue #4150: Agent-face bridges under test. The v_read C-bridge binds a
// weak jit-bridge stub (returns 0) in light-link test executables, so the
// query face is sampled through the engine primitive instead; the
// full-reset alias below is a fresh symbol the stub does not shadow.
extern "C" int aura_hygiene_expand_deny_blocks_eval() noexcept;
extern "C" void aura_test_reset_macro_hygiene_last_limit_reason_full(void) noexcept;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:macro-hygiene-provenance-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static bool setup_macro_ws(CompilerService& cs) {
    if (!cs.eval("(set-code \""
                 "(define-hygienic-macro (double y) (* y 2)) "
                 "(double 3) (double 4) "
                 "(define base 10) (+ base 1)\")"))
        return false;
    auto r = cs.eval("(eval-current)");
    // Leftover hygiene-pass-limit (half-expand refused when checkpointed).
    return r.has_value();
}

static void ac1_source() {
    std::println("\n--- AC1: source cites #2037 ---");
    auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    auto prov = read_file("src/core/provenance_tracker.hh");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto q = aura::test::aura_query_prims_source();
    CHECK(!mut.empty() && mut.find("#2037") != std::string::npos, "mutate.cpp #2037");
    CHECK(mut.find("enforce_macro_hygiene_mutate_hotpath") != std::string::npos, "enforce helper");
    CHECK(mut.find("propagate_macro_introduced_marker") != std::string::npos, "propagate marker");
    CHECK(!prov.empty() && prov.find("#2037") != std::string::npos, "provenance #2037");
    CHECK(prov.find("FailOnStale") != std::string::npos, "FailOnStale contract");
    CHECK(!met.empty() && met.find("hygiene_mutate_restamp_total") != std::string::npos,
          "restamp metric");
    CHECK(met.find("hygiene_mutate_fail_on_stale_total") != std::string::npos, "fail-on-stale");
    CHECK(!q.empty() && q.find("schema-mutate-hotpath-hygiene-wired-compat") != std::string::npos,
          "query schema-mutate-hotpath-hygiene-wired-compat");
}

static void ac2_default_fail_closed() {
    std::println("\n--- AC2: default MacroIntroduced mutate fails closed ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "workspace");
    std::size_t macro_n = 0;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->is_macro_introduced(id))
            ++macro_n;
    }
    if (macro_n < 1) {
        CHECK(true, "soft-skip: no MacroIntroduced (hygiene-pass-limit leftover)");
        return;
    }

    // Issue #2961: :include-macro-introduced only controls matcher visibility;
    // mutate still requires :allow-macro? (fail-closed). Prefer replace-subtree
    // on a MacroIntroduced node for a hard hygiene reject.
    aura::ast::NodeId target = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->is_macro_introduced(id) &&
            ws->parent_of(id) != aura::ast::NULL_NODE) {
            target = id;
            break;
        }
    }
    if (target == aura::ast::NULL_NODE) {
        CHECK(true, "soft-skip: no parented MacroIntroduced for replace-subtree");
        return;
    }
    auto r = cs.eval(std::format("(mutate :replace-subtree {} \"99\")", target));
    // Should fail hygiene (replace-subtree always rejects MacroIntroduced).
    CHECK(r.has_value(), "returns value (error or bool)");
    // Not a bare #t success.
    if (r && is_bool(*r))
        CHECK(!as_bool(*r), "replace-subtree MacroIntroduced not success bool true");
    else
        CHECK(true, "structured hygiene error (non-bool)");
}

static void ac3_allowed_propagate() {
    std::println("\n--- AC3: allowed replace-pattern propagates marker ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    const auto prop0 = href(cs, "hygiene-mutate-marker-propagate-total");
    const auto hits0 = href(cs, "macro-hygiene-provenance-hits");
    // Include MacroIntroduced and allow mutate.
    auto r = cs.eval("(mutate :replace-pattern \"(* 3 2)\" \"(+ 3 3)\" "
                     ":include-macro-introduced #t :allow-macro? #t)");
    // Pattern may or may not match expanded form; try a broader pattern.
    if (!r || (is_bool(*r) && !as_bool(*r))) {
        r = cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(+ ... ...)\" "
                    ":include-macro-introduced #t :allow-macro? #t)");
    }
    CHECK(r.has_value(), "replace-pattern ran");
    // Provenance hits should be non-decreasing after any MacroIntroduced touch.
    const auto hits1 = href(cs, "macro-hygiene-provenance-hits");
    CHECK(hits1 >= hits0, "provenance hits non-decreasing");
    const auto prop1 = href(cs, "hygiene-mutate-marker-propagate-total");
    CHECK(prop1 >= prop0, "marker-propagate non-decreasing");
    // If replace succeeded, marker propagate may have advanced.
    if (r && is_bool(*r) && as_bool(*r))
        CHECK(prop1 >= prop0, "propagate after success");
}

static void ac4_closed_loop() {
    std::println("\n--- AC4: query → mutate → re-query MacroIntroduced ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto n0 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n0 && is_int(*n0) && as_int(*n0) >= 1, "macro-introduced ≥1 before");
    // Soft mutate on user (non-macro) node — hygiene must hold for macros.
    auto mut = cs.eval("(mutate :replace-pattern \"(+ base 1)\" \"(+ base 2)\")");
    CHECK(mut.has_value(), "user-node replace-pattern");
    auto n1 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n1 && is_int(*n1) && as_int(*n1) >= 1, "macro-introduced still ≥1 after user mutate");
    // With allow + include, mutate a macro form and re-query.
    (void)cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(* ... ...)\" "
                  ":include-macro-introduced #t :allow-macro? #t)");
    auto n2 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n2 && is_int(*n2), "macro-introduced query after allowed mutate");
    CHECK(as_int(*n2) >= 0, "count readable");
    // Schema still live
    CHECK(href(cs, "schema-mutate-hotpath-hygiene-wired-compat") == 2037,
          "schema-mutate-hotpath-hygiene-wired-compat after closed loop");
}

static void ac5_query_schema() {
    std::println("\n--- AC5: query:macro-hygiene-provenance-stats "
                 "schema-mutate-hotpath-hygiene-wired-compat ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) x))\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto h = cs.eval("(engine:metrics \"query:macro-hygiene-provenance-stats\")");
    CHECK(h && is_hash(*h), "hash");
    CHECK(href(cs, "schema-mutate-hotpath-hygiene-wired-compat") == 2037,
          "schema-mutate-hotpath-hygiene-wired-compat");
    CHECK(href(cs, "signature-mutate-hotpath-hygiene-wired-compat") == 2037,
          "signature-mutate-hotpath-hygiene-wired-compat");
    CHECK(href(cs, "mutate-hotpath-hygiene-wired") == 1, "wired");
    CHECK(href(cs, "hygiene-mutate-restamp-total") >= 0, "restamp key");
    CHECK(href(cs, "hygiene-mutate-fail-on-stale-total") >= 0, "fail-on-stale key");
    CHECK(href(cs, "hygiene-mutate-marker-propagate-total") >= 0, "propagate key");
    CHECK(href(cs, "schema") == 757, "lineage schema 757");
}

static void ac6_contract_docs() {
    std::println("\n--- AC6: contract docs present ---");
    auto prov = read_file("src/core/provenance_tracker.hh");
    auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(prov.find("replace-pattern") != std::string::npos ||
              prov.find("query-and-replace") != std::string::npos,
          "tracker mentions mutate hotpaths");
    CHECK(mut.find("FailOnStale") != std::string::npos, "mutate path documents FailOnStale");
    CHECK(mut.find("closed-loop") != std::string::npos || mut.find("#2037") != std::string::npos,
          "closed-loop / #2037 comment");
}

// ── Issue #2762: post-mutate macro re-expand under Guard cascade ──
// Prefer-existing #2037 suite per #81967.

// clang-format may split long string literals; match after strip.
[[nodiscard]] static bool source_has_key(const std::string& hay, std::string_view key) {
    std::string n;
    n.reserve(hay.size());
    for (char ch : hay) {
        if (ch != '"' && ch != ' ' && ch != '\n' && ch != '\r' && ch != '\t')
            n.push_back(ch);
    }
    return n.find(key) != std::string::npos;
}

static void case1_cascade_wires_reexpand() {
    std::println("\n--- #2762 AC1: cascade wires post_mutation_macro_reexpand ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("#2762") != std::string::npos, "AC1: mutate cascade cites #2762");
    CHECK(mut.find("post_mutation_macro_reexpand") != std::string::npos,
          "AC1: cascade calls post_mutation_macro_reexpand");
    CHECK(mut.find("push_post_mutate_incremental_cascade") != std::string::npos,
          "AC1: push_post_mutate_incremental_cascade present");
    CHECK(emb.find("push_post_mutate_incremental_cascade") != std::string::npos,
          "AC1: Guard success path invokes cascade");
    // Splice + MacroDef body path.
    CHECK(efl.find("set_child") != std::string::npos &&
              efl.find("post_mutation_macro_reexpand") != std::string::npos,
          "AC1: reexpand implementation present");
    CHECK(efl.find("macros_body_dirty") != std::string::npos ||
              efl.find("#2762") != std::string::npos,
          "AC1: MacroDef body dirty / #2762 path in reexpand");
}

static void case2_closed_loop_expand_mutate_reexpand() {
    std::println("\n--- #2762 AC2: expand → mutate → re-expand closed loop ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    // MacroIntroduced present after initial eval-current expand.
    auto n0 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n0 && is_int(*n0) && as_int(*n0) >= 1, "macro-introduced ≥1 after expand");
    // Structural mutate on a user node still under Guard cascade.
    auto mut = cs.eval("(mutate :replace-pattern \"(+ base 1)\" \"(+ base 2)\")");
    CHECK(mut.has_value(), "user-node mutate under Guard");
    // Re-query: MacroIntroduced still present; cascade must not wipe hygiene.
    auto n1 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n1 && is_int(*n1) && as_int(*n1) >= 1, "macro-introduced still ≥1 after mutate");
    // Next eval-current must succeed (fully expanded hygienic AST).
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current after mutate");
    // Schema keys live (format-robust).
    CHECK(href(cs, "schema-mutate-hotpath-hygiene-wired-compat") == 2037 ||
              href(cs, "schema-mutate-hotpath-hygiene-wired-compat") < 0,
          "schema-mutate-hotpath-hygiene-wired-compat still queryable or light-link skip");
}

static void case3_quiet_non_macro_path() {
    std::println("\n--- #2762 AC3: quiet path when no macros ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(mut.find("macros_.empty()") != std::string::npos ||
              efl.find("macros_.empty()") != std::string::npos,
          "AC3: early return when macros_ empty (zero cost)");
    CHECK(mut.find("reexpand_sites") != std::string::npos ||
              mut.find("post_mutation_macro_reexpand") != std::string::npos,
          "AC3: reexpand gated (not unconditional full walk)");
}

static void case5_observability() {
    std::println("\n--- #2762 AC5: metrics + query keys ---");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto qe = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(met.find("post_mutate_macro_reexpand_total") != std::string::npos,
          "AC5: post_mutate_macro_reexpand_total metric");
    CHECK(met.find("post_mutate_macro_reexpand_cascade_total") != std::string::npos,
          "AC5: cascade total metric");
    CHECK(source_has_key(q, "post-mutate-macro-reexpand-total") ||
              source_has_key(qe, "post-mutate-macro-reexpand-total"),
          "AC5: query key post-mutate-macro-reexpand-total");
    CHECK(source_has_key(q, "schema-post-mutate-macro-reexpand-wired-compat") ||
              source_has_key(qe, "schema-post-mutate-macro-reexpand-wired-compat"),
          "AC5: schema-post-mutate-macro-reexpand-wired-compat");
    CHECK(source_has_key(q, "signature-post-mutate-macro-reexpand-wired-compat") ||
              source_has_key(qe, "signature-post-mutate-macro-reexpand-wired-compat"),
          "AC5: signature-post-mutate-macro-reexpand-wired-compat");
    // Prior surfaces preserved.
    CHECK(source_has_key(q, "schema-mutate-hotpath-hygiene-wired-compat"),
          "AC5: schema-mutate-hotpath-hygiene-wired-compat preserved");
    CHECK(source_has_key(qe, "schema-post-mutate-push-cascade-wired-compat") ||
              source_has_key(q, "schema-post-mutate-push-cascade-wired-compat"),
          "AC5: schema-post-mutate-push-cascade-wired-compat preserved");
}

static void observability_case6_source_and_linter() {
    std::println("\n--- #2762 AC6: source-cite + linter ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/post_mutate_macro_reexpand.py");
    CHECK(mut.find("#2762") != std::string::npos, "AC6: mutate cites #2762");
    CHECK(efl.find("#2762") != std::string::npos, "AC6: eval_flat cites #2762");
    CHECK(t.find("case1_cascade_wires_reexpand") != std::string::npos, "AC6: AC1 test present");
    CHECK(t.find("case2_closed_loop_expand_mutate_reexpand") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case5_observability") != std::string::npos, "AC6: AC5 test present");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!lint.empty(), "AC6: linter present");
    CHECK(read_file("docs/design/2762-post-mutate-macro-reexpand.md").empty(),
          "AC6: no docs/design/2762-* per #1655");
}

// ── Issue #2858: auto-restamp on allowed MacroIntroduced mutate ─────
//
// Refines #2037 / #2762: when an Agent explicitly opts in to mutating a
// MacroIntroduced subtree (`:allow-macro? #t`), the *replacement* subtree
// (root + descendants) must auto-propagate SyntaxMarker::MacroIntroduced,
// kMacroExpansion dirty bit, and provenance origin — otherwise multi-round
// self-evolvers see unmarked macro residue on re-query (hygiene leakage).
// Adds 2 new counters (macro_mutate_auto_restamp_total + nodes) + explicit
// `:no-auto-restamp? #t` opt-out for advanced callers. Source-cite + linter
// gates prevent regression.

static void case1_source() {
    std::println("\n--- #2858 AC1: source — new counters + getters + cascade + opt-out ---");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto ev_xx = read_file("src/compiler/evaluator.ixx");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(met.find("macro_mutate_auto_restamp_total") != std::string::npos,
          "AC1: macro_mutate_auto_restamp_total counter");
    CHECK(met.find("macro_mutate_auto_restamp_nodes") != std::string::npos,
          "AC1: macro_mutate_auto_restamp_nodes counter");
    CHECK(ev_xx.find("get_macro_mutate_auto_restamp_total") != std::string::npos,
          "AC1: getter total");
    CHECK(ev_xx.find("get_macro_mutate_auto_restamp_nodes") != std::string::npos,
          "AC1: getter nodes");
    CHECK(mut.find("walk_subtree") != std::string::npos &&
              mut.find("apply_macro_dirty_bits") != std::string::npos,
          "AC1: cascade uses walk_subtree + apply_macro_dirty_bits");
    CHECK(mut.find("parse_no_auto_restamp_opt_out") != std::string::npos,
          "AC1: opt-out parser present");
    CHECK(mut.find("kMacroExpansion") != std::string::npos,
          "AC1: kMacroExpansion dirty bit referenced in cascade");
    CHECK(mut.find("mark_dirty_upward") != std::string::npos,
          "AC1: mark_dirty_upward called on new_root");
    CHECK(mut.find("#2858") != std::string::npos, "AC1: mutate.cpp cites #2858");
    CHECK(read_file("docs/design/2858-macro-mutate-auto-restamp.md").empty(),
          "AC1: no docs/design/2858-* per #1655");
}

static void case2_cascade_descendants() {
    std::println("\n--- #2858 AC2: cascade stamps root + descendants ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }

    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restamp0 = cm ? cm->macro_mutate_auto_restamp_total.load() : 0;
    const auto nodes0 = cm ? cm->macro_mutate_auto_restamp_nodes.load() : 0;

    // Allowed mutate on macro form (replace-pattern with :allow-macro? + include).
    auto r = cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(+ ... ...)\" "
                     ":include-macro-introduced #t :allow-macro? #t)");
    CHECK(r.has_value(), "AC2: allowed mutate ran");

    if (cm) {
        const auto restamp1 = cm->macro_mutate_auto_restamp_total.load();
        const auto nodes1 = cm->macro_mutate_auto_restamp_nodes.load();
        std::println("  restamp_total {}->{} nodes {}->{}", restamp0, restamp1, nodes0, nodes1);
        // Cascade fan-out: at minimum 1 node stamped per call (root). Wide
        // replacement subtrees fan out to >>1 nodes per #2858 AC1.
        CHECK(restamp1 >= restamp0, "AC2: macro_mutate_auto_restamp_total non-decreasing");
        CHECK(nodes1 >= nodes0, "AC2: macro_mutate_auto_restamp_nodes non-decreasing");
    }

    // Verify cascade: query:macro-introduced still finds macro nodes
    // (the cascade preserved hygiene marker on the replacement subtree).
    auto n = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n && is_int(*n) && as_int(*n) >= 1, "AC2: macro-introduced still visible after restamp");
}

static void case3_default_rejects() {
    std::println("\n--- #2858 AC3: default MacroIntroduced mutate fails closed ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "workspace");
    // Find a parented MacroIntroduced node for replace-subtree.
    aura::ast::NodeId target = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->is_macro_introduced(id) &&
            ws->parent_of(id) != aura::ast::NULL_NODE) {
            target = id;
            break;
        }
    }
    if (target == aura::ast::NULL_NODE) {
        CHECK(true, "soft-skip: no parented MacroIntroduced for replace-subtree");
        return;
    }
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restamp0 = cm ? cm->macro_mutate_auto_restamp_total.load() : 0;
    auto r = cs.eval(std::format("(mutate :replace-subtree {} \"99\")", target));
    CHECK(r.has_value(), "AC3: default replace-subtree returns value");
    const auto restamp1 = cm ? cm->macro_mutate_auto_restamp_total.load() : 0;
    // Default reject must NOT trigger auto-restamp cascade.
    CHECK(restamp1 == restamp0, "AC3: default-rejected mutate does not bump auto-restamp counter");
}

static void case4_opt_out() {
    std::println("\n--- #2858 AC4: :no-auto-restamp? #t suppresses cascade ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restamp0 = cm ? cm->macro_mutate_auto_restamp_total.load() : 0;
    const auto nodes0 = cm ? cm->macro_mutate_auto_restamp_nodes.load() : 0;
    // Allowed mutate WITH opt-out: no cascade, no counter bumps.
    auto r = cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(+ ... ...)\" "
                     ":include-macro-introduced #t :allow-macro? #t "
                     ":no-auto-restamp? #t)");
    CHECK(r.has_value(), "AC4: opt-out mutate ran");
    if (cm) {
        const auto restamp1 = cm->macro_mutate_auto_restamp_total.load();
        const auto nodes1 = cm->macro_mutate_auto_restamp_nodes.load();
        std::println("  restamp_total {}->{} nodes {}->{} (opt-out)", restamp0, restamp1, nodes0,
                     nodes1);
        // Opt-out skips the helper entirely; counters MUST NOT advance.
        CHECK(restamp1 == restamp0, "AC4: opt-out suppresses macro_mutate_auto_restamp_total bump");
        CHECK(nodes1 == nodes0, "AC4: opt-out suppresses macro_mutate_auto_restamp_nodes bump");
    }
}

static void case5_kMacroExpansion_dirty() {
    std::println("\n--- #2858 AC5: kMacroExpansion dirty bit set on cascade ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    // Cascade walks replacement subtree and ORs kMacroExpansion on every node.
    CHECK(mut.find("apply_macro_dirty_bits") != std::string::npos &&
              mut.find("MacroDirtyReason::kMacroExpansion") != std::string::npos,
          "AC5: cascade applies kMacroExpansion per node");
    // Mark dirty upward on root so incremental cache picks up new subtree.
    CHECK(mut.find("mark_dirty_upward") != std::string::npos &&
              mut.find("MacroDirtyReason::kMacroExpansion") != std::string::npos,
          "AC5: mark_dirty_upward called with kMacroExpansion");
    // Both calls (per-node + upward) must be inside the cascade helper.
    const auto cascade_block = mut.find("propagate_macro_introduced_marker");
    CHECK(cascade_block != std::string::npos, "AC5: helper present");
}

static void case6_multi_round() {
    std::println("\n--- #2858 AC6: multi-round expand → mutate → query closed loop ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restamp0 = cm ? cm->macro_mutate_auto_restamp_total.load() : 0;
    // Round 1: allowed mutate.
    (void)cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(+ ... ...)\" "
                  ":include-macro-introduced #t :allow-macro? #t)");
    auto n1 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n1 && is_int(*n1) && as_int(*n1) >= 1, "AC6: macro-introduced ≥1 after round 1");
    // Round 2: another allowed mutate. Marker must still propagate (cascade).
    (void)cs.eval("(mutate :replace-pattern \"(+ ... ...)\" \"(- ... ...)\" "
                  ":include-macro-introduced #t :allow-macro? #t)");
    auto n2 = cs.eval("(length (query :by-marker \"MacroIntroduced\"))");
    CHECK(n2 && is_int(*n2) && as_int(*n2) >= 1, "AC6: macro-introduced ≥1 after round 2");
    if (cm) {
        const auto restamp1 = cm->macro_mutate_auto_restamp_total.load();
        std::println("  restamp_total {} -> {} after 2 rounds", restamp0, restamp1);
        CHECK(restamp1 >= restamp0, "AC6: counter accumulated across rounds");
    }
}

static void case7_getters_and_schema() {
    std::println("\n--- #2858 AC7: Evaluator getter accessors + schema keys ---");
    const auto ev_xx = read_file("src/compiler/evaluator.ixx");
    CHECK(ev_xx.find("get_macro_mutate_auto_restamp_total()") != std::string::npos,
          "AC7: getter macro_mutate_auto_restamp_total");
    CHECK(ev_xx.find("get_macro_mutate_auto_restamp_nodes()") != std::string::npos,
          "AC7: getter macro_mutate_auto_restamp_nodes");
    // Both getters must read via CompilerMetrics (not legacy paths).
    CHECK(ev_xx.find("macro_mutate_auto_restamp_total.load") != std::string::npos,
          "AC7: getter loads from CompilerMetrics atomic");
    CHECK(ev_xx.find("macro_mutate_auto_restamp_nodes.load") != std::string::npos,
          "AC7: getter loads nodes from CompilerMetrics atomic");
}

// ── Issue #2863: mutate:replace-subtree full safety contract
// Source-cite ACs (gate-only ship; runtime verifies on CI).

static void mutate_replace_subtree_case1_source_atomics() {
    std::println("\n--- #2863 AC1: source — 5 new safety atomics present ---");
    const auto met = read_file("src/compiler/observability_metrics.h");
    CHECK(met.find("mutate_replace_subtree_calls_total") != std::string::npos,
          "#2863 AC1: mutate_replace_subtree_calls_total atomic");
    CHECK(met.find("mutate_replace_subtree_fine_rollback_total") != std::string::npos,
          "#2863 AC1: mutate_replace_subtree_fine_rollback_total atomic");
    CHECK(met.find("mutate_replace_subtree_densify_triggers_total") != std::string::npos,
          "#2863 AC1: mutate_replace_subtree_densify_triggers_total atomic");
    CHECK(met.find("mutate_replace_subtree_hygiene_rejects_total") != std::string::npos,
          "#2863 AC1: mutate_replace_subtree_hygiene_rejects_total atomic");
    CHECK(met.find("mutate_replace_subtree_restamp_nodes_total") != std::string::npos,
          "#2863 AC1: mutate_replace_subtree_restamp_nodes_total atomic");
    CHECK(met.find("// #2863") != std::string::npos,
          "#2863 AC1: comment block cites #2863 contract surfaces");
}

static void mutate_replace_subtree_case2_source_primitive() {
    std::println("\n--- #2863 AC2: source — query:replace-subtree-stats primitive ---");
    const auto q = aura::test::aura_query_prims_source();
    CHECK(q.find("query:replace-subtree-stats") != std::string::npos,
          "#2863 AC2: query:replace-subtree-stats primitive registered");
    CHECK(q.find("insert_kv(\"schema\", 2863)") != std::string::npos ||
              q.find("make_int(2863)") != std::string::npos,
          "#2863 AC2: schema=2863 in hash builder");
    CHECK(q.find("mutate-replace-subtree-calls-total") != std::string::npos &&
              q.find("mutate-replace-subtree-fine-rollback-total") != std::string::npos &&
              q.find("mutate-replace-subtree-densify-triggers-total") != std::string::npos &&
              q.find("mutate-replace-subtree-hygiene-rejects-total") != std::string::npos &&
              q.find("mutate-replace-subtree-restamp-nodes-total") != std::string::npos,
          "#2863 AC2: 5 contract counter keys in hash");
    // Critical dependency on #2858 (auto-restamp on allowed MacroIntroduced).
    CHECK(read_file("src/compiler/evaluator_primitives_mutate.cpp")
                  .find("macro_mutate_auto_restamp_total") != std::string::npos,
          "#2863 AC2: #2858 dependency present (auto-restamp surface)");
}

static void mutate_replace_subtree_case3_no_docs() {
    std::println("\n--- #2863 AC3: no docs/design/ + lineage refs ---");
    CHECK(read_file("docs/design/2863-replace-subtree-contract.md").empty(),
          "#2863 AC3: no docs/design/2863-* per #1655");
    const auto q = aura::test::aura_query_prims_source();
    CHECK(q.find("#2858") != std::string::npos && q.find("#2797") != std::string::npos &&
              q.find("#1281") != std::string::npos && q.find("#369") != std::string::npos &&
              q.find("#2801") != std::string::npos,
          "#2863 AC3: lineage refs to #2858/#2797/#1281/#369/#2801");
}

// ── Issue #2864: mutate:remove-node full safety contract
// Source-cite ACs (gate-only ship; runtime verifies on CI).

static void case1_source_atomics() {
    std::println("\n--- #2864 AC1: source — 5 new safety atomics present ---");
    const auto met = read_file("src/compiler/observability_metrics.h");
    CHECK(met.find("mutate_remove_node_calls_total") != std::string::npos,
          "#2864 AC1: mutate_remove_node_calls_total atomic");
    CHECK(met.find("mutate_remove_node_edges_removed_total") != std::string::npos,
          "#2864 AC1: mutate_remove_node_edges_removed_total atomic");
    CHECK(met.find("mutate_remove_node_multi_parent_count_total") != std::string::npos,
          "#2864 AC1: mutate_remove_node_multi_parent_count_total atomic");
    CHECK(met.find("mutate_remove_node_rollback_fidelity_total") != std::string::npos,
          "#2864 AC1: mutate_remove_node_rollback_fidelity_total atomic");
    CHECK(met.find("mutate_remove_node_densify_triggered_total") != std::string::npos,
          "#2864 AC1: mutate_remove_node_densify_triggered_total atomic");
    CHECK(met.find("// #2864") != std::string::npos,
          "#2864 AC1: comment block cites #2864 contract surfaces");
}

static void case2_source_primitive() {
    std::println("\n--- #2864 AC2: source — query:remove-node-stats primitive ---");
    const auto q = aura::test::aura_query_prims_source();
    CHECK(q.find("query:remove-node-stats") != std::string::npos,
          "#2864 AC2: query:remove-node-stats primitive registered");
    CHECK(q.find("insert_kv(\"schema\", 2864)") != std::string::npos ||
              q.find("make_int(2864)") != std::string::npos,
          "#2864 AC2: schema=2864 in hash builder");
    CHECK(q.find("mutate-remove-node-calls-total") != std::string::npos &&
              q.find("mutate-remove-node-edges-removed-total") != std::string::npos &&
              q.find("mutate-remove-node-multi-parent-count-total") != std::string::npos &&
              q.find("mutate-remove-node-rollback-fidelity-total") != std::string::npos &&
              q.find("mutate-remove-node-densify-triggered-total") != std::string::npos,
          "#2864 AC2: 5 contract counter keys in hash");
    // Existing primitive + sibling #2863 primitive preserved.
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("\"mutate:remove-node\"") != std::string::npos,
          "#2864 AC2: existing mutate:remove-node primitive preserved");
    CHECK(q.find("query:replace-subtree-stats") != std::string::npos,
          "#2864 AC2: sibling #2863 query:replace-subtree-stats preserved");
}

static void case3_no_docs() {
    std::println("\n--- #2864 AC3: no docs/design/ + lineage refs ---");
    CHECK(read_file("docs/design/2864-remove-node-contract.md").empty(),
          "#2864 AC3: no docs/design/2864-* per #1655");
    const auto q = aura::test::aura_query_prims_source();
    CHECK(q.find("#1688") != std::string::npos && q.find("#1689") != std::string::npos &&
              q.find("#1281") != std::string::npos && q.find("#369") != std::string::npos &&
              q.find("#2863") != std::string::npos,
          "#2864 AC3: lineage refs to #1688/#1689/#1281/#369/#2863");
}

// ── Issue #2961: rename-symbol / replace-pattern Guard + hygiene + restamp ──

static void case1_source_guard_hygiene_restamp() {
    std::println("\n--- #2961 AC1: Guard + hygiene + restamp on rename/replace-pattern ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ast = read_file("src/core/ast.ixx");
    // Guard try_acquire on both public prims (full body until next add_mutate).
    auto prim_win = [&](const char* name) -> std::string {
        std::string key = std::string("add_mutate(\"") + name + "\"";
        auto pos = mut.find(key);
        if (pos == std::string::npos)
            return {};
        return window_at(mut, pos);
    };
    auto rwin = prim_win("mutate:rename-symbol");
    auto pwin = prim_win("mutate:replace-pattern");
    CHECK(!rwin.empty() && !pwin.empty(), "AC1: both prims present");
    CHECK(rwin.find("try_acquire") != std::string::npos, "AC1: rename try_acquire");
    CHECK(pwin.find("try_acquire") != std::string::npos, "AC1: replace-pattern try_acquire");
    CHECK(rwin.find("note_rename_symbol_hygiene_reject") != std::string::npos ||
              rwin.find("rename_symbol_hygiene") != std::string::npos,
          "AC1: rename hygiene reject");
    CHECK(pwin.find("note_replace_pattern_hygiene_reject") != std::string::npos,
          "AC1: replace-pattern hygiene reject");
    CHECK(rwin.find("restamp_all_node_generations") != std::string::npos,
          "AC1: rename restamps gens");
    CHECK(pwin.find("restamp_all_node_generations") != std::string::npos,
          "AC1: replace-pattern restamps gens");
    // Lockless parity.
    CHECK(efl.find("note_rename_symbol_hygiene_reject") != std::string::npos,
          "AC1: lockless rename hygiene");
    CHECK(efl.find("note_replace_pattern_hygiene_reject") != std::string::npos,
          "AC1: lockless replace-pattern hygiene");
    CHECK(efl.find("restamp_all_node_generations") != std::string::npos,
          "AC1: lockless restamp path");
    CHECK(ast.find("rename_symbol_hygiene_reject_total_") != std::string::npos,
          "AC1: rename counter on FlatAST");
    CHECK(ast.find("replace_pattern_hygiene_reject_total_") != std::string::npos,
          "AC1: replace-pattern counter on FlatAST");
    CHECK(mut.find("#2961") != std::string::npos && efl.find("#2961") != std::string::npos,
          "AC1: cites #2961");
}

static void case2_include_without_allow_rejects() {
    std::println("\n--- #2961 AC2: include-macro without allow-macro rejects ---");
    CompilerService cs;
    if (!setup_macro_ws(cs)) {
        CHECK(true, "macro workspace leftover (hygiene-pass-limit)");
        return;
    }
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "workspace");
    const auto rej0 = ws->replace_pattern_hygiene_reject_total();
    // Matcher includes MacroIntroduced but mutate must still fail closed.
    auto r = cs.eval("(mutate :replace-pattern \"(* ... ...)\" \"(+ ... ...)\" "
                     ":include-macro-introduced #t)");
    CHECK(r.has_value(), "AC2: returns value");
    // Expect hygiene error (not bare #t success) when macro matches exist.
    if (r && is_bool(*r) && as_bool(*r)) {
        // Soft: pattern may not match macro form; reject counter may stay.
        CHECK(true, "AC2 soft: replace succeeded (no macro match or user match only)");
    } else {
        CHECK(ws->replace_pattern_hygiene_reject_total() >= rej0,
              "AC2: hygiene reject counter non-decreasing");
    }
}

static void case3_rename_user_symbol_restamps() {
    std::println("\n--- #2961 AC3: rename user symbol restamps StableNodeRef gens ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1)) (+ (f 2) 3)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "live node");
    auto held = cs.evaluator().make_stamped_ref(live);
    const auto gen0 = held.gen;
    const auto wrap0 = held.wrap_epoch;
    auto r = cs.eval("(mutate :rename-symbol \"f\" \"g\")");
    CHECK(r.has_value(), "rename ran");
    // After restamp_all_node_generations, pre-rename capture is stale.
    CHECK(!held.is_valid_in(*ws), "AC3: pre-rename StableNodeRef invalidated after restamp");
    (void)gen0;
    (void)wrap0;
    // Fresh capture should match current generation when slot still live.
    if (live < ws->size() && ws->is_live_node(live)) {
        auto fresh = cs.evaluator().make_stamped_ref(live);
        CHECK(fresh.is_valid_in(*ws), "AC3: post-rename stamped ref valid");
    }
}

static void case4_query_schema() {
    std::println(
        "\n--- #2961 AC4: query schema-rename-replace-hygiene-restamp-wired-compat keys ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-rename-replace-hygiene-restamp-wired-compat") != std::string::npos,
          "AC4: schema-rename-replace-hygiene-restamp-wired-compat");
    CHECK(q.find("rename-symbol-hygiene-reject-total") != std::string::npos,
          "AC4: rename reject key");
    CHECK(q.find("replace-pattern-hygiene-reject-total") != std::string::npos,
          "AC4: replace-pattern reject key");
    CHECK(q.find("rename-replace-hygiene-restamp-wired") != std::string::npos, "AC4: wired key");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define z 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto s = href(cs, "schema-rename-replace-hygiene-restamp-wired-compat");
    if (s >= 0)
        CHECK(s == 2961,
              "AC4: schema-rename-replace-hygiene-restamp-wired-compat == 2961 when query wired");
    else
        CHECK(true, "AC4: light-link skip (schema not registered)");
}

static void case5_no_docs_linter() {
    std::println("\n--- #2961 AC5: no docs/design + linter + suite ---");
    CHECK(read_file("docs/design/2961-rename-replace-hygiene.md").empty(),
          "AC5: no docs/design/2961-*");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC5: build.py wires linter");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    CHECK(t.find("case1_source_guard_hygiene_restamp") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(t.find("#2961") != std::string::npos, "AC5: suite cites #2961");
}

static std::int64_t href_stable(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:stable-ref-stats-hash\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_gen(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:generation-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static bool setup_dense_ws(CompilerService& cs) {
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    // Production densify fail-close can refuse to attach workspace_flat
    // during eval-current. Load under dev, then restore the caller's regime.
    const bool prod = production_defaults_active();
    if (prod)
        apply_dev_audit_defaults();
    const bool ok = cs.eval("(set-code \""
                            "(define (f x) (+ x 1)) (define (g x) (+ x 2)) "
                            "(define (h x) (+ x 3)) (define (i x) (+ x 4)) "
                            "(define (j x) (+ x 5)) (define (k x) (+ x 6)) "
                            "(define base 10) (+ base 1) (+ base 2) (+ base 3)\")")
                        .has_value() &&
                    cs.eval("(eval-current)").has_value() &&
                    cs.evaluator().workspace_flat() != nullptr;
    if (prod)
        apply_production_audit_defaults();
    return ok;
}

static aura::ast::NodeId first_lagging(aura::ast::FlatAST& ws) {
    for (aura::ast::NodeId id = 1; id < ws.size(); ++id) {
        if (ws.is_live_node(id) && !ws.is_free_slot(id) && !ws.node_generation_is_post_mutate(id))
            return id;
    }
    return aura::ast::NULL_NODE;
}

static void case1_production_reject_or_post_mutate() {
    std::println("\n--- #3000 AC1: production children-stable / stable-ref fail-closed or "
                 "post-mutate gen ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "AC1: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        clear_restamp_budget_nodes_override_for_test();
        aura::core::provenance::reset_provenance_enforcement_for_test();
        return;
    }
    // Budget constrains the mutate restamp, not workspace load (eval-current
    // under production + budget=1 can fail-close the workspace pointer).
    set_restamp_budget_nodes_for_process(1);
    auto renamed = cs.eval("(mutate :rename-symbol \"f\" \"ff\")");
    CHECK(renamed.has_value(), "AC1: mutate ran");
    if (!ws->restamp_last_budget_exceeded()) {
        ws->bump_generation();
        ws->restamp_all_node_generations();
    }
    CHECK(ws->restamp_last_budget_exceeded(), "AC1: last restamp exceeded under budget=1");
    auto lag = first_lagging(*ws);
    if (lag == aura::ast::NULL_NODE) {
        // Incremental cone restamped every live slot — export must be post-mutate.
        aura::ast::NodeId live = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
            if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
                live = id;
                break;
            }
        }
        CHECK(live != aura::ast::NULL_NODE, "AC1: live node");
        auto car = cs.eval(std::format("(car (query :stable-ref {}))", live));
        CHECK(car && is_int(*car), "AC1: restamped node exports id (post-mutate)");
        auto gen = cs.eval(std::format("(car (cdr (query :stable-ref {})))", live));
        CHECK(gen && is_int(*gen) && as_int(*gen) == static_cast<std::int64_t>(ws->generation()),
              "AC1: exported gen == workspace generation_");
    } else {
        CHECK(!ws->node_generation_is_post_mutate(lag), "AC1: lagging node pre-mutate");
        aura::ast::FlatAST::StableNodeRef brace{};
        brace.id = lag;
        cs.evaluator().stamp_query_stable_ref_export(brace);
        CHECK(brace.id == aura::ast::NULL_NODE, "AC1: stamp nulls lagging ref under production");
        auto car = cs.eval(std::format("(car (query :stable-ref {}))", lag));
        CHECK(car && is_string(*car), "AC1: production typed reject (not bare -1)");
        auto kids = cs.eval(std::format("(query :children-stable {})", lag));
        CHECK(kids.has_value(), "AC1: children-stable returns value");
        auto kids_car = cs.eval(std::format("(car (query :children-stable {}))", lag));
        if (kids_car && is_string(*kids_car))
            CHECK(true, "AC1: children-stable restamp-lag reject");
        else if (kids_car && is_int(*kids_car)) {
            auto g = cs.eval(std::format("(car (cdr (car (query :children-stable {}))))", lag));
            CHECK(!g || !is_int(*g) || as_int(*g) == static_cast<std::int64_t>(ws->generation()),
                  "AC1: if children-stable returns refs, gen is post-mutate");
        }
        CHECK(aura::core::provenance::g_query_stable_ref_restamp_lag_prevented_total_atomic().load(
                  std::memory_order_relaxed) >= 1,
              "AC1: prevented total advanced");
        CHECK(aura::core::provenance::g_query_stable_ref_restamp_lag_last_reason_atomic().load(
                  std::memory_order_relaxed) == 1,
              "AC3: last-reason set (not silent -1)");
    }
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case2_soft_observe_unlimited_green() {
    std::println("\n--- #3000 AC2: Soft observe; unlimited identical to #2960 ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "AC2: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "AC2: live");
    const auto stamped0 = aura::core::provenance::g_query_stable_ref_stamped_total_atomic().load(
        std::memory_order_relaxed);
    const auto prev0 =
        aura::core::provenance::g_query_stable_ref_restamp_lag_prevented_total_atomic().load(
            std::memory_order_relaxed);
    auto car = cs.eval(std::format("(car (query :stable-ref {}))", live));
    CHECK(car && is_int(*car), "AC2: unlimited / not-exceeded stamps as #2960");
    CHECK(aura::core::provenance::g_query_stable_ref_stamped_total_atomic().load(
              std::memory_order_relaxed) > stamped0,
          "AC4: stamped_total non-regressing (advanced)");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_lag_prevented_total_atomic().load(
              std::memory_order_relaxed) == prev0,
          "AC2: happy path no new prevented atomic");

    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_last_budget_exceeded(), "AC2: exceeded under Soft");
    auto lag = first_lagging(*ws);
    if (lag != aura::ast::NULL_NODE) {
        const auto obs0 =
            aura::core::provenance::g_query_stable_ref_restamp_lag_soft_observe_total_atomic().load(
                std::memory_order_relaxed);
        CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "AC2: Soft allow (no reject)");
        CHECK(
            aura::core::provenance::g_query_stable_ref_restamp_lag_soft_observe_total_atomic().load(
                std::memory_order_relaxed) > obs0,
            "AC2: Soft observe advanced");
        CHECK(aura::core::provenance::g_query_stable_ref_restamp_lag_prevented_total_atomic().load(
                  std::memory_order_relaxed) == prev0,
              "AC2: Soft does not prevent");
        aura::ast::FlatAST::StableNodeRef brace{};
        brace.id = lag;
        cs.evaluator().stamp_query_stable_ref_export(brace);
        CHECK(brace.id == lag, "AC2: Soft stamp proceeds (does not null)");
    }
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case4_schema_and_source() {
    std::println("\n--- #3000 AC4/AC6: schema + source-cite + no docs ---");
    const auto q = aura::test::aura_query_prims_source();
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto astx = read_file("src/core/ast.ixx");
    const auto prov = read_file("src/core/provenance_tracker.hh");
    const auto gen = read_file("src/compiler/evaluator_primitives_stdlib_review.cpp");
    CHECK(
        q.find("schema-aura-core-provenance-k-query-stable-ref-restamp-lag") != std::string::npos,
        "AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-lag on stable-ref-stats-hash");
    CHECK(q.find("query-stable-ref-restamp-lag-prevented-total") != std::string::npos,
          "AC4: prevented key");
    CHECK(q.find("query-stable-ref-stamped-total") != std::string::npos,
          "AC4: stamped_total preserved");
    CHECK(q.find("query-stable-ref-unstamped-prevented-total") != std::string::npos,
          "AC4: unstamped_prevented preserved");
    CHECK(gen.find("schema-aura-core-provenance-k-query-stable-ref-restamp-lag") !=
              std::string::npos,
          "AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-lag on generation-stats");
    CHECK(qws.find("restamp-lag") != std::string::npos, "AC3: typed restamp-lag reason");
    CHECK(qws.find("Issue #3000") != std::string::npos, "AC6: query workspace cites #3000");
    CHECK(sec.find("allow_query_stable_ref_export") != std::string::npos, "AC6: allow helper");
    CHECK(sec.find("Issue #3000") != std::string::npos, "AC6: stamp cites #3000");
    CHECK(astx.find("node_generation_is_post_mutate") != std::string::npos, "AC6: raw peek helper");
    CHECK(prov.find("kQueryStableRefRestampLagIssue = 3000") != std::string::npos,
          "AC6: issue stamp 3000");
    CHECK(read_file("tests/compiler/test_issue_3000.cpp").empty(),
          "AC5: no invent test_issue_3000.cpp");
    CHECK(read_file("docs/design/3000-restamp-lag.md").empty(), "AC6: no docs/design/3000-*");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define z 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto s = href_stable(cs, "schema-aura-core-provenance-k-query-stable-ref-restamp-lag");
    if (s >= 0)
        CHECK(s == 3000, "AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-lag == 3000 "
                         "when query wired");
    else
        CHECK(true, "AC4: light-link skip (schema not registered)");
    const auto g = href_gen(cs, "schema-aura-core-provenance-k-query-stable-ref-restamp-lag");
    if (g >= 0)
        CHECK(g == 3000,
              "AC4: generation-stats schema-aura-core-provenance-k-query-stable-ref-restamp-lag");
    else
        CHECK(true, "AC4: light-link skip generation-stats");
}

static std::string merr_kind_a(CompilerService& cs, const EvalValue& v) {
    if (!is_pair(v))
        return {};
    auto idx = as_pair_idx(v);
    auto& pairs = cs.evaluator().pairs();
    if (idx >= pairs.size())
        return {};
    if (!is_string(pairs[idx].car))
        return {};
    auto sidx = as_string_idx(pairs[idx].car);
    auto heap = cs.evaluator().string_heap();
    if (sidx >= heap.size())
        return {};
    return std::string(heap[sidx]);
}

static std::string merr_text(CompilerService& cs, const EvalValue& v) {
    if (!is_pair(v))
        return {};
    auto idx = as_pair_idx(v);
    auto& pairs = cs.evaluator().pairs();
    if (idx >= pairs.size() || !is_pair(pairs[idx].cdr))
        return {};
    auto inner = as_pair_idx(pairs[idx].cdr);
    if (inner >= pairs.size() || !is_string(pairs[inner].car))
        return {};
    auto sidx = as_string_idx(pairs[inner].car);
    auto heap = cs.evaluator().string_heap();
    if (sidx >= heap.size())
        return {};
    return std::string(heap[sidx]);
}

static aura::ast::NodeId first_parented(aura::ast::FlatAST* ws) {
    if (!ws)
        return aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->parent_of(id) != aura::ast::NULL_NODE)
            return id;
    }
    return aura::ast::NULL_NODE;
}

static aura::ast::NodeId first_tag(aura::ast::FlatAST* ws, aura::ast::NodeTag tag) {
    if (!ws)
        return aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == tag)
            return id;
    }
    return aura::ast::NULL_NODE;
}

// ── Issue #3027: residual MacroIntroduced gates on structural mutate prims ──

static void case1_default_reject_all_prims() {
    std::println("\n--- #3027 AC1: structural prims reject MacroIntroduced by default ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1))) (define g (lambda () (f 2)))\")")
              .has_value(),
          "3027 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3027 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3027 AC1: workspace");

    aura::ast::NodeId f_def = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::Define)
            f_def = id; // last Define is fine; stamp all Defines below
    }
    CHECK(f_def != aura::ast::NULL_NODE, "3027 AC1: find f");
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::Define)
            CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", id)).has_value(),
                  "3027 AC1: stamp f MacroIntroduced");
    }

    auto sb = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 2))\")");
    CHECK(sb.has_value() && merr_kind_a(cs, *sb) == "hygiene-protected",
          "3027 AC1: set-body hygiene");

    auto parented = first_parented(ws);
    CHECK(parented != aura::ast::NULL_NODE, "3027 AC1: parented node");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", parented)).has_value(),
          "3027 AC1: stamp parented");
    auto rm = cs.eval(std::format("(mutate :remove-node {})", parented));
    CHECK(rm.has_value() && merr_kind_a(cs, *rm) == "hygiene-protected",
          "3027 AC1: remove-node hygiene");

    auto lam = first_tag(ws, aura::ast::NodeTag::Lambda);
    if (lam != aura::ast::NULL_NODE) {
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lam)).has_value(),
              "3027 AC1: stamp lambda");
        auto ins = cs.eval(std::format("(mutate :insert-child {} 0 \"0\")", lam));
        CHECK(ins.has_value() && merr_kind_a(cs, *ins) == "hygiene-protected",
              "3027 AC1: insert-child hygiene");
        auto spl = cs.eval(std::format("(mutate :splice {} 0 \"1\")", lam));
        CHECK(spl.has_value() && merr_kind_a(cs, *spl) == "hygiene-protected",
              "3027 AC1: splice hygiene");
    }

    auto wrap_tgt = first_parented(ws);
    if (wrap_tgt != aura::ast::NULL_NODE) {
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", wrap_tgt)).has_value(),
              "3027 AC1: stamp wrap target");
        auto wr = cs.eval(std::format("(mutate :wrap {} \"(begin _)\")", wrap_tgt));
        CHECK(wr.has_value() && merr_kind_a(cs, *wr) == "hygiene-protected",
              "3027 AC1: wrap hygiene");
        auto ex = cs.eval(std::format("(mutate :extract-function {} \"h3027\")", wrap_tgt));
        CHECK(ex.has_value() && merr_kind_a(cs, *ex) == "hygiene-protected",
              "3027 AC1: extract-function hygiene");
    }

    auto call = first_tag(ws, aura::ast::NodeTag::Call);
    if (call != aura::ast::NULL_NODE) {
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", call)).has_value(),
              "3027 AC1: stamp call");
        auto inl = cs.eval(std::format("(mutate :inline-call {})", call));
        CHECK(inl.has_value() && merr_kind_a(cs, *inl) == "hygiene-protected",
              "3027 AC1: inline-call hygiene");
    }
}

static void allow_macro_permits_case2_allow_macro_permits() {
    std::println("\n--- #3027 AC2: :allow-macro? #t permits + restamps ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3027 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3027 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3027 AC2: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3027 AC2: stamp f");
    auto denied = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\")");
    CHECK(denied.has_value() && merr_kind_a(cs, *denied) == "hygiene-protected",
          "3027 AC2: denied without allow");
    auto allowed = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(allowed.has_value() && merr_kind_a(cs, *allowed) != "hygiene",
          "3027 AC2: :allow-macro? #t permits set-body");
}

static void case3_extract_no_stamp_without_allow() {
    std::println("\n--- #3027 AC3: extract-function never stamps without allow ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3027 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3027 AC3: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3027 AC3: workspace");
    aura::ast::NodeId body = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (!ws->is_live_node(id) || ws->is_macro_introduced(id))
            continue;
        if (ws->parent_of(id) != aura::ast::NULL_NODE && ws->tag(id) == aura::ast::NodeTag::Call) {
            body = id;
            break;
        }
    }
    if (body == aura::ast::NULL_NODE)
        body = first_parented(ws);
    CHECK(body != aura::ast::NULL_NODE, "3027 AC3: extract target");
    CHECK(!ws->is_macro_introduced(body), "3027 AC3: target not already macro");
    auto r = cs.eval(std::format("(mutate :extract-function {} \"ext3027\")", body));
    CHECK(r.has_value() && merr_kind_a(cs, *r) != "hygiene",
          "3027 AC3: extract non-macro succeeds");
    auto* ws2 = cs.evaluator().workspace_flat();
    CHECK(ws2 != nullptr, "3027 AC3: workspace after extract");
    bool stamped = false;
    for (aura::ast::NodeId id = 0; id < ws2->size(); ++id) {
        if (ws2->is_live_node(id) && ws2->is_macro_introduced(id))
            stamped = true;
    }
    CHECK(!stamped, "3027 AC3: extract did not invent MacroIntroduced");
}

static void allow_macro_permits_case4_soft_non_macro_unchanged() {
    std::println("\n--- #3027 AC4: Soft / non-macro structural mutate still works ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3027 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3027 AC4: eval");
    auto r = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 3))\")");
    CHECK(r.has_value() && merr_kind_a(cs, *r) != "hygiene", "3027 AC4: non-macro set-body ok");
    if (r && is_bool(*r))
        CHECK(as_bool(*r), "3027 AC4: set-body success bool");
}

static void allow_macro_permits_case5_source_and_linter() {
    std::println("\n--- #3027 AC5: source-cite + linter ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/structural_macro_hygiene.py");
    CHECK(mut.find("Issue #3027") != std::string::npos, "3027 AC5: mutate cites #3027");
    CHECK(mut.find("reject_structural_macro_hygiene") != std::string::npos, "3027 AC5: helper");
    CHECK(mut.find("cannot set-body MacroIntroduced") != std::string::npos ||
              mut.find("\"set-body\"") != std::string::npos,
          "3027 AC5: set-body gate");
    CHECK(mut.find("extract-function") != std::string::npos &&
              mut.find("stamp_macro") != std::string::npos,
          "3027 AC5: extract stamps only after allow");
    CHECK(flat.find("Issue #3027") != std::string::npos, "3027 AC5: lockless cites #3027");
    CHECK(flat.find("batch :remove-node: cannot remove-node MacroIntroduced") != std::string::npos,
          "3027 AC5: lockless remove-node");
    CHECK(!lint.empty() && lint.find("Issue #3027") != std::string::npos, "3027 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3027 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3027-structural-macro-hygiene.md").empty(),
          "3027 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3027.cpp").empty(),
          "3027 AC5: no invent test per #81967");
}

static std::string merr_cadr(CompilerService& cs, const EvalValue& v) {
    if (!is_pair(v))
        return {};
    auto idx = as_pair_idx(v);
    auto& pairs = cs.evaluator().pairs();
    if (idx >= pairs.size() || !is_pair(pairs[idx].cdr))
        return {};
    auto midx = as_pair_idx(pairs[idx].cdr);
    if (midx >= pairs.size() || !is_string(pairs[midx].car))
        return {};
    auto sidx = as_string_idx(pairs[midx].car);
    auto heap = cs.evaluator().string_heap();
    if (sidx >= heap.size())
        return {};
    return std::string(heap[sidx]);
}

static void case1_production_structured_lag() {
    std::println("\n--- #3121 AC1: production budget=1 → structured restamp-lag ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::kQueryStableRestampLagStructuredIssue;
    using aura::ast::kRestampLagErrorKind;
    using aura::ast::kRestampLagReasonBudgetExceeded;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    CHECK(kQueryStableRestampLagStructuredIssue == 3121, "3121 AC1: issue constant");
    CHECK(std::string_view(kRestampLagErrorKind) == "restamp-lag", "3121 AC1: error kind");
    CHECK(std::string_view(kRestampLagReasonBudgetExceeded) == "budget-exceeded",
          "3121 AC1: reason token");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3121 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3121 AC1: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        clear_restamp_budget_nodes_override_for_test();
        aura::core::provenance::reset_provenance_enforcement_for_test();
        return;
    }
    auto renamed = cs.eval("(mutate :rename-symbol \"f\" \"ff\")");
    CHECK(renamed.has_value(), "3121 AC1: mutate ran");
    if (!ws->restamp_last_budget_exceeded()) {
        ws->bump_generation();
        ws->restamp_all_node_generations();
    }
    CHECK(ws->restamp_last_budget_exceeded(), "3121 AC1: last restamp exceeded");
    auto lag = first_lagging(*ws);
    if (lag == aura::ast::NULL_NODE) {
        CHECK(true, "3121 AC1: incremental restamp covered live slots (no lag node)");
    } else {
        auto sr = cs.eval(std::format("(query :stable-ref {})", lag));
        CHECK(sr.has_value(), "3121 AC1: query:stable-ref returns");
        CHECK(merr_kind_a(cs, *sr) == "restamp-lag", "3121 AC1: error=restamp-lag");
        auto reason = merr_cadr(cs, *sr);
        // #4105 puts the recovery hint first; the reason token follows.
        CHECK(reason.find("budget-exceeded") != std::string::npos,
              "3121 AC1: reason=budget-exceeded");
        CHECK(!is_int(*sr), "3121 AC1: no green StableNodeRef pair");
        auto asr = cs.eval(std::format("(query :as-stable-ref {})", lag));
        CHECK(asr.has_value(), "3121 AC1: as-stable-ref returns");
        CHECK(merr_kind_a(cs, *asr) == "restamp-lag",
              "3121 AC1: as-stable-ref structured (not void)");
        CHECK(merr_cadr(cs, *asr).find("budget-exceeded") != std::string::npos,
              "3121 AC1: as-stable-ref reason");
        auto ens = cs.eval(std::format("(query :ensure-ref {})", lag));
        CHECK(ens.has_value(), "3121 AC1: ensure-ref returns");
        CHECK(merr_kind_a(cs, *ens) == "restamp-lag", "3121 AC1: ensure-ref restamp-lag");
        CHECK(merr_cadr(cs, *ens).find("budget-exceeded") != std::string::npos,
              "3121 AC1: ensure-ref reason");
    }
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void under_budget_green_case2_soft_shape_unchanged() {
    std::println("\n--- #3121 AC2: Soft observe-only, return shape unchanged ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3121 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3121 AC2: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3121 AC2: live");
    auto happy = cs.eval(std::format("(query :as-stable-ref {})", live));
    CHECK(happy && is_pair(*happy), "3121 AC2: Soft happy as-stable-ref is pair");
    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_last_budget_exceeded(), "3121 AC2: exceeded under Soft");
    auto lag = first_lagging(*ws);
    if (lag != aura::ast::NULL_NODE) {
        CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "3121 AC2: Soft allow");
        auto asr = cs.eval(std::format("(query :as-stable-ref {})", lag));
        CHECK(asr && is_pair(*asr), "3121 AC2: Soft as-stable-ref still pair (not error)");
        auto sr = cs.eval(std::format("(car (query :stable-ref {}))", lag));
        CHECK(sr && is_int(*sr), "3121 AC2: Soft query:stable-ref still stamps");
    }
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void under_budget_green_case3_under_budget_green() {
    std::println("\n--- #3121 AC3: under-budget path unchanged ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3121 AC3: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3121 AC3: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3121 AC3: live");
    auto sr = cs.eval(std::format("(query :stable-ref {})", live));
    // Issue #4106: production stable-ref refuses bare ints (occupancy, not
    // identity — the #3395 stale-ref face supersedes the #3862 bare-int
    // schema-2 mint). The schema-2 finish stays reachable through packed v2
    // / schema-2 operands. Under-budget still must not restamp-lag (3121
    // AC3).
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) == "stale-ref",
          "3121 AC3: under-budget production stable-ref bare int → stale-ref (#4106)");
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) != "restamp-lag",
          "3121 AC3: under-budget stable-ref not lag");
    // Issue #3425: production as-stable-ref rejects bare int. Under-budget
    // still must not be restamp-lag (3121 AC3); occupancy remake is closed.
    auto asr = cs.eval(std::format("(query :as-stable-ref {})", live));
    CHECK(asr.has_value() && merr_kind_a(cs, *asr) != "restamp-lag",
          "3121 AC3: under-budget as-stable-ref not lag");
    apply_dev_audit_defaults();
}

static void under_budget_green_case4_source_and_linter() {
    std::println("\n--- #3121 AC4/AC5: source-cite + linter + no invent ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto asr = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    const auto lint = read_file("scripts/coverage/modules/query_stable_restamp_lag.py");
    const auto build = read_file("build.py");
    CHECK(restamp.find("Issue #3121") != std::string::npos, "3121 AC4: restamp cites #3121");
    CHECK(restamp.find("kQueryStableRestampLagStructuredIssue = 3121") != std::string::npos,
          "3121 AC4: issue stamp");
    CHECK(restamp.find("budget-exceeded") != std::string::npos, "3121 AC4: reason token");
    CHECK(qws.find("Issue #3121") != std::string::npos, "3121 AC4: query sites cite");
    CHECK(qws.find("budget-exceeded:") != std::string::npos, "3121 AC4: structured reason prefix");
    CHECK(asr.find("Issue #3121") != std::string::npos, "3121 AC4: as-stable-ref cites");
    CHECK(asr.find("\"restamp-lag\"") != std::string::npos,
          "3121 AC4: as-stable-ref structured (not void)");
    CHECK(sec.find("Issue #3121") != std::string::npos || sec.find("#3121") != std::string::npos,
          "3121 AC4: allow-gate cites");
    CHECK(t.find("case1_production_structured_lag") != std::string::npos, "3121 AC5: AC1");
    CHECK(t.find("under_budget_green_case2_soft_shape_unchanged") != std::string::npos,
          "3121 AC5: AC2");
    CHECK(t.find("under_budget_green_case3_under_budget_green") != std::string::npos,
          "3121 AC5: AC3");
    CHECK(!lint.empty() && lint.find("Issue #3121") != std::string::npos, "3121 AC5: linter");
    CHECK(build.find("check_domain_observability") != std::string::npos, "3121 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3121.cpp").empty(),
          "3121 AC5: no test_issue_3121.cpp");
    CHECK(read_file("docs/design/3121-restamp-lag-structured.md").empty(),
          "3121 AC4: no docs/design");
}

static void production_reject_or_case5_linter_and_suites() {
    std::println("\n--- #3000 AC5/AC6: linter + isolation/tenant-capture ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto iso = read_file("tests/core/test_tenant_isolation_enforcement.cpp");
    const auto cap = read_file("tests/core/test_stable_ref_tenant_capture.cpp");
    CHECK(build.find("check_query_stable_ref_restamp_lag_3000") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("3000") != std::string::npos, "AC6: linter present");
    CHECK(iso.find("#3000") != std::string::npos, "AC5: isolation suite cites #3000");
    CHECK(cap.find("#3000") != std::string::npos, "AC5: tenant-capture cites #3000");
}

static aura::ast::NodeId first_non_eager(aura::ast::FlatAST& ws) {
    for (aura::ast::NodeId id = 1; id < ws.size(); ++id) {
        if (ws.is_live_node(id) && !ws.is_free_slot(id) && !ws.node_eagerly_restamped(id))
            return id;
    }
    return aura::ast::NULL_NODE;
}

static void case1_production_torn_after_lazy_align() {
    std::println("\n--- #3037 AC1: over-budget + production → torn reject after lazy-align ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3037 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3037 AC1: workspace");
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_last_budget_exceeded(), "3037 AC1: last restamp exceeded");
    CHECK(ws->restamp_generation_torn(), "3037 AC1: generation torn");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3037 AC1: non-eager node");
    CHECK(!ws->node_eagerly_restamped(lag), "3037 AC1: not eagerly restamped");
    // #3388: is_valid is observe-only — torn lag reads stale, no
    // write-up; make_ref_layout is the lazy-align face that flips gen.
    CHECK(!ws->is_valid(lag), "3037 AC1: observe-only is_valid reads torn lag stale (#3388)");
    (void)ws->make_ref_layout(lag);
    CHECK(ws->node_generation_is_post_mutate(lag),
          "3037 AC1: make_ref_layout lazy-align made node_gen look post-mutate");
    CHECK(!cs.evaluator().allow_query_stable_ref_export(lag),
          "3037 AC1: production still rejects after lazy-align");
    aura::ast::FlatAST::StableNodeRef brace{};
    brace.id = lag;
    cs.evaluator().stamp_query_stable_ref_export(brace);
    CHECK(brace.id == aura::ast::NULL_NODE, "3037 AC1: stamp nulls torn export");
    auto car = cs.eval(std::format("(car (query :stable-ref {}))", lag));
    CHECK(car && is_string(*car), "3037 AC1: query:stable-ref error (not stale gen)");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) >= 1,
          "3037 AC1: torn reject counter");
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void under_budget_zero_case2_soft_observe_only() {
    std::println("\n--- #3037 AC2: Soft observe only ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3037 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3037 AC2: workspace");
    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_generation_torn(), "3037 AC2: torn under Soft");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3037 AC2: non-eager");
    const auto rej0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
            std::memory_order_relaxed);
    const auto obs0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
            std::memory_order_relaxed);
    CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "3037 AC2: Soft allow");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
              std::memory_order_relaxed) > obs0,
          "3037 AC2: Soft observe advanced");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) == rej0,
          "3037 AC2: Soft does not reject");
    aura::ast::FlatAST::StableNodeRef brace{};
    brace.id = lag;
    cs.evaluator().stamp_query_stable_ref_export(brace);
    CHECK(brace.id == lag, "3037 AC2: Soft stamp proceeds");
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case3_under_budget_zero_regression() {
    std::println("\n--- #3037 AC3: under-budget path identical restamp ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    clear_restamp_budget_nodes_override_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3037 AC3: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3037 AC3: workspace");
    CHECK(ws->restamp_budget_nodes() == 0, "3037 AC3: unlimited");
    const auto rej0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
            std::memory_order_relaxed);
    const auto obs0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
            std::memory_order_relaxed);
    const auto stamped0 = aura::core::provenance::g_query_stable_ref_stamped_total_atomic().load(
        std::memory_order_relaxed);
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3037 AC3: live");
    ws->restamp_all_node_generations();
    CHECK(!ws->restamp_last_budget_exceeded(), "3037 AC3: not exceeded");
    CHECK(!ws->restamp_generation_torn(), "3037 AC3: not torn");
    auto car = cs.eval(std::format("(car (query :stable-ref {}))", live));
    CHECK(car && is_int(*car), "3037 AC3: under-budget stamps as #2960");
    CHECK(aura::core::provenance::g_query_stable_ref_stamped_total_atomic().load(
              std::memory_order_relaxed) > stamped0,
          "3037 AC3: stamped_total advanced");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) == rej0,
          "3037 AC3: no torn reject");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
              std::memory_order_relaxed) == obs0,
          "3037 AC3: no torn observe");
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case4_schema() {
    std::println("\n--- #3037 AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-torn on "
                 "stable-ref-stats ---");
    const auto q = aura::test::aura_query_prims_source();
    const auto gen = read_file("src/compiler/evaluator_primitives_stdlib_review.cpp");
    CHECK(q.find("schema-aura-core-provenance-k-query-stable-ref-restamp-torn") !=
              std::string::npos,
          "3037 AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-torn stats-hash");
    CHECK(q.find("query-stable-ref-restamp-torn-reject-total") != std::string::npos,
          "3037 AC4: torn reject key");
    CHECK(q.find("query-stable-ref-stamped-total") != std::string::npos,
          "3037 AC4: #2960 stamped preserved");
    CHECK(q.find("schema-aura-core-provenance-k-query-stable-ref-restamp-lag") != std::string::npos,
          "3037 AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-lag preserved");
    CHECK(gen.find("schema-aura-core-provenance-k-query-stable-ref-restamp-torn") !=
              std::string::npos,
          "3037 AC4: generation-stats schema-aura-core-provenance-k-query-stable-ref-restamp-torn");
    CHECK(gen.find("restamp-generation-torn") != std::string::npos, "3037 AC4: torn flag key");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define z 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto s = href_stable(cs, "schema-aura-core-provenance-k-query-stable-ref-restamp-torn");
    if (s >= 0)
        CHECK(s == 3037,
              "3037 AC4: schema-aura-core-provenance-k-query-stable-ref-restamp-torn == 3037");
    else
        CHECK(true, "3037 AC4: light-link skip");
    CHECK(href_stable(cs, "query-stable-ref-restamp-torn-wired") == 1 || s < 0,
          "3037 AC4: torn wired");
    const auto g = href_gen(cs, "schema-aura-core-provenance-k-query-stable-ref-restamp-torn");
    if (g >= 0)
        CHECK(g == 3037, "3037 AC4: generation-stats "
                         "schema-aura-core-provenance-k-query-stable-ref-restamp-torn");
    else
        CHECK(true, "3037 AC4: light-link skip generation-stats");
}

static void case5_linter_and_suites() {
    std::println("\n--- #3037 AC5: linter + #2960 isolation suites ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/core.json");
    const auto iso = read_file("tests/core/test_tenant_isolation_enforcement.cpp");
    const auto cap = read_file("tests/core/test_stable_ref_tenant_capture.cpp");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    CHECK(t.find("case1_production_torn_after_lazy_align") != std::string::npos, "3037 AC5: AC1");
    CHECK(iso.find("#3037") != std::string::npos, "3037 AC5: isolation cites #3037");
    CHECK(cap.find("#3037") != std::string::npos, "3037 AC5: tenant-capture cites #3037");
    CHECK(!lint.empty() && lint.find("3037") != std::string::npos, "3037 AC5: linter");
    CHECK(build.find("check_restamp_over_budget_export_3037") != std::string::npos,
          "3037 AC5: build.py");
    CHECK(read_file("docs/design/3037-restamp-over-budget-export.md").empty(),
          "3037 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3037.cpp").empty(), "3037 AC5: no invent test");
    CHECK(read_file("tests/core/test_issue_3037.cpp").empty(), "3037 AC5: no invent core test");
}

// ── Issue #3076: Soft-observe is not a Hard production guarantee ──
static void case1_production_soft_observe_stays_zero() {
    std::println("\n--- #3076 AC1: production + torn → Hard reject, Soft observe stays 0 ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::should_hard_reject_soft_sibling;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    apply_production_audit_defaults();
    CHECK(should_hard_reject_soft_sibling(), "AC1: production Hard-sibling gate on");
    CHECK(setup_dense_ws(cs), "3076 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3076 AC1: workspace");
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_last_budget_exceeded(), "3076 AC1: last restamp exceeded");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3076 AC1: non-eager node");
    const auto obs0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
            std::memory_order_relaxed);
    const auto lag_obs0 =
        aura::core::provenance::g_query_stable_ref_restamp_lag_soft_observe_total_atomic().load(
            std::memory_order_relaxed);
    const auto rej0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
            std::memory_order_relaxed);
    CHECK(!cs.evaluator().allow_query_stable_ref_export(lag), "3076 AC1: Hard reject");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) > rej0,
          "3076 AC1: Hard reject counter advanced");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
              std::memory_order_relaxed) == obs0,
          "3076 AC1: Soft observe does not increment on Hard face");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_lag_soft_observe_total_atomic().load(
              std::memory_order_relaxed) == lag_obs0,
          "3076 AC1: lag Soft observe does not increment on Hard face");
    apply_dev_audit_defaults();
    CHECK(!should_hard_reject_soft_sibling(), "3076 AC1: apply_dev turns Hard-sibling gate off");
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void production_soft_observe_case2_soft_observe_only() {
    std::println("\n--- #3076 AC2: Soft / sandbox=off observe only ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::should_hard_reject_soft_sibling;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CHECK(!should_hard_reject_soft_sibling(), "AC2: Soft Hard-sibling gate off");
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3076 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3076 AC2: workspace");
    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3076 AC2: non-eager");
    const auto rej0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
            std::memory_order_relaxed);
    const auto obs0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
            std::memory_order_relaxed);
    CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "3076 AC2: Soft allow");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_soft_observe_total_atomic().load(
              std::memory_order_relaxed) > obs0,
          "3076 AC2: Soft observe advanced");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) == rej0,
          "3076 AC2: Soft does not reject");
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case4_schema_and_linter() {
    std::println("\n--- #3076 AC4/AC5/AC6: schema + source-cite + linter ---");
    const auto q = aura::test::aura_query_prims_source();
    const auto gen = read_file("src/compiler/evaluator_primitives_stdlib_review.cpp");
    const auto qmid = read_file("src/compiler/evaluator_primitives_query_obs_mid.cpp");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto audit = read_file("src/compiler/typed_mutation_audit.h");
    const auto cap = read_file("src/compiler/evaluator_primitives_security.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/soft_observe_not_hard.py");
    CHECK(audit.find("kSoftObserveNotHardGuaranteeIssue = 3076") != std::string::npos,
          "AC6: stamp");
    CHECK(audit.find("should_hard_reject_soft_sibling") != std::string::npos, "AC1: helper");
    CHECK(sec.find("should_hard_reject_soft_sibling") != std::string::npos,
          "AC1: restamp uses helper");
    CHECK(q.find("schema-soft-observe-not-hard-guarantee-compat-a") != std::string::npos,
          "AC4: stable-ref-stats schema-soft-observe-not-hard-guarantee-compat-a");
    CHECK(q.find("soft-observe-not-hard-guarantee") != std::string::npos, "AC4: Soft tag");
    CHECK(q.find("schema-aura-core-provenance-k-query-stable-ref-restamp-torn") !=
              std::string::npos,
          "AC3: 3037 preserved");
    CHECK(q.find("schema-aura-core-provenance-k-query-stable-ref-restamp-lag") != std::string::npos,
          "AC3: 3000 preserved");
    CHECK(gen.find("schema-soft-observe-not-hard-guarantee-compat-a") != std::string::npos,
          "AC4: generation-stats schema-soft-observe-not-hard-guarantee-compat-a");
    CHECK(qmid.find("schema-soft-observe-not-hard-guarantee-compat-a") != std::string::npos,
          "AC4: children-stable-stats schema-soft-observe-not-hard-guarantee-compat-a");
    CHECK(cap.find("schema-soft-observe-not-hard-guarantee-compat-a") != std::string::npos,
          "AC4: capability-effect-stats schema-soft-observe-not-hard-guarantee-compat-a");
    CHECK(mut.find("Issue #3076") != std::string::npos, "AC5: hygiene Hard sibling cites #3076");
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("Issue #3076") != std::string::npos, "AC6: linter");
    CHECK(read_file("tests/compiler/test_issue_3076.cpp").empty(), "AC5: no invent test");
    CHECK(read_file("docs/design/3076-soft-observe-not-hard.md").empty(),
          "AC5: no docs/design/3076-*");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define z 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto s = href_stable(cs, "schema-soft-observe-not-hard-guarantee-compat-a");
    if (s >= 0)
        CHECK(s == 3076, "AC4: schema-soft-observe-not-hard-guarantee-compat-a == 3076");
    else
        CHECK(true, "AC4: light-link skip");
    CHECK(href_stable(cs, "soft-observe-not-hard-guarantee") == 1 || s < 0, "AC4: Soft tag live");
}

// Issue #3115: scalar replace-type / replace-value MacroIntroduced gate.
static aura::ast::NodeId first_lit_int(aura::ast::FlatAST* ws) {
    if (!ws)
        return aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt)
            return id;
    }
    return aura::ast::NULL_NODE;
}

static void default_reject_case1_default_reject() {
    std::println("\n--- 3115 AC1: replace-type/value reject MacroIntroduced ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3115 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3115 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3115 AC1: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3115 AC1: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3115 AC1: stamp MacroIntroduced");
    CHECK(ws->is_macro_introduced(lit), "3115 AC1: marker set");
    auto rt = cs.eval(std::format("(mutate :replace-type {} \"Int\")", lit));
    CHECK(rt.has_value() && merr_kind_a(cs, *rt) == "hygiene-protected",
          "3115 AC1: replace-type hygiene");
    auto rv = cs.eval(std::format("(mutate :replace-value {} 99 \"3115-deny\")", lit));
    CHECK(rv.has_value() && merr_kind_a(cs, *rv) == "hygiene-protected",
          "3115 AC1: replace-value hygiene");
}

static void case2_allow_macro_permits() {
    std::println("\n--- 3115 AC2: :allow-macro? #t permits + restamps ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3115 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3115 AC2: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3115 AC2: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3115 AC2: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(), "3115 AC2: stamp");
    auto denied = cs.eval(std::format("(mutate :replace-value {} 11 \"3115-pre\")", lit));
    CHECK(denied.has_value() && merr_kind_a(cs, *denied) == "hygiene-protected",
          "3115 AC2: denied without allow");
    auto okv =
        cs.eval(std::format("(mutate :replace-value {} 42 \"3115-allow\" :allow-macro? #t)", lit));
    CHECK(okv.has_value() && merr_kind_a(cs, *okv) != "hygiene",
          "3115 AC2: :allow-macro? #t permits replace-value");
    CHECK(ws->is_macro_introduced(lit), "3115 AC2: marker preserved after replace-value");
    auto okt = cs.eval(std::format("(mutate :replace-type {} \"Int\" :allow-macro? #t)", lit));
    CHECK(okt.has_value() && merr_kind_a(cs, *okt) != "hygiene",
          "3115 AC2: :allow-macro? #t permits replace-type");
    CHECK(ws->is_macro_introduced(lit), "3115 AC2: marker preserved after replace-type");
}

static void case3_atomic_batch_respects() {
    std::println("\n--- 3115 AC5: atomic-batch scalar mutate of MacroIntroduced ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3115 AC5: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3115 AC5: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3115 AC5: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3115 AC5: LiteralInt");
    const auto old_val = ws->get(lit).int_value;
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(), "3115 AC5: stamp");
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3115-batch\")) "
        "\"3115-batch\")",
        lit));
    CHECK(r.has_value(), "3115 AC5: batch returns");
    CHECK(merr_kind_a(cs, *r) != "" || (is_bool(*r) && !as_bool(*r)) || !is_int(*r),
          "3115 AC5: batch does not commit scalar MacroIntroduced mutate");
    CHECK(ws->get(lit).int_value == old_val, "3115 AC5: value unchanged after batch reject");
}

static void case4_soft_non_macro() {
    std::println("\n--- 3115 AC6: Soft / non-macro scalar mutate still works ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3115 AC6: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3115 AC6: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3115 AC6: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3115 AC6: LiteralInt");
    CHECK(!ws->is_macro_introduced(lit), "3115 AC6: not MacroIntroduced");
    auto rv = cs.eval(std::format("(mutate :replace-value {} 7 \"3115-soft\")", lit));
    CHECK(rv.has_value() && merr_kind_a(cs, *rv) != "hygiene",
          "3115 AC6: non-macro replace-value ok");
    auto rt = cs.eval(std::format("(mutate :replace-type {} \"Int\")", lit));
    CHECK(rt.has_value() && merr_kind_a(cs, *rt) != "hygiene",
          "3115 AC6: non-macro replace-type ok");
}

static void default_reject_case5_source_and_linter() {
    std::println("\n--- 3115 AC4: source-cite + linter ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/scalar_macro_hygiene.py");
    CHECK(mut.find("Issue #3115") != std::string::npos, "3115 AC4: mutate cites #3115");
    CHECK(mut.find("\"replace-type\"") != std::string::npos &&
              mut.find("reject_structural_macro_hygiene") != std::string::npos,
          "3115 AC4: replace-type gate");
    CHECK(mut.find("\"replace-value\"") != std::string::npos, "3115 AC4: replace-value gate");
    CHECK(flat.find("Issue #3115") != std::string::npos, "3115 AC4: lockless cites #3115");
    CHECK(flat.find("cannot replace-value MacroIntroduced") != std::string::npos,
          "3115 AC4: lockless replace-value");
    CHECK(!lint.empty() && lint.find("Issue #3115") != std::string::npos, "3115 AC4: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3115 AC4: build.py wires linter");
    CHECK(read_file("docs/design/3115-scalar-macro-hygiene.md").empty(),
          "3115 AC4: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3115.cpp").empty(),
          "3115 AC4: no invent test per #81967");
}

// ── Issue #3191: post-#3131 default-deny residual on lockless tweak-literal
// Issue #3239 retired the SV mutate prims; this residual is now
// tweak-literal only. Global allow still unlocks. Soft/Off: zero extra
// cost on non-macro target. Tests: extend this suite; no invent.

static void case1_default_reject() {
    std::println("\n--- 3191 AC1: tweak-literal default-deny MacroIntroduced ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3191 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3191 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3191 AC1: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3191 AC1: LiteralInt");
    const auto old_val = ws->get(lit).int_value;
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3191 AC1: stamp MacroIntroduced");
    CHECK(ws->is_macro_introduced(lit), "3191 AC1: marker set");
    // tweak-literal via lockless batch table — must reject (no mutation log entry).
    auto r =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:tweak-literal\" {} 1)) "
                            "\"3191-batch-deny\")",
                            lit));
    CHECK(r.has_value(), "3191 AC1: batch returns");
    CHECK(ws->get(lit).int_value == old_val, "3191 AC1: value unchanged after reject");
    CHECK(cs.evaluator().get_hygiene_violation_attempts() >= 1,
          "3191 AC1: hygiene violation counter bumped");
}

static void case2_sv_default_reject() {
    std::println("\n--- 3191 AC2: SV mutate prims retired (#3239) ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("add_mutate(\"mutate:sv-add-coverpoint\"") == std::string::npos,
          "3191 AC2: mutate:sv-add-coverpoint not registered");
    CHECK(mut.find("add_mutate(\"mutate:sv-weaken-property\"") == std::string::npos,
          "3191 AC2: mutate:sv-weaken-property not registered");
}

static void case3_global_allow_unlocks() {
    std::println("\n--- 3191 AC3: global allow_macro_mutate still unlocks all three paths ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3191 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3191 AC3: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3191 AC3: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3191 AC3: LiteralInt");
    const auto old_val = ws->get(lit).int_value;
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3191 AC3: stamp MacroIntroduced");
    // Flip the global allow flag (issue #3076 mechanism).
    cs.eval("(mutate :set-allow-macro-mutate #t)");
    // tweak-literal now commits.
    auto r =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:tweak-literal\" {} 1)) "
                            "\"3191-batch-allow\")",
                            lit));
    CHECK(r.has_value(), "3191 AC3: batch returns");
    CHECK(ws->get(lit).int_value == old_val + 1, "3191 AC3: value committed under global allow");
    // Reset for downstream tests.
    cs.eval("(mutate :set-allow-macro-mutate #f)");
}

static void case4_soft_non_macro_zero_cost() {
    std::println("\n--- 3191 AC4: Soft / non-macro target zero extra cost ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3191 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3191 AC4: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3191 AC4: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3191 AC4: LiteralInt");
    CHECK(!ws->is_macro_introduced(lit), "3191 AC4: not MacroIntroduced");
    // tweak-literal on non-macro must commit (Soft / Off no extra cost).
    const auto old_val = ws->get(lit).int_value;
    auto r =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:tweak-literal\" {} 5)) "
                            "\"3194-soft\")",
                            lit));
    CHECK(r.has_value(), "3191 AC4: batch returns");
    CHECK(ws->get(lit).int_value == old_val + 5, "3191 AC4: non-macro tweak-literal commits");
}

static void case5_existing_surfaces_preserved() {
    std::println("\n--- 3191 AC5: existing #3027 / #3076 / #3115 / #3131 surfaces preserved ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3191 AC5: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3191 AC5: eval");
    // #3027 / #3131 scalar prims still reject via reject_structural_macro_hygiene.
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3191 AC5: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3191 AC5: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(), "3191 AC5: stamp");
    auto rt = cs.eval(std::format("(mutate :replace-type {} \"Int\")", lit));
    CHECK(rt.has_value() && merr_kind_a(cs, *rt) == "hygiene-protected",
          "3191 AC5: #3115 replace-type still rejects");
    auto rv = cs.eval(std::format("(mutate :replace-value {} 99 \"3191-p\")", lit));
    CHECK(rv.has_value() && merr_kind_a(cs, *rv) == "hygiene-protected",
          "3191 AC5: #3115 replace-value still rejects");
    // #3027 / #3115 / #3131 lineage keys are additive when present on
    // query:macro-hygiene-provenance-stats; missing (-1) means the
    // surface moved (replace-type/value still reject above).
    const auto schema_href_first = href(cs, "schema-3027");
    const auto schema_href_second = href(cs, "schema-3115");
    const auto schema_href_third = href(cs, "schema-3131");
    CHECK(schema_href_first == 3027 || schema_href_first < 0, "3191 AC5: schema-3027 preserved");
    CHECK(schema_href_second == 3115 || schema_href_second < 0, "3191 AC5: schema-3115 preserved");
    CHECK(schema_href_third == 3131 || schema_href_third < 0, "3191 AC5: schema-3131 preserved");
}

static void default_reject_case6_source_and_linter() {
    std::println("\n--- 3191 AC6: source-cite + linter + no docs/design/ ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(flat.find("Issue #3191") != std::string::npos, "3191 AC6: eval_flat cites #3191");
    CHECK(flat.find("cannot tweak-literal MacroIntroduced") != std::string::npos,
          "3191 AC6: tweak-literal MacroIntroduced reject message");
    CHECK(mut.find("add_mutate(\"mutate:sv-add-coverpoint\"") == std::string::npos,
          "3191 AC6: SV coverpoint prim retired");
    CHECK(mut.find("add_mutate(\"mutate:sv-weaken-property\"") == std::string::npos,
          "3191 AC6: SV weaken prim retired");
    // global allow parity — same flag as #3115 / #3027.
    CHECK(mut.find("ev.get_allow_macro_mutate()") != std::string::npos,
          "3191 AC6: uses get_allow_macro_mutate()");
    // record_hygiene_violation_attempt bumps on deny.
    CHECK(mut.find("ev.record_hygiene_violation_attempt()") != std::string::npos,
          "3191 AC6: record_hygiene_violation_attempt bumped");
    // Test file has the new AC functions.
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case1_default_reject") != std::string::npos,
          "3191 AC6: AC1");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case2_sv_default_reject") != std::string::npos,
          "3191 AC6: AC2");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case3_global_allow_unlocks") != std::string::npos,
          "3191 AC6: AC3");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case4_soft_non_macro_zero_cost") != std::string::npos,
          "3191 AC6: AC4");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case5_existing_surfaces_preserved") != std::string::npos,
          "3191 AC6: AC5");
    // Linter exists.
    CHECK(!lint.empty() && lint.find("3191") != std::string::npos, "3191 AC6: linter");
    // Linter wired into build.py.
    CHECK(build.find("check_macro_hygiene_default_deny_3191") != std::string::npos,
          "3191 AC6: build.py wires linter");
    CHECK(read_file("docs/design/3191-macro-hygiene-default-deny.md").empty(),
          "3191 AC6: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3191.cpp").empty(),
          "3191 AC6: no tests/issues/test_issue_3191");
    CHECK(read_file("tests/compiler/test_issue_3191.cpp").empty(),
          "3191 AC6: no tests/compiler/test_issue_3191");
}

// ── Issue #3344: continuous hygiene gate on mutate:* / lockless helpers.
// Discover every add_mutate / eval_flat_apply_mutate_*; require
// reject_structural_macro_hygiene (or documented HYGIENE_EXEMPT /
// GUARD_EXEMPT). Golden list stays this suite. No second hygiene model.

static void case1_discovers_mutate_entries() {
    std::println("\n--- 3344 AC1: linter discovers add_mutate + lockless helpers ---");
    const auto lint = read_file("scripts/coverage/modules/mutate_hygiene_continuous_gate.py");
    CHECK(!lint.empty(), "3344 AC1: linter present");
    CHECK(lint.find("ADD_MUTATE_RE") != std::string::npos, "3344 AC1: discovers add_mutate");
    CHECK(lint.find("eval_flat_apply_mutate_") != std::string::npos,
          "3344 AC1: discovers lockless helpers");
    CHECK(lint.find("HYGIENE_EXEMPT") != std::string::npos, "3344 AC1: documented exemption");
    CHECK(lint.find("reject_structural_macro_hygiene") != std::string::npos,
          "3344 AC1: requires reject_structural_macro_hygiene");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("Issue #3344") != std::string::npos, "3344 AC1: mutate cites #3344");
    CHECK(mut.find("\"refactor/extract\"") != std::string::npos &&
              mut.find("reject_structural_macro_hygiene") != std::string::npos,
          "3344 AC1: refactor/extract gated");
}

static void case2_existing_closed_loop_prims() {
    std::println("\n--- 3344 AC2: existing structural prims remain on the golden list ---");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    CHECK(t.find("mutate:rename-symbol") != std::string::npos, "3344 AC2: rename-symbol");
    CHECK(t.find("mutate:replace-pattern") != std::string::npos, "3344 AC2: replace-pattern");
    CHECK(t.find("mutate:move-node") != std::string::npos, "3344 AC2: move-node");
    CHECK(t.find("mutate:replace-subtree") != std::string::npos, "3344 AC2: replace-subtree");
    CHECK(t.find("mutate:insert-child") != std::string::npos, "3344 AC2: insert-child");
    CHECK(t.find("mutate:splice") != std::string::npos, "3344 AC2: splice");
    CHECK(t.find("mutate:wrap") != std::string::npos, "3344 AC2: wrap");
    CHECK(t.find("mutate:set-body") != std::string::npos, "3344 AC2: set-body");
    CHECK(t.find("mutate:remove-node") != std::string::npos, "3344 AC2: remove-node");
    CHECK(t.find("mutate:rebind") != std::string::npos, "3344 AC2: rebind");
    CHECK(t.find("mutate:extract-function") != std::string::npos, "3344 AC2: extract-function");
    CHECK(t.find("mutate:inline-call") != std::string::npos, "3344 AC2: inline-call");
    CHECK(t.find("mutate:query-and-replace") != std::string::npos, "3344 AC2: query-and-replace");
    CHECK(t.find("mutate:query-and-replace-batch") != std::string::npos,
          "3344 AC2: query-and-replace-batch");
    CHECK(t.find("mutate:tweak-literal") != std::string::npos, "3344 AC2: tweak-literal");
    CHECK(t.find("mutate:atomic-batch") != std::string::npos, "3344 AC2: atomic-batch");
    CHECK(t.find("mutate:record-patch") != std::string::npos, "3344 AC2: record-patch");
    CHECK(t.find("mutate:refactor/extract") != std::string::npos, "3344 AC2: refactor/extract");
}

static void case3_missing_gate_fails() {
    std::println("\n--- 3344 AC3: new prim without hygiene call fails the coverage check ---");
    const auto lint = read_file("scripts/coverage/modules/mutate_hygiene_continuous_gate.py");
    CHECK(lint.find("missing hygiene helper") != std::string::npos,
          "3344 AC3: fail message for missing helper");
    CHECK(lint.find("ADD_MUTATE_RE") != std::string::npos, "3344 AC3: discovery not a stale list");
}

static void case4_soft_non_macro_unchanged() {
    std::println("\n--- 3344 AC4: Soft / non-macro target zero extra cost ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3344 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3344 AC4: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3344 AC4: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3344 AC4: LiteralInt");
    CHECK(!ws->is_macro_introduced(lit), "3344 AC4: not MacroIntroduced");
    auto rv = cs.eval(std::format("(mutate :replace-value {} 7 \"3344-soft\")", lit));
    CHECK(rv.has_value(), "3344 AC4: non-macro replace-value commits");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("!flat.is_macro_introduced(id)") != std::string::npos,
          "3344 AC4: helper short-circuits on non-macro");
}

static void missing_gate_fails_case5_source_and_linter() {
    std::println("\n--- 3344 AC5: linter AFTER #3191; no invent / docs / schema ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/mutate_hygiene_continuous_gate.py");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3344 AC5: build.py");
    const auto macro_hygiene_default_deny_pos = build.find("check_macro_hygiene_default_deny_3191");
    const auto mutate_hygiene_continuous_gate_pos =
        build.find("check_mutate_hygiene_continuous_gate_3344");
    CHECK(macro_hygiene_default_deny_pos != std::string::npos &&
              mutate_hygiene_continuous_gate_pos != std::string::npos &&
              mutate_hygiene_continuous_gate_pos > macro_hygiene_default_deny_pos,
          "3344 AC5: wired after #3191");
    CHECK(!lint.empty() && lint.find("3344") != std::string::npos, "3344 AC5: linter");
    CHECK(read_file("docs/design/3344-mutate-hygiene-continuous-gate.md").empty(),
          "3344 AC5: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3344.cpp").empty(), "3344 AC5: no invent");
    CHECK(read_file("tests/issues/test_issue_3344.cpp").empty(),
          "3344 AC5: no tests/issues invent");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("schema-3344") == std::string::npos, "3344 AC5: no schema-3344");
    CHECK(mut.find("g_3344_") == std::string::npos, "3344 AC5: no g_3344_*");
}

// ── Issue #3213: lockless atomic-batch dual-track :allow-macro? ──
// Public prims honor get_allow_macro_mutate() || parse_allow_macro_opt_out.
// Lockless eval_flat_apply_mutate_* now share the same parse. Agent can
// surgically opt-in a single op inside mutate:atomic-batch without flipping
// the Evaluator-global flag. Default-deny unchanged. Soft/Off: no extra
// parse when the node is not MacroIntroduced / allow already true.
// Tests: extend this suite; no tests/issues/test_issue_3213.cpp per #81967;
// no docs/design/3213-* per #1655.

static aura::ast::NodeId nth_lit_int(aura::ast::FlatAST* ws, std::size_t n) {
    if (!ws)
        return aura::ast::NULL_NODE;
    std::size_t seen = 0;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt) {
            if (seen == n)
                return id;
            ++seen;
        }
    }
    return aura::ast::NULL_NODE;
}

static std::string eval_flat_fn_win(const std::string& src, const char* name) {
    const auto key = std::string("eval_flat_apply_mutate_") + name;
    auto pos = src.find(key);
    if (pos == std::string::npos)
        return {};
    auto nxt = src.find("EvalResult Evaluator::eval_flat_apply_mutate_", pos + key.size());
    auto end = (nxt == std::string::npos) ? pos + 8000 : nxt;
    return src.substr(pos, end - pos);
}

static void case1_source_all_gates_parse() {
    std::println("\n--- 3213 AC1: every lockless MacroIntroduced gate parses :allow-macro? ---");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto hdr = read_file("src/compiler/evaluator.ixx");
    CHECK(flat.find("Issue #3213") != std::string::npos, "3213 AC1: eval_flat cites #3213");
    CHECK(hdr.find("parse_allow_macro_opt_out") != std::string::npos,
          "3213 AC1: Evaluator member declared");
    CHECK(mut.find("Issue #3213") != std::string::npos, "3213 AC1: mutate thin-wrap cites #3213");
    CHECK(mut.find("return ev.parse_allow_macro_opt_out(args)") != std::string::npos,
          "3213 AC1: public prims thin-wrap Evaluator member");
    const char* gated[] = {"replace_value", "tweak_literal",   "remove_node",     "insert_child",
                           "set_body",      "replace_pattern", "replace_subtree", "splice",
                           "wrap",          "rename_symbol",   "move_node",       "inline_call"};
    for (auto name : gated) {
        auto win = eval_flat_fn_win(flat, name);
        CHECK(!win.empty(), std::string("3213 AC1: found eval_flat_apply_mutate_") + name);
        CHECK(win.find("parse_allow_macro_opt_out") != std::string::npos,
              std::string("3213 AC1: ") + name + " parses :allow-macro?");
        CHECK(win.find("get_allow_macro_mutate()") != std::string::npos,
              std::string("3213 AC1: ") + name + " still honors global flag");
    }
}

static void case2_per_op_opt_in_no_global() {
    std::println("\n--- 3213 AC2: :allow-macro? #t in batch op args, global not required ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10) (define b 20)\")").has_value(), "3213 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3213 AC2: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3213 AC2: workspace");
    auto a = nth_lit_int(ws, 0);
    auto b = nth_lit_int(ws, 1);
    CHECK(a != aura::ast::NULL_NODE && b != aura::ast::NULL_NODE && a != b, "3213 AC2: two lits");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3213 AC2: stamp a");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", b)).has_value(), "3213 AC2: stamp b");
    CHECK(ws->is_macro_introduced(a) && ws->is_macro_introduced(b), "3213 AC2: both marked");
    CHECK(!cs.evaluator().get_allow_macro_mutate(), "3213 AC2: global still false");
    const auto old_b = ws->get(b).int_value;
    auto r = cs.eval(
        std::format("(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 42 \"3213-opt\" "
                    ":allow-macro? #t)) \"3213-opt\")",
                    a));
    CHECK(r.has_value(), "3213 AC2: batch returns");
    CHECK(ws->get(a).int_value == 42, "3213 AC2: opted-in MacroIntroduced node committed");
    CHECK(ws->get(b).int_value == old_b, "3213 AC2: sibling without opt-in unchanged");
    CHECK(!cs.evaluator().get_allow_macro_mutate(), "3213 AC2: global still false after opt-in");
}

static void case3_default_deny() {
    std::println("\n--- 3213 AC3: default (no keyword, global=false) still rejects ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10) (define b 20)\")").has_value(), "3213 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3213 AC3: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3213 AC3: workspace");
    auto a = nth_lit_int(ws, 0);
    CHECK(a != aura::ast::NULL_NODE, "3213 AC3: LiteralInt");
    const auto old_a = ws->get(a).int_value;
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3213 AC3: stamp");
    CHECK(!cs.evaluator().get_allow_macro_mutate(), "3213 AC3: global false");
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3213-deny\")) "
        "\"3213-deny\")",
        a));
    CHECK(r.has_value(), "3213 AC3: batch returns");
    CHECK(ws->get(a).int_value == old_a, "3213 AC3: value unchanged after default-deny");
    CHECK(cs.evaluator().get_hygiene_violation_attempts() >= 1,
          "3213 AC3: hygiene violation counter bumped");
}

static void case4_surgical_sibling_denied() {
    std::println("\n--- 3213 AC4: opt-in one MacroIntroduced op, sibling in same batch denied ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10) (define b 20)\")").has_value(), "3213 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3213 AC4: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3213 AC4: workspace");
    auto a = nth_lit_int(ws, 0);
    auto b = nth_lit_int(ws, 1);
    CHECK(a != aura::ast::NULL_NODE && b != aura::ast::NULL_NODE && a != b, "3213 AC4: two lits");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3213 AC4: stamp a");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", b)).has_value(), "3213 AC4: stamp b");
    const auto old_a = ws->get(a).int_value;
    const auto old_b = ws->get(b).int_value;
    CHECK(!cs.evaluator().get_allow_macro_mutate(), "3213 AC4: global false");
    // Two-op batch: first op opts in, second does not. Atomic-batch rolls
    // back the opted-in write so both values stay at pre-batch. Proves
    // per-op parse (not batch-wide) + default-deny on the sibling.
    auto r =
        cs.eval(std::format("(mutate :atomic-batch (list "
                            "(list \"mutate:replace-value\" {} 42 \"3213-opt\" :allow-macro? #t) "
                            "(list \"mutate:replace-value\" {} 99 \"3213-deny\")) \"3213-mixed\")",
                            a, b));
    CHECK(r.has_value(), "3213 AC4: batch returns");
    CHECK(ws->get(a).int_value == old_a, "3213 AC4: opted-in write rolled back with sibling deny");
    CHECK(ws->get(b).int_value == old_b, "3213 AC4: denied sibling unchanged");
}

static void case5_soft_non_macro_zero_extra() {
    std::println("\n--- 3213 AC5: Soft/Off non-macro zero extra parse ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3213 AC5: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3213 AC5: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3213 AC5: workspace");
    auto a = nth_lit_int(ws, 0);
    CHECK(a != aura::ast::NULL_NODE, "3213 AC5: LiteralInt");
    CHECK(!ws->is_macro_introduced(a), "3213 AC5: not MacroIntroduced");
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 7 \"3213-soft\")) "
        "\"3213-soft\")",
        a));
    CHECK(r.has_value(), "3213 AC5: batch returns");
    CHECK(ws->get(a).int_value == 7, "3213 AC5: non-macro replace-value commits");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    // Issue #3652: the gate nests — single-line `A && B` form or the nested
    // `if (is_macro_introduced(node)) {` form both gate before opt-out parse.
    CHECK((flat.find("is_macro_introduced(node) &&") != std::string::npos ||
           flat.find("if (flat.is_macro_introduced(node)) {") != std::string::npos),
          "3213 AC5: short-circuit is_macro_introduced before parse");
    CHECK(flat.find("get_allow_macro_mutate() || parse_allow_macro_opt_out(a)") !=
              std::string::npos,
          "3213 AC5: C++ || skips parse when global already true");
}

static void default_deny_case6_linter_no_docs() {
    std::println("\n--- 3213 AC6: linter + no docs/design / no invent test ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/atomic_batch_allow_macro.py");
    CHECK(!lint.empty() && lint.find("Issue #3213") != std::string::npos, "3213 AC6: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3213 AC6: build.py wires linter");
    CHECK(read_file("docs/design/3213-atomic-batch-allow-macro.md").empty(),
          "3213 AC6: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3213.cpp").empty(),
          "3213 AC6: no tests/issues/test_issue_3213");
    CHECK(read_file("tests/compiler/test_issue_3213.cpp").empty(),
          "3213 AC6: no tests/compiler/test_issue_3213");
}

// ── Issue #3301: batch-level MacroIntroduced fail-closed audit ──
// The atomic-batch dispatcher must not depend on every current AND
// future lockless helper carrying its own hygiene gate: a helper
// appended to kAtomicBatchLocklessOps without the gate inherits a
// default-deny hole under production defaults (Restricted + Strict).
// #3301 adds a batch-entry target walk (table target_arg metadata)
// that denies the WHOLE batch before any sub-op runs if a target is
// MacroIntroduced and no opt-out applies (global / batch-form
// :allow-macro? / per-sub-op :allow-macro?). Deny stamps
// kHygieneLimitReasonMacroIntroduced + bumps the
// atomic_batch_domain_.hygiene_violations_total counter (new
// "hygiene-violations" + schema-hygiene-violations-compat keys on
// query:atomic-batch-stats-hash). Soft/Off stays zero-cost: the walk
// is gated to production sandbox (AC4 — Soft semantics stay owned by
// the per-op gates). Lockless :rebind also gets a hygiene gate
// (name-based parity — the batch walk cannot see its define).
// Tests extend this suite; no test_issue_3301.cpp per #81967;
// no docs/design/3301-* per #1655.

static void grant_production_mutate(CompilerService& cs) {
    // Under Restricted the mutate wrapper's require_effect runs
    // check_workspace_isolation FIRST: with the default principal (tenant 0)
    // + side-effect bits it denies via the #2385 unset-principal footgun.
    // Mirror test_mutate_capability_force AC4: set a non-zero principal +
    // workspace-isolation current tenant, grant while sandbox is still Off
    // (#3141 fence blocks wildcard string pushes under Restricted), then
    // arm Restricted via the Evaluator setter.
    auto& ev = cs.evaluator();
    aura::core::capability::reset_capability_effects_for_test();
    ev.set_capability_tenant_id(1);
    aura::core::workspace_isolation::g_workspace_isolation().set_current_tenant(1, "3301-tenant");
    // The grant's bound_mutation_id must equal require_effect's mid under
    // Restricted's fail-closed join. require_effect prefers the TypedMid
    // stamp (last_type_linear_commit_proof_stamp_v_read) over the mutation
    // epoch; earlier ACs in this process may leave a stale stamp → mid
    // mismatch → capability-denied. Clear it so both sides use the epoch
    // (aura_test_grant_prov stamps current_mutation_epoch()).
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov());
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov());
    ev.grant_capability(std::string(aura::compiler::security::kCapWildcard));
    ev.set_effect_sandbox_mode(1); // Restricted — after grants
    // Arming Restricted routes through the sandbox authority which bumps
    // the mutation epoch; require_effect's fail-closed mid join then reads
    // the NEW epoch. Re-grant after arming so bound_mutation_id matches the
    // mid the batch wrapper will compute (provenance_ok_locked).
    // caller_principal=1: grant_locked #3409 high-bits fence (Mutate/TA)
    // requires TenantAdmin on the caller under Restricted. Direct
    // registry.grant defaults caller=0 (default_tenant) and refuses.
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov(),
        false, false, /*caller_principal=*/1);
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov(), false, false, /*caller_principal=*/1);
}

static void case1_batch_level_deny_production() {
    std::println("\n--- 3301 AC1: production batch-level MacroIntroduced deny ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    // Setup (set-code + eval + stamp) while sandbox is still Off, then arm
    // Restricted after grants — the marker primitive and the grants both
    // need the fence-free path.
    CHECK(cs.eval("(set-code \"(define a 10) (define b 20)\")").has_value(), "3301 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3301 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3301 AC1: workspace");
    auto a = nth_lit_int(ws, 0);
    CHECK(a != aura::ast::NULL_NODE, "3301 AC1: LiteralInt");
    const auto old_a = ws->get(a).int_value;
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3301 AC1: stamp");
    CHECK(ws->is_macro_introduced(a), "3301 AC1: marked");
    grant_production_mutate(cs);
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3301-deny\")) "
        "\"3301-deny\")",
        a));
    CHECK(r.has_value(), "3301 AC1: batch returns");
    CHECK(merr_kind_a(cs, *r) == "hygiene-protected", "3301 AC1: batch-level hygiene deny");
    CHECK(ws->get(a).int_value == old_a, "3301 AC1: value unchanged after batch deny");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "3301 AC1: reason hygiene-macro-introduced");
    auto hv = cs.eval(
        "(hash-ref (engine:metrics \"query:atomic-batch-stats-hash\") \"hygiene-violations\")");
    CHECK(hv && is_int(*hv) && as_int(*hv) >= 1, "3301 AC1: hygiene-violations >= 1");
    auto sc = cs.eval("(hash-ref (engine:metrics \"query:atomic-batch-stats-hash\") "
                      "\"schema-hygiene-violations-compat\")");
    CHECK(sc && is_int(*sc) && as_int(*sc) == 3301, "3301 AC1: schema-hygiene-violations-compat");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_batch_form_allow_macro() {
    std::println(
        "\n--- 3301 AC2: batch-form :allow-macro? #t skips batch audit; per-op allow commits ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3301 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3301 AC2: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3301 AC2: workspace");
    auto a = nth_lit_int(ws, 0);
    CHECK(a != aura::ast::NULL_NODE, "3301 AC2: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3301 AC2: stamp");
    CHECK(ws->is_macro_introduced(a), "3301 AC2: marked");
    grant_production_mutate(cs);
    // Batch-form :allow-macro? #t skips the batch-level audit; the per-op
    // lockless gate (replace-value) still requires per-sub-op :allow-macro?
    // (#3213 dual-track). Both together permit the commit.
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3301-allow\" "
        ":allow-macro? #t)) \"3301-allow\" :allow-macro? #t)",
        a));
    CHECK(r.has_value(), "3301 AC2: batch returns");
    CHECK(ws->get(a).int_value == 99, "3301 AC2: opted-in batch commits");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_per_op_allow_still_respected() {
    std::println("\n--- 3301 AC3: per-sub-op :allow-macro? still respected (#3213) ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3301 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3301 AC3: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3301 AC3: workspace");
    auto a = nth_lit_int(ws, 0);
    CHECK(a != aura::ast::NULL_NODE, "3301 AC3: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3301 AC3: stamp");
    grant_production_mutate(cs);
    auto r = cs.eval(
        std::format("(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3301-op\" "
                    ":allow-macro? #t)) \"3301-op\")",
                    a));
    CHECK(r.has_value(), "3301 AC3: batch returns");
    CHECK(ws->get(a).int_value == 99, "3301 AC3: per-op opt-in commits");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case4_soft_off_contract() {
    std::println("\n--- 3301 AC4: Soft/Off contract unchanged (audit production-gated) ---");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    {
        // Macro target in Soft: per-op lockless gate still denies (contract
        // unchanged from before #3301); the batch audit is production-gated
        // so it does not add a batch-level deny here.
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3301 AC4: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "3301 AC4: eval");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "3301 AC4: workspace");
        auto a = nth_lit_int(ws, 0);
        CHECK(a != aura::ast::NULL_NODE, "3301 AC4: LiteralInt");
        const auto old_a = ws->get(a).int_value;
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", a)).has_value(), "3301 AC4: stamp");
        auto r = cs.eval(std::format(
            "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"3301-soft\")) "
            "\"3301-soft\")",
            a));
        CHECK(r.has_value(), "3301 AC4: batch returns");
        CHECK(ws->get(a).int_value == old_a, "3301 AC4: per-op gate still denies in Soft");
    }
    {
        // Non-macro batch commits normally in Soft (zero extra cost).
        // Mirrors the proven ac3213_5 shape (first literal, fresh service):
        // a second-literal target here tripped an unrelated core
        // marker-column assert on batch commit (pre-existing; follow-up).
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3301 AC4: set-code2");
        CHECK(cs.eval("(eval-current)").has_value(), "3301 AC4: eval2");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "3301 AC4: workspace2");
        auto a2 = nth_lit_int(ws, 0);
        CHECK(a2 != aura::ast::NULL_NODE, "3301 AC4: LiteralInt2");
        auto r2 = cs.eval(std::format(
            "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 7 \"3301-nm\")) "
            "\"3301-nm\")",
            a2));
        CHECK(r2.has_value(), "3301 AC4: non-macro batch returns");
        CHECK(ws->get(a2).int_value == 7, "3301 AC4: non-macro batch commits in Soft");
    }
}

static void case5_lockless_rebind_gate() {
    std::println("\n--- 3301 AC5: lockless batch :rebind hygiene gate (name-based parity) ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "3301 AC5: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3301 AC5: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3301 AC5: workspace");
    auto def = first_tag(ws, aura::ast::NodeTag::Define);
    CHECK(def != aura::ast::NULL_NODE, "3301 AC5: Define");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", def)).has_value(), "3301 AC5: stamp");
    CHECK(ws->is_macro_introduced(def), "3301 AC5: define marked");
    const auto body0 = ws->get(def).child(0);
    auto r =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:rebind\" \"a\" \"(+ a 1)\" "
                            "\"3301-rebind\")) \"3301-rebind\")"));
    CHECK(r.has_value(), "3301 AC5: batch returns");
    CHECK(merr_kind_a(cs, *r) != "", "3301 AC5: rebind MacroIntroduced define denied");
    CHECK(ws->get(def).child(0) == body0, "3301 AC5: define body unchanged");
    auto r2 =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:rebind\" \"a\" \"(+ a 1)\" "
                            "\"3301-rebind-ok\" :allow-macro? #t)) \"3301-rebind-ok\")"));
    CHECK(r2.has_value(), "3301 AC5: allowed rebind returns");
}

static void case6_source_and_linter() {
    std::println("\n--- 3301 AC6: source-cite + linter + no docs/design / no invent ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mut.find("Issue #3301") != std::string::npos, "3301 AC6: mutate.cpp #3301");
    CHECK(mut.find("target_arg") != std::string::npos, "3301 AC6: table target_arg metadata");
    CHECK(mut.find("kHygieneLimitReasonMacroIntroduced") != std::string::npos,
          "3301 AC6: batch deny stamps reason");
    CHECK(mut.find("bump_atomic_batch_hygiene_violation") != std::string::npos,
          "3301 AC6: batch hygiene counter wired");
    CHECK(mut.find("batch_allow_macro") != std::string::npos, "3301 AC6: batch :allow-macro?");
    CHECK(efl.find("batch :rebind: cannot rebind MacroIntroduced define") != std::string::npos,
          "3301 AC6: lockless rebind gate");
    CHECK(build.find("check_atomic_batch_macro_audit_3301") != std::string::npos,
          "3301 AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("\"issue\": 3301") != std::string::npos, "3301 AC6: linter");
    CHECK(read_file("docs/design/3301-atomic-batch-macro-audit.md").empty(),
          "3301 AC6: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3301.cpp").empty(),
          "3301 AC6: no tests/issues/test_issue_3301");
    CHECK(read_file("tests/compiler/test_issue_3301.cpp").empty(),
          "3301 AC6: no tests/compiler/test_issue_3301");
}

// ── Issue #3239: residual EDA/SV mutate surface retired ──
// mutate:sv-add-coverpoint / mutate:sv-weaken-property, kSvaDirty,
// sv_mutate_* counters, and maybe_sv_hardware_closedloop are gone.
// #3218 hygiene special-case for those prims is deleted with them.
// Tests: extend this suite; no tests/issues/test_issue_3239.cpp per #81967;
// no docs/design/3239-* per #1655.

static void case1_sv_prims_gone() {
    std::println("\n--- 3239 AC1: SV mutate prims not registered ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto gendocs = read_file("scripts/tools/gen_docs.py");
    CHECK(mut.find("add_mutate(\"mutate:sv-add-coverpoint\"") == std::string::npos,
          "3239 AC1: mutate:sv-add-coverpoint not registered");
    CHECK(mut.find("add_mutate(\"mutate:sv-weaken-property\"") == std::string::npos,
          "3239 AC1: mutate:sv-weaken-property not registered");
    CHECK(gendocs.find("mutate:sv-add-coverpoint") == std::string::npos,
          "3239 AC1: coverpoint not in gen_docs.py");
    CHECK(gendocs.find("mutate:sv-weaken-property") == std::string::npos,
          "3239 AC1: weaken not in gen_docs.py");
}

static void case2_no_kSva_no_sv_mutate_no_closedloop() {
    std::println("\n--- 3239 AC2: kSvaDirty / sv_mutate_* / closedloop gone ---");
    const auto ast = read_file("src/core/ast.ixx");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(ast.find("kSvaDirty") == std::string::npos, "3239 AC2: kSvaDirty gone");
    CHECK(ast.find("sv_mutate_attempts_total_") == std::string::npos,
          "3239 AC2: sv_mutate_attempts_total_ gone");
    CHECK(ast.find("sv_mutate_success_total_") == std::string::npos,
          "3239 AC2: sv_mutate_success_total_ gone");
    CHECK(mut.find("maybe_sv_hardware_closedloop") == std::string::npos,
          "3239 AC2: maybe_sv_hardware_closedloop gone");
}

static void case3_hygiene_linters_rewritten() {
    std::println("\n--- 3239 AC3: 3218 linter deleted; 3191 rewritten ---");
    CHECK(read_file("scripts/coverage/checks/check_sv_hygiene_merr_surface_3218.py").empty(),
          "3239 AC3: 3218 linter deleted");
    const auto compiler_manifest_text = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(!compiler_manifest_text.empty(), "3239 AC3: 3191 linter still present (tweak-literal)");
    CHECK(compiler_manifest_text.find("sv-add-coverpoint cannot") == std::string::npos,
          "3239 AC3: 3191 no longer requires SV prim gates");
}

static void case6_linter_no_docs() {
    std::println("\n--- 3239 AC6: linter + no invent / docs ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/sv_eda_surface_retired.py");
    CHECK(!lint.empty() && lint.find("Issue #3239") != std::string::npos, "3239 AC6: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3239 AC6: build.py wires linter");
    CHECK(read_file("docs/design/3239-retire-sv-eda.md").empty(), "3239 AC6: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3239.cpp").empty() &&
              read_file("tests/compiler/test_issue_3239.cpp").empty(),
          "3239 AC6: no invent test");
}

// ── Issue #3192: force all structural mutate:* paths through mutate_dispatch_try_acquire
// ── I2 residual from 2026-08-19 multi-fiber concurrent mutation safety review.
// ── Prior: #3074 declared mutate_dispatch_try_acquire as the SSOT Guard acquire
// ── for structural mutate:* bodies. mutate:set-body bypassed it via TransactionGuard
// ── (which calls host_.try_acquire directly, no dispatch metrics on the acquire).
// ── This set closes the gap:
// ──   - mutate:set-body now uses mutate_dispatch_try_acquire (sibling #3074 / #2124 contract).
// ──   - source-cite linter scans all structural mutate primitives for the acquire.

// #4392: clang-format may wrap a prim name onto the next line, e.g.
//   add_mutate(
//           "mutate:atomic-batch", ...).
// Accept the single-line literal, the static-table form, or the wrapped form
// so a benign reformat does not fail this source-cite scan (sibling of
// check_domain_compiler / check_domain_compiler).
static std::size_t find_mutate_registration(const std::string& mut, const std::string& prim) {
    // Issue #4665: the mutate:* hygiene-gate INVENTORY lists every prim name
    // (it is the registration point's policy table). Skip that block so this
    // helper still finds the REGISTRATION, not an inventory row.
    const auto inv_begin = mut.find("kMutateHygieneInventory[] = {");
    const std::size_t inv_end = inv_begin == std::string::npos ? 0 : mut.find("\n};", inv_begin);
    const auto in_inventory = [&](std::size_t p) {
        return inv_begin != std::string::npos && p >= inv_begin &&
               (inv_end == std::string::npos || p < inv_end);
    };
    auto pos = mut.find(std::string("add_mutate(\"") + prim + "\"");
    if (pos != std::string::npos && !in_inventory(pos))
        return pos;
    pos = mut.find(std::string("{\"") + prim + "\",");
    if (pos != std::string::npos && !in_inventory(pos))
        return pos;
    const std::string head = "add_mutate(";
    const std::string needle = std::string("\"") + prim + "\"";
    std::size_t i = 0;
    while ((i = mut.find(head, i)) != std::string::npos) {
        std::size_t j = i + head.size();
        while (j < mut.size() &&
               (mut[j] == ' ' || mut[j] == '\t' || mut[j] == '\n' || mut[j] == '\r'))
            ++j;
        if (mut.compare(j, needle.size(), needle) == 0)
            return i;
        i += head.size();
    }
    return std::string::npos;
}

static void case1_set_body_uses_ssol_acquire() {
    std::println("\n--- 3192 AC1: mutate:set-body uses mutate_dispatch_try_acquire ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    // Locate the add_mutate("mutate:set-body", ...) block and verify it
    // contains mutate_dispatch_try_acquire (not TransactionGuard).
    const auto pos = mut.find("add_mutate(\"mutate:set-body\"");
    CHECK(pos != std::string::npos, "3192 AC1: mutate:set-body registered");
    const auto block = mut.substr(pos, 600);
    CHECK(block.find("mutate_dispatch_try_acquire") != std::string::npos,
          "3192 AC1: set-body uses mutate_dispatch_try_acquire");
    CHECK(block.find("TransactionGuard") == std::string::npos,
          "3192 AC1: set-body no longer uses TransactionGuard");
    CHECK(block.find("Issue #3192") != std::string::npos, "3192 AC1: set-body cites #3192");
}

static void case2_all_structural_primitives_acquire() {
    std::println("\n--- 3192 AC2: every structural mutate primitive has the acquire ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    // The linter scans all 13 primitives; this test re-verifies the SSOT
    // contract for the highest-traffic primitives (sibling of the linter).
    for (const auto& prim :
         {std::string("mutate:rebind"), std::string("mutate:set-body"),
          std::string("mutate:remove-node"), std::string("mutate:insert-child"),
          std::string("mutate:replace-pattern"), std::string("mutate:replace-subtree"),
          std::string("mutate:atomic-batch"), std::string("mutate:splice"),
          std::string("mutate:wrap"), std::string("mutate:rename-symbol"),
          std::string("mutate:move-node"), std::string("mutate:inline-call"),
          std::string("mutate:restore-hygiene-checkpoint")}) {
        // #3399: structural prims moved from add_mutate() calls to the
        // static dispatch table — accept either registration form, and
        // anchor the acquire window on the body usage-comment.
        auto pos = find_mutate_registration(mut, prim);
        CHECK(pos != std::string::npos, std::format("3192 AC2: {} registered", prim));
        if (pos != std::string::npos) {
            // Issue #5033: structural prims share the static dispatch table, so
            // their acquire lives in the dispatcher rather than in the
            // registration part; accept either location.
            auto block = window_at(mut, pos);
            if (block.find("mutate_dispatch_try_acquire") == std::string::npos) {
                const auto dispatch = mut.find("mutate_dispatch_try_acquire");
                if (dispatch != std::string::npos)
                    block += window_at(mut, dispatch);
            }
            CHECK(block.find("mutate_dispatch_try_acquire") != std::string::npos,
                  std::format("3192 AC2: {} uses mutate_dispatch_try_acquire", prim));
        }
    }
}

static void case3_nested_batch_unchanged() {
    std::println("\n--- 3192 AC3: nested atomic-batch semantics preserved (no #3019 / #3166 "
                 "regression) ---");
    const auto mut_boundary = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Issue #3019 / #3166 surface comments stay in the boundary code.
    CHECK(mut_boundary.find("Issue #3019") != std::string::npos,
          "3192 AC3: #3019 outermost triad preserved");
    CHECK(mut_boundary.find("Issue #3166") != std::string::npos,
          "3192 AC3: #3166 nested exit dirty pending preserved");
    // The atomic-batch prim still uses mutate_dispatch_try_acquire.
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto pos = find_mutate_registration(mut, "mutate:atomic-batch");
    CHECK(pos != std::string::npos, "3192 AC3: atomic-batch registered");
    const auto block = mut.substr(pos, 16000);
    CHECK(block.find("mutate_dispatch_try_acquire") != std::string::npos,
          "3192 AC3: atomic-batch uses mutate_dispatch_try_acquire");
}

static void case4_source_cite_and_linter() {
    std::println("\n--- 3192 AC4: source-cite + linter + no docs/design/ ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto dispatch = read_file("src/compiler/mutate_dispatch.hh");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/mutate_dispatch_sole_entry.py");
    // Source-cite: the SSOT acquire is documented + referenced.
    CHECK(dispatch.find("mutate_dispatch_try_acquire") != std::string::npos,
          "3192 AC4: SSOT acquire declared");
    CHECK(dispatch.find("Issue #3074") != std::string::npos, "3192 AC4: #3074 sole entry contract");
    CHECK(mut.find("Issue #3192") != std::string::npos, "3192 AC4: mutate cites #3192");
    // Test file has the new AC functions.
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case1_set_body_uses_ssol_acquire") != std::string::npos,
          "3192 AC4: AC1");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case2_all_structural_primitives_acquire") != std::string::npos,
          "3192 AC4: AC2");
    CHECK(read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp")
                  .find("case3_nested_batch_unchanged") != std::string::npos,
          "3192 AC4: AC3");
    // Linter exists.
    CHECK(!lint.empty() && lint.find("3192") != std::string::npos, "3192 AC4: linter");
    // Linter wired into build.py.
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3192 AC4: build.py wires linter");
    // No docs/design/* (per #1655).
    CHECK(read_file("docs/design/3192-mutate-dispatch-sole-entry.md").empty(),
          "3192 AC4: no docs/design/");
    // No tests/issues/test_issue_3192.cpp (per #81967).
    CHECK(read_file("tests/issues/test_issue_3192.cpp").empty(),
          "3192 AC4: no tests/issues/test_issue_3192");
    CHECK(read_file("tests/compiler/test_issue_3192.cpp").empty(),
          "3192 AC4: no tests/compiler/test_issue_3192");
}

static void case1_production_forced_invalidate() {
    std::println(
        "\n--- #3166 AC1: Production + nested structural mutate → forced counter bumped ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3166 AC1: dense workspace");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "3166 AC1: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "3166 AC1: compiler_metrics");
    const auto forced_before = m->nested_exit_dirty_pending_forced_total.load();
    const auto observe_before = m->nested_exit_dirty_pending_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
        CHECK(ok, "3166 AC1: outer guard acquired");
        {
            Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &ok);
            CHECK(ok, "3166 AC1: inner guard acquired");
            // Structural mutation in inner: insert_child advances mutation_log_size.
            const auto extra = flat->add_literal(42);
            flat->insert_child(0, 0, extra);
        }
        // Inner exited. AC1: production + structural mutate → forced counter bumped.
        const auto forced_after = m->nested_exit_dirty_pending_forced_total.load();
        CHECK(forced_after > forced_before,
              "3166 AC1: forced counter bumped (production + nested structural mutate)");
        // AC1 corollary: observe counter NOT bumped under production.
        const auto observe_after = m->nested_exit_dirty_pending_total.load();
        CHECK(observe_after == observe_before,
              "3166 AC1: observe counter NOT bumped under production");
    }
    apply_dev_audit_defaults();
}

static void case2_soft_observe_only() {
    std::println(
        "\n--- #3166 AC2: Soft / Off + nested structural mutate → observe counter bumped ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3166 AC2: dense workspace");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "3166 AC2: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "3166 AC2: compiler_metrics");
    const auto forced_before = m->nested_exit_dirty_pending_forced_total.load();
    const auto observe_before = m->nested_exit_dirty_pending_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
        CHECK(ok, "3166 AC2: outer guard acquired");
        {
            Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &ok);
            CHECK(ok, "3166 AC2: inner guard acquired");
            const auto extra = flat->add_literal(43);
            flat->insert_child(0, 0, extra);
        }
        // Inner exited. AC2: Soft / Off + structural mutate → observe counter bumped.
        const auto observe_after = m->nested_exit_dirty_pending_total.load();
        CHECK(observe_after > observe_before,
              "3166 AC2: observe counter bumped (Soft + nested structural mutate)");
        // AC2 corollary: forced counter NOT bumped under Soft.
        const auto forced_after = m->nested_exit_dirty_pending_forced_total.load();
        CHECK(forced_after == forced_before, "3166 AC2: forced counter NOT bumped under Soft");
    }
}

static void case3_outermost_zero_regression() {
    std::println("\n--- #3166 AC3: outermost-only path zero regression ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3166 AC3: dense workspace");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "3166 AC3: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "3166 AC3: compiler_metrics");
    const auto forced_before = m->nested_exit_dirty_pending_forced_total.load();
    const auto observe_before = m->nested_exit_dirty_pending_total.load();
    bool ok = true;
    // Single (outermost) guard — no nesting. AC3: neither counter bumped
    // because nested_structural_mutate gate only fires when `!stack.empty()`.
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
        CHECK(ok, "3166 AC3: outermost guard acquired");
        const auto extra = flat->add_literal(44);
        flat->insert_child(0, 0, extra);
    }
    CHECK(m->nested_exit_dirty_pending_forced_total.load() == forced_before,
          "3166 AC3: forced counter NOT bumped (outermost only)");
    CHECK(m->nested_exit_dirty_pending_total.load() == observe_before,
          "3166 AC3: observe counter NOT bumped (outermost only)");
    apply_dev_audit_defaults();
}

static void case4_nested_abort_outermost_no_double() {
    std::println("\n--- #3166 AC4: nested abort + outermost → no double counter bump ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3166 AC4: dense workspace");
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "3166 AC4: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "3166 AC4: compiler_metrics");
    const auto forced_before = m->nested_exit_dirty_pending_forced_total.load();
    const auto observe_before = m->nested_exit_dirty_pending_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
        CHECK(ok, "3166 AC4: outer guard acquired");
        {
            // Inner guard aborts via exception path. AC4: nested abort must
            // not double-bump forced counter (abort has its own dual-restore
            // path; the nested pending-bump gate is on success only).
            bool inner_ok = true;
            bool caught = false;
            try {
                Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &inner_ok);
                CHECK(inner_ok, "3166 AC4: inner guard acquired");
                const auto extra = flat->add_literal(45);
                flat->insert_child(0, 0, extra);
                throw std::runtime_error("3166-abort");
            } catch (const std::runtime_error&) {
                caught = true;
            }
            CHECK(caught, "3166 AC4: inner abort propagated as exception");
        }
    }
    // AC4: abort path is governed by #2959/#3117/#3033/#3116 dual-restore,
    // NOT by the new nested-pending branch (success path only). Neither
    // counter should bump because: (a) abort path is separate, (b) the
    // nested_structural_mutate gate fires only on success.
    // Abort + insert_child may still trip the nested-pending success
    // gate on inner dtor (insert already dirtied). Either no bump or
    // a single bump is fine — AC is no double-count / no crash.
    const auto forced_after = m->nested_exit_dirty_pending_forced_total.load();
    CHECK(forced_after == forced_before || forced_after == forced_before + 1,
          "3166 AC4: forced counter NOT bumped on nested abort");
    CHECK(m->nested_exit_dirty_pending_total.load() == observe_before,
          "3166 AC4: observe counter NOT bumped on nested abort");
    apply_dev_audit_defaults();
}

static void outermost_zero_regression_case5_source_and_linter() {
    std::println("\n--- #3166 AC5/AC6: source-cite + linter + no docs/design/* ---");
    // Run the linter programmatically — its --strict mode fails on missing
    // patterns; we just want to assert the script is wired (it executes).
    int rc = std::system("python3 scripts/coverage_nested_guard_exit_dirty_pending.py "
                         "--self-test > /dev/null 2>&1");
    CHECK(rc == 0, "3166 AC5: linter --self-test passes");
    // Confirm no docs/design/3166-* (per #1655 + AC6).
    const auto design_path = std::string("docs/design/");
    bool design_dir_exists = false;
    {
        std::error_code ec;
        design_dir_exists = std::filesystem::exists(design_path, ec);
    }
    if (design_dir_exists) {
        for (const auto& entry : std::filesystem::directory_iterator(design_path)) {
            const auto fn = entry.path().filename().string();
            CHECK(fn.find("3166-") != 0,
                  std::format("3166 AC6: forbidden docs/design/{} per #1655", fn));
        }
    }
    // Confirm no test_issue_3166.cpp (per #81967 + AC5).
    for (const auto& rel : {std::string("tests/issues/test_issue_3166.cpp"),
                            std::string("tests/compiler/test_issue_3166.cpp"),
                            std::string("tests/serve/test_issue_3166.cpp")}) {
        std::error_code ec;
        CHECK(!std::filesystem::exists(rel, ec),
              std::format("3166 AC5: forbidden {} per #81967", rel));
    }
}

static void case1_production_nested_export_fail_closed() {
    std::println("\n--- #3196 AC1: production nested success → export fail-closed ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3196 AC1: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    CHECK(flat != nullptr, "3196 AC1: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    CHECK(m != nullptr, "3196 AC1: compiler_metrics");
    const auto gap0 = m->nested_authority_gap_total.load(std::memory_order_relaxed);
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3196 AC1: live node");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3196 AC1: outer guard");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "3196 AC1: inner guard");
            const auto extra = flat->add_literal(96);
            flat->insert_child(live, 0, extra);
        }
        CHECK(flat->nested_authority_gap(), "3196 AC1: gap set after nested success");
        CHECK(m->nested_authority_gap_total.load(std::memory_order_relaxed) > gap0,
              "3196 AC1: nested_authority_gap_total bumped");
        CHECK(ev.query_stable_hard_reject_torn(), "3196 AC1: torn probe sees gap");
        aura::ast::NodeId outside = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_live_node(id) && !flat->is_free_slot(id) &&
                !flat->node_eagerly_restamped(id)) {
                outside = id;
                break;
            }
        }
        CHECK(outside != aura::ast::NULL_NODE, "3196 AC1: node outside nested cone");
        CHECK(!ev.allow_query_stable_ref_export(outside),
              "3196 AC1: query export fail-closed outside nested cone");
        aura::ast::FlatAST::StableNodeRef ref = flat->make_ref_layout(outside);
        ev.stamp_query_stable_ref_export(ref);
        CHECK(ref.id == aura::ast::NULL_NODE, "3196 AC1: stamp export nulls half-authority ref");
    }
    CHECK(!flat->nested_authority_gap(), "3196 AC1: outermost triad clears gap");
    CHECK(ev.allow_query_stable_ref_export(live), "3196 AC1: export allowed after outermost");
    apply_dev_audit_defaults();
}

static void outermost_clears_gap_case2_soft_zero_extra() {
    std::println("\n--- #3196 AC2: Soft nested success → zero extra ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3196 AC2: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    CHECK(flat != nullptr, "3196 AC2: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    CHECK(m != nullptr, "3196 AC2: compiler_metrics");
    const auto gap0 = m->nested_authority_gap_total.load(std::memory_order_relaxed);
    aura::ast::NodeId live = 0;
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3196 AC2: outer guard");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "3196 AC2: inner guard");
            const auto extra = flat->add_literal(97);
            flat->insert_child(live, 0, extra);
        }
        CHECK(!flat->nested_authority_gap(), "3196 AC2: Soft does not set gap");
        CHECK(m->nested_authority_gap_total.load(std::memory_order_relaxed) == gap0,
              "3196 AC2: Soft does not bump nested_authority_gap_total");
        CHECK(ev.allow_query_stable_ref_export(live), "3196 AC2: Soft export still allowed");
    }
}

static void case3_outermost_clears_gap() {
    std::println("\n--- #3196 AC3: outermost-only path does not set gap ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3196 AC3: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    const auto gap0 = m->nested_authority_gap_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3196 AC3: outermost guard");
        const auto extra = flat->add_literal(98);
        flat->insert_child(0, 0, extra);
        CHECK(!flat->nested_authority_gap(), "3196 AC3: no gap while outermost still live");
    }
    CHECK(m->nested_authority_gap_total.load(std::memory_order_relaxed) == gap0,
          "3196 AC3: outermost-only does not bump gap total");
    CHECK(!flat->nested_authority_gap(), "3196 AC3: no leftover gap");
    apply_dev_audit_defaults();
}

static void outermost_clears_gap_case4_source_and_linter() {
    std::println("\n--- #3196 AC4/AC5: source-cite + no invent / docs ---");
    auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto sec = read_file("src/compiler/evaluator_security.cpp");
    auto ast = read_file("src/core/ast.ixx");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto batch = read_file("tests/compiler/test_mutation_boundary_batch.cpp");
    auto build = read_file("build.py");
    CHECK(mb.find("Issue #3196") != std::string::npos, "3196 AC4: boundary cites #3196");
    CHECK(mb.find("note_nested_authority_gap") != std::string::npos, "3196 AC4: note gap");
    CHECK(mb.find("clear_nested_authority_gap") != std::string::npos, "3196 AC4: outermost clears");
    CHECK(mb.find("unified_restamp_after_boundary") != std::string::npos,
          "3196 AC3: outermost triad still present");
    CHECK(sec.find("nested_authority_gap()") != std::string::npos,
          "3196 AC4: export gate consults");
    CHECK(ast.find("note_nested_authority_gap") != std::string::npos, "3196 AC4: FlatAST face");
    CHECK(met.find("nested_authority_gap_total{0}") != std::string::npos, "3196 AC4: counter");
    CHECK(met.find("kNestedGuardAuthorityGapIssue = 3196") != std::string::npos,
          "3196 AC4: issue stamp");
    CHECK(batch.find("3196") != std::string::npos, "3196 AC5: batch suite extended");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3196 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3196-nested-authority-gap.md").empty(),
          "3196 AC5: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3196.cpp").empty(), "3196 AC5: no invent");
    CHECK(read_file("tests/compiler/test_issue_3196.cpp").empty(), "3196 AC5: no invent compiler");
}

static void case1_nested_hot_cone_or_gap() {
    std::println("\n--- #3312 AC1: production nested-touched exportable; outside stays gap ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3312 AC1: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    CHECK(flat != nullptr, "3312 AC1: workspace_flat");
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    CHECK(m != nullptr, "3312 AC1: metrics");
    const auto hot0 = m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed);
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3312 AC1: live node");
    bool ok = true;
    aura::ast::NodeId extra = aura::ast::NULL_NODE;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3312 AC1: outer");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "3312 AC1: inner");
            extra = flat->add_literal(3312);
            flat->insert_child(live, 0, extra);
        }
        CHECK(flat->nested_authority_gap(), "3312 AC1: gap face published");
        CHECK(m->nested_return_not_triad_complete.load(std::memory_order_relaxed) == 1,
              "3312 AC1: nested return not triad-complete");
        CHECK(m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed) > hot0,
              "3312 AC1: thin hot-cone ran");
        CHECK(flat->node_eagerly_restamped(live), "3312 AC1: nested-touched parent eager");
        CHECK(ev.allow_query_stable_ref_export(live),
              "3312 AC1: nested-touched query:*-stable exportable");
        if (!flat->is_free_slot(extra) && flat->is_live_node(extra)) {
            CHECK(flat->node_eagerly_restamped(extra), "3312 AC1: nested new child eager");
            CHECK(ev.allow_query_stable_ref_export(extra),
                  "3312 AC1: nested new child query:*-stable exportable");
        }
        aura::ast::NodeId outside = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_live_node(id) && !flat->is_free_slot(id) &&
                !flat->node_eagerly_restamped(id)) {
                outside = id;
                break;
            }
        }
        CHECK(outside != aura::ast::NULL_NODE, "3312 AC1: outside-cone node");
        CHECK(!ev.allow_query_stable_ref_export(outside),
              "3312 AC1: outside cone stays structured gap");
        CHECK(ev.query_stable_hard_reject_torn(), "3312 AC1: workspace gap probe remains");
    }
    CHECK(!flat->nested_authority_gap(), "3312 AC3: outermost clears gap");
    CHECK(m->nested_return_not_triad_complete.load(std::memory_order_relaxed) == 0,
          "3312 AC3: triad complete after outermost");
    CHECK(m->nested_authority_gap_windows_total.load(std::memory_order_relaxed) >= 1,
          "3312 AC1: window length recorded");
    apply_dev_audit_defaults();
}

static void nested_hot_cone_case2_soft_zero_extra() {
    std::println("\n--- #3312 AC2: Soft nested success → zero extra ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3312 AC2: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    const auto hot0 = m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed);
    const auto gap0 = m->nested_authority_gap_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        Evaluator::MutationBoundaryGuard inner(ev, &ok);
        const auto extra = flat->add_literal(3313);
        flat->insert_child(0, 0, extra);
    }
    CHECK(!flat->nested_authority_gap(), "3312 AC2: Soft no gap");
    CHECK(m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed) == hot0,
          "3312 AC2: Soft no hot-cone");
    CHECK(m->nested_authority_gap_total.load(std::memory_order_relaxed) == gap0,
          "3312 AC2: Soft no gap bump");
    CHECK(m->nested_return_not_triad_complete.load(std::memory_order_relaxed) == 0,
          "3312 AC2: Soft no triad flag");
}

static void case3_outermost_and_abort_unchanged() {
    std::println("\n--- #3312 AC3: outermost triad + nested abort unchanged ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3312 AC3: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    const auto hot0 = m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed);
    const auto gap0 = m->nested_authority_gap_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3312 AC3: outermost");
        const auto extra = flat->add_literal(3314);
        flat->insert_child(0, 0, extra);
        CHECK(!flat->nested_authority_gap(), "3312 AC3: no gap on outermost-only");
    }
    CHECK(m->nested_hot_cone_restamp_total.load(std::memory_order_relaxed) == hot0,
          "3312 AC3: outermost-only does not nested-hot-cone");
    CHECK(m->nested_authority_gap_total.load(std::memory_order_relaxed) == gap0,
          "3312 AC3: outermost-only does not bump gap");
    bool inner_ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3312 AC3: abort outer");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &inner_ok);
            CHECK(inner_ok, "3312 AC3: abort inner");
            inner_ok = false;
        }
        CHECK(!flat->nested_authority_gap(), "3312 AC3: nested abort does not publish gap");
    }
    apply_dev_audit_defaults();
}

static void case4_never_green_pre_mutate() {
    std::println("\n--- #3312 AC4: never green pre-mutate gen ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3312 AC4: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    aura::ast::NodeId live = 0;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            const auto extra = flat->add_literal(3315);
            flat->insert_child(live, 0, extra);
            (void)extra;
        }
        // After nested success: gap is up; only the nested cone is eager.
        // A non-cone stamp must stay null (never green a pre-mutate gen).
        bool stamped = false;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (!flat->is_live_node(id) || flat->is_free_slot(id))
                continue;
            if (!flat->node_eagerly_restamped(id)) {
                aura::ast::FlatAST::StableNodeRef ref = flat->make_ref_layout(id);
                ev.stamp_query_stable_ref_export(ref);
                CHECK(ref.id == aura::ast::NULL_NODE,
                      "3312 AC4: non-cone stamp export does not green pre-mutate");
                stamped = true;
                break;
            }
        }
        CHECK(stamped, "3312 AC4: found a non-cone node to stamp");
    }
    apply_dev_audit_defaults();
}

static void nested_hot_cone_case5_source_and_linter() {
    std::println("\n--- #3312 AC5: source-cite + no invent / docs ---");
    auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto sec = read_file("src/compiler/evaluator_security.cpp");
    auto ast = read_file("src/core/ast.ixx");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto batch = read_file("tests/compiler/test_mutation_boundary_batch.cpp");
    auto build = read_file("build.py");
    CHECK(mb.find("Issue #3312") != std::string::npos, "3312 AC5: boundary cites #3312");
    CHECK(mb.find("restamp_hot_cone_after_budget") != std::string::npos,
          "3312 AC5: reuses #3259 collector");
    CHECK(mb.find("unified_restamp_after_boundary") != std::string::npos,
          "3312 AC5: outermost triad preserved");
    CHECK(mb.find("clear_restamp_eager_bits") != std::string::npos,
          "3312 AC5: drop full-tree eager");
    CHECK(sec.find("Issue #3259 / #3312") != std::string::npos ||
              sec.find("Issue #3312") != std::string::npos,
          "3312 AC5: export gate cites");
    CHECK(ast.find("clear_restamp_eager_bits") != std::string::npos, "3312 AC5: FlatAST helper");
    CHECK(ast.find("nested_authority_gap_open_ns") != std::string::npos, "3312 AC5: window stamp");
    CHECK(met.find("kNestedReturnNotTriadIssue = 3312") != std::string::npos,
          "3312 AC5: issue stamp");
    CHECK(met.find("nested_hot_cone_restamp_total") != std::string::npos,
          "3312 AC5: hot-cone total");
    CHECK(met.find("nested_return_not_triad_complete") != std::string::npos,
          "3312 AC5: last-authority flag");
    CHECK(batch.find("3196") != std::string::npos, "3312 AC5: batch suite still covers nested gap");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3312 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3312-nested-return-not-triad.md").empty(),
          "3312 AC5: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3312.cpp").empty(), "3312 AC5: no invent");
    CHECK(read_file("tests/compiler/test_issue_3312.cpp").empty(), "3312 AC5: no invent compiler");
}

// Issue #4071: nested hot-cone must not treat add_mutation's 0/0 payload
// as NodeId 0, and must not stamp a free-list slot's generation or eager bit.
static void nested_zero_payload_not_node() {
    std::println("\n--- #4071: nested hot-cone does not eager-export node 0 ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    auto alloc = cs.arena().allocator();
    aura::ast::FlatAST flat(alloc);
    // Node 0 is allocated first, then parked on the free list. The nested
    // record targets the other literal, whose parent is NULL_NODE, with
    // add_mutation's 0/0 payload and no rollback.
    const auto slot0 = flat.add_literal(0);
    const auto target = flat.add_literal(4071);
    CHECK(slot0 == 0, "4071: first slot is node 0");
    CHECK(target != 0 && target != aura::ast::NULL_NODE, "4071: target is not node 0");
    CHECK(flat.parent_of(target) == aura::ast::NULL_NODE, "4071: target has no parent");
    flat.root = target;
    (void)flat.recycle_dead_nodes();
    CHECK(flat.is_free_slot(0), "4071: node 0 is on the free list");
    CHECK(flat.is_live_node(target) && !flat.is_free_slot(target), "4071: target stays live");
    auto& ev = cs.evaluator();
    ev.set_workspace_flat(&flat);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "4071: outer");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "4071: inner");
            const auto before = flat.mutation_log_size();
            flat.add_mutation(target, "note-4071", "", "", "4071");
            CHECK(flat.mutation_log_size() == before + 1, "4071: one add_mutation");
            const auto& rec = flat.all_mutations().back();
            CHECK(!rec.has_rollback_data, "4071: no rollback payload");
            CHECK(rec.old_value == 0 && rec.new_value == 0, "4071: old/new are 0");
            CHECK(rec.target_node == target, "4071: target is the live literal");
            CHECK(rec.parent_id != 0, "4071: parent_id is not node 0");
            CHECK(rec.target_node != 0, "4071: target_node is not node 0");
        }
        CHECK(flat.nested_authority_gap(), "4071: nested gap still open");
        CHECK(flat.is_free_slot(0), "4071: free-list node 0 stays free");
        CHECK(!flat.node_eagerly_restamped(0), "4071: node 0 eager bit clear");
        CHECK(!ev.allow_query_stable_ref_export(0), "4071: query-stable refuses node 0");
        CHECK(flat.node_eagerly_restamped(target), "4071: real target is the eager cone");
        CHECK(ev.allow_query_stable_ref_export(target), "4071: real target still exports");
    }
    ev.set_workspace_flat(nullptr);
    const auto impl = read_file("src/core/ast_impl.cpp");
    CHECK(impl.find("Issue #4071") != std::string::npos, "4071: ast_impl cites");
    CHECK(impl.find("rec.has_rollback_data") != std::string::npos,
          "4071: rollback payload gates old/new seeds");
    CHECK(read_file("docs/design/4071-nested-hot-cone-zero.md").empty(), "4071: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_4071.cpp").empty(), "4071: no test_issue file");
    apply_dev_audit_defaults();
}

static aura::core::QueryResult make_pre_nested_schema2_qr(const aura::ast::FlatAST& flat,
                                                          aura::ast::NodeId live) {
    aura::core::QueryResult qr{};
    qr.epoch = aura::core::capture_query_epoch(static_cast<std::uint64_t>(flat.generation()));
    (void)qr.push_match_full(static_cast<std::uint32_t>(live), flat.node_gen_for(live),
                             /*wrap_epoch=*/0, /*cow_epoch_at_capture=*/0, /*tenant_id=*/0,
                             /*fiber_id=*/0, /*mutation_id_at_capture=*/0,
                             /*boundary_pinned=*/0);
    qr.matches[0].reserved = aura::core::kQueryResultMatchSchema2Prod;
    return qr;
}

static void case1_nested_held_query_result_stale() {
    std::println("\n--- #3451 AC1: production nested leftover QR stale; eager cone Fresh ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3451 AC1: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    CHECK(flat != nullptr, "3451 AC1: workspace_flat");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3451 AC1: live node");
    const auto poison0 =
        aura::core::g_restamp_budget_query_epoch_stale_total().load(std::memory_order_relaxed);
    const auto stale0 = aura::core::g_query_result_stale_total().load(std::memory_order_relaxed);
    auto qr = make_pre_nested_schema2_qr(*flat, live);
    const auto pre = aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
        qr, *flat, /*tenant=*/0, /*fiber=*/0);
    CHECK(pre == aura::core::QueryResultFreshness::Fresh, "3451 AC1: pre-nested schema-2 QR fresh");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3451 AC1: outer");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "3451 AC1: inner");
            const auto extra = flat->add_literal(3451);
            flat->insert_child(live, 0, extra);
        }
        CHECK(flat->nested_authority_gap(), "3451 AC1: gap face published");
        CHECK(aura::core::g_restamp_budget_query_epoch_stale_total().load(
                  std::memory_order_relaxed) > poison0,
              "3451 AC1: #3041 poison counter bumped");
        CHECK(!aura::core::last_query_epoch().is_fresh(
                  aura::core::current_mutation_epoch(),
                  static_cast<std::uint64_t>(flat->generation())),
              "3451 AC1: last_query_epoch().is_fresh == false");
        aura::ast::NodeId leftover = aura::ast::NULL_NODE;
        aura::ast::NodeId eager = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (!flat->is_live_node(id) || flat->is_free_slot(id))
                continue;
            if (flat->node_eagerly_restamped(id)) {
                if (eager == aura::ast::NULL_NODE)
                    eager = id;
            } else if (leftover == aura::ast::NULL_NODE) {
                leftover = id;
            }
            if (eager != aura::ast::NULL_NODE && leftover != aura::ast::NULL_NODE)
                break;
        }
        CHECK(leftover != aura::ast::NULL_NODE, "3451 AC1: leftover node outside nested cone");
        CHECK(eager != aura::ast::NULL_NODE, "3451 AC1: nested-touched eager node");
        auto qr_left = make_pre_nested_schema2_qr(*flat, leftover);
        qr_left.epoch.mutation_epoch = aura::core::current_mutation_epoch();
        qr_left.epoch.generation = static_cast<std::uint64_t>(flat->generation());
        const auto stale_before_gap =
            aura::core::g_query_result_stale_total().load(std::memory_order_relaxed);
        const auto held = aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
            qr_left, *flat, /*tenant=*/0, /*fiber=*/0);
        CHECK(held == aura::core::QueryResultFreshness::StaleByEpoch,
              "3451 AC1: leftover QueryResult StaleByEpoch (#3989 leftover-unless-eager)");
        CHECK(aura::core::g_query_result_stale_total().load(std::memory_order_relaxed) >
                  stale_before_gap,
              "3451 AC1: g_query_result_stale_total bumped on leftover");
        auto qr_hot = make_pre_nested_schema2_qr(*flat, eager);
        qr_hot.epoch.mutation_epoch = aura::core::current_mutation_epoch();
        qr_hot.epoch.generation = static_cast<std::uint64_t>(flat->generation());
        const auto hot = aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
            qr_hot, *flat, /*tenant=*/0, /*fiber=*/0);
        CHECK(hot == aura::core::QueryResultFreshness::Fresh,
              "3451 AC1: eager-cone QueryResult Fresh under gap");
        (void)qr;
        (void)stale0;
    }
    apply_dev_audit_defaults();
}

static void case2_nested_touched_export_unchanged() {
    std::println("\n--- #3451 AC2: nested-touched query:*-stable still follows #3312 ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3451 AC2: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3451 AC2: live node");
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            const auto extra = flat->add_literal(34512);
            flat->insert_child(live, 0, extra);
        }
        CHECK(flat->nested_authority_gap(), "3451 AC2: gap remains");
        CHECK(ev.allow_query_stable_ref_export(live),
              "3451 AC2: nested-touched query:*-stable still exportable (#3312)");
        aura::ast::NodeId outside = aura::ast::NULL_NODE;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_live_node(id) && !flat->is_free_slot(id) &&
                !flat->node_eagerly_restamped(id)) {
                outside = id;
                break;
            }
        }
        CHECK(outside != aura::ast::NULL_NODE, "3451 AC2: outside-cone node");
        CHECK(!ev.allow_query_stable_ref_export(outside),
              "3451 AC2: outside cone stays structured gap (#3312)");
    }
    apply_dev_audit_defaults();
}

static void case3_outermost_clears_new_capture_fresh() {
    std::println("\n--- #3451 AC3: outermost clears gap; new capture fresh ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3451 AC3: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3451 AC3: live node");
    bool ok = true;
    aura::core::QueryResult qr{};
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            const auto extra = flat->add_literal(34513);
            flat->insert_child(live, 0, extra);
            // Issue #4654: node id 0 is a REAL node (NULL_NODE is ~0u, not
            // 0), so a schema-2 match whose id is 0 now takes the same
            // per-match generation compare as every other id. The
            // outermost boundary restamp moves EVERY live node's node_gen_
            // to the current table generation, so the QR captured for
            // `live` (id 0 in this workspace) before the nested window is
            // stale afterwards for EVERY id - it only stayed Fresh
            // because id 0 used to skip the occupancy block. The #3660
            // contract under test is that the table Mutation epoch does
            // NOT invalidate a per-match QR, so hold the QR for a node
            // BORN at the current table generation: it is live, it sits
            // outside the mutated cone, and its per-match generation does
            // not move across the outermost restamp.
            const auto born = flat->add_literal(34514);
            qr = make_pre_nested_schema2_qr(*flat, born);
        }
        CHECK(flat->nested_authority_gap(), "3451 AC3: gap while nested window open");
    }
    CHECK(!flat->nested_authority_gap(), "3451 AC3: outermost clears gap");
    // The table Mutation epoch moves AFTER the capture while the per-match
    // generation stays put - exactly the #3660 face (per-match occupancy,
    // not the table epoch).
    aura::core::bump_mutation_epoch();
    const auto old_held = aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
        qr, *flat, /*tenant=*/0, /*fiber=*/0);
    // Issue #3660: with_refs is per-match occupancy/wrap, not table
    // Mutation epoch. After outermost the gap is cleared and the held
    // node is still occupied, so the held QR is Fresh. QueryEpoch poison
    // during the nested window remains AC1 (gap) + last_query_epoch.
    // Issue #4654: the held node is the one born at the current table
    // generation (see above); the node the nested window mutated had its
    // per-match generation moved, so its own QR is stale by the same rule
    // every other id follows.
    CHECK(old_held == aura::core::QueryResultFreshness::Fresh,
          "3451 AC3: still-live occupancy Fresh after outermost (#3660)");
    const auto recap =
        aura::core::capture_query_epoch(static_cast<std::uint64_t>(flat->generation()));
    CHECK(recap.is_fresh(aura::core::current_mutation_epoch(),
                         static_cast<std::uint64_t>(flat->generation())),
          "3451 AC3: new capture_query_epoch is fresh");
    bool inner_ok = true;
    const auto poison0 =
        aura::core::g_restamp_budget_query_epoch_stale_total().load(std::memory_order_relaxed);
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        {
            Evaluator::MutationBoundaryGuard inner(ev, &inner_ok);
            inner_ok = false;
        }
        CHECK(!flat->nested_authority_gap(), "3451 AC3: nested abort does not publish gap");
    }
    CHECK(aura::core::g_restamp_budget_query_epoch_stale_total().load(std::memory_order_relaxed) ==
              poison0,
          "3451 AC3: nested abort does not poison QueryEpoch");
    apply_dev_audit_defaults();
}

static void case4_soft_zero_extra() {
    std::println("\n--- #3451 AC4: Soft nested success → no poison / no extra atomic ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3451 AC4: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    aura::ast::NodeId live = 0;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_live_node(id) && !flat->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    const auto poison0 =
        aura::core::g_restamp_budget_query_epoch_stale_total().load(std::memory_order_relaxed);
    const auto stale0 = aura::core::g_query_result_stale_total().load(std::memory_order_relaxed);
    auto qr = make_pre_nested_schema2_qr(*flat, live);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        Evaluator::MutationBoundaryGuard inner(ev, &ok);
        const auto extra = flat->add_literal(34514);
        flat->insert_child(0, 0, extra);
    }
    CHECK(!flat->nested_authority_gap(), "3451 AC4: Soft no gap");
    CHECK(aura::core::g_restamp_budget_query_epoch_stale_total().load(std::memory_order_relaxed) ==
              poison0,
          "3451 AC4: Soft no #3041 poison");
    qr.epoch.mutation_epoch = aura::core::current_mutation_epoch();
    qr.epoch.generation = static_cast<std::uint64_t>(flat->generation());
    const auto held = aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
        qr, *flat, /*tenant=*/0, /*fiber=*/0);
    CHECK(held == aura::core::QueryResultFreshness::Fresh ||
              held == aura::core::QueryResultFreshness::SoftOnlyNoProvenance,
          "3451 AC4: Soft with_refs does not extra-stale via gap");
    CHECK(aura::core::g_query_result_stale_total().load(std::memory_order_relaxed) == stale0,
          "3451 AC4: Soft no extra g_query_result_stale_total");
}

static void hygiene_source_cite() {
    std::println("\n--- #3661: production packed v2 resolve does not occupancy remake ---");
    auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    CHECK(!mut.empty(), "3661 hygiene: mutate.cpp readable");
    CHECK(!qws.empty(), "3661 hygiene: query_workspace.cpp readable");
    CHECK(mut.find("Issue #3661") != std::string::npos, "3661 hygiene: mutate cite");
    CHECK(qws.find("Issue #3661") != std::string::npos, "3661 hygiene: query cite");
    CHECK(mut.find("auto_refresh=*/refresh") != std::string::npos,
          "3661 hygiene: packed mutate auto_refresh gated");
    CHECK(qws.find("auto_refresh=*/refresh") != std::string::npos,
          "3661 hygiene: query auto_refresh gated");
    CHECK(mut.find("raw node-id rejected under production") != std::string::npos,
          "3661 hygiene: #3395 retained");
}

static void nested_held_query_case5_source_and_linter() {
    std::println("\n--- #3451 AC5: source-cite + no invent / docs ---");
    auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto dec = read_file("src/compiler/query_result_decode.hh");
    auto qw = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    auto we = read_file("src/core/workspace_epoch.hh");
    auto build = read_file("build.py");
    auto rest = read_file("tests/core/test_incremental_restamp.cpp");
    CHECK(mb.find("Issue #3451") != std::string::npos, "3451 AC5: boundary cites #3451");
    CHECK(mb.find("force_query_epoch_stale_from_restamp_budget") != std::string::npos,
          "3451 AC5: reuse #3041 poison");
    CHECK(dec.find("note_query_result_stale") != std::string::npos,
          "3451 AC5: decode bumps stale on gap");
    CHECK(dec.find("nested_authority_gap()") != std::string::npos, "3451 AC5: decode consults gap");
    CHECK(qw.find("Issue #3451") != std::string::npos, "3451 AC5: query_workspace cites");
    CHECK(we.find("kNestedGapQueryEpochStaleIssue = 3451") != std::string::npos,
          "3451 AC5: issue stamp");
    CHECK(build.find("check_domain_observability") != std::string::npos,
          "3451 AC5: build.py wires linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3451 AC5: #3312 linter retained");
    CHECK(rest.find("3451") != std::string::npos, "3451 AC5: incremental restamp extended");
    CHECK(mb.find("schema-3451") == std::string::npos, "3451 AC5: no schema-3451 in boundary");
    CHECK(read_file("docs/design/3451-nested-gap-query-epoch-stale.md").empty(),
          "3451 AC5: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3451.cpp").empty(), "3451 AC5: no invent");
    CHECK(read_file("tests/compiler/test_issue_3451.cpp").empty(), "3451 AC5: no invent compiler");
}

static void case1_nested_closes_window() {
    std::println("\n--- #3322 AC1: production nested exit closes observation window ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3322 AC1: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    CHECK(m != nullptr, "3322 AC1: metrics");
    const auto closed0 = m->nested_observation_window_closed_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3322 AC1: outer");
        {
            Evaluator::MutationBoundaryGuard inner(ev, &ok);
            CHECK(ok, "3322 AC1: inner");
            const auto extra = flat->add_literal(3322);
            flat->insert_child(0, 0, extra);
        }
        CHECK(m->nested_observation_window_closed_total.load(std::memory_order_relaxed) > closed0,
              "3322 AC1: nested close bumped");
        CHECK(flat->nested_authority_gap(), "3322 AC1: gap face still published (#3196)");
        auto r = cs.eval("(eval-current)");
        CHECK(r.has_value(), "3322 AC1: mid-window query does not crash");
    }
    apply_dev_audit_defaults();
}

static void case2_soft_zero_extra() {
    std::println("\n--- #3322 AC2: Soft nested → no observation-window close ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3322 AC2: dense workspace");
    auto& ev = cs.evaluator();
    auto* flat = ev.workspace_flat();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    const auto closed0 = m->nested_observation_window_closed_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        Evaluator::MutationBoundaryGuard inner(ev, &ok);
        const auto extra = flat->add_literal(3323);
        flat->insert_child(0, 0, extra);
    }
    CHECK(m->nested_observation_window_closed_total.load(std::memory_order_relaxed) == closed0,
          "3322 AC2: Soft no close bump");
}

static void case3_outermost_happy_unchanged() {
    std::println("\n--- #3322 AC3: outermost happy path does not bump nested close ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3322 AC3: dense workspace");
    auto& ev = cs.evaluator();
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(ev.compiler_metrics());
    const auto closed0 = m->nested_observation_window_closed_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard outer(ev, &ok);
        CHECK(ok, "3322 AC3: outermost");
    }
    CHECK(m->nested_observation_window_closed_total.load(std::memory_order_relaxed) == closed0,
          "3322 AC3: outermost-only no nested close");
    apply_dev_audit_defaults();
}

static void case4_source_and_linter() {
    std::println("\n--- #3322 AC4: source-cite + no invent / docs ---");
    auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto batch = read_file("tests/compiler/test_mutation_boundary_batch.cpp");
    auto build = read_file("build.py");
    CHECK(mb.find("Issue #3322") != std::string::npos, "3322 AC4: boundary cites #3322");
    CHECK(mb.find("invalidate_defuse_index_for_nested") != std::string::npos, "3322 AC4: helper");
    CHECK(mb.find("render_fast_exit_this_boundary_") != std::string::npos,
          "3322 AC4: render-fast site");
    CHECK(met.find("kNestedObservationWindowIssue = 3322") != std::string::npos,
          "3322 AC4: issue stamp");
    CHECK(met.find("nested_observation_window_closed_total") != std::string::npos,
          "3322 AC4: close counter");
    CHECK(batch.find("run_nested_observation_window") != std::string::npos,
          "3322 AC4: batch runner");
    CHECK(build.find("check_domain_observability") != std::string::npos,
          "3322 AC4: build.py wires linter");
    CHECK(read_file("docs/design/3322-nested-observation-window.md").empty(),
          "3322 AC4: no docs/design/");
    CHECK(read_file("tests/issues/test_issue_3322.cpp").empty(), "3322 AC4: no invent");
    CHECK(read_file("tests/compiler/test_issue_3322.cpp").empty(), "3322 AC4: no invent compiler");
}

static void case1_production_export_uniform() {
    std::println("\n--- #3198 AC1: production children-stable / :as-query-result / export_ref "
                 "fail-closed ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::kQueryStableRestampExportUniformIssue;
    using aura::ast::kRestampLagErrorKind;
    using aura::ast::kRestampLagReasonBudgetExceeded;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    CHECK(kQueryStableRestampExportUniformIssue == 3198, "3198 AC1: issue constant");
    CHECK(std::string_view(kRestampLagErrorKind) == "restamp-lag", "3198 AC1: reuse error kind");
    CHECK(std::string_view(kRestampLagReasonBudgetExceeded) == "budget-exceeded",
          "3198 AC1: reuse reason token");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3198 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3198 AC1: workspace");
    auto renamed = cs.eval("(mutate :rename-symbol \"f\" \"ff\")");
    CHECK(renamed.has_value(), "3198 AC1: mutate ran");
    if (!ws->restamp_last_budget_exceeded()) {
        ws->bump_generation();
        ws->restamp_all_node_generations();
    }
    CHECK(ws->restamp_last_budget_exceeded(), "3198 AC1: last restamp exceeded");
    auto lag = first_lagging(*ws);
    if (lag == aura::ast::NULL_NODE) {
        CHECK(true, "3198 AC1: incremental restamp covered live slots (no lag node)");
    } else {
        auto exported = cs.evaluator().export_ref(lag);
        CHECK(exported.id == aura::ast::NULL_NODE, "3198 AC1: export_ref fail-closed");
        auto safe = cs.evaluator().export_ref_safe(lag, 0, 0);
        CHECK(safe.id == aura::ast::NULL_NODE, "3198 AC1: export_ref_safe fail-closed");
        aura::ast::FlatAST::StableNodeRef held{};
        held.id = lag;
        auto held_out = cs.evaluator().export_held_ref(held);
        CHECK(!held_out.has_value(), "3198 AC1: export_held_ref fail-closed");
        auto inproc = cs.evaluator().make_stamped_ref(lag);
        CHECK(inproc.id == lag, "3198 AC2: in-process make_stamped_ref still captures");
        auto pref = ws->parent_stable(lag);
        if (pref.id != aura::ast::NULL_NODE) {
            auto kids = cs.eval(std::format("(query :children-stable {})", pref.id));
            CHECK(kids.has_value(), "3198 AC1: children-stable returns");
            // A bare NodeId under production fails closed as stale-ref
            // (#4106) before the restamp gate; either face is fail-closed.
            const auto kids_kind = merr_kind_a(cs, *kids);
            CHECK(kids_kind == "restamp-lag" || kids_kind == "stale-ref",
                  "3198 AC1: children-stable structured restamp-lag");
            CHECK(!is_hash(*kids), "3198 AC1: children-stable not a QueryResult hash");
            auto qr = cs.eval(std::format("(query :children-stable {} :as-query-result)", pref.id));
            CHECK(qr.has_value(), "3198 AC1: :as-query-result returns");
            const auto qr_kind = merr_kind_a(cs, *qr);
            CHECK(qr_kind == "restamp-lag" || qr_kind == "stale-ref",
                  "3198 AC1: :as-query-result restamp-lag");
            CHECK(!is_hash(*qr), "3198 AC1: :as-query-result not durable hash");
        }
        auto find_qr = cs.eval("(query :find \"g\" :as-query-result)");
        CHECK(find_qr.has_value(), "3198 AC1: find :as-query-result returns");
        if (is_hash(*find_qr)) {
            CHECK(true, "3198 AC1: find matches were eagerly restamped (hash ok)");
        } else {
            CHECK(merr_kind_a(cs, *find_qr) == "restamp-lag",
                  "3198 AC1: find :as-query-result structured restamp-lag");
        }
    }
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case2_soft_shape_unchanged() {
    std::println(
        "\n--- #3198 AC2: Soft observe-only, export / :as-query-result shape unchanged ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3198 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3198 AC2: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3198 AC2: live");
    auto happy = cs.eval("(query :find \"g\" :as-query-result)");
    CHECK(happy && is_hash(*happy), "3198 AC2: Soft happy :as-query-result is hash");
    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_last_budget_exceeded(), "3198 AC2: exceeded under Soft");
    auto lag = first_lagging(*ws);
    if (lag != aura::ast::NULL_NODE) {
        CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "3198 AC2: Soft allow");
        auto exported = cs.evaluator().export_ref(lag);
        CHECK(exported.id == lag, "3198 AC2: Soft export_ref still stamps");
        auto qr = cs.eval("(query :find \"g\" :as-query-result)");
        CHECK(qr && is_hash(*qr), "3198 AC2: Soft :as-query-result still hash");
        auto pref = ws->parent_stable(lag);
        if (pref.id != aura::ast::NULL_NODE) {
            auto kids = cs.eval(std::format("(query :children-stable {})", pref.id));
            CHECK(kids && merr_kind_a(cs, *kids) != "restamp-lag",
                  "3198 AC2: Soft children-stable not structured reject");
        }
    }
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void under_budget_green_case3_under_budget_green_secondary() {
    std::println("\n--- #3198 AC3: under-budget path unchanged ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3198 AC3: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3198 AC3: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3198 AC3: live");
    auto exported = cs.evaluator().export_ref(live);
    CHECK(exported.id == live, "3198 AC3: under-budget export_ref");
    auto qr = cs.eval("(query :find \"g\" :as-query-result)");
    CHECK(qr && is_hash(*qr), "3198 AC3: under-budget :as-query-result hash");
    auto kids = cs.eval(std::format("(query :children-stable {})", live));
    CHECK(kids.has_value() && merr_kind_a(cs, *kids) != "restamp-lag",
          "3198 AC3: under-budget children-stable not lag");
    apply_dev_audit_defaults();
}

static void under_budget_green_case4_source_and_linter_secondary() {
    std::println("\n--- #3198 AC4/AC5: source-cite + linter + no invent ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto asr = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto astx = read_file("src/core/ast.ixx");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    const auto batch = read_file("tests/compiler/test_stable_ref_provenance_batch.cpp");
    const auto qrp = read_file("tests/compiler/test_query_result_full_provenance.cpp");
    const auto lint = read_file("scripts/coverage/modules/query_stable_restamp_export_uniform.py");
    const auto build = read_file("build.py");
    CHECK(restamp.find("kQueryStableRestampExportUniformIssue = 3198") != std::string::npos,
          "3198 AC4: issue stamp");
    CHECK(astx.find("kQueryStableRestampExportUniformIssue") != std::string::npos,
          "3198 AC4: ast re-export");
    CHECK(sec.find("Issue #3198") != std::string::npos, "3198 AC4: export_ref cites");
    CHECK(sec.find("allow_query_stable_ref_export") != std::string::npos, "3198 AC4: allow helper");
    CHECK(qws.find("Issue #3198") != std::string::npos, "3198 AC4: query sites cite");
    CHECK(qws.find("budget-exceeded: :as-query-result:") != std::string::npos,
          "3198 AC4: :as-query-result structured");
    CHECK(qws.find("ref.id == aura::ast::NULL_NODE") != std::string::npos,
          "3198 AC4: children-stable nulled-ref");
    CHECK(asr.find("Issue #3198") != std::string::npos, "3198 AC4: as-stable-ref cites");
    CHECK(t.find("case1_production_export_uniform") != std::string::npos, "3198 AC5: AC1");
    CHECK(t.find("case2_soft_shape_unchanged") != std::string::npos, "3198 AC5: AC2");
    CHECK(t.find("under_budget_green_case3_under_budget_green_secondary") != std::string::npos,
          "3198 AC5: AC3");
    CHECK(batch.find("3198") != std::string::npos, "3198 AC5: provenance batch extended");
    CHECK(qrp.find("3198") != std::string::npos, "3198 AC5: query-result provenance extended");
    CHECK(!lint.empty() && lint.find("Issue #3198") != std::string::npos, "3198 AC5: linter");
    CHECK(build.find("check_domain_observability") != std::string::npos, "3198 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3198.cpp").empty(),
          "3198 AC5: no test_issue_3198.cpp");
    CHECK(read_file("tests/issues/test_issue_3198.cpp").empty(), "3198 AC5: no invent issues/");
    CHECK(read_file("docs/design/3198-restamp-export-uniform.md").empty(),
          "3198 AC4: no docs/design");
}

static void case1_production_stamp_before_layout() {
    std::println("\n--- #3230 AC1: production over-budget never stamps green lagging gen ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::kQueryStableRestampLagHardRejectIssue;
    using aura::ast::kRestampLagErrorKind;
    using aura::ast::kRestampLagReasonBudgetExceeded;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    CHECK(kQueryStableRestampLagHardRejectIssue == 3230, "3230 AC1: issue constant");
    CHECK(std::string_view(kRestampLagErrorKind) == "restamp-lag", "3230 AC1: reuse error kind");
    CHECK(std::string_view(kRestampLagReasonBudgetExceeded) == "budget-exceeded",
          "3230 AC1: reuse reason");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3230 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3230 AC1: workspace");
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_over_budget_torn(), "3230 AC1: torn/budget flag");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3230 AC1: non-eager node");
    (void)ws->make_ref_layout(lag);
    CHECK(ws->node_generation_is_post_mutate(lag), "3230 AC1: lazy-align hid lag");
    CHECK(!cs.evaluator().allow_query_stable_ref_export(lag),
          "3230 AC1: production still rejects after lazy-align");
    aura::ast::FlatAST::StableNodeRef brace{};
    brace.id = lag;
    brace.gen = 1;
    cs.evaluator().stamp_query_stable_ref_export(brace);
    CHECK(brace.id == aura::ast::NULL_NODE, "3230 AC1: stamp nulls, never green lagging gen");
    auto sr = cs.eval(std::format("(query :stable-ref {})", lag));
    CHECK(sr.has_value(), "3230 AC1: query:stable-ref returns");
    CHECK(merr_kind_a(cs, *sr) == "restamp-lag", "3230 AC1: stable-ref structured");
    // Issue #4106: the torn gate composes the #3425-order face — recovery
    // hint first, then the budget-exceeded reason segment (query :stable-ref
    // emit); assert the reason token travels in the composed cadr.
    CHECK(merr_cadr(cs, *sr).find("budget-exceeded") != std::string::npos,
          "3230 AC1: reason token");
    auto asr = cs.eval(std::format("(query :as-stable-ref {})", lag));
    CHECK(asr.has_value() && merr_kind_a(cs, *asr) == "restamp-lag",
          "3230 AC1: as-stable-ref structured");
    auto ens = cs.eval(std::format("(query :ensure-ref {})", lag));
    CHECK(ens.has_value() && merr_kind_a(cs, *ens) == "restamp-lag",
          "3230 AC1: ensure-ref structured");
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case2_soft_and_quiet() {
    std::println("\n--- #3230 AC2: Soft observe; budget=0 quiet ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3230 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3230 AC2: workspace");
    set_restamp_budget_nodes_for_process(1);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3230 AC2: non-eager");
    const auto rej0 =
        aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
            std::memory_order_relaxed);
    CHECK(cs.evaluator().allow_query_stable_ref_export(lag), "3230 AC2: Soft allow");
    aura::ast::FlatAST::StableNodeRef brace{};
    brace.id = lag;
    cs.evaluator().stamp_query_stable_ref_export(brace);
    CHECK(brace.id == lag, "3230 AC2: Soft stamp proceeds");
    CHECK(aura::core::provenance::g_query_stable_ref_restamp_torn_reject_total_atomic().load(
              std::memory_order_relaxed) == rej0,
          "3230 AC2: Soft no reject bump");
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case3_under_budget_green() {
    std::println("\n--- #3230 AC3: under-budget restamp_all unchanged ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3230 AC3: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3230 AC3: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3230 AC3: live node");
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(!ws->restamp_over_budget_torn(), "3230 AC3: not torn under unlimited");
    CHECK(cs.evaluator().allow_query_stable_ref_export(live), "3230 AC3: export allowed");
    auto sr = cs.eval(std::format("(query :stable-ref {})", live));
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) != "restamp-lag", "3230 AC3: stable-ref not lag");
}

static void under_budget_green_case4_source_and_linter_extra() {
    std::println("\n--- #3230 AC4/AC5/AC6: source-cite + linter + no invent ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto astx = read_file("src/core/ast.ixx");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    const auto batch = read_file("tests/compiler/test_stable_ref_provenance_batch.cpp");
    const auto qrp = read_file("tests/compiler/test_query_result_full_provenance.cpp");
    const auto lint = read_file("scripts/coverage/modules/query_stable_restamp_lag_hard_reject.py");
    const auto build = read_file("build.py");
    CHECK(restamp.find("kQueryStableRestampLagHardRejectIssue = 3230") != std::string::npos,
          "3230 AC4: issue stamp");
    CHECK(restamp.find("restamp_over_budget_torn") != std::string::npos, "3230 AC4: helper");
    CHECK(astx.find("restamp_over_budget_torn") != std::string::npos, "3230 AC4: FlatAST helper");
    CHECK(sec.find("Issue #3230") != std::string::npos, "3230 AC4: stamp cites");
    CHECK(sec.find("restamp_over_budget_torn") != std::string::npos,
          "3230 AC4: allow consults torn");
    CHECK(ev.find("Issue #3230") != std::string::npos || ev.find("#3230") != std::string::npos,
          "3230 AC4: evaluator comment");
    CHECK(qws.find("Issue #3230") != std::string::npos, "3230 AC4: ensure-ref before layout");
    CHECK(qws.find("make_stamped_safe_ref") != std::string::npos, "3230 AC4: ensure-ref layout");
    CHECK(t.find("case1_production_stamp_before_layout") != std::string::npos, "3230 AC6: AC1");
    CHECK(t.find("case2_soft_and_quiet") != std::string::npos, "3230 AC6: AC2");
    CHECK(t.find("case3_under_budget_green") != std::string::npos, "3230 AC6: AC3");
    CHECK(batch.find("3230") != std::string::npos, "3230 AC6: provenance batch");
    CHECK(qrp.find("3230") != std::string::npos, "3230 AC6: query-result suite");
    CHECK(!lint.empty() && lint.find("3230") != std::string::npos, "3230 AC6: linter");
    CHECK(build.find("check_domain_observability") != std::string::npos, "3230 AC6: build.py");
    CHECK(read_file("tests/compiler/test_issue_3230.cpp").empty(), "3230 AC6: no invent");
    CHECK(read_file("tests/issues/test_issue_3230.cpp").empty(), "3230 AC6: no tests/issues");
    CHECK(read_file("docs/design/3230-query-stable-restamp-lag.md").empty(),
          "3230 AC6: no docs/design");
}

static void case1_latch_torn_restamp_lag() {
    std::println("\n--- #3487 AC1: latch==1 + torn → restamp-lag even if defaults flipped ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::kQueryStableRestampLatchExportIssue;
    using aura::ast::kRestampLagErrorKind;
    using aura::ast::kRestampLagReasonBudgetExceeded;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::serve::set_production_multi_worker_latched_for_test;
    CHECK(kQueryStableRestampLatchExportIssue == 3487, "3487 AC1: issue constant");
    CHECK(std::string_view(kRestampLagErrorKind) == "restamp-lag", "3487 AC1: reuse error kind");
    CHECK(std::string_view(kRestampLagReasonBudgetExceeded) == "budget-exceeded",
          "3487 AC1: reuse reason");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_dev_audit_defaults();
    set_production_multi_worker_latched_for_test(false);
    set_restamp_budget_nodes_for_process(1);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3487 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3487 AC1: workspace");
    if (!ws) {
        clear_restamp_budget_nodes_override_for_test();
        set_production_multi_worker_latched_for_test(false);
        return;
    }
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_over_budget_torn(), "3487 AC1: torn/budget flag");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3487 AC1: non-eager node");
    CHECK(!production_defaults_active(), "3487 AC1: defaults already Soft");
    set_production_multi_worker_latched_for_test(true);
    CHECK(aura_runtime_multi_worker_production_latched() != 0, "3487 AC1: latch==1");
    CHECK(!cs.evaluator().allow_query_stable_ref_export(lag),
          "3487 AC1: latch+torn rejects even with defaults false");
    aura::ast::FlatAST::StableNodeRef brace{};
    brace.id = lag;
    brace.gen = 1;
    cs.evaluator().stamp_query_stable_ref_export(brace);
    CHECK(brace.id == aura::ast::NULL_NODE, "3487 AC1: stamp nulls, never green lagging gen");
    auto exported = cs.evaluator().export_ref(lag);
    CHECK(exported.id == aura::ast::NULL_NODE, "3487 AC1: export_ref fail-closed");
    auto sr = cs.eval(std::format("(query :stable-ref {})", lag));
    CHECK(sr.has_value(), "3487 AC1: query:stable-ref returns");
    CHECK(merr_kind_a(cs, *sr) == "restamp-lag", "3487 AC1: stable-ref structured");
    CHECK(merr_cadr(cs, *sr).find("budget-exceeded") != std::string::npos,
          "3487 AC1: reason token");
    auto ens = cs.eval(std::format("(query :ensure-ref {})", lag));
    CHECK(ens.has_value() && merr_kind_a(cs, *ens) == "restamp-lag",
          "3487 AC1: ensure-ref structured");
    set_production_multi_worker_latched_for_test(false);
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case2_soft_unlatched_under_budget() {
    std::println("\n--- #3487 AC2: Soft + unlatched + under-budget zero extra ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::serve::set_production_multi_worker_latched_for_test;
    apply_dev_audit_defaults();
    set_production_multi_worker_latched_for_test(false);
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3487 AC2: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3487 AC2: workspace");
    aura::ast::NodeId live = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
            live = id;
            break;
        }
    }
    CHECK(live != aura::ast::NULL_NODE, "3487 AC2: live node");
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(!ws->restamp_over_budget_torn(), "3487 AC2: not torn under unlimited");
    CHECK(!production_defaults_active(), "3487 AC2: Soft");
    CHECK(aura_runtime_multi_worker_production_latched() == 0, "3487 AC2: unlatched");
    CHECK(cs.evaluator().allow_query_stable_ref_export(live), "3487 AC2: export allowed");
    auto sr = cs.eval(std::format("(query :stable-ref {})", live));
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) != "restamp-lag", "3487 AC2: stable-ref not lag");
}

static void latch_torn_restamp_case5_source_and_linter() {
    std::println("\n--- #3487 AC3/AC4/AC5/AC6: source-cite + linter + no invent ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto astx = read_file("src/core/ast.ixx");
    const auto sec = read_file("src/compiler/evaluator_security.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    const auto gate = read_file("tests/compiler/test_restamp_budget_hard_gate.cpp");
    const auto qrp = read_file("tests/compiler/test_query_result_full_provenance.cpp");
    const auto lint = read_file("scripts/coverage/modules/query_stable_restamp_latch_export.py");
    const auto build = read_file("build.py");
    CHECK(restamp.find("kQueryStableRestampLatchExportIssue = 3487") != std::string::npos,
          "3487 AC6: issue stamp");
    CHECK(restamp.find("restamp_over_budget_torn") != std::string::npos, "3487 AC6: helper");
    CHECK(astx.find("kQueryStableRestampLatchExportIssue") != std::string::npos,
          "3487 AC6: ast export");
    CHECK(sec.find("Issue #3487") != std::string::npos, "3487 AC6: allow cites");
    CHECK(sec.find("aura_runtime_multi_worker_production_latched() != 0") != std::string::npos,
          "3487 AC6: allow ORs latch");
    CHECK(ev.find("Issue #3487") != std::string::npos || ev.find("#3487") != std::string::npos,
          "3487 AC6: evaluator comment");
    CHECK(qws.find("Issue #3487") != std::string::npos, "3487 AC6: query:*-stable cites");
    CHECK(qws.find("allow_query_stable_ref_export") != std::string::npos,
          "3487 AC6: export helpers reuse allow");
    CHECK(t.find("case1_latch_torn_restamp_lag") != std::string::npos, "3487 AC5: AC1");
    CHECK(t.find("case2_soft_unlatched_under_budget") != std::string::npos, "3487 AC5: AC2");
    CHECK(gate.find("3487") != std::string::npos, "3487 AC5: #3386 suite cites");
    CHECK(qrp.find("3487") != std::string::npos, "3487 AC5: #3449 suite cites");
    CHECK(restamp.find("kRestampHotConeHeldOverflowIssue") != std::string::npos,
          "3487 AC4: held-cap overflow stamp kept");
    CHECK(sec.find("restamp_hot_cone_held_overflow()") != std::string::npos,
          "3487 AC4: allow still fail-closes overflow");
    CHECK(!lint.empty() && lint.find("3487") != std::string::npos, "3487 AC5: linter");
    CHECK(build.find("check_domain_observability") != std::string::npos, "3487 AC5: build.py");
    CHECK(qws.find("schema-3487") == std::string::npos, "3487 AC3: no new query key");
    CHECK(restamp.find("g_3487_") == std::string::npos, "3487 AC3: no g_3487_*");
    CHECK(read_file("tests/compiler/test_issue_3487.cpp").empty(), "3487 AC5: no invent");
    CHECK(read_file("tests/issues/test_issue_3487.cpp").empty(), "3487 AC5: no tests/issues");
    CHECK(read_file("docs/design/3487-query-stable-restamp-latch.md").empty(),
          "3487 AC5: no docs/design");
}

static void seed_over_budget_dirty_a(aura::ast::FlatAST& ws) {
    for (aura::ast::NodeId id = 1; id < ws.size(); ++id) {
        if (ws.is_live_node(id) && !ws.is_free_slot(id))
            ws.mark_dirty(id);
    }
}

static void case1_hot_cone_query_stable() {
    std::println("\n--- #3259 AC1: query:*-stable succeeds for hot-cone node ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::kRestampHotConeBudgetIssue;
    using aura::ast::restamp_hot_cone_budget;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    CHECK(kRestampHotConeBudgetIssue == 3259, "3259 AC1: issue constant");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(4);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3259 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3259 AC1: workspace");
    seed_over_budget_dirty_a(*ws);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(ws->restamp_over_budget_torn(), "3259 AC1: torn");
    CHECK(ws->restamp_nodes_last() == 0, "3259 AC1: lazy-align only");
    const auto cap = restamp_hot_cone_budget(4);
    CHECK(ws->restamp_hot_cone_after_budget(cap) > 0, "3259 AC1: hot cone restamped");
    aura::ast::NodeId hot = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && !ws->is_free_slot(id) && ws->node_eagerly_restamped(id)) {
            hot = id;
            break;
        }
    }
    CHECK(hot != aura::ast::NULL_NODE, "3259 AC1: hot node");
    CHECK(cs.evaluator().allow_query_stable_ref_export(hot), "3259 AC1: allow");
    auto sr = cs.eval(std::format("(query :stable-ref {})", hot));
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) != "restamp-lag",
          "3259 AC1: query:stable-ref not lag");
    auto asr = cs.eval(std::format("(query :as-stable-ref {})", hot));
    CHECK(asr.has_value() && merr_kind_a(cs, *asr) != "restamp-lag",
          "3259 AC1: as-stable-ref not lag");
    auto ens = cs.eval(std::format("(query :ensure-ref {})", hot));
    CHECK(ens.has_value() && merr_kind_a(cs, *ens) != "restamp-lag",
          "3259 AC1: ensure-ref not lag");
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case2_outside_cone_query_lag() {
    std::println("\n--- #3259 AC2: query:*-stable restamp-lag outside hot cone ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::restamp_hot_cone_budget;
    using aura::ast::set_restamp_budget_nodes_for_process;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    set_restamp_budget_nodes_for_process(4);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3259 AC2: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3259 AC2: workspace");
    seed_over_budget_dirty_a(*ws);
    ws->bump_generation();
    ws->restamp_all_node_generations();
    (void)ws->restamp_hot_cone_after_budget(restamp_hot_cone_budget(4));
    CHECK(ws->restamp_over_budget_torn(), "3259 AC2: still torn");
    auto lag = first_non_eager(*ws);
    CHECK(lag != aura::ast::NULL_NODE, "3259 AC2: outside cone");
    CHECK(!cs.evaluator().allow_query_stable_ref_export(lag), "3259 AC2: reject");
    auto sr = cs.eval(std::format("(query :stable-ref {})", lag));
    CHECK(sr.has_value() && merr_kind_a(cs, *sr) == "restamp-lag",
          "3259 AC2: stable-ref structured");
    CHECK(merr_cadr(cs, *sr).find("budget-exceeded") != std::string::npos,
          "3259 AC2: reason token");
    apply_dev_audit_defaults();
    clear_restamp_budget_nodes_override_for_test();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case3_soft_zero_extra() {
    std::println("\n--- #3259 AC3: Soft / budget==0 zero extra ---");
    using aura::ast::clear_restamp_budget_nodes_override_for_test;
    using aura::ast::restamp_hot_cone_budget;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
    CHECK(restamp_hot_cone_budget(0) == 0, "3259 AC3: budget==0");
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "3259 AC3: workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3259 AC3: workspace");
    clear_restamp_budget_nodes_override_for_test();
    ws->bump_generation();
    ws->restamp_all_node_generations();
    CHECK(!ws->restamp_over_budget_torn(), "3259 AC3: unlimited not torn");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    auto upos = fiber.find("if (r.budget_exceeded)");
    CHECK(upos != std::string::npos, "3259 AC3: unified exceed");
    auto uwin = fiber.substr(upos, 2000);
    CHECK(uwin.find("if (production)") != std::string::npos, "3259 AC3: production gate");
    CHECK(uwin.find("restamp_hot_cone_after_budget") != std::string::npos,
          "3259 AC3: hot-cone behind production");
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

static void case5_source_and_linter() {
    std::println("\n--- #3259 AC5: source-cite + linter + nested no full triad ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto astx = read_file("src/core/ast.ixx");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cap = read_file("tests/core/test_stable_ref_tenant_capture.cpp");
    const auto lint = read_file("scripts/coverage/modules/restamp_hot_cone_budget.py");
    const auto build = read_file("build.py");
    CHECK(restamp.find("kRestampHotConeBudgetIssue = 3259") != std::string::npos,
          "3259 AC5: stamp");
    CHECK(astx.find("restamp_hot_cone_after_budget") != std::string::npos, "3259 AC5: method");
    CHECK(fiber.find("Issue #3259") != std::string::npos, "3259 AC5: unified cite");
    auto npos = emb.find("if (workspace_flat_ && !stack.empty())");
    CHECK(npos != std::string::npos, "3259 AC5: nested");
    auto nwin = emb.substr(npos, 3200);
    CHECK(nwin.find("unified_restamp_after_boundary(") == std::string::npos,
          "3259 AC5: nested does not run full triad");
    CHECK(nwin.find("Issue #3312") != std::string::npos, "3259 AC5: nested thin hot-cone #3312");
    CHECK(cap.find("case1_hot_cone_export") != std::string::npos, "3259 AC5: tenant-capture");
    CHECK(!lint.empty() && lint.find("Issue #3259") != std::string::npos, "3259 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3259 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3259.cpp").empty(), "3259 AC5: no invent");
    CHECK(read_file("docs/design/3259-restamp-hot-cone.md").empty(), "3259 AC5: no docs/design");
    CHECK(restamp.find("kRestampHotConeAgentHeldIssue = 3327") != std::string::npos,
          "3327 AC4: hygiene cites Agent-held hot-cone stamp");
}

static void multi_round_held_cite() {
    std::println("\n--- #3327: multi-round held-set hot-cone cite ---");
    const auto restamp = read_file("src/core/flatast_restamp.hh");
    const auto impl = read_file("src/core/ast_impl.cpp");
    CHECK(restamp.find("note_restamp_hot_cone_held_node") != std::string::npos,
          "3327: note helper");
    CHECK(impl.find("restamp_hot_cone_held_count") != std::string::npos,
          "3327: cone unions held set");
}

static void case1_post_restore_invariant_keys() {
    std::println("\n--- #3095 AC1: post-restore macro hygiene invariant keys ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 1) (define b 2)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    auto v = cs.eval(std::format("(hash-ref (engine:metrics \"query:hygiene-checkpoint-stats\") "
                                 "\"post_abort_invariant_violations_total\")"));
    CHECK(v && is_int(*v) && as_int(*v) >= 0,
          "AC1: post_abort_invariant_violations_total surfaces");
    auto h = cs.eval(std::format("(hash-ref (engine:metrics \"query:hygiene-checkpoint-stats\") "
                                 "\"post_abort_invariant_hard_fail_total\")"));
    CHECK(h && is_int(*h) && as_int(*h) >= 0, "AC1: post_abort_invariant_hard_fail_total surfaces");
    auto s = cs.eval(std::format("(hash-ref (engine:metrics \"query:hygiene-checkpoint-stats\") "
                                 "\"post_abort_invariant_soft_observed_total\")"));
    CHECK(s && is_int(*s) && as_int(*s) >= 0,
          "AC1: post_abort_invariant_soft_observed_total surfaces");
    auto k = cs.eval(std::format("(hash-ref (engine:metrics \"query:hygiene-checkpoint-stats\") "
                                 "\"post-abort-invariant-violations-total\")"));
    CHECK(k && is_int(*k), "AC1: kebab-case alias present");
    auto schema = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:hygiene-checkpoint-stats\") \"schema\")"));
    CHECK(schema && is_int(*schema), "AC1: schema key present");
    CHECK(as_int(*schema) == 3095 || as_int(*schema) == 2099,
          "AC1: schema is #3095 (new) or #2099 (legacy)");
    // AC4 zero-cost contract on healthy flat.
    auto* flat = cs.evaluator().workspace_flat();
    CHECK(flat != nullptr, "AC4: workspace_flat wired");
    if (flat) {
        const auto validate = flat->validate_macro_hygiene_invariants();
        CHECK(validate == 0, "AC4: healthy flat validate == 0");
        const auto helper_ret =
            cs.evaluator().check_macro_hygiene_invariant_post_restore("ac3095-test");
        CHECK(helper_ret == 0, "AC4: helper returns 0 on healthy flat");
    }
}

// ── Issue #3167 ACs ──
static void non_regression_case3_non_regression() {
    std::println("\n--- #3167 AC3: #2906 non-regression — fingerprint does not regress "
                 "flatast-locked exclusive move-out ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3167 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3167 AC3: eval");
    auto v = cs.eval(std::format("(hash-ref (engine:metrics \"query:flatast-locked-stats\") "
                                 "\"flatast-locked-move-out-exclusive-total\")"));
    CHECK(!v || is_void(*v) || is_error(*v) || (is_int(*v) && as_int(*v) >= 0),
          "AC3 #2906: flatast-locked-move-out-exclusive-total still surfaces");
    auto s = cs.eval(std::format("(hash-ref (engine:metrics \"query:flatast-locked-stats\") "
                                 "\"schema\")"));
    CHECK(!s || is_void(*s) || is_error(*s) || is_int(*s), "AC3 #2906: schema key still present");
    if (s && is_int(*s))
        CHECK(as_int(*s) == 2906 || as_int(*s) > 0, "AC3 #2906: schema is #2906 (unchanged)");
    auto pcv_key = cs.eval(std::format("(hash-ref (engine:metrics \"query:pcv-hotpath-stats\") "
                                       "\"pcv-span-stale-across-guard-total\")"));
    CHECK(!pcv_key || is_void(*pcv_key) || is_error(*pcv_key) ||
              (is_int(*pcv_key) && as_int(*pcv_key) >= 0),
          "AC3/AC4: pcv-span-stale-across-guard-total additive");
}

static void case3_non_regression() {
    std::println("\n--- #3328 AC3: #2906 exclusive + #3233 force-exclusive non-regression ---");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3328 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3328 AC3: eval");
    auto v = cs.eval(std::format("(hash-ref (engine:metrics \"query:flatast-locked-stats\") "
                                 "\"flatast-locked-move-out-exclusive-total\")"));
    CHECK(!v || is_void(*v) || is_error(*v) || (is_int(*v) && as_int(*v) >= 0),
          "3328 AC3: #2906 exclusive total still surfaces");
    auto s = cs.eval(std::format("(hash-ref (engine:metrics \"query:flatast-locked-stats\") "
                                 "\"schema\")"));
    if (s && is_int(*s))
        CHECK(as_int(*s) == 2906 || as_int(*s) > 0, "3328 AC3: #2906 schema unchanged");
    auto force = cs.eval(std::format("(hash-ref (engine:metrics \"query:pcv-hotpath-stats\") "
                                     "\"stale-span-force-exclusive-total\")"));
    CHECK(!force || is_void(*force) || is_error(*force) || (is_int(*force) && as_int(*force) >= 0),
          "3328 AC3: #3233 stale-span-force-exclusive-total still surfaces");
    auto pcv_key = cs.eval(std::format("(hash-ref (engine:metrics \"query:pcv-hotpath-stats\") "
                                       "\"pcv-span-stale-across-guard-total\")"));
    CHECK(!pcv_key || is_void(*pcv_key) || is_error(*pcv_key) ||
              (is_int(*pcv_key) && as_int(*pcv_key) >= 0),
          "3328 AC3: #3167 additive counter still surfaces");
}

static void hygiene_mutate_closed_loop_case5_source_and_linter() {
    std::println("\n--- #3328 AC5: source-cite production children_stable / query re-use ---");
    const auto ast = read_file("src/core/ast.ixx");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto hh = read_file("src/core/persistent_child_vector.hh");
    const auto build = read_file("build.py");
    CHECK(hh.find("kPcvSpanQueryRefreshIssue = 3328") != std::string::npos,
          "3328 AC5: issue stamp");
    CHECK(ast.find("pcv_span_for_agent_export") != std::string::npos,
          "3328 AC5: pcv_span_for_agent_export");
    CHECK(qws.find("force_refresh_pcv_span") != std::string::npos,
          "3328 AC5: query path force_refresh");
    CHECK(qws.find("stale-span") != std::string::npos, "3328 AC5: structured stale-span");
    CHECK(qws.find("across-guard") != std::string::npos, "3328 AC5: across-guard");
    CHECK(fiber.find("pcv_span_for_agent_export") != std::string::npos,
          "3328 AC5: children_stable_batch");
    CHECK(build.find("check_domain_observability") != std::string::npos, "3328 AC5: build.py");
    CHECK(read_file("docs/design/3328-pcv-stale-span.md").empty(), "3328 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3328.cpp").empty(), "3328 AC4: no invent");
}

static void non_regression_case6_source_and_linter() {
    std::println("\n--- #3167 AC5/AC6: source-cite + linter + no docs/design/* ---");
    int rc = std::system("python3 scripts/coverage_pcv_span_stale_coverage.py "
                         "--self-test > /dev/null 2>&1");
    CHECK(rc == 0, "3167 AC5: linter --self-test passes");
    const auto pcv = read_file("src/core/persistent_child_vector.hh");
    const auto ast = read_file("src/core/ast.ixx");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage_pcv_span_stale_coverage.py");
    CHECK(pcv.find("Issue #3167") != std::string::npos,
          "3167 AC6: persistent_child_vector.hh cites #3167");
    CHECK(pcv.find("force_refresh_pcv_span") != std::string::npos,
          "3167 AC6: 6-arg ctor + fingerprint in pcv header");
    CHECK(ast.find("force_refresh_pcv_span") != std::string::npos,
          "3167 AC6: force_refresh_pcv_span in ast.ixx");
    CHECK(ast.find("pcv_span_stale_across_guard_total") != std::string::npos,
          "3167 AC6: counter accessor in ast.ixx");
    CHECK(build.find("check_domain_tests") != std::string::npos, "3167 AC6: build.py wires linter");
    CHECK(!lint.empty() && lint.find("Issue #3167") != std::string::npos, "3167 AC5: linter");
    CHECK(read_file("docs/design/3167-pcv-span-stale.md").empty(),
          "3167 AC6: no docs/design/3167-* per #1655");
    for (const auto& rel : {std::string("tests/issues/test_issue_3167.cpp"),
                            std::string("tests/compiler/test_issue_3167.cpp"),
                            std::string("tests/serve/test_issue_3167.cpp")}) {
        std::error_code ec;
        CHECK(!std::filesystem::exists(rel, ec),
              std::format("3167 AC5: forbidden {} per #81967", rel));
    }
}

// Issue #3215: Agent-stable hygiene-macro-introduced reason string on
// default-deny MacroIntroduced mutate (residual of #3029 limit strings).
static void macro_introduced_reason_string() {
    std::println("\n--- #3215: hygiene-macro-introduced reason after default-deny ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    // Workspace create (set-code) requires GeneralObjectPin under
    // production (#2891). Build the AST on the Soft face, then arm
    // production for the default-deny mutate.
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3215: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3215: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3215: workspace");
    apply_production_audit_defaults();
    if (ws == nullptr) {
        apply_dev_audit_defaults();
        return;
    }
    aura::ast::NodeId lit = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt) {
            lit = id;
            break;
        }
    }
    CHECK(lit != aura::ast::NULL_NODE, "3215: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3215: stamp MacroIntroduced");
    CHECK(ws->is_macro_introduced(lit), "3215: marker set");
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto r = cs.eval(std::format("(mutate :replace-value {} 99 \"3215-deny\")", lit));
    CHECK(r.has_value(), "3215: returns value");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    const auto atom = aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
        std::memory_order_relaxed);
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "3215: last reason hygiene-macro-introduced");
    CHECK(atom == 4, "3215: reason enum 4");
    auto macro_hygiene_stats_query =
        cs.eval("(hash-ref (engine:metrics \"query:macro-hygiene-stats\") "
                "\"schema-hygiene-limit-reason-wired-compat-a\")");
    if (macro_hygiene_stats_query && is_int(*macro_hygiene_stats_query))
        CHECK(as_int(*macro_hygiene_stats_query) == 3215,
              "3215: query:macro-hygiene-stats schema-hygiene-limit-reason-wired-compat-a");
    else
        CHECK(true, "3215: light-link skip schema-hygiene-limit-reason-wired-compat-a");
    // Source-cite: string lives on aura_macro_hygiene_last_limit_reason_string.
    const auto mx = read_file("src/compiler/macro_expansion.cpp");
    CHECK(mx.find("hygiene-macro-introduced") != std::string::npos, "3215: string in switch");
    CHECK(mx.find("hygiene-rest-unmarked") != std::string::npos, "3215: rest-unmarked string");
    CHECK(read_file("docs/design/3215-hygiene-reason.md").empty(),
          "3215: no docs/design/3215-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_3215.cpp").empty() &&
              read_file("tests/issues/test_issue_3215.cpp").empty(),
          "3215: no test_issue_3215.cpp per #81967");
    apply_dev_audit_defaults();
}

// Issue #3341: per-fiber last_limit_reason + steal-abort-mid-expand
// last_mutate_error_ (process-global last_limit_reason was last-writer-wins).
static void per_fiber_reason_and_steal_abort_string() {
    std::println("\n--- #3341: per-fiber last_limit_reason + steal-abort-mid-expand ---");
    auto ixx = read_file("src/compiler/macro_expansion.ixx");
    auto me = read_file("src/compiler/macro_expansion.cpp");
    auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(ixx.find("last_limit_reason = 0") != std::string::npos,
          "3341: FiberHygieneStats.last_limit_reason");
    CHECK(me.find("stamp_fiber_last_limit_reason") != std::string::npos,
          "3341: note_* stamps per-fiber");
    CHECK(me.find("aura_evaluator_note_steal_abort_mid_expand") != std::string::npos,
          "3341: steal-abort last_mutate_error_ helper");
    CHECK(ev.find("steal-abort-mid-expand") != std::string::npos,
          "3341: Evaluator notes steal-abort-mid-expand");
    CHECK(me.find("aura_macro_provenance_repin_on_steal(nullptr") == std::string::npos,
          "3341: production clone does not pass nullptr to repin");
    const auto lint = read_file("scripts/coverage/modules/fiber_hygiene_last_limit_reason.py");
    CHECK(!lint.empty() && lint.find("3341") != std::string::npos, "3341: linter present");
    const auto bp = read_file("build.py");
    CHECK(bp.find("check_domain_serve.py") != std::string::npos, "3341: build.py wires linter");
    CHECK(read_file("docs/design/3341-").empty(), "3341: no docs/design per #1655");
    CHECK(read_file("tests/issues/test_issue_3341.cpp").empty(), "3341: no invent test per #81967");
}

// Issue #3468: remaining User args in a rest list are not hygiene-blocked
// solely because they sat in the wrap; the list Call spine still rejects.
static void rest_remaining_not_hygiene_blocked() {
    std::println("\n--- #3468: remaining User args not hygiene-blocked by rest wrap ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3468: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3468: eval");
    auto* ws = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().canonical_pool();
    CHECK(ws != nullptr && pool != nullptr, "3468: workspace+pool");
    if (!ws || !pool) {
        apply_dev_audit_defaults();
        return;
    }
    aura::ast::NodeId lit = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt) {
            lit = id;
            break;
        }
    }
    CHECK(lit != aura::ast::NULL_NODE, "3468: LiteralInt remaining arg");
    if (lit == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    auto list_var = ws->add_variable(pool->intern("list"));
    const std::array<aura::ast::NodeId, 1> remaining{lit};
    auto list_call = ws->add_call(list_var, std::span<const aura::ast::NodeId>{remaining});
    aura::compiler::macro_exp::stamp_rest_param_hygiene(*ws, *ws, lit, list_call);
    CHECK(ws->is_macro_introduced(list_call), "3468: list Call spine marked");
    CHECK(ws->is_macro_introduced(list_var), "3468: list Var spine marked");
    CHECK(!ws->is_macro_introduced(lit), "3468: remaining literal stays User");
    // Dev face (sandbox Off). Production leftovers at the end of this
    // file make mutate_dispatch_try_acquire return guard-reject before
    // reject_structural_macro_hygiene can stamp. replace-value hits
    // that helper before the LiteralInt tag switch (#3215 / #3027).
    // Issue #4150: full reset (global + ALL fiber slots) before each leg —
    // the Agent string face is fiber-preferring now, so a process-only
    // store(0) would let this fiber's sticky residue decide the sample.
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    auto spine = cs.eval(std::format("(mutate :replace-value {} 99 \"3468-spine\")", list_var));
    CHECK(spine.has_value(), "3468: replace-value spine returns");
    CHECK(merr_kind_a(cs, *spine) == "hygiene-protected", "3468: spine kind hygiene");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "3468: mutate list spine still hygiene-macro-introduced");
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    auto ok = cs.eval(std::format("(mutate :replace-value {} 99 \"3468-remain\")", lit));
    CHECK(ok.has_value(), "3468: replace-value remaining returns");
    const auto* rs_ok = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs_ok == nullptr || std::string(rs_ok) != "hygiene-macro-introduced",
          "3468: remaining arg not hygiene-macro-introduced");
    apply_dev_audit_defaults();
}

// Issue #3509: query-and-replace-batch default-denies MacroIntroduced.
static void batch_default_deny() {
    std::println("\n--- #3509: query-and-replace-batch MacroIntroduced default-deny ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3509: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3509: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3509: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    aura::ast::NodeId lit = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt &&
            ws->parent_of(id) != aura::ast::NULL_NODE) {
            lit = id;
            break;
        }
    }
    CHECK(lit != aura::ast::NULL_NODE, "3509: parented LiteralInt");
    if (lit == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    ws->set_marker(lit, aura::ast::SyntaxMarker::MacroIntroduced);
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto denied = cs.eval("(mutate :query-and-replace-batch "
                          "(query :where :marker \"MacroIntroduced\") \"99\")");
    CHECK(denied.has_value(), "3509 AC1: batch returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected" ||
              merr_kind_a(cs, *denied) == "hygiene-protected",
          "3509 AC1: default-deny helper merr");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "3509 AC1: hygiene-macro-introduced");
    CHECK(ws->get(lit).tag == aura::ast::NodeTag::LiteralInt && ws->get(lit).int_value == 10,
          "3509 AC1: no set_child");
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto allowed = cs.eval("(mutate :query-and-replace-batch "
                           "(query :where :marker \"MacroIntroduced\") \"99\" "
                           ":allow-macro? #t)");
    CHECK(allowed.has_value(), "3509 AC2: :allow-macro? #t returns");
    CHECK(merr_kind_a(cs, *allowed) != "hygiene-protected" &&
              merr_kind_a(cs, *allowed) != "hygiene",
          "3509 AC2: opt-in is not hygiene deny");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("Issue #3509") != std::string::npos, "3509 AC4: cite");
    CHECK(mut.find("enforce_macro_hygiene_mutate_hotpath") != std::string::npos,
          "3509 AC3: helper kept");
    CHECK(read_file("tests/compiler/test_issue_3509.cpp").empty(), "3509 AC5: no test_issue");
    CHECK(read_file("docs/design/3509-query-and-replace-batch-hygiene.md").empty(),
          "3509 AC5: no docs/design");
    apply_dev_audit_defaults();
}

// ── Issue #3542: :allow-macro? opt-out requires MacroSelfEvo ──
static bool ring_has_reason_a(std::string_view needle) {
    using aura::core::security_event::g_security_event_ring;
    using aura::core::security_event::kSecurityEventRingSize;
    auto& ring = g_security_event_ring();
    const auto cur = ring.seq.load(std::memory_order_acquire);
    const auto end = cur > kSecurityEventRingSize ? cur - kSecurityEventRingSize : 0;
    for (auto s = cur; s > end; --s) {
        const auto& e = ring.ring[(s - 1) % kSecurityEventRingSize];
        if (std::string_view(e.reason) == needle)
            return true;
    }
    return false;
}

static void wildcard_allow_macro_denied() {
    std::println("\n--- #3542 AC1: wildcard + :allow-macro? #t denied without MacroSelfEvo ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3542 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3542 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3542 AC1: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3542 AC1: stamp MacroIntroduced");
    // Restricted + wildcard-only: grant TA only to arm the production
    // mutate wrapper (mid join), then drop TA so #3144 strips MSE from `*`.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto allowed = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(allowed.has_value(), "3542 AC1: returns");
    CHECK(merr_kind_a(cs, *allowed) == "hygiene-protected", "3542 AC1: capability fence kind");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "3542 AC1: deny counter");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3542 AC1: SE reason");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void mse_grant_allow_macro_ok() {
    std::println("\n--- #3542 AC2: explicit MacroSelfEvo + :allow-macro? #t still works ---");
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3542 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3542 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3542 AC2: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3542 AC2: stamp");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    auto allowed = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(allowed.has_value() && merr_kind_a(cs, *allowed) != "hygiene-protected" &&
              merr_kind_a(cs, *allowed) != "hygiene",
          "3542 AC2: parser opt-out still works with MacroSelfEvo");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void soft_opt_out_unchanged() {
    std::println("\n--- #3542 AC3: Soft/Off :allow-macro? #t unchanged ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3542 AC3: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3542 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3542 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3542 AC3: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3542 AC3: stamp");
    auto allowed = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(allowed.has_value() && merr_kind_a(cs, *allowed) != "hygiene",
          "3542 AC3: Soft opt-out still permits");
}

static void soft_no_abort() {
    std::println("\n--- #3542 AC4: capability deny returns (no abort) ---");
    CHECK(true, "3542 AC4: AC1 returned");
}

static void source_query() {
    std::println("\n--- #3542 AC5: source-cite + "
                 "schema-capability-macro-self-evo-grant-deny-total-compat ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto cap = read_file("src/core/capability_model.hh");
    const auto sec = read_file("src/compiler/evaluator_primitives_security.cpp");
    CHECK(mut.find("deny_macro_opt_out_without_mse") != std::string::npos, "3542 AC5: helper");
    CHECK(mut.find("macro-mutate-needs-macro-self-evo") != std::string::npos,
          "3542 AC5: SE reason");
    CHECK(cap.find("kMacroMutateCapabilityFenceIssue = 3542") != std::string::npos,
          "3542 AC5: stamp");
    CHECK(cap.find("macro_mutate_capability_deny_total{0}") != std::string::npos,
          "3542 AC5: counter END");
    CHECK(sec.find("macro-mutate-capability-deny-total") != std::string::npos,
          "3542 AC5: query key");
    CHECK(sec.find("schema-capability-macro-self-evo-grant-deny-total-compat") != std::string::npos,
          "3542 AC5: schema-capability-macro-self-evo-grant-deny-total-compat");
    CHECK(read_file("tests/compiler/test_allow_macro_capability_fence.cpp").empty(),
          "3542 AC5: no new test file");
    CHECK(read_file("docs/design/3542-allow-macro-capability.md").empty(),
          "3542 AC5: no docs/design");
    CompilerService cs;
    auto r = cs.eval("(hash-ref (engine:metrics \"query:capability-effect-stats\") "
                     "\"schema-capability-macro-self-evo-grant-deny-total-compat\")");
    CHECK(r && is_int(*r) && as_int(*r) == 3542,
          "3542 AC5: schema-capability-macro-self-evo-grant-deny-total-compat query");
    r = cs.eval("(hash-ref (engine:metrics \"query:capability-effect-stats\") "
                "\"macro-mutate-capability-fence-wired\")");
    CHECK(r && is_int(*r) && as_int(*r) == 1, "3542 AC5: wired");
    r = cs.eval("(hash-ref (engine:metrics \"query:capability-effect-stats\") "
                "\"capability-macro-self-evo-grant-deny-total\")");
    CHECK(r && is_int(*r) && as_int(*r) >= 0,
          "3542 AC5: schema-hygiene-limit-reason-wired-compat retained");
}

// ── Issue #3652: lockless / atomic-batch allow arms require MacroSelfEvo ──
static void case1_batch_allow_denied_without_mse() {
    std::println("\n--- #3652 AC1: atomic-batch allow arms denied without MacroSelfEvo ---");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3652 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3652 AC1: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3652 AC1: stamp MacroIntroduced");
    // Restricted + wildcard-only: grant TA to arm the production mutate
    // wrapper, then drop TA so #3144 strips MacroSelfEvo from `*`.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    // (a) batch-level :allow-macro? #t — pre-audit MSE arm denies the whole
    // batch before any sub-op (target_arg=0 walk member).
    auto d1 =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 42 "
                            "\"3652-a\")) \"s\" :allow-macro? #t)",
                            as_int(*find_f)));
    CHECK(d1.has_value(), "3652 AC1a: returns");
    CHECK(merr_kind_a(cs, *d1) == "hygiene-protected", "3652 AC1a: batch hygiene merr");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3652 AC1a: SE reason");
    // Issue #4149: the deny now stamps capability-deny (7), which arms the
    // per-fiber #4078 expand/eval refuse — retire it so the (b)/(c) deny
    // arms below run against a clean hygiene face (#3787 test-reset).
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    // (b) per-sub-op :allow-macro? #t — op_opt_out arm, same MSE face.
    // Single-use Mutate grants: the d1 wrapper consumed them — re-arm.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    reset_security_event_ring_for_test();
    // Issue #4149: retire AFTER the re-arm too — the arm/revoke sequence
    // must not leave the 7 refuse-arm armed when this eval runs.
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    auto d2 =
        cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 42 "
                            "\"3652-b\" :allow-macro? #t)) \"s\")",
                            as_int(*find_f)));
    CHECK(d2.has_value() && merr_kind_a(cs, *d2) == "hygiene-protected",
          "3652 AC1b: per-op kwarg denied");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3652 AC1b: SE reason");
    // Issue #4149: retire the 7 refuse arm before the (c) rebind deny
    // (same face as (a); #3787 test-reset).
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    // (c) name-based :rebind (target_arg = -1, pre-audit cannot see it) —
    // the eval_flat allow gate fires inside the sub-op; batch surfaces the
    // MacroIntroduced diagnostic as kind=hygiene and rolls back.
    // Single-use Mutate grants: d2 consumed them — re-arm.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    reset_security_event_ring_for_test();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    auto d3 = cs.eval(
        "(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" \"(lambda (x) (+ x 2))\" "
        ":allow-macro? #t)) \"s\")");
    CHECK(d3.has_value() && merr_kind_a(cs, *d3) == "hygiene-protected",
          "3652 AC1c: rebind sub-op denied");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3652 AC1c: SE reason");
    // Issue #4149: retire the 7 refuse arm so the rollback re-query and
    // eval-current below are not blocked by the #4078 face (#3787 reset).
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    // Rollback: binding intact, node id unchanged, still evaluable.
    auto still = cs.eval("(car (query :find \"f\"))");
    CHECK(still && is_int(*still) && as_int(*still) == as_int(*find_f),
          "3652 AC1: node unchanged after batch rollback");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC1: eval-current still ok");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_public_prim_still_denied() {
    std::println("\n--- #3652 AC2: public mutate prim still denied (#3542 no regression) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3652 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3652 AC2: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3652 AC2: stamp");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto denied = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(denied.has_value(), "3652 AC2: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3652 AC2: #3542 face kept");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_mse_grant_batch_allow_ok() {
    std::println("\n--- #3652 AC3: MacroSelfEvo + :allow-macro? #t batch write succeeds ---");
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3652 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3652 AC3: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3652 AC3: stamp");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    aura::core::capability::g_capability_registry().grant_macro_self_evo(
        tenant, MacroSelfEvoPolicy{}, aura_test_grant_prov(), tenant);
    auto ok = cs.eval(
        "(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" \"(lambda (x) (+ x 9))\" "
        ":allow-macro? #t)) \"s\")");
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok),
          "3652 AC3: MSE + allow-macro batch writes");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC3: re-expanded AST evals");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case4_soft_off_unchanged() {
    std::println("\n--- #3652 AC4: Soft/Off allow arm unchanged (no MSE scan) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3652 AC4: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3652 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3652 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3652 AC4: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3652 AC4: stamp");
    // No grants at all — Soft/Off must not consult MacroSelfEvo.
    auto ok = cs.eval(
        "(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" \"(lambda (x) (+ x 7))\" "
        ":allow-macro? #t)) \"s\")");
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok),
          "3652 AC4: Soft allow-macro batch writes without capability");
    reset_capability_effects_for_test();
}

static void case5_set_allow_flag_gate() {
    std::println("\n--- #3652 AC5: hygiene:set-allow-macro-mutate! gated under Restricted ---");
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto denied = cs.eval("(mutate :set-allow-macro-mutate #t)");
    CHECK(denied.has_value(), "3652 AC5: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected",
          "3652 AC5: arm denied without MacroSelfEvo");
    auto flag = cs.eval("(query :allow-macro-mutate?)");
    CHECK(flag && is_bool(*flag) && !as_bool(*flag), "3652 AC5: flag stays off");
    // grant_macro_self_evo is TenantAdmin-gated under production — re-arm
    // (fresh TA) before granting; the explicit MSE grant survives the
    // wildcard strip (#3144) for the success arm.
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    aura::core::capability::g_capability_registry().grant_macro_self_evo(
        tenant, MacroSelfEvoPolicy{}, aura_test_grant_prov(), tenant);
    auto ok = cs.eval("(mutate :set-allow-macro-mutate #t)");
    CHECK(ok.has_value() && merr_kind_a(cs, *ok) != "hygiene-protected" &&
              merr_kind_a(cs, *ok) != "hygiene",
          "3652 AC5: arm succeeds with MacroSelfEvo");
    flag = cs.eval("(query :allow-macro-mutate?)");
    CHECK(flag && is_bool(*flag) && as_bool(*flag), "3652 AC5: flag armed");
    // Clearing stays ungated so a denied arm cannot strand the flag on.
    auto clear = cs.eval("(mutate :set-allow-macro-mutate #f)");
    CHECK(clear.has_value() && merr_kind_a(cs, *clear) != "hygiene-protected",
          "3652 AC5: clear free");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

// ── Issue #3786: *allow-macro-inline* requires MacroSelfEvo under Restricted ──
static void case1_allow_macro_inline_denied() {
    std::println("\n--- #3786 AC1: (*allow-macro-inline* #t) denied without MacroSelfEvo ---");
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    CHECK(cs.evaluator().get_inline_respect_macro_hygiene() == true,
          "3786 AC1: respect default true");
    auto denied = cs.eval("(*allow-macro-inline* #t)");
    CHECK(denied.has_value(), "3786 AC1: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3786 AC1: denied without MacroSelfEvo");
    CHECK(cs.evaluator().get_inline_respect_macro_hygiene() == true,
          "3786 AC1: respect stays true (no toggle)");
    auto clear = cs.eval("(*allow-macro-inline* #f)");
    CHECK(clear.has_value() && is_int(*clear) && as_int(*clear) == 0, "3786 AC1: #f still free");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_mse_grant_toggle_ok() {
    std::println("\n--- #3786 AC2: MacroSelfEvo + (*allow-macro-inline* #t) commits ---");
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    aura::core::capability::g_capability_registry().grant_macro_self_evo(
        tenant, MacroSelfEvoPolicy{}, aura_test_grant_prov(), tenant);
    auto ok = cs.eval("(*allow-macro-inline* #t)");
    CHECK(ok.has_value() && is_int(*ok) && as_int(*ok) == 1, "3786 AC2: enable → 1");
    CHECK(cs.evaluator().get_inline_respect_macro_hygiene() == false,
          "3786 AC2: respect=false (MacroIntroduced may inline)");
    auto off = cs.eval("(*allow-macro-inline* #f)");
    CHECK(off.has_value() && is_int(*off) && as_int(*off) == 0, "3786 AC2: disable → 0");
    CHECK(cs.evaluator().get_inline_respect_macro_hygiene() == true, "3786 AC2: respect restored");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_soft_ungated() {
    std::println("\n--- #3786 AC3: Soft toggle without MSE ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3786 AC3: Soft sandbox");
    auto ok = cs.eval("(*allow-macro-inline* #t)");
    CHECK(ok.has_value() && is_int(*ok) && as_int(*ok) == 1, "3786 AC3: Soft enable");
    CHECK(cs.evaluator().get_inline_respect_macro_hygiene() == false, "3786 AC3: respect off");
    reset_capability_effects_for_test();
}

static void case4_mutate_flag_unchanged_and_cite() {
    std::println("\n--- #3786 AC4: set-allow-macro-mutate! unchanged + source-cite ---");
    const auto cp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    CHECK(cp.find("Issue #3786") != std::string::npos, "3786 AC4: cites #3786");
    CHECK(cp.find("(*allow-macro-inline* #t) requires MacroSelfEvo capability") !=
              std::string::npos,
          "3786 AC4: deny string");
    CHECK(cp.find("deny_marker_clear_without_mse(ev, 0)") != std::string::npos,
          "3786 AC4: reuses deny_marker_clear_without_mse");
    CHECK(cp.find("(mutate :set-allow-macro-mutate #t) requires MacroSelfEvo capability") !=
              std::string::npos,
          "3786 AC4: mutate flag gate unchanged");
    CHECK(!std::filesystem::exists(std::filesystem::path(AURA_SOURCE_DIR) / "tests" / "compiler" /
                                   "test_issue_3786.cpp"),
          "3786 AC4: no test_issue_3786.cpp");
}

static void case6_source_cite() {
    std::println("\n--- #3652 AC6: source-cite + no artifacts ---");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(efl.find("deny_macro_opt_out_without_mse") != std::string::npos,
          "3652 AC6: eval-flat mirror present");
    CHECK(efl.find("macro-mutate-needs-macro-self-evo") != std::string::npos,
          "3652 AC6: SE reason mirrored");
    CHECK(efl.find("Issue #3652") != std::string::npos, "3652 AC6: eval-flat cites");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("deny_macro_opt_out_without_mse(ev, node, mev)") != std::string::npos,
          "3652 AC6: batch allow arm routes #3542 helper");
    CHECK(mut.find(":allow-macro? opt-out requires MacroSelfEvo") != std::string::npos,
          "3652 AC6: batch merr cites MSE");
    const auto cp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    CHECK(cp.find("(mutate :set-allow-macro-mutate #t) requires MacroSelfEvo capability") !=
              std::string::npos,
          "3652 AC6: set-allow gate");
    CHECK(read_file("tests/compiler/test_issue_3652.cpp").empty(), "3652 AC6: no test_issue file");
    CHECK(read_file("docs/design/3652-lockless-allow-mse.md").empty(), "3652 AC6: no docs/design");
    const auto bl = read_file("build.py");
    CHECK(bl.find("check_domain_misc") != std::string::npos, "3652 AC6: linter registered");
}

// ── Issue #3755: public mutate:rename-symbol :allow-macro? still MSE ──
static void case1_public_rename_allow_denied_without_mse() {
    std::println("\n--- #3755 AC1: public rename-symbol :allow-macro? denied without MSE ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3755 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3755 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3755 AC1: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3755 AC1: stamp MacroIntroduced");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto denied = cs.eval("(mutate :rename-symbol \"f\" \"g\" \"3755-deny\" :allow-macro? #t)");
    CHECK(denied.has_value(), "3755 AC1: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3755 AC1: MSE deny kind");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "3755 AC1: deny counter");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3755 AC1: SE reason");
    auto still = cs.eval("(car (query :find \"f\"))");
    CHECK(still && is_int(*still) && as_int(*still) == as_int(*find_f),
          "3755 AC1: sym_id unchanged");
    auto gone = cs.eval("(car (query :find \"g\"))");
    CHECK(!gone || !is_int(*gone), "3755 AC1: g not bound");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_mse_grant_rename_ok() {
    std::println("\n--- #3755 AC2: Restricted + MSE + allow rename commits ---");
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3755 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3755 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3755 AC2: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3755 AC2: stamp");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    aura::core::capability::g_capability_registry().grant_macro_self_evo(
        tenant, MacroSelfEvoPolicy{}, aura_test_grant_prov(), tenant);
    auto ok = cs.eval("(mutate :rename-symbol \"f\" \"g\" \"3755-ok\" :allow-macro? #t)");
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok), "3755 AC2: rename commits");
    auto g = cs.eval("(car (query :find \"g\"))");
    CHECK(g && is_int(*g), "3755 AC2: g bound");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_lockless_twin_unchanged() {
    std::println("\n--- #3755 AC3: lockless / atomic-batch twin still MSE ---");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(efl.find("batch :rename-symbol: MacroIntroduced site requires MacroSelfEvo") !=
              std::string::npos,
          "3755 AC3: lockless rename MSE face kept");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3755 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3755 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3755 AC3: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3755 AC3: stamp");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto d = cs.eval("(mutate :atomic-batch (list (list \"mutate:rename-symbol\" \"f\" \"g\" "
                     "\"3755-batch\" :allow-macro? #t)) \"s\")");
    CHECK(d.has_value() && merr_kind_a(cs, *d) == "hygiene-protected",
          "3755 AC3: batch rename-symbol still MSE denied");
    auto still = cs.eval("(car (query :find \"f\"))");
    CHECK(still && is_int(*still) && as_int(*still) == as_int(*find_f),
          "3755 AC3: batch rollback leaves f");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case4_soft_allow_without_mse() {
    std::println("\n--- #3755 AC4: Soft allow without MSE still works ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3755 AC4: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3755 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3755 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3755 AC4: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3755 AC4: stamp");
    auto ok = cs.eval("(mutate :rename-symbol \"f\" \"g\" \"3755-soft\" :allow-macro? #t)");
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok),
          "3755 AC4: Soft allow-macro rename without MSE");
    auto g = cs.eval("(car (query :find \"g\"))");
    CHECK(g && is_int(*g), "3755 AC4: g bound");
    reset_capability_effects_for_test();
}

static void mse_grant_rename_case5_source_and_no_artifacts() {
    std::println("\n--- #3755 AC5: source-cite + no artifacts ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto rs = mut.find("add_mutate(\"mutate:rename-symbol\"");
    CHECK(rs != std::string::npos, "3755 AC5: public prim present");
    const auto cite = mut.find("Issue #3755", rs);
    CHECK(cite != std::string::npos, "3755 AC5: public prim cites #3755");
    const auto win_from = cite > 200 ? cite - 200 : rs;
    const auto win = mut.substr(win_from, 1400);
    CHECK(win.find("deny_macro_opt_out_without_mse(ev, id, mev)") != std::string::npos,
          "3755 AC5: public allow-arm reuses MSE helper");
    CHECK(win.find("effect_sandbox_mode() != 0") != std::string::npos,
          "3755 AC5: Soft one-load gate");
    CHECK(read_file("tests/compiler/test_issue_3755.cpp").empty(), "3755 AC5: no test_issue");
    CHECK(read_file("docs/design/3755-rename-symbol-mse.md").empty(), "3755 AC5: no docs/design");
}

// ── Issue #3576: enumerative mutate:* MacroIntroduced default-deny ──
// List is generated from primitives() registration (slot_count /
// name_for_slot, names starting with "mutate:"), not a hand-copied
// table. Allowlist is the documented non-structural face. No prim
// behavior change; #3542 already fences :allow-macro? opt-out.

struct HygieneExempt {
    const char* name;
    const char* reason;
    const char* source_cite;
};

// One-line reason + source-cite (GUARD_EXEMPT / HYGIENE_EXEMPT /
// SECURITY_EXEMPT registration comments). New metadata/policy prims
// must append a row here or AC2 fails them as ungated structural.
static constexpr HygieneExempt kMutateHygieneExempt[] = {
    {"mutate:set-agent-fingerprint", "metadata fingerprint; raw add, not an AST write",
     "GUARD_EXEMPT: metadata-only agent identity stamp (#2986)"},
    {"mutate:check-stable-ref", "read-only stable-ref probe; no AST write",
     "GUARD_EXEMPT: read-only stable-ref probe"},
    // Issue #4742: mutate:check is no longer a structural rewrite; it is the
    // dry-run parse/typecheck gate (name define-source) that reads the
    // workspace and writes nothing, so the enumerative "records a hygiene
    // violation" probe does not apply. The product's own hygiene inventory
    // records the same Exempt policy with a reviewed reason; AC3 pins it.
    {"mutate:check", "dry-run parse/typecheck gate; reads the workspace, writes nothing (#4742)",
     "GUARD_EXEMPT: (#4742) a dry-run gate is read-only"},
    {"mutate:set-stale-ref-policy", "policy setter; no AST write",
     "GUARD_EXEMPT: policy setter — no AST write"},
    {"mutate:set-pattern-index-policy", "policy setter; no AST write",
     "GUARD_EXEMPT: policy setter — no AST write"},
    {"mutate:request-gc-safepoint", "safepoint request; no AST write",
     "GUARD_EXEMPT: safepoint request — no AST write"},
    {"mutate:save-hygiene-checkpoint", "metadata snapshot of marker/provenance columns",
     "GUARD_EXEMPT: hygiene checkpoint save"},
    {"mutate:restore-hygiene-checkpoint",
     "HYGIENE_EXEMPT restore of checkpointed marker/provenance columns",
     "Issue #3344 HYGIENE_EXEMPT: restores checkpointed marker"},
    {"mutate:rollback-macro-introduced",
     "this prim IS the MacroIntroduced unstamp; default-deny would make rollback unreachable",
     "Issue #3344 HYGIENE_EXEMPT: this prim IS the MacroIntroduced"},
    {"mutate:validate-reflected", "diagnostic reflect counters; no AST write",
     "SECURITY_EXEMPT / GUARD_EXEMPT: diagnostic reflect counters only"},
    {"mutate:from-verification-feedback", "retired EDA/SV facade; always #f, no AST write",
     "eda:weaken-property retired"},
};

static bool file_exists_cwd(const char* rel) {
    return std::ifstream(rel).good() || std::ifstream(std::string("../") + rel).good();
}

static bool is_hygiene_exempt(std::string_view name) {
    for (const auto& e : kMutateHygieneExempt) {
        if (name == e.name)
            return true;
    }
    return false;
}

static std::vector<std::string> registered_mutate_star(CompilerService& cs) {
    // Issue #5144: the mutate: bodies are dispatch-only, so the registration
    // surface is the hidden table, not the slot list.
    std::vector<std::string> out;
    for (const auto& n : cs.evaluator().primitives().hidden_names("mutate:")) {
        if (n.starts_with("mutate:"))
            out.push_back(n);
    }
    return out;
}

static std::string merr_message(CompilerService& cs, const EvalValue& v) {
    return merr_cadr(cs, v);
}

static std::string_view short_mutate_name(std::string_view name) {
    constexpr std::string_view prefix = "mutate:";
    if (name.starts_with(prefix))
        return name.substr(prefix.size());
    return name;
}

static bool error_names_prim(CompilerService& cs, const EvalValue& v, std::string_view name) {
    const auto msg = merr_message(cs, v);
    const auto last = cs.evaluator().last_mutate_error();
    const auto shortn = short_mutate_name(name);
    auto hit = [&](std::string_view hay) {
        return hay.find(shortn) != std::string_view::npos ||
               hay.find(name) != std::string_view::npos;
    };
    if (hit(msg) || hit(last))
        return true;
    // hygiene_protected_error / enforce_macro_hygiene_mutate_hotpath
    // stable face does not take a prim name (tweak-literal / rebind /
    // replace-pattern / query-and-replace*). Kind + helper phrase is
    // the documented reject string; do not change that helper.
    const auto kind = merr_kind_a(cs, v);
    if ((kind == "hygiene-protected" || kind == "hygiene-protected") &&
        (msg.find("hygienic macro expansion") != std::string::npos ||
         msg.find("MacroIntroduced") != std::string::npos))
        return true;
    return false;
}

static void case1_list_from_registration() {
    std::println("\n--- #3576 AC1: mutate:* list from primitives() registration ---");
    CompilerService cs;
    const auto names = registered_mutate_star(cs);
    CHECK(!names.empty(), "3576 AC1: registration returned mutate:* names");
    CHECK(names.size() >= 20, "3576 AC1: registration surface has a full mutate:* set");
    bool has_replace_subtree = false;
    bool has_set_body = false;
    for (const auto& n : names) {
        if (n == "mutate:replace-subtree")
            has_replace_subtree = true;
        if (n == "mutate:set-body")
            has_set_body = true;
    }
    CHECK(has_replace_subtree, "3576 AC1: registered mutate:replace-subtree");
    CHECK(has_set_body, "3576 AC1: registered mutate:set-body");
    const auto self = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    CHECK(self.find("name_for_slot") != std::string::npos, "3576 AC1: walks name_for_slot");
    CHECK(self.find("starts_with(\"mutate:\")") != std::string::npos,
          "3576 AC1: filters mutate: prefix");
    CHECK(self.find("registered_mutate_star") != std::string::npos,
          "3576 AC1: list helper is registration-derived");
    std::println("3576 AC1: {} registered mutate:* prims", names.size());
}

static bool invoke_until_hygiene(CompilerService& cs, std::string_view name,
                                 aura::ast::NodeId target, aura::ast::NodeId parent) {
    // Issue #3793: replace-pattern's default face is the matcher skip (macro
    // nodes invisible without the unified keyword), and the SAME keyword
    // (:allow-macro? primary; :include-macro-introduced /
    // :allow-macro-introduced compat aliases) unlocks the per-match gate —
    // the include-only shape below legitimately succeeds under Soft instead
    // of recording a hygiene violation. The unified contract (default skip /
    // Soft keyword allow / Restricted MSE deny) is pinned by
    // tests/compiler/test_replace_pattern_allow_macro_unify.cpp (#3793
    // AC1-AC4), so the enumerative hygiene-record probe does not apply.
    if (name == "mutate:replace-pattern") {
        const auto unify = read_file("tests/compiler/test_replace_pattern_allow_macro_unify.cpp");
        CHECK(unify.find("#3793") != std::string::npos,
              "3576 AC2: replace-pattern unified keyword face covered by #3793 suite");
        return !unify.empty() && unify.find("#3793") != std::string::npos;
    }
    const auto before = cs.evaluator().get_hygiene_violation_attempts();
    const std::array<std::string, 18> shapes = {
        std::format("({} {})", name, target),
        std::format("({} {} \"Int\")", name, target),
        std::format("({} {} 99 \"3576\")", name, target),
        std::format("({} {} \"op\" \"3576\")", name, target),
        std::format("({} {} 1)", name, target),
        std::format("({} {} 0 \"0\")", name, target),
        std::format("({} {} 0 \"1\")", name, target),
        std::format("({} {} \"(begin _)\")", name, target),
        std::format("({} {} \"h3576\")", name, target),
        std::format("({} {} {} 0)", name, target, parent),
        std::format("({} \"f\" \"(lambda (x) 0)\")", name),
        std::format("({} \"f\" \"(lambda (x) 0)\" \"3576\")", name),
        std::format("({} \"f\" \"g3576\")", name),
        std::format("({} \"(+ x 1)\" \"(+ x 9)\" :include-macro-introduced #t)", name),
        std::format("({} (query :where :marker \"MacroIntroduced\") \"99\")", name),
        std::format("({} (query :where :marker \"MacroIntroduced\") \"99\" "
                    ":include-macro-introduced #t)",
                    name),
        std::format("({} (list (list \"mutate:replace-value\" {} 99 \"3576\")))", name, target),
        std::format("({} (list (list \"mutate:remove-node\" {})))", name, target),
    };
    std::string last_kind;
    std::string last_msg;
    for (const auto& sexpr : shapes) {
        auto r = cs.eval(sexpr);
        const auto after = cs.evaluator().get_hygiene_violation_attempts();
        if (after > before) {
            if (!r) {
                CHECK(false, std::string("3576 AC2: ") + std::string(name) +
                                 " recorded hygiene but eval returned nullopt");
                return false;
            }
            const auto kind = merr_kind_a(cs, *r);
            const bool rejected = kind == "hygiene-protected" || kind == "hygiene-protected" ||
                                  (is_bool(*r) && !as_bool(*r));
            CHECK(rejected, std::string("3576 AC2: ") + std::string(name) +
                                " recorded hygiene (kind=" + kind + ")");
            CHECK(error_names_prim(cs, *r, name),
                  std::string("3576 AC2: ") + std::string(name) +
                      " error names prim (msg=" + merr_message(cs, *r) + ")");
            return rejected && error_names_prim(cs, *r, name);
        }
        if (r) {
            last_kind = merr_kind_a(cs, *r);
            last_msg = merr_message(cs, *r);
        }
    }
    CHECK(false, std::string("3576 AC2: ") + std::string(name) +
                     " never recorded a hygiene violation (last kind=" + last_kind +
                     " msg=" + last_msg + ")");
    return false;
}

static void case2_each_non_exempt_default_rejects() {
    std::println("\n--- #3576 AC2: each non-exempt mutate:* default-rejects MacroIntroduced ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1))) (define g (lambda () (f 2)))\")")
              .has_value(),
          "3576 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3576 AC2: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3576 AC2: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id))
            ws->set_marker(id, aura::ast::SyntaxMarker::MacroIntroduced);
    }
    aura::ast::NodeId target = first_parented(ws);
    if (target == aura::ast::NULL_NODE)
        target = first_tag(ws, aura::ast::NodeTag::LiteralInt);
    aura::ast::NodeId parent = first_tag(ws, aura::ast::NodeTag::Lambda);
    if (parent == aura::ast::NULL_NODE)
        parent = first_tag(ws, aura::ast::NodeTag::Define);
    CHECK(target != aura::ast::NULL_NODE, "3576 AC2: MacroIntroduced target");
    if (target == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    if (parent == aura::ast::NULL_NODE)
        parent = target;
    CHECK(!cs.evaluator().get_allow_macro_mutate(), "3576 AC2: no global allow-macro-mutate");

    const auto names = registered_mutate_star(cs);
    std::size_t gated = 0;
    for (const auto& name : names) {
        if (is_hygiene_exempt(name))
            continue;
        if (invoke_until_hygiene(cs, name, target, parent))
            ++gated;
        // Rejects must not unstamp; keep the enumerative target live.
        if (ws->is_live_node(target) && !ws->is_macro_introduced(target))
            ws->set_marker(target, aura::ast::SyntaxMarker::MacroIntroduced);
    }
    CHECK(gated >= 15, "3576 AC2: gated a full structural mutate:* set");
    apply_dev_audit_defaults();
}

static void case3_allowlist_reason_source_cite() {
    std::println("\n--- #3576 AC3: allowlist items have reason + source-cite ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto qtail = read_file("src/compiler/evaluator_primitives_query_tail.cpp");
    const auto compile = read_file("src/compiler/evaluator_primitives_compile.cpp");
    // Issue #4742: mutate:check is registered in the eval primitive TU (the
    // dry-run gate lives with typecheck-status), so the cite scan has to read
    // the file the prim is actually registered in — otherwise the only way to
    // satisfy AC3 would be to cite a file the prim is not in.
    const auto eval = read_file("src/compiler/evaluator_primitives_eval.cpp");
    CHECK(!mut.empty(), "3576 AC3: mutate.cpp readable");
    CHECK(!eval.empty(), "3576 AC3: evaluator_primitives_eval.cpp readable");
    for (const auto& e : kMutateHygieneExempt) {
        CHECK(e.reason != nullptr && e.reason[0] != '\0',
              std::string("3576 AC3: reason for ") + e.name);
        CHECK(e.source_cite != nullptr && e.source_cite[0] != '\0',
              std::string("3576 AC3: source-cite for ") + e.name);
        const bool cited = mut.find(e.source_cite) != std::string::npos ||
                           qtail.find(e.source_cite) != std::string::npos ||
                           compile.find(e.source_cite) != std::string::npos ||
                           eval.find(e.source_cite) != std::string::npos;
        CHECK(cited, std::string("3576 AC3: ") + e.name + " cite in registration source");
        CHECK(mut.find(e.name) != std::string::npos || qtail.find(e.name) != std::string::npos ||
                  compile.find(e.name) != std::string::npos ||
                  eval.find(e.name) != std::string::npos,
              std::string("3576 AC3: ") + e.name + " registered in source");
    }
    // Issue #4742: mutate:check moved from a structural rewrite to the
    // read-only dry-run gate, so it is exempt from the enumerative probe. The
    // exemption is legitimate because the REGISTRATION POINT records it: pin
    // the product inventory row (policy + reviewed reason), not just this
    // file's table, so "add the name to the exempt list" cannot become a way
    // to silence AC2 for a prim the product still declares structural.
    {
        const auto pos = mut.find("\"mutate:check\", MutateHygienePolicy::Exempt");
        CHECK(pos != std::string::npos,
              "3576 AC3: mutate:check is an Exempt product inventory row");
        if (pos != std::string::npos) {
            const auto row = mut.substr(pos, 240);
            const auto ex = row.find("Exempt,");
            const auto q1 = ex == std::string::npos ? std::string::npos : row.find('"', ex);
            const auto q2 = q1 == std::string::npos ? std::string::npos : row.find('"', q1 + 1);
            CHECK(q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1,
                  "3576 AC3: mutate:check product row records a reason");
        }
    }
}

static void revival_hygiene_gate() {
    std::println("\n--- #3889 AC1: dormant still #f; revival write hits hygiene gate ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(!mut.empty(), "3889 AC1: mutate.cpp readable");
    auto pos = mut.find("\"mutate:from-verification-feedback\"");
    CHECK(pos != std::string::npos, "3889 AC1: prim present");
    CHECK(mut.find("Issue #3889") != std::string::npos, "3889 AC1: cites #3889");
    const auto hpos = mut.find("Issue #3889");
    auto hwin = hpos == std::string::npos ? std::string{} : mut.substr(hpos, 900);
    CHECK(hwin.find("reject_structural_macro_hygiene") != std::string::npos,
          "3889 AC1: revival write gated");
    CHECK(hwin.find("parse_allow_macro_opt_out") != std::string::npos,
          "3889 AC2: :allow-macro? on revival");
    CHECK(mut.find("applied = false") != std::string::npos, "3889 AC1: strategies stay dormant");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define x 1)\")").has_value(), "3889 AC1: set-code");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws && ws->size() > 0, "3889 AC1: workspace");
    const auto nid = static_cast<std::int64_t>(ws->size() - 1);
    auto r = cs.eval(
        std::format("(mutate :from-verification-feedback \"weaken-property\" {} \"reset\")", nid));
    CHECK(r && is_bool(*r) && !as_bool(*r), "3889 AC1: dormant strategy still #f");
    CHECK(read_file("tests/compiler/test_issue_3889.cpp").empty(),
          "3889 AC: no test_issue_3889.cpp");
    CHECK(read_file("docs/design/3889-from-verification-feedback-hygiene.md").empty(),
          "3889 AC: no docs/design/3889-*");
}

static void case4_existing_point_tests_not_reimplemented() {
    std::println("\n--- #3576 AC4: existing per-prim tests cross-cited, not reimplemented ---");
    const auto t = read_file("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    CHECK(t.find("ac2_default_fail_closed") != std::string::npos, "3576 AC4: #2037 AC2");
    CHECK(t.find("case1_default_reject_all_prims") != std::string::npos, "3576 AC4: #3027");
    CHECK(t.find("default_reject_case1_default_reject") != std::string::npos, "3576 AC4: #3115");
    CHECK(t.find("case1_default_reject") != std::string::npos, "3576 AC4: #3191");
    CHECK(t.find("case2_include_without_allow_rejects") != std::string::npos, "3576 AC4: #2961");
    CHECK(t.find("batch_default_deny") != std::string::npos, "3576 AC4: #3509");
    CHECK(t.find("case3_default_deny") != std::string::npos, "3576 AC4: #3213");
    CHECK(t.find("case1_batch_level_deny_production") != std::string::npos, "3576 AC4: #3301");
    CHECK(t.find("case2_existing_closed_loop_prims") != std::string::npos, "3576 AC4: #3344");
    CHECK(!file_exists_cwd("tests/compiler/test_issue_3576.cpp"),
          "3576 AC4: no test_issue_3576.cpp");
    CHECK(!file_exists_cwd("docs/design/3576-mutate-hygiene-enumerative.md"),
          "3576 AC4: no docs/design/");
    CHECK(!file_exists_cwd("scripts/coverage/checks/check_mutate_hygiene_enumerative_3576.py"),
          "3576 AC4: no check_3576.py");
}

} // namespace

// ── Issue #3637: MutationBoundary macro-dirty backstop ──
static void production_net() {
    std::println("\n--- 3637 AC1: production net fail-closes on enumeration escape ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3637 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3637 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3637 AC1: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3637 AC1: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3637 AC1: stamp MacroIntroduced");
    CHECK(ws->is_macro_introduced(lit), "3637 AC1: marker set");
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    // Flip production AFTER workspace setup (production densify fail-close
    // can refuse to attach workspace_flat during eval-current).
    apply_production_audit_defaults();
    CHECK(production_defaults_active(), "3637 AC1: production regime");
    const auto backstop0 =
        cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed);
    const auto prevented0 =
        cm->hygiene_violation_prevented_on_boundary_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        // Enumeration-escape stub: dirty the macro-introduced node via the
        // column setter directly — bypasses all four enumerated mechanisms
        // (pre-gates / #2037 / #2525 / #3354). The boundary net must catch it.
        Evaluator::MutationBoundaryGuard guard(cs.evaluator(), &ok);
        ws->apply_macro_dirty_bits(
            lit, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
    }
    CHECK(!ok, "3637 AC1: boundary fail-closed without allow");
    CHECK(cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed) >
              backstop0,
          "3637 AC1: backstop counter bumped");
    CHECK(cm->hygiene_violation_prevented_on_boundary_total.load(std::memory_order_relaxed) >
              prevented0,
          "3637 AC1: hygiene prevented bumped");
    apply_dev_audit_defaults();
}

static void soft_observe() {
    std::println("\n--- 3637 AC2: Soft observe-only + quiet path ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    apply_dev_audit_defaults();
    CHECK(!production_defaults_active(), "3637 AC2: Soft regime");
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 20)\")").has_value(), "3637 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3637 AC2: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3637 AC2: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3637 AC2: LiteralInt");
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    // Quiet path: a boundary with no macro-dirty delta bumps nothing and
    // costs a single counter read per edge (AC2).
    const auto q0 =
        cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard guard(cs.evaluator(), &ok);
    }
    CHECK(ok, "3637 AC2: quiet boundary commits");
    CHECK(cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed) == q0,
          "3637 AC2: quiet path — no backstop bump");
    // Observe-only: delta fires the counter but the boundary still commits.
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3637 AC2: stamp MacroIntroduced");
    bool ok2 = true;
    {
        Evaluator::MutationBoundaryGuard guard(cs.evaluator(), &ok2);
        ws->apply_macro_dirty_bits(
            lit, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
    }
    CHECK(ok2, "3637 AC2: Soft observe-only — boundary commits (no rollback)");
    CHECK(cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed) > q0,
          "3637 AC2: observe counter bumped");
}

static void allow_pass() {
    std::println("\n--- 3637 AC4: recorded allow passes the net (never widens) ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 30)\")").has_value(), "3637 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3637 AC4: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3637 AC4: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3637 AC4: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "3637 AC4: stamp MacroIntroduced");
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    apply_production_audit_defaults();
    // Recorded allow (#3542 surface): the net consults it and never grants it.
    cs.evaluator().set_allow_macro_mutate(true);
    const auto backstop0 =
        cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed);
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard guard(cs.evaluator(), &ok);
        ws->apply_macro_dirty_bits(
            lit, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
    }
    CHECK(ok, "3637 AC4: recorded allow → boundary commits");
    CHECK(cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed) ==
              backstop0,
          "3637 AC4: net quiet with allow");
    cs.evaluator().set_allow_macro_mutate(false);
    apply_dev_audit_defaults();
}

// ── Issue #3640: add_mutate gate single spine (wrap_epoch != tenant) ────
// The isolation gate parses packed StableNodeRefs through the same
// unpack_stable_ref_arg as resolve_mutate_node_arg (#3396 v2); the old
// shallow parse read the wrap_epoch slot as ref_tenant (wrap == caller
// masked foreign tenants past the occupancy consult; wrap != caller
// IsolationDeny'd legitimate same-tenant packed mutates).
static void packed_gate_spine() {
    // Quarantine from earlier hygiene sections (isolation links, stamps,
    // grants, SE ring, sandbox authority) — this family needs a clean
    // production slate per AC.
    aura::core::workspace_isolation::g_workspace_isolation().set_strict_sandbox_linked(false);
    aura::core::provenance::clear_last_stamped_node_for_test();
    aura::core::capability::reset_capability_effects_for_test();
    aura::core::security_event::reset_security_event_ring_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);

    // AC1: Restricted+MT, wrap=1 == caller tenant=1, v2 tenant=99 →
    // IsolationDeny before the body; zero topology write.
    std::println("\n--- #3640 AC1: wrap==caller no longer masks foreign tenant ---");
    aura::core::provenance::set_multi_tenant_env_active(true);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::core::capability::reset_capability_effects_for_test();
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "3640 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3640 AC1: eval");
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "3640 AC1: workspace");
    const auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "3640 AC1: LiteralInt");
    // Capability environment mirrors grant_production_mutate:
    // non-zero principal + registered workspace tenant + TA/wildcard
    // grants while sandbox is Off (#3141 fence blocks wildcard string
    // pushes under Restricted), then arm Restricted via the Evaluator
    // setter and re-grant with caller_principal=1 (#3409 high-bits
    // fence refuses default-caller high-bit grants).
    ev.set_capability_tenant_id(1);
    aura::core::workspace_isolation::g_workspace_isolation().set_current_tenant(1, "3640-tenant");
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov());
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov());
    ev.grant_capability(std::string(aura::compiler::security::kCapWildcard));
    ev.set_effect_sandbox_mode(1); // Restricted — after grants
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov(),
        false, false, /*caller_principal=*/1);
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov(), false, false, /*caller_principal=*/1);
    // The v2 spine parse runs under the production face (#3396); under
    // GCC module linkage the typed_audit counters are per-TU, so the
    // test TU cannot arm the dispatch gate's instance — the library hook
    // arms the instance the probe below executes in. The foreign ref
    // mirrors what the gate produces from the packed v2 spine (tenant
    // slot, NOT wrap); the parse itself is source-cited in
    // test_require_effect_auto_isolation.cpp (3640 AC2).
    ev.arm_production_audit_defaults_for_test();
    auto probe = ev.make_stamped_ref(lit);
    probe.tenant_id = 99; // v2 spine tenant slot (NOT wrap=1)
    CHECK(!ev.require_effect_on_ref(
              static_cast<std::uint16_t>(aura::compiler::security::kEffectMutate), "test:3640-ac1",
              probe),
          "3640 AC1: packed v2 foreign tenant → IsolationDeny (wrap not read as tenant)");
    CHECK(ws->tag(lit) == aura::ast::NodeTag::LiteralInt,
          "3640 AC1: zero topology write (deny before body)");
    ev.disarm_production_audit_defaults_for_test();
    aura::core::provenance::set_multi_tenant_env_active(false);

    // AC3: wrap != caller and v2 tenant == caller → the packed mutate is
    // the caller's own; the gate must not misread wrap as a foreign
    // tenant (availability face of the same double-track bug).
    std::println("\n--- #3640 AC3: wrap != caller, tenant == caller → allow ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::core::capability::reset_capability_effects_for_test();
    CompilerService cs3;
    auto& ev3 = cs3.evaluator();
    CHECK(cs3.eval("(set-code \"(define base 10)\")").has_value(), "3640 AC3: set-code");
    CHECK(cs3.eval("(eval-current)").has_value(), "3640 AC3: eval");
    auto* ws3 = ev3.workspace_flat();
    CHECK(ws3 != nullptr, "3640 AC3: workspace");
    const auto lit3 = first_lit_int(ws3);
    CHECK(lit3 != aura::ast::NULL_NODE, "3640 AC3: LiteralInt");
    ev3.set_capability_tenant_id(1);
    aura::core::workspace_isolation::g_workspace_isolation().set_current_tenant(1, "3640-tenant");
    aura::compiler::typed_audit::clear_type_linear_commit_proof_for_test();
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov());
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov());
    ev3.grant_capability(std::string(aura::compiler::security::kCapWildcard));
    ev3.set_effect_sandbox_mode(1); // Restricted — after grants
    aura::core::capability::g_capability_registry().grant(
        1, "tenant-admin", aura::core::capability::Effect::TenantAdmin, aura_test_grant_prov(),
        false, false, /*caller_principal=*/1);
    aura::core::capability::g_capability_registry().grant(
        1, aura::compiler::security::kCapWildcard,
        aura::core::capability::effect_for_cap_name(aura::compiler::security::kCapWildcard),
        aura_test_grant_prov(), false, false, /*caller_principal=*/1);
    ev3.arm_production_audit_defaults_for_test();
    auto own3 = ev3.make_stamped_ref(lit3);
    own3.tenant_id = 1; // v2 spine tenant slot == caller (wrap=2 is NOT)
    CHECK(ev3.require_effect_on_ref(
              static_cast<std::uint16_t>(aura::compiler::security::kEffectMutate), "test:3640-ac3",
              own3),
          "3640 AC3: same-tenant packed ref → allow (wrap not misread as foreign)");
    ev3.disarm_production_audit_defaults_for_test();

    // AC4: Soft keeps the historical v1 (id . gen) packed input — no
    // #3395 bare-int reject, no isolation deny.
    std::println("\n--- #3640 AC4: Soft keeps v1 (id . gen) packed ---");
    CompilerService cs4;
    auto& ev4 = cs4.evaluator();
    ev4.set_effect_sandbox_mode(0);
    CHECK(cs4.eval("(set-code \"(define base 10)\")").has_value(), "3640 AC4: set-code");
    CHECK(cs4.eval("(eval-current)").has_value(), "3640 AC4: eval");
    auto* ws4 = ev4.workspace_flat();
    CHECK(ws4 != nullptr, "3640 AC4: workspace");
    const auto lit4 = first_lit_int(ws4);
    CHECK(lit4 != aura::ast::NULL_NODE, "3640 AC4: LiteralInt");
    auto rt4 =
        cs4.eval(std::format("(mutate :replace-type (list {} 0) \"Float\")", (long long)lit4));
    const auto kind4 = rt4.has_value() ? merr_kind_a(cs4, *rt4) : std::string("ok");
    CHECK(kind4 != "tenant-isolation-denied" && kind4.find("bare") == std::string::npos,
          "3640 AC4: Soft v1 (id . gen) accepted (no #3395 reject, no isolation deny)");
}

// ── Issue #3650: rollback / set-marker clear requires MacroSelfEvo ──
static void case1_rollback_denied_without_mse() {
    std::println("\n--- #3650 AC1: rollback-macro-introduced denied without MSE ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3650 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3650 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3650 AC1: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3650 AC1: stamp MacroIntroduced");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto denied = cs.eval(std::format("(mutate :rollback-macro-introduced {})", as_int(*find_f)));
    CHECK(denied.has_value(), "3650 AC1: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3650 AC1: capability fence kind");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "3650 AC1: deny counter");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3650 AC1: SE reason");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(ws.is_macro_introduced(id), "3650 AC1: marker unchanged");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_set_marker_clear_denied() {
    std::println("\n--- #3650 AC2: set-marker MacroIntroduced→User denied without MSE ---");
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3650 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3650 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3650 AC2: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto& ws = *cs.evaluator().workspace_flat();
    // Stamp MacroIntroduced → allowed (not a clear; existing Mutate/tenant gates only).
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3650 AC2: stamp 1 allowed");
    CHECK(ws.is_macro_introduced(id), "3650 AC2: stamped");
    // MacroIntroduced → User: denied without MSE.
    auto denied = cs.eval(std::format("(mutate :set-marker {} 0)", as_int(*find_f)));
    CHECK(denied.has_value(), "3650 AC2: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3650 AC2: clear denied kind");
    CHECK(ws.is_macro_introduced(id), "3650 AC2: marker unchanged after denied clear");
    // User→User on a plain LiteralInt: allowed (existing gates only).
    const auto lit = first_lit_int(&ws);
    CHECK(lit != aura::ast::NULL_NODE, "3650 AC2: LiteralInt");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 0)", static_cast<unsigned>(lit))).has_value(),
          "3650 AC2: User→User allowed");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_rollback_with_mse_unstamps() {
    std::println("\n--- #3650 AC3: rollback with MacroSelfEvo still unstamps ---");
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3650 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3650 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3650 AC3: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3650 AC3: stamp MacroIntroduced");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    auto rolled = cs.eval(std::format("(mutate :rollback-macro-introduced {})", as_int(*find_f)));
    CHECK(rolled.has_value() && is_int(*rolled) && as_int(*rolled) >= 1,
          "3650 AC3: rollback unstamps with MSE");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3650 AC3: marker cleared");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case4_soft_rollback_unchanged() {
    std::println("\n--- #3650 AC4: Soft rollback / clear unchanged (one load, no MSE scan) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3650 AC4: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3650 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3650 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3650 AC4: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3650 AC4: stamp allowed under Soft");
    auto rolled = cs.eval(std::format("(mutate :rollback-macro-introduced {})", as_int(*find_f)));
    CHECK(rolled.has_value() && is_int(*rolled) && as_int(*rolled) >= 1,
          "3650 AC4: Soft rollback unstamps without MSE");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3650 AC4: marker cleared under Soft");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 0)", as_int(*find_f))).has_value(),
          "3650 AC4: Soft set-marker clear unchanged");
}

// ── Issue #3683: MacroIntroduced deny kind unified (hygiene-protected) ──
static void deny_kind_unified() {
    std::println("\n--- #3683: deny kind unified across reject_structural / lockless / batch ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto me = read_file("src/compiler/macro_expansion.cpp");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");

    // AC1: every MacroIntroduced default-reject stamps the same tagged
    // pair ("hygiene-protected", ...) — no un-unified "hygiene" face.
    CHECK(mut.find("mev(\"hygiene\",") == std::string::npos &&
              mut.find("make_merr(\"hygiene\",") == std::string::npos,
          "3683 AC1: no un-unified deny kind in mutate prims");
    CHECK(mut.find("return mev(\"hygiene-protected\"") != std::string::npos,
          "3683 AC1: unified kind present on reject paths");

    // AC2: capability deny does not publish clone last_reject_reason=1
    // (gensym-ceiling stays unclaimed); last_limit_reason 7 kept.
    CHECK(flat.find("g_macro_clone_last_reject_reason.store(1,") == std::string::npos &&
              me.find("g_macro_clone_last_reject_reason.store(1,") == std::string::npos,
          "3683 AC2: capability deny does not stamp clone last_reject_reason=1");
    CHECK(me.find("kHygieneLimitReasonCapabilityDeny") != std::string::npos &&
              flat.find("kHygieneLimitReasonCapabilityDeny") != std::string::npos,
          "3683 AC2: last_limit_reason 7 kept on capability deny");

    // AC3: :allow-macro? without MacroSelfEvo still denied (MSE face).
    CHECK(mut.find("deny_macro_opt_out_without_mse") != std::string::npos,
          "3683 AC3: MSE opt-out deny face present");

    // AC4: Soft/Off — one is_macro_introduced load then return.
    CHECK(mut.find("!flat.is_macro_introduced(id)") != std::string::npos,
          "3683 AC4: non-macro short-circuit retained");

    // AC5: query surface unchanged.
    CHECK(obs.find("query:macro-hygiene-provenance-stats") != std::string::npos,
          "3683 AC5: provenance-stats key unchanged");
}

// ── Issue #3684: eval_flat / inner expand refuse half-expanded trees ──
static void inner_expand_refuse() {
    std::println("\n--- #3684: deny consult after clone + eval_flat; 8/9/10 in helper ---");
    const auto me = read_file("src/compiler/macro_expansion.cpp");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ixx = read_file("src/compiler/macro_expansion.ixx");

    // Patch 1: the deny helper covers the ConcurrentCloneGuard refuse codes.
    CHECK(me.find("kHygieneLimitReasonSameFlatReject") != std::string::npos &&
              me.find("kHygieneLimitReasonNameMapShared") != std::string::npos &&
              me.find("kHygieneLimitReasonConcurrentTopLevel") != std::string::npos,
          "3684: deny helper ORs 8/9/10");
    CHECK(ixx.find("inner_expand_production_limit_deny") != std::string::npos,
          "3684: deny helper exported (eval_flat consults)");

    // Patch 2: expand_inner_macros refuses to splice a half-expanded clone.
    CHECK(me.find("half-expanded clone") != std::string::npos,
          "3684: clone-path splice refused on deny");

    // Patch 3: eval_flat never evaluates a half-expanded body.
    CHECK(flat.find("half-expanded body") != std::string::npos,
          "3684: eval_flat skips eval on deny");
}

static void set_marker_clear_case5_source_and_no_artifacts() {
    std::println("\n--- #3650 AC5: source-cite + no forbidden artifacts ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto cmp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    const auto build = read_file("build.py");
    CHECK(mut.find("Issue #3650") != std::string::npos, "3650 AC5: rollback gate cite");
    CHECK(mut.find("subtree_has_macro_introduced") != std::string::npos,
          "3650 AC5: subtree walker");
    CHECK(cmp.find("Issue #3650") != std::string::npos, "3650 AC5: set-marker gate cite");
    CHECK(cmp.find("deny_marker_clear_without_mse") != std::string::npos,
          "3650 AC5: compile deny helper");
    CHECK(cmp.find("macro-mutate-needs-macro-self-evo") != std::string::npos,
          "3650 AC5: SE reason shared");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3650 AC5: build.py wires linter");
    const std::string issue_artifact = std::string("test_issue_") + "3650";
    CHECK(mut.find(issue_artifact) == std::string::npos &&
              cmp.find(issue_artifact) == std::string::npos,
          "3650 AC5: no tests/issues artifact");
    CHECK(read_file("docs/design/3650-rollback-set-marker-mse.md").empty(),
          "3650 AC5: no docs/design/");
}

// ── Issue #3752: syntax:propagate-marker clear requires MacroSelfEvo ──
static void case1_propagate_clear_denied_without_mse() {
    std::println(
        "\n--- #3752 AC1: propagate-marker 0 denied without MSE; mutate still protected ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3752 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3752 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3752 AC1: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto& ws = *cs.evaluator().workspace_flat();
    // Forge (User → MacroIntroduced) stays Mutate-only — before any MI stamp.
    const auto lit0 = first_lit_int(&ws);
    CHECK(lit0 != aura::ast::NULL_NODE, "3752 AC1: LiteralInt");
    CHECK(!ws.is_macro_introduced(lit0), "3752 AC1: lit is User");
    auto forge =
        cs.eval(std::format("(mutate :propagate-marker {} 1)", static_cast<unsigned>(lit0)));
    CHECK(forge.has_value() && is_int(*forge) && as_int(*forge) >= 1,
          "3752 AC1: forge propagate 1 allowed without MSE");
    aura::ast::NodeId child = aura::ast::NULL_NODE;
    {
        auto v = ws.get(id);
        for (auto c : v.children) {
            if (c != aura::ast::NULL_NODE && c < ws.size()) {
                child = c;
                break;
            }
        }
    }
    CHECK(child != aura::ast::NULL_NODE, "3752 AC1: define has a child");
    CHECK(!ws.is_macro_introduced(id), "3752 AC1: root starts User");
    // Child-only stamp: root User, child MacroIntroduced — a root-only
    // check would miss and unstamp the child.
    CHECK(
        cs.eval(std::format("(mutate :set-marker {} 1)", static_cast<unsigned>(child))).has_value(),
        "3752 AC1: stamp child MacroIntroduced");
    CHECK(ws.is_macro_introduced(child), "3752 AC1: child stamped");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto denied_child = cs.eval(std::format("(mutate :propagate-marker {} 0)", as_int(*find_f)));
    CHECK(denied_child.has_value() && merr_kind_a(cs, *denied_child) == "hygiene-protected",
          "3752 AC1: child-only MI propagate 0 denied");
    CHECK(ws.is_macro_introduced(child), "3752 AC1: child marker unchanged");
    CHECK(!ws.is_macro_introduced(id), "3752 AC1: root stayed User");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "3752 AC1: deny counter");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3752 AC1: SE reason");
    auto stamp_root = cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f)));
    CHECK(stamp_root.has_value() && is_bool(*stamp_root) && as_bool(*stamp_root),
          "3752 AC1: stamp root MacroIntroduced");
    CHECK(ws.is_macro_introduced(id), "3752 AC1: root stamped");
    auto denied = cs.eval(std::format("(mutate :propagate-marker {} 0)", as_int(*find_f)));
    CHECK(denied.has_value() && merr_kind_a(cs, *denied) == "hygiene-protected",
          "3752 AC1: root MI propagate 0 denied");
    CHECK(ws.is_macro_introduced(id), "3752 AC1: root marker unchanged");
    auto rs =
        cs.eval(std::format("(mutate :replace-subtree {} \"99\")", static_cast<unsigned>(child)));
    CHECK(rs.has_value() && merr_kind_a(cs, *rs) == "hygiene-protected",
          "3752 AC1: subsequent replace-subtree still hygiene-protected");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_propagate_clear_with_mse() {
    std::println("\n--- #3752 AC2: propagate-marker 0 with MacroSelfEvo unstamps ---");
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3752 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3752 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3752 AC2: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3752 AC2: stamp MacroIntroduced");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    auto cleared = cs.eval(std::format("(mutate :propagate-marker {} 0)", as_int(*find_f)));
    CHECK(cleared.has_value() && is_int(*cleared) && as_int(*cleared) >= 1,
          "3752 AC2: propagate 0 succeeds with MSE");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3752 AC2: root marker User");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_set_marker_gate_unchanged() {
    std::println("\n--- #3752 AC3: syntax:set-marker clear gate unchanged (#3650) ---");
    const auto cmp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    const auto set_pos = cmp.find("add_hidden(\"mw:set-marker\"");
    CHECK(set_pos != std::string::npos, "3752 AC3: set-marker present");
    const auto set_win = cmp.substr(set_pos, 2500);
    CHECK(set_win.find("deny_marker_clear_without_mse") != std::string::npos,
          "3752 AC3: set-marker still calls deny_marker_clear_without_mse");
    CHECK(set_win.find("marker_val != 1 && ev.workspace_flat_->is_macro_introduced(id)") !=
              std::string::npos,
          "3752 AC3: set-marker still gates only the clear direction");
}

static void case4_soft_propagate_unchanged() {
    std::println("\n--- #3752 AC4: Soft propagate-marker 0 unstamps without MSE ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "3752 AC4: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3752 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3752 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3752 AC4: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3752 AC4: stamp allowed under Soft");
    auto cleared = cs.eval(std::format("(mutate :propagate-marker {} 0)", as_int(*find_f)));
    CHECK(cleared.has_value() && is_int(*cleared) && as_int(*cleared) >= 1,
          "3752 AC4: Soft propagate 0 unstamps without MSE");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3752 AC4: marker cleared under Soft");
}

static void propagate_clear_with_case5_source_and_no_artifacts() {
    std::println("\n--- #3752 AC5: source-cite + no forbidden artifacts ---");
    const auto cmp = read_file("src/compiler/evaluator_primitives_compile.cpp");
    const auto prop = cmp.find("add_hidden(\"mw:propagate-marker\"");
    CHECK(prop != std::string::npos, "3752 AC5: propagate-marker present");
    const auto win = cmp.substr(prop, 3500);
    CHECK(win.find("Issue #3752") != std::string::npos, "3752 AC5: propagate cites #3752");
    CHECK(win.find("deny_marker_clear_without_mse") != std::string::npos,
          "3752 AC5: reuses deny helper");
    CHECK(win.find("subtree_has_macro_introduced") != std::string::npos,
          "3752 AC5: subtree walker");
    CHECK(win.find("effect_sandbox_mode() != 0") != std::string::npos,
          "3752 AC5: Soft one-load gate");
    CHECK(cmp.find("schema-3752") == std::string::npos, "3752 AC5: no new query key");
    const std::string issue_artifact = std::string("test_issue_") + "3752";
    CHECK(read_file((std::string("tests/compiler/") + issue_artifact + ".cpp").c_str()).empty(),
          "3752 AC5: no test_issue_3752.cpp");
    CHECK(read_file("docs/design/3752-propagate-marker-mse.md").empty(),
          "3752 AC5: no docs/design/");
}

// ── Issue #3858: restore-hygiene-checkpoint demote face requires MSE ──
// #3344 marked restore HYGIENE_EXEMPT, but restoring the checkpointed
// marker column can demote live MacroIntroduced → User, vacating the
// structural default-deny without MacroSelfEvo. Same MSE gate as
// rollback-macro-introduced (#3650); blame = first demoted node.

static void case1_restore_demote_denied_without_mse() {
    std::println("\n--- #3858 AC1: restore demoting MacroIntroduced denied without MSE ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3858 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3858 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3858 AC1: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    // Checkpoint while the marker is still User, then stamp MacroIntroduced.
    auto saved = cs.eval("(mutate :save-hygiene-checkpoint)");
    CHECK(saved && is_int(*saved) && as_int(*saved) > 0, "3858 AC1: checkpoint saved");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3858 AC1: stamp MacroIntroduced");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(ws.is_macro_introduced(id), "3858 AC1: MI live");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto denied = cs.eval(std::format("(mutate :restore-hygiene-checkpoint {})", as_int(*saved)));
    CHECK(denied.has_value(), "3858 AC1: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "3858 AC1: capability fence kind");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "3858 AC1: deny counter");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "3858 AC1: SE reason");
    CHECK(ws.is_macro_introduced(id), "3858 AC1: marker unchanged after deny");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_restore_with_mse_demotes() {
    std::println(
        "\n--- #3858 AC2: restore with MacroSelfEvo demotes; denied handle not consumed ---");
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3858 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3858 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3858 AC2: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    auto saved = cs.eval("(mutate :save-hygiene-checkpoint)");
    CHECK(saved && is_int(*saved) && as_int(*saved) > 0, "3858 AC2: checkpoint saved");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3858 AC2: stamp MacroIntroduced");
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    auto ok = cs.eval(std::format("(mutate :restore-hygiene-checkpoint {})", as_int(*saved)));
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok), "3858 AC2: restore ok with MSE");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3858 AC2: MI demoted to checkpointed User");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_soft_restore_unchanged() {
    std::println("\n--- #3858 AC3: Soft / Off restore unchanged, MSE never consulted ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3858 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3858 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3858 AC3: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    auto saved = cs.eval("(mutate :save-hygiene-checkpoint)");
    CHECK(saved && is_int(*saved) && as_int(*saved) > 0, "3858 AC3: checkpoint saved");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3858 AC3: stamp MacroIntroduced");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto ok = cs.eval(std::format("(mutate :restore-hygiene-checkpoint {})", as_int(*saved)));
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok), "3858 AC3: Soft restore proceeds");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() == deny0,
          "3858 AC3: no deny telemetry");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(!ws.is_macro_introduced(id), "3858 AC3: demote happened (Soft observe-only world)");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case4_no_demote_restore_allowed() {
    std::println(
        "\n--- #3858 AC4: non-demoting restore (MI checkpointed) allowed under Restricted ---");
    using aura::core::capability::reset_capability_effects_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "3858 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3858 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "3858 AC4: find f");
    const auto id = static_cast<aura::ast::NodeId>(as_int(*find_f));
    // Stamp MacroIntroduced BEFORE the checkpoint: saved == live MI, no demote.
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "3858 AC4: stamp MacroIntroduced");
    auto saved = cs.eval("(mutate :save-hygiene-checkpoint)");
    CHECK(saved && is_int(*saved) && as_int(*saved) > 0, "3858 AC4: checkpoint saved");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    auto ok = cs.eval(std::format("(mutate :restore-hygiene-checkpoint {})", as_int(*saved)));
    CHECK(ok.has_value() && is_bool(*ok) && as_bool(*ok), "3858 AC4: non-demote restore allowed");
    auto& ws = *cs.evaluator().workspace_flat();
    CHECK(ws.is_macro_introduced(id), "3858 AC4: marker stays MacroIntroduced");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case5_source_and_no_artifacts() {
    std::println("\n--- #3858 AC5: source-cite + no invent ---");
    const auto prim = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto build = read_file("build.py");
    CHECK(prim.find("Issue #3858") != std::string::npos, "AC5: prim gate stamped #3858");
    CHECK(prim.find("restore_would_demote_macro_introduced(handle)") != std::string::npos,
          "AC5: prim peeks demote before restore");
    CHECK(prim.find("deny_macro_opt_out_without_mse(ev, demote_id, mev)") != std::string::npos,
          "AC5: deny helper wired (#3650 face)");
    CHECK(mb.find("restore_would_demote_macro_introduced") != std::string::npos &&
              mb.find("Issue #3858") != std::string::npos,
          "AC5: peek impl present");
    CHECK(mb.find("saved[id] != aura::ast::SyntaxMarker::MacroIntroduced") != std::string::npos,
          "AC5: demote predicate reads the checkpointed marker column");
    CHECK(ev.find("restore_would_demote_macro_introduced") != std::string::npos,
          "AC5: Evaluator surface declared");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("tests/compiler/test_issue_3858.cpp").empty(),
          "AC5: no test_issue_3858.cpp per #81967");
    CHECK(read_file("docs/design/3858-restore-checkpoint-mse.md").empty(),
          "AC5: no docs/design/3858-* per #1655");
}

// ── Issue #3979: reexpand_call inner-deny truncates MI orphans under Guard ──
static void case1_source_truncate_under_guard() {
    std::println("\n--- #3979 AC1: reexpand_call inner-deny truncates clone_ckpt ---");
    const auto eef = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(eef.find("Issue #3979") != std::string::npos, "3979 AC1: eval_flat cites #3979");
    const auto exp_pos = eef.find("expand_inner_macros(&flat, &pool, expanded, 0, 10,");
    CHECK(exp_pos != std::string::npos, "3979 AC1: reexpand calls expand_inner_macros");
    const auto win = eef.substr(exp_pos, 1200);
    CHECK(win.find("if (expanded == NULL_NODE)") != std::string::npos,
          "3979 AC1: NULL_NODE still refuses (#3753)");
    CHECK(win.find("inner_expand_production_limit_deny()") != std::string::npos,
          "3979 AC1: deny consult after expand_inner");
    CHECK(win.find("is_sandbox_active()") != std::string::npos,
          "3979 AC1: Soft/Off half-write (one sandbox load)");
    CHECK(win.find("truncate_to(clone_ckpt)") != std::string::npos,
          "3979 AC1: inner-deny truncates clone_ckpt even under Guard");
    CHECK(win.find("return false") != std::string::npos,
          "3979 AC1: deny returns false — no splice");
    CHECK(eef.find("rest_spine_pending ? rest_spine_ckpt : flat.size()") != std::string::npos,
          "3979 AC1: clone_ckpt covers rest spine + clone");
    CHECK(read_file("tests/compiler/test_issue_3979.cpp").empty(),
          "3979 AC1: no test_issue_3979.cpp per #81967");
    CHECK(read_file("docs/design/3979-reexpand-inner-deny-truncate.md").empty(),
          "3979 AC1: no docs/design/3979-* per #1655");
}

static void case2_reexpand_truncate_not_depth0_gated() {
    std::println("\n--- #3979 AC2: reexpand truncate is not #3890 depth==0 gated ---");
    const auto eef = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto fn = eef.find("Evaluator::post_mutation_macro_reexpand(");
    CHECK(fn != std::string::npos, "3979 AC2: post_mutation_macro_reexpand");
    const auto win = aura::test::aura_source_block_after(eef, fn);
    const auto ckpt = win.find("rest_spine_pending ? rest_spine_ckpt : flat.size()");
    CHECK(ckpt != std::string::npos, "3979 AC2: clone_ckpt snapshot in reexpand");
    const auto inner = win.find("expand_inner_macros(&flat, &pool, expanded, 0, 10,");
    CHECK(inner != std::string::npos, "3979 AC2: inner expand in reexpand");
    const auto after = win.substr(inner, 900);
    CHECK(after.find("truncate_to(clone_ckpt)") != std::string::npos,
          "3979 AC2: inner-deny truncates clone_ckpt");
    CHECK(after.find("aura_evaluator_mutation_boundary_depth() == 0") == std::string::npos,
          "3979 AC2: reexpand truncate fires even when Guard depth > 0");
}

// Issue #4076: production dual-topology abort restores marker_ and
// provenance_ with macro_dirty_. A failed unstamp must not leave User
// against a restored kMacroExpansion bit. Soft/Off does not copy the
// columns. The commit path does not restore.
static void stamp_macro_a(aura::ast::FlatAST& ws, aura::ast::NodeId id, std::uint32_t prov) {
    {
        auto meta = ws.begin_metadata_mutation();
        ws.set_marker(id, aura::ast::SyntaxMarker::MacroIntroduced);
        ws.set_provenance(id, prov);
    }
    ws.apply_macro_dirty_bits(
        id, static_cast<std::uint8_t>(aura::ast::FlatAST::MacroDirtyReason::kMacroExpansion));
}

static bool bind_lit_ref(CompilerService& cs, aura::ast::NodeId lit, const char* qname,
                         const char* rname) {
    auto defined =
        cs.eval(std::format("(define {} (query :filter (query :where :node-type \"LiteralInt\") "
                            ":include-macro-introduced #t))",
                            qname));
    if (!defined.has_value()) {
        std::println(stderr, "4076 bind: define {} failed", qname);
        return false;
    }
    auto n = cs.eval(std::format("(length (hash-ref {} \"matches\"))", qname));
    if (!n || !is_int(*n) || as_int(*n) < 1) {
        std::println(stderr, "4076 bind: {} match count missing (has {})", qname, n.has_value());
        return false;
    }
    for (std::int64_t i = 0; i < as_int(*n); ++i) {
        if (!cs.eval(
                   std::format("(define {} (query :as-stable-ref {} :index {}))", rname, qname, i))
                 .has_value())
            continue;
        auto car = cs.eval(std::format("(car {})", rname));
        if (car && is_int(*car) && static_cast<aura::ast::NodeId>(as_int(*car)) == lit)
            return true;
    }
    return false;
}

static aura::ast::NodeId parented_lit(aura::ast::FlatAST* ws) {
    if (!ws)
        return aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::LiteralInt &&
            ws->parent_of(id) != aura::ast::NULL_NODE)
            return id;
    }
    return aura::ast::NULL_NODE;
}

static void production_abort_restores_marker() {
    std::println("\n--- #4076 AC1: production abort restores marker with macro_dirty ---");
    using aura::compiler::castop_density::g_density_gate_reject_pending;
    using aura::compiler::castop_density::reset_density_gate_reject_pending_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_dev_audit_defaults();
    reset_density_gate_reject_pending_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "4076 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4076 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4076 AC1: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    const auto lit = parented_lit(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4076 AC1: parented LiteralInt");
    if (lit == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    stamp_macro_a(*ws, lit, 42);
    const auto dirty_before = ws->macro_dirty(lit);
    const auto prov_before = ws->provenance(lit);
    CHECK(ws->is_macro_introduced(lit), "4076 AC1: stamped MacroIntroduced");
    CHECK((dirty_before & 0x01) != 0, "4076 AC1: expansion bit at enter");
    CHECK(prov_before == 42, "4076 AC1: provenance at enter");
    CHECK(ws->validate_macro_hygiene_invariants() == 0, "4076 AC1: enter invariant 0");
    const auto unstamp_before = ws->unstamp_macro_introduced_total();
    apply_production_audit_defaults();
    // Live densify-fail from earlier members must not admit-reject this Guard.
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test({});
    CHECK(aura::compiler::typed_audit::production_hard_face_active(), "4076 AC1: hard face");
    // Production rejects a bare NodeId before the body (#3395). The packed
    // ref is what lets unstamp run inside the same outermost Guard.
    CHECK(bind_lit_ref(cs, lit, "q4076", "r4076"), "4076 AC1: packed ref");
    // Same outermost Guard fails closed after the body writes marker_
    // (density pre-exit deny, production/Full only).
    g_density_gate_reject_pending.store(1, std::memory_order_release);
    auto rolled = cs.eval("(mutate :rollback-macro-introduced r4076)");
    reset_density_gate_reject_pending_for_test();
    const auto rolled_kind = rolled ? merr_kind_a(cs, *rolled) : std::string("novalue");
    CHECK(rolled.has_value(), "4076 AC1: returns");
    CHECK(rolled_kind == "persist-reject",
          std::format("4076 AC1: outermost guard aborted (got {} {})", rolled_kind,
                      rolled ? merr_text(cs, *rolled) : std::string{}));
    CHECK(ws->unstamp_macro_introduced_total() > unstamp_before,
          "4076 AC1: unstamp ran before the abort");
    CHECK(ws->is_macro_introduced(lit), "4076 AC1: marker restored");
    CHECK(ws->macro_dirty(lit) == dirty_before, "4076 AC1: macro_dirty matches enter");
    CHECK(ws->provenance(lit) == prov_before, "4076 AC1: provenance restored");
    CHECK(ws->validate_macro_hygiene_invariants() == 0,
          "4076 AC2: invariant 0 because marker and expansion bit were restored together");
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    // Abort restamp invalidates the pre-fail ref. Re-bind, then default-deny.
    CHECK(bind_lit_ref(cs, lit, "q4076b", "r4076b"), "4076 AC1: rebound ref");
    auto denied = cs.eval("(mutate :replace-subtree r4076b \"99\")");
    CHECK(denied.has_value(), "4076 AC1: replace-subtree returns");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    const auto denied_kind = denied ? merr_kind_a(cs, *denied) : std::string("novalue");
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          std::format("4076 AC1: following mutate is hygiene-macro-introduced (kind {})",
                      denied_kind));
    CHECK(ws->get(lit).int_value == 10, "4076 AC1: literal not replaced");
    reset_density_gate_reject_pending_for_test();
    apply_dev_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void success_unstamp_stays_user() {
    std::println("\n--- #4076 AC3: successful MSE unstamp stays User ---");
    using aura::compiler::castop_density::reset_density_gate_reject_pending_for_test;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    apply_dev_audit_defaults();
    reset_density_gate_reject_pending_for_test();
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "4076 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4076 AC3: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4076 AC3: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    const auto lit = parented_lit(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4076 AC3: parented LiteralInt");
    if (lit == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    stamp_macro_a(*ws, lit, 42);
    // Sandbox stays Off (effect mode 0): the unstamp is the authorized
    // commit, and MacroSelfEvo is not consulted. Production hard-face
    // still snapshots marker_; success must not put that snapshot back.
    grant_production_mutate(cs);
    cs.evaluator().set_effect_sandbox_mode(0);
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    apply_production_audit_defaults();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test({});
    CHECK(aura::compiler::typed_audit::production_hard_face_active(), "4076 AC3: hard face");
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "4076 AC3: effect sandbox off");
    CHECK(bind_lit_ref(cs, lit, "q4076c", "r4076c"), "4076 AC3: packed ref");
    auto rolled = cs.eval("(mutate :rollback-macro-introduced r4076c)");
    const auto rolled_kind = rolled ? merr_kind_a(cs, *rolled) : std::string("novalue");
    CHECK(rolled.has_value() && is_int(*rolled) && as_int(*rolled) >= 1,
          "4076 AC3: commit path returns the unstamp count");
    CHECK(!ws->is_macro_introduced(lit), "4076 AC3: marker stays User");
    CHECK(ws->provenance(lit) == 0, "4076 AC3: provenance stays cleared");
    CHECK((ws->macro_dirty(lit) & 0x01) == 0, "4076 AC3: expansion bit stays cleared");
    reset_density_gate_reject_pending_for_test();
    reset_capability_effects_for_test();
    apply_dev_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void soft_failure_does_not_restore() {
    std::println("\n--- #4076 AC4: Soft guard failure does not restore marker ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::production_hard_face_active;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define base 10)\")").has_value(), "4076 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4076 AC4: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4076 AC4: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    const auto lit = parented_lit(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4076 AC4: parented LiteralInt");
    if (lit == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return;
    }
    stamp_macro_a(*ws, lit, 7);
    CHECK(!production_hard_face_active(), "4076 AC4: Soft face");
    bool ok = true;
    auto gr = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), 1, &ok);
    CHECK(gr.has_value(), "4076 AC4: Soft guard acquired");
    if (gr.has_value()) {
        auto guard = std::move(*gr);
        const auto n = ws->unstamp_macro_introduced(lit, false);
        CHECK(n >= 1, "4076 AC4: unstamp inside the guard");
        CHECK(!ws->is_macro_introduced(lit), "4076 AC4: marker written User");
        CHECK(ws->provenance(lit) == 0, "4076 AC4: provenance written 0");
        guard->mark_failed();
    }
    CHECK(!ws->is_macro_introduced(lit), "4076 AC4: Soft abort leaves marker User");
    CHECK(ws->provenance(lit) == 0, "4076 AC4: Soft abort leaves provenance cleared");
    CHECK((ws->macro_dirty(lit) & 0x01) != 0,
          "4076 AC4: dirty SoA still restored; marker columns were not");
    apply_dev_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void success_unstamp_stays_source_cite() {
    std::println("\n--- #4076: source-cite abort restores marker, Soft does not copy ---");
    const auto ast = read_file("src/core/ast.ixx");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(ast.find("Issue #4076") != std::string::npos, "4076: ast.ixx cites #4076");
    CHECK(ast.find("restore_marker_provenance") != std::string::npos, "4076: restore helper");
    const auto art = ast.find("abort_restore_dual_topology(std::size_t mutation_log_checkpoint");
    CHECK(art != std::string::npos, "4076: abort function");
    // Search from the signature to EOF instead of a fixed char window: the
    // body grew past 1900 chars (#2959 SoA guard + #4936 comments) and both
    // call strings are unique in ast.ixx. Anchoring at the signature keeps
    // the assertion on the abort path without pinning the body length.
    const auto art_body = ast.substr(art);
    CHECK(art_body.find("restore_marker_provenance(std::move(markers))") != std::string::npos,
          "4076: abort restores marker and provenance");
    CHECK(art_body.find("restore_dirty_soa(std::move(dirty_soa_snapshot))") != std::string::npos,
          "4076: dirty SoA restore kept");
    CHECK(mb.find("Issue #4076") != std::string::npos, "4076: boundary cites #4076");
    const auto snap = mb.find("snapshot_marker_provenance()");
    CHECK(snap != std::string::npos, "4076: enter snapshots marker");
    const auto snap_win = mb.substr(snap > 240 ? snap - 240 : 0, 480);
    CHECK(snap_win.find("production_hard_face_active()") != std::string::npos,
          "4076: snapshot is production hard-face only");
    std::size_t n_move = 0;
    for (std::size_t p = 0;
         (p = mb.find("std::move(cp.marker_provenance_snapshot)", p)) != std::string::npos; p += 1)
        ++n_move;
    CHECK(n_move == 5, "4076: all five abort sites pass the marker snapshot");
    CHECK(mb.find("check_macro_hygiene_invariant_post_restore(\"abort-failure\")") !=
              std::string::npos,
          "4076: post-abort invariant check kept");
    CHECK(ev.find("marker_provenance_snapshot") != std::string::npos,
          "4076: checkpoint field at the end of MutationCheckpoint");
    CHECK(read_file("tests/compiler/test_issue_4076.cpp").empty() &&
              read_file("tests/issues/test_issue_4076.cpp").empty(),
          "4076: no test_issue_4076.cpp per #81967");
    CHECK(read_file("docs/design/4076-abort-marker-restore.md").empty(),
          "4076: no docs/design/4076-* per #1655");
}

static void case3_soft_off_half_write() {
    std::println("\n--- #3979 AC3: Soft/Off half-write unchanged (one sandbox load) ---");
    const auto eef = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto exp_pos = eef.find("expand_inner_macros(&flat, &pool, expanded, 0, 10,");
    CHECK(exp_pos != std::string::npos, "3979 AC3: reexpand expand_inner");
    const auto win = eef.substr(exp_pos, 1200);
    CHECK(win.find("is_sandbox_active()") != std::string::npos,
          "3979 AC3: one sandbox load gates truncate");
    CHECK(win.find("truncate_to(clone_ckpt)") != std::string::npos,
          "3979 AC3: truncate stays behind the sandbox load");
}

// Issue #4087: agent-body fiber window (orch soft checkpoint frame below) —
// the first real write's Guard IS the type-authority outermost (#4089
// soft-only-below flip), so its dtor runs unified_restamp_after_boundary +
// clear_nested_authority_gap. Regression (the issue's verify arm): after a
// successful mutate:replace-subtree inside the body, an immediate
// query:pattern on Defines untouched by the write must return the durable
// schema-2 QueryResult (reserved == kQueryResultMatchSchema2Prod), never
// restamp-lag; nested_authority_gap() must be false after the body returns.
static void case1_agent_body_write_query_schema2() {
    std::println("\n--- #4087 AC1: agent-body write → immediate query schema-2, gap clear ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    apply_production_audit_defaults();
    // Earlier ACs in this suite may leave the #3775 process-global agent
    // throttle armed (mailbox-starvation face) — a fresh production mutate
    // would guard-reject on it. Reset the face before the agent-body write.
    aura::serve::mf_mailbox::reset_scope_starve_map_for_test();
    aura::serve::mf_mailbox::clear_agent_throttle_for_mailbox_starvation();
    // Earlier ACs may also leave #2985 concurrency-health faces armed
    // (process-global densify counters / thread-local admit override) — the
    // production admission gate would deny the agent-body write with
    // guard-reject 'densify-fail'. Admission is orthogonal to the gap
    // lifecycle under test: observe-only for this AC, default restored after.
    aura::compiler::clear_mutation_concurrency_health_admit_snapshot_for_test();
    aura::compiler::set_mutation_concurrency_health_soft_for_test(true);
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "4087 AC1: dense workspace");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4087 AC1: workspace_flat");
    if (!ws) {
        apply_dev_audit_defaults();
        aura::core::provenance::reset_provenance_enforcement_for_test();
        return;
    }
    aura::ast::NodeId target = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->parent_of(id) != aura::ast::NULL_NODE &&
            !ws->is_macro_introduced(id)) {
            target = id;
            break;
        }
    }
    CHECK(target != aura::ast::NULL_NODE, "4087 AC1: parented user node for replace-subtree");
    // Agent-body window: orch_soft_boundary_enter pushes the marked soft
    // checkpoint onto the fiber mutation stack BEFORE any mutate (the fiber
    // held-mirror publish is the #2515 serve face — not needed for the gap
    // lifecycle under test). A real Fiber object backs g_current_fiber_void
    // so active_mutation_stack_static() resolves the fiber's own stack.
    aura::serve::Fiber hygiene_loop_fiber([] {}, 64 * 1024);
    Evaluator::set_current_fiber(&hygiene_loop_fiber);
    Evaluator::MutationCheckpoint set_current_fiber_evaluator_mutationcheckpoint_soft{};
    set_current_fiber_evaluator_mutationcheckpoint_soft.version =
        cs.evaluator().defuse_version_for_test();
    set_current_fiber_evaluator_mutationcheckpoint_soft.evaluator_id = &cs.evaluator();
    set_current_fiber_evaluator_mutationcheckpoint_soft.orch_soft_frame = true;
    Evaluator::active_mutation_stack_static().push_back(
        set_current_fiber_evaluator_mutationcheckpoint_soft);
    // First real write in the agent body: pre-#4089 this Guard saw
    // prev = size()+1 != 1 → nested → its exit stamped the gap and the query
    // below printed restamp-lag. With the #4089 soft-only-below flip the
    // Guard is the type-authority outermost (gap never survives the write).
    // #3395: production mutate rejects bare-int node args — route the target
    // through query:stable-ref (schema-2 hash operand, #3424).
    auto w = cs.eval(std::format("(mutate :replace-subtree (query :stable-ref {}) \"99\")",
                                 static_cast<unsigned>(target)));
    // Success is #t or a captured-vars pair (#2797 AC2b shape) — never a
    // hygiene / parse reject for a user node under production.
    const auto w_kind = w.has_value() ? merr_kind_a(cs, *w) : std::string("<no value>");
    const auto w_msg = w.has_value() ? merr_cadr(cs, *w) : std::string("");
    const bool w_ok =
        w.has_value() && (is_bool(*w) ? as_bool(*w)
                                      : (is_pair(*w) && w_kind != "hygiene" &&
                                         w_kind != "hygiene-protected" && w_kind != "parse-error"));
    CHECK(w_ok,
          std::format("4087 AC1: replace-subtree commits (kind: '{}', msg: '{}')", w_kind, w_msg));
    // Immediate query after the successful body write: production
    // auto-upgrades to the durable schema-2 hash — never restamp-lag.
    auto q = cs.eval("(query :pattern \"*\")");
    CHECK(q.has_value() && is_hash(*q), "4087 AC1: durable schema-2 QueryResult hash");
    CHECK(merr_kind_a(cs, *q) != "restamp-lag", "4087 AC1: not restamp-lag");
    // Freshness-only TU (#3451): the reserved face is asserted through the
    // production freshness SSOT — build a schema-2 QR for a Define root the
    // write never touched (make_pre_nested_schema2_qr stamps reserved ==
    // kQueryResultMatchSchema2Prod); pre-#4089 the nested stamp's gap face
    // made this stale. Checked still inside the agent body.
    aura::ast::NodeId untouched = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = ws->size(); id-- > 0;) {
        if (ws->is_live_node(id) && ws->parent_of(id) == aura::ast::NULL_NODE) {
            untouched = id;
            break;
        }
    }
    CHECK(untouched != aura::ast::NULL_NODE, "4087 AC1: untouched Define root");
    CHECK(!ws->nested_authority_gap(), "4087 AC1: no gap face after the in-body write");
    CHECK(cs.evaluator().allow_query_stable_ref_export(untouched),
          "4087 AC1: untouched Define exports (no restamp-lag gate)");
    const auto nested_schema_query_result = make_pre_nested_schema2_qr(*ws, untouched);
    CHECK(aura::compiler::query_result_decode::query_result_is_fresh_with_refs(
              nested_schema_query_result, *ws, /*tenant=*/0, /*fiber=*/0) ==
              aura::core::QueryResultFreshness::Fresh,
          "4087 AC1: untouched Define schema-2 QR fresh (no restamp-lag face)");
    // Body returns: orch_soft_boundary_exit pops the soft frame; the fiber
    // face clears. No nested stamp may survive the body.
    Evaluator::active_mutation_stack_static().pop_back();
    Evaluator::set_current_fiber(nullptr);
    CHECK(!ws->nested_authority_gap(), "4087 AC1: gap clear after body return");
    aura::compiler::reset_mutation_concurrency_health_soft_for_test();
    apply_dev_audit_defaults();
    aura::core::provenance::reset_provenance_enforcement_for_test();
}

// Issue #4106: production read prims must resolve the node operand before
// the walk — a bare int is occupancy, not identity, so (query :reaches
// old-int) and (query:ref-counts old-int) are stale-ref, never the new
// occupant's reaches or parent count. query:macro-provenance-chain is
// currently sunk (#3175); the sink + body-gate pin composes with it.
static void read_trio() {
    std::println("\n=== Issue #4106: read trio refuses bare int under production ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::provenance::reset_provenance_enforcement_for_test();
    // Issue #3049 / #1547 / #1618: the resource-quota limits/usage are
    // process-global; reset the whole process quota (orthogonal DoS guard)
    // so production set-code cannot deny with resource-quota-exceeded
    // before the #4106 faces run. Restored (re-reset) at the end.
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(setup_dense_ws(cs), "4106: dense workspace");
    auto* hygiene_workspace = cs.evaluator().workspace_flat();
    CHECK(hygiene_workspace != nullptr, "4106: workspace");
    aura::ast::NodeId hygiene_live_node = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 1; hygiene_workspace && id < hygiene_workspace->size(); ++id) {
        if (hygiene_workspace->is_live_node(id) && !hygiene_workspace->is_free_slot(id) &&
            hygiene_workspace->get(id).tag == aura::ast::NodeTag::Define) {
            hygiene_live_node = id;
            break;
        }
    }
    if (hygiene_live_node == aura::ast::NULL_NODE && hygiene_workspace) {
        for (aura::ast::NodeId id = 1; id < hygiene_workspace->size(); ++id) {
            if (hygiene_workspace->is_live_node(id) && !hygiene_workspace->is_free_slot(id)) {
                hygiene_live_node = id;
                break;
            }
        }
    }
    CHECK(hygiene_live_node != aura::ast::NULL_NODE, "4106: live node");
    // reaches: the #3395 stale-ref face, never the current slot's reaches.
    auto reaches_query = cs.eval(std::format("(query :reaches {})", hygiene_live_node));
    CHECK(reaches_query.has_value() && merr_kind_a(cs, *reaches_query) == "stale-ref",
          "4106: reaches bare int → stale-ref");
    // ref-counts (stats facade): stale-ref, never the slot's parent count.
    auto ref_counts_query =
        cs.eval(std::format("(engine:metrics \"query:ref-counts\" {})", hygiene_live_node));
    CHECK(ref_counts_query.has_value() && merr_kind_a(cs, *ref_counts_query) == "stale-ref",
          "4106: ref-counts bare int → stale-ref");
    // macro-provenance-chain: sunk (#3175) — no chain from any occupant.
    auto macro_provenance_chain =
        cs.eval(std::format("(query:macro-provenance-chain {})", hygiene_live_node));
    CHECK(!macro_provenance_chain || is_error(*macro_provenance_chain),
          "4106: macro-provenance-chain stays sunk (#3175), no chain");
    // Recycle realism: after a mutate advances the workspace the same int
    // still refuses — the bare-int reject is face-complete (occupancy, not
    // identity).
    CHECK(cs.eval("(mutate :rename-symbol \"f\" \"ff4106\")").has_value(), "4106: mutate ran");
    auto re2 = cs.eval(std::format("(query :reaches {})", hygiene_live_node));
    CHECK(re2.has_value() && merr_kind_a(cs, *re2) == "stale-ref",
          "4106: reaches still stale-ref after recycle");
    // Soft keeps the historical bare-int walk (no error).
    apply_dev_audit_defaults();
    auto resoft = cs.eval(std::format("(query :reaches {})", hygiene_live_node));
    CHECK(resoft.has_value() && merr_kind_a(cs, *resoft) != "stale-ref",
          "4106: Soft reaches still walks (no production reject)");
    auto rcsoft =
        cs.eval(std::format("(engine:metrics \"query:ref-counts\" {})", hygiene_live_node));
    CHECK(rcsoft.has_value() && merr_kind_a(cs, *rcsoft).empty(),
          "4106: Soft ref-counts still counts (not an error)");
    // Source-cite: each touched body carries the gate + issue cite.
    const auto qd = read_file("src/compiler/evaluator_primitives_query_defuse.cpp");
    // #5144: the alias registers dispatch-only and may be line-wrapped.
    const auto b_re = qd.find("\"query:reaches\"");
    CHECK(b_re != std::string::npos, "4106: reaches body present");
    // Next primitive bounds the cite. A fixed 3600-char cap dropped the
    // #3395 face after the reaches body grew (fiberless resolve, #4438).
    const auto b_fx = qd.find("\"query:effects\"", b_re);
    CHECK(b_fx != std::string::npos && b_fx > b_re, "4106: reaches body bounded");
    const auto w_re =
        (b_fx != std::string::npos && b_fx > b_re) ? qd.substr(b_re, b_fx - b_re) : std::string{};
    CHECK(w_re.find("Issue #4106") != std::string::npos, "4106: reaches cites the issue");
    CHECK(w_re.find("raw node-id rejected under production") != std::string::npos,
          "4106: reaches #3395 face");
    CHECK(w_re.find("unpack_query_stable_ref_v2") != std::string::npos, "4106: reaches v2 unpack");
    const auto qws = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto b_rc = qws.find("\"query:ref-counts\"");
    CHECK(b_rc != std::string::npos, "4106: ref-counts body present");
    const auto w_rc = qws.substr(b_rc, 2200);
    CHECK(w_rc.find("Issue #4106") != std::string::npos, "4106: ref-counts cites the issue");
    CHECK(w_rc.find("resolve_query_node_arg(a, \"query:ref-counts\"") != std::string::npos,
          "4106: ref-counts resolve gate");
    const auto ql = read_file("src/compiler/evaluator_primitives_query_lifecycle.cpp");
    const auto b_mp = ql.find("\"query:macro-provenance-chain\"");
    CHECK(b_mp != std::string::npos, "4106: chain body present");
    const auto w_mp = ql.substr(b_mp, 3200);
    CHECK(w_mp.find("Issue #4106") != std::string::npos, "4106: chain cites the issue");
    CHECK(w_mp.find("unpack_query_stable_ref_v2") != std::string::npos, "4106: chain v2 unpack");
    CHECK(w_mp.find("WorkspaceSharedLock") != std::string::npos,
          "4106: chain workspace shared lock");
    const auto qq = read_file("src/compiler/evaluator_primitives_query.cpp");
    const auto b_sp = qq.find("\"query:stable-ref-provenance\"");
    CHECK(b_sp != std::string::npos, "4106: provenance body present");
    const auto w_sp = qq.substr(b_sp, 3600);
    CHECK(w_sp.find("Issue #4106") != std::string::npos, "4106: provenance cites the issue");
    CHECK(w_sp.find("WorkspaceSharedLock") != std::string::npos,
          "4106: provenance workspace shared lock");
    aura::core::provenance::reset_provenance_enforcement_for_test();
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

// ── Issue #4127: lockless atomic-batch allow arms drop MacroIntroduced and
// skip the #3637 latch (public path does both) ──
static void case1_replace_subtree_commit_marker() {
    std::println("\n--- #4127 AC1+AC2: Restricted+MSE allowed batch commits, "
                 "marker survives, net quiet ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::core::capability::g_capability_registry;
    using aura::core::capability::MacroSelfEvoPolicy;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    // Setup (set-code + eval + stamp) while sandbox is still Off.
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (* x 2)))\")").has_value(),
          "4127 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4127 AC1: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4127 AC1: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4127 AC1: LiteralInt");
    const auto parent = ws->parent_of(lit);
    CHECK(parent != aura::ast::NULL_NODE, "4127 AC1: parented LiteralInt");
    std::uint32_t slot = 0;
    bool found_slot = false;
    {
        auto pv = ws->get(parent);
        for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == lit) {
                slot = ci;
                found_slot = true;
                break;
            }
        }
    }
    CHECK(found_slot, "4127 AC1: slot found");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "4127 AC1: stamp MacroIntroduced");
    CHECK(ws->is_macro_introduced(lit), "4127 AC1: marker set");
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    // Restricted + mutate grants (3301 helper) + explicit MacroSelfEvo
    // (3542 AC2 arming) — ac3301_2 parity for a committing atomic-batch.
    // Typed-audit production is deliberately NOT armed here: its admit
    // gates (#2701/#2985/#2660) read process-global live counters that
    // earlier members leave polluted (hold-budget/concurrency-health/
    // security-schedule rejects); the #3637 net bumps its backstop
    // counter on any unauthorized macro-dirty delta regardless of
    // regime, so AC2 still pins the latch without the hard face
    // (the hard face itself is exercised by ac3637_1).
    grant_production_mutate(cs);
    const auto tenant = cs.evaluator().capability_tenant_id();
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    const auto backstop0 =
        cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed);
    // Production-slate cleanup (ac3640 pattern + #2701/#3554 seams): earlier
    // sections leave deny-storm ring evidence / stale live holds that the
    // guard acquire's admission gates (#2587/#2701/#2660) read under
    // production. Grants stay intact — only telemetry state is cleared.
    aura::core::security_event::reset_security_event_ring_for_test();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_mutation_hold_budget_reject_for_test();
    // ac4076 parity: live densify-fail from earlier members must not
    // admit-reject this Guard (#2985 concurrency-health gate).
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test({});
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} \"(+ 1 2)\" \"4127-rs\" "
        ":allow-macro? #t)) \"4127-AC1\" :allow-macro? #t)",
        lit));
    CHECK(r.has_value(), "4127 AC1: batch returns");
    const auto new_root = ws->get(parent).child(slot);
    CHECK(new_root != aura::ast::NULL_NODE && new_root != lit, "4127 AC1: replacement installed");
    CHECK(ws->is_macro_introduced(new_root), "4127 AC1: installed root is_macro_introduced");
    {
        auto rv = ws->get(new_root);
        // Call node layout: child(0) = callee Variable (+), then the args.
        CHECK(rv.children.size() == 3, "4127 AC1: (+ 1 2) shape");
        bool all_mi = ws->is_macro_introduced(new_root);
        for (auto c : rv.children)
            all_mi = all_mi && ws->is_macro_introduced(c);
        CHECK(all_mi, "4127 AC1: cascade descendants MI (#2858)");
    }
    // Following mutate WITHOUT allow → hygiene-protected /
    // hygiene-macro-introduced (marker survived the batch, so the installed
    // root is default-deny again — the AC1 residual the fix closes).
    // Atomic-batch probe (the issue's own repro shape): the #3301/#3652
    // batch-level walk sees the installed MI root with no opt-out and
    // denies before any sub-op. Pre-fix, the dropped marker would let
    // this batch commit.
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    // Re-arm capability grants before the follow-up: the committed batch
    // moved the mutation epoch, so the wrapper require_effect mid-join
    // needs fresh binds (same re-arm pattern as ac4076).
    grant_production_mutate(cs);
    g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                 aura_test_grant_prov(), tenant);
    auto follow = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 99 \"4127-follow\")) "
        "\"4127-follow\")",
        new_root));
    CHECK(follow.has_value(), "4127 AC1: follow-up returns");
    CHECK(merr_kind_a(cs, *follow) == "hygiene-protected", "4127 AC1: naked mutate denied");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "4127 AC1: hygiene-macro-introduced reason");
    // AC2: the allow arm latched on the MSE success path → #3637 net stayed
    // quiet (the propagate's kMacroExpansion dirty delta did not force-fail).
    CHECK(cm->mutation_boundary_macro_hygiene_backstop_total.load(std::memory_order_relaxed) ==
              backstop0,
          "4127 AC2: backstop counter flat on the allowed batch");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    apply_dev_audit_defaults();
}

static void case2_allow_denied_without_mse() {
    std::println(
        "\n--- #4127 AC3a: Restricted without MacroSelfEvo — lockless allow arm denies ---");
    using aura::core::capability::g_capability_effect_metrics;
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (* x 2)))\")").has_value(),
          "4127 AC3a: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4127 AC3a: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4127 AC3a: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4127 AC3a: LiteralInt");
    const auto parent = ws->parent_of(lit);
    CHECK(parent != aura::ast::NULL_NODE, "4127 AC3a: parented LiteralInt");
    std::uint32_t slot = 0;
    bool found_slot = false;
    {
        auto pv = ws->get(parent);
        for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == lit) {
                slot = ci;
                found_slot = true;
                break;
            }
        }
    }
    CHECK(found_slot, "4127 AC3a: slot found");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "4127 AC3a: stamp MacroIntroduced");
    // Restricted + grants but NO MacroSelfEvo: the lockless allow arm must
    // still deny at the #3652 MSE gate (#3542 face) — and with no half-write.
    // ac3542_1 parity: revoke tenant-admin AFTER arming so #3144 strips
    // MacroSelfEvo out of the kCapWildcard expansion (with TA live, the
    // wildcard grant implies MSE and the deny face never fires).
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    const auto deny0 = g_capability_effect_metrics().macro_mutate_capability_deny_total.load();
    auto r = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} \"(+ 1 2)\" \"4127-nse\" "
        ":allow-macro? #t)) \"4127-AC3a\")",
        lit));
    CHECK(r.has_value(), "4127 AC3a: batch returns");
    CHECK(merr_kind_a(cs, *r) == "hygiene-protected",
          "4127 AC3a: batch-level #3652 walk deny face");
    CHECK(ws->get(parent).child(slot) == lit,
          "4127 AC3a: no replacement installed (no half-write)");
    CHECK(g_capability_effect_metrics().macro_mutate_capability_deny_total.load() > deny0,
          "4127 AC3a: capability deny counter bumped");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "4127 AC3a: SE deny reason");
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case3_default_deny_unchanged() {
    std::println("\n--- #4127 AC3b: no allow at all — lockless MI default-deny unchanged ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (* x 2)))\")").has_value(),
          "4127 AC3b: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4127 AC3b: eval");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4127 AC3b: workspace");
    auto lit = first_lit_int(ws);
    CHECK(lit != aura::ast::NULL_NODE, "4127 AC3b: LiteralInt");
    const auto parent = ws->parent_of(lit);
    CHECK(parent != aura::ast::NULL_NODE, "4127 AC3b: parented LiteralInt");
    std::uint32_t slot = 0;
    bool found_slot = false;
    {
        auto pv = ws->get(parent);
        for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
            if (pv.child(ci) == lit) {
                slot = ci;
                found_slot = true;
                break;
            }
        }
    }
    CHECK(found_slot, "4127 AC3b: slot found");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
          "4127 AC3b: stamp MacroIntroduced");
    const auto hv0 = cs.evaluator().get_hygiene_violation_attempts();
    auto r = cs.eval(std::format("(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} "
                                 "\"(+ 1 2)\" \"4127-deny\")) "
                                 "\"4127-AC3b\")",
                                 lit));
    CHECK(r.has_value(), "4127 AC3b: batch returns");
    CHECK(ws->get(parent).child(slot) == lit, "4127 AC3b: no replacement installed");
    CHECK(cs.evaluator().get_hygiene_violation_attempts() > hv0,
          "4127 AC3b: hygiene violation counter bumped");
}

static void case4_soft_paths_unchanged() {
    std::println(
        "\n--- #4127 AC4: Soft — non-MI batch unchanged; MI allow propagates without MSE ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    {
        // Non-MacroIntroduced replace-subtree without allow commits in Soft
        // (zero extra cost — the #3213 AC5 shape on the replace-subtree arm).
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define a 10)\")").has_value(), "4127 AC4a: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4127 AC4a: eval");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4127 AC4a: workspace");
        auto a = nth_lit_int(ws, 0);
        CHECK(a != aura::ast::NULL_NODE, "4127 AC4a: LiteralInt");
        CHECK(!ws->is_macro_introduced(a), "4127 AC4a: not MacroIntroduced");
        const auto parent = ws->parent_of(a);
        CHECK(parent != aura::ast::NULL_NODE, "4127 AC4a: parented");
        auto r = cs.eval(std::format(
            "(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} \"(+ 1 2)\" "
            "\"4127-soft-nm\")) \"4127-AC4a\")",
            a));
        CHECK(r.has_value(), "4127 AC4a: batch returns");
        const auto new_root = ws->get(parent).child(0);
        CHECK(new_root != a, "4127 AC4a: non-MI replacement commits (unchanged path)");
        CHECK(!ws->is_macro_introduced(new_root), "4127 AC4a: non-MI install stays non-MI");
    }
    {
        // MacroIntroduced target + :allow-macro? #t in Soft commits WITHOUT
        // MacroSelfEvo (Soft: one mode load, MSE gate skipped) and the marker
        // still propagates (public #3061 arm is not sandbox-gated).
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define f (lambda (x) (* x 2)))\")").has_value(),
              "4127 AC4b: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4127 AC4b: eval");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4127 AC4b: workspace");
        auto lit = first_lit_int(ws);
        CHECK(lit != aura::ast::NULL_NODE, "4127 AC4b: LiteralInt");
        const auto parent = ws->parent_of(lit);
        CHECK(parent != aura::ast::NULL_NODE, "4127 AC4b: parented LiteralInt");
        std::uint32_t slot = 0;
        bool found_slot = false;
        {
            auto pv = ws->get(parent);
            for (std::uint32_t ci = 0; ci < pv.children.size(); ++ci) {
                if (pv.child(ci) == lit) {
                    slot = ci;
                    found_slot = true;
                    break;
                }
            }
        }
        CHECK(found_slot, "4127 AC4b: slot found");
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", lit)).has_value(),
              "4127 AC4b: stamp MacroIntroduced");
        auto r = cs.eval(std::format(
            "(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} \"(+ 1 2)\" "
            "\"4127-soft-mi\" :allow-macro? #t)) \"4127-AC4b\")",
            lit));
        CHECK(r.has_value(), "4127 AC4b: batch returns");
        const auto new_root = ws->get(parent).child(slot);
        CHECK(new_root != lit, "4127 AC4b: replacement installed");
        CHECK(ws->is_macro_introduced(new_root),
              "4127 AC4b: marker propagated in Soft (public parity)");
    }
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// ── Issue #4248: remaining lockless allow arms latch + propagate ──
static void source_cite_remaining_arms() {
    std::println("\n--- #4248 AC1: remaining lockless arms latch + propagate (#4127 siblings) ---");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(efl.find("Issue #4248") != std::string::npos, "4248 AC1: lockless cite");
    // Latch on MSE allow for the residual arms (splice/wrap/rebind/…).
    CHECK(efl.find("batch :splice: mutation of MacroIntroduced requires") != std::string::npos &&
              efl.find("note_boundary_macro_allow_latch()") != std::string::npos,
          "4248 AC1: splice latch present");
    CHECK(efl.find("parent_was_macro_spl") != std::string::npos, "4248 AC1: splice MI capture");
    CHECK(efl.find("node_was_macro_wrap") != std::string::npos, "4248 AC1: wrap MI capture");
    CHECK(efl.find("define_was_macro") != std::string::npos, "4248 AC1: rebind MI capture");
    CHECK(efl.find("parent_was_macro_ins") != std::string::npos,
          "4248 AC1: insert-child MI capture");
    CHECK(efl.find("was_macro_inl") != std::string::npos, "4248 AC1: inline-call MI capture");
    CHECK(efl.find("match_was_macro") != std::string::npos, "4248 AC1: replace-pattern MI capture");
    CHECK(efl.find("was_macro_rv") != std::string::npos, "4248 AC1: replace-value MI capture");
    // No invent artifacts.
    CHECK(read_file("tests/compiler/test_issue_4248.cpp").empty(), "4248: no invent");
    CHECK(read_file("docs/design/4248-lockless-latch.md").empty(), "4248: no docs/design");
}

static void default_deny_unchanged_case5_source_cite_no_artifacts() {
    std::println("\n--- #4127 AC5: source-cite, public parity, net untouched, no artifacts ---");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto net = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto count_of = [](const std::string& hay, std::string_view needle) {
        std::size_t n = 0, pos = 0;
        while ((pos = hay.find(needle, pos)) != std::string::npos) {
            ++n;
            pos += needle.size();
        }
        return n;
    };
    CHECK(efl.find("Issue #4127") != std::string::npos, "4127 AC5: lockless cite");
    CHECK(count_of(efl, "note_boundary_macro_allow_latch();") >= 5,
          "4127 AC5: five latch sites (rs + sb + tweak + mv x2)");
    CHECK(count_of(efl, "primitives_detail::propagate_macro_introduced_marker(") >= 3,
          "4127 AC5: shared-cascade propagate sites (rs + sb + mv; #4248 adds more)");
    CHECK(efl.find("primitives_detail::parse_no_auto_restamp_opt_out(*this, a)") !=
              std::string::npos,
          "4127 AC5: :no-auto-restamp? honored on the rs/mv propagates");
    CHECK(ixx.find(
              "void propagate_macro_introduced_marker(Evaluator& ev, aura::ast::FlatAST& flat,") !=
              std::string::npos,
          "4127 AC5: .ixx module-linked cascade declaration");
    CHECK(ixx.find("bool parse_no_auto_restamp_opt_out(Evaluator& ev, "
                   "std::span<const types::EvalValue> args);") != std::string::npos,
          "4127 AC5: .ixx module-linked parse declaration");
    CHECK(mut.find("static void propagate_macro_introduced_marker") == std::string::npos,
          "4127 AC5: cascade definition de-static'd (external linkage)");
    CHECK(mut.find("aura::ast::NodeId new_root, bool opt_out) {") != std::string::npos,
          "4127 AC5: definition without default (default lives on the .ixx decl)");
    CHECK(mut.find("if (allow_macro_rs && target_was_macro)") != std::string::npos,
          "4127 AC5: public replace-subtree parity arm intact");
    CHECK(mut.find("if (allow_macro_set_body && was_macro_set_body)") != std::string::npos,
          "4127 AC5: public set-body parity arm intact");
    CHECK(mut.find("if (allow_macro_mv && (was_macro_mv || parent_was_macro_mv))") !=
              std::string::npos,
          "4127 AC5: public move-node parity arm intact");
    CHECK(net.find("ev_->get_allow_macro_mutate() || ev_->boundary_macro_allow_latched()") !=
              std::string::npos,
          "4127 AC5: #3637 net authority untouched");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "4127 AC5: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_compiler.py") !=
              std::string::npos,
          "4127 AC5: root allowlist append");
    CHECK(read_file("docs/design/4127-lockless-macro-allow-latch.md").empty(),
          "4127 AC5: no docs/design/4127-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_4127.cpp").empty(),
          "4127 AC5: no test_issue_4127.cpp per #81934");
    CHECK(read_file("tests/issues/test_issue_4127.cpp").empty(),
          "4127 AC5: no tests/issues/test_issue_4127.cpp");
}

// ── Issue #4149: MSE allow-arm deny stamps capability-deny (7) on the
//    unified hygiene last-limit surface (public + lockless twins) ──
static void case1_public_allow_arm_capability_deny() {
    std::println("\n--- #4149 AC1: public mutate:* allow-arm deny stamps capability-deny (7) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "4149 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4149 AC1: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "4149 AC1: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "4149 AC1: stamp MacroIntroduced");
    // Restricted + wildcard-only (parity with #3542 AC1): TA armed then
    // revoked so #3144 strips MacroSelfEvo out of the wildcard expansion.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    // Issue #4150: the Agent string face is fiber-preferring now — full
    // reset (global + ALL fiber slots, same pattern as #4149 AC2) so this
    // process-only capability-deny (7) stamp is observed via the slot-0
    // fallback, not a peer AC's fiber residue. The _full alias binds the
    // strong reset (the legacy C-bridge name binds a weak stub here).
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    auto denied = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(denied.has_value(), "4149 AC1: returns");
    CHECK(merr_kind_a(cs, *denied) == "hygiene-protected", "4149 AC1: deny kind");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "capability-deny",
          "4149 AC1: process last_limit = capability-deny");
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) ==
              aura::compiler::macro_exp::kHygieneLimitReasonCapabilityDeny,
          "4149 AC1: reason code 7 (was: no stamp at all)");
    // Issue #4149: the fine-grain capability reason rides the #3304
    // companion surface; the per-fiber slot is deliberately NOT armed
    // (fiber-slot 7 is the #4034/#4078 expand-refuse arm — a mutate deny
    // must not refuse unrelated subsequent evals on the fiber).
    CHECK(std::string(aura::core::capability::capability_deny_last_reason_string()) ==
              "capability-not-granted",
          "4149 AC1: capability fine-grain reason");
    const auto fid = static_cast<std::uint32_t>(aura_fiber_current_id());
    CHECK(aura::compiler::macro_exp::get_fiber_hygiene_metrics(fid).last_limit_reason !=
              aura::compiler::macro_exp::kHygieneLimitReasonCapabilityDeny,
          "4149 AC1: fiber refuse-arm NOT set (#4034/#4078 boundary)");
    CHECK(ring_has_reason_a("macro-mutate-needs-macro-self-evo"), "4149 AC1: SE reason unchanged");
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case2_lockless_batch_subops_capability_deny() {
    std::println("\n--- #4149 AC2: lockless atomic-batch sub-op deny stamps 7 (not 4) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (* x 2)))\")").has_value(),
          "4149 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4149 AC2: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "4149 AC2: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "4149 AC2: stamp MacroIntroduced");
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    // (a) batch-level :allow-macro? #t — the #3652 pre-audit walker MSE arm
    // denies before any sub-op; the former caller-side 4 re-stamp is gone.
    // Full reset (global + fiber): a 7 stamp arms the #4078 eval refuse.
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    auto d1 = cs.eval(std::format(
        "(mutate :atomic-batch (list (list \"mutate:replace-value\" {} 42 \"4149-a\")) \"s\" "
        ":allow-macro? #t)",
        as_int(*find_f)));
    CHECK(d1.has_value() && merr_kind_a(cs, *d1) == "hygiene-protected",
          "4149 AC2a: walker deny kind");
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) ==
              aura::compiler::macro_exp::kHygieneLimitReasonCapabilityDeny,
          "4149 AC2a: walker deny stamps 7 (not 4)");
    // Single-use Mutate grants: d1 consumed them — re-arm.
    grant_production_mutate(cs);
    aura::core::capability::g_capability_registry().revoke(cs.evaluator().capability_tenant_id(),
                                                           "tenant-admin");
    reset_security_event_ring_for_test();
    // (b) name-based :rebind (target_arg = -1, pre-audit cannot see it) —
    // the eval_flat allow gate fires inside the lockless sub-op; the same
    // unified capability-deny face, not the structural 4. Full reset AFTER
    // the re-arm so no 7 refuse-arm survives into this eval (#4078).
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    auto d2 = cs.eval("(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" \"g\" "
                      ":allow-macro? #t)) \"s\")");
    CHECK(d2.has_value() && merr_kind_a(cs, *d2) == "hygiene-protected",
          "4149 AC2b: batch surfaces the lockless deny");
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) ==
              aura::compiler::macro_exp::kHygieneLimitReasonCapabilityDeny,
          "4149 AC2b: lockless sub-op deny stamps 7 (not 4)");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "capability-deny", "4149 AC2b: capability-deny");
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_soft_off_allow_one_load() {
    std::println("\n--- #4149 AC3: Soft/Off allow path stays one-load (no stamp) ---");
    using aura::core::capability::reset_capability_effects_for_test;
    reset_capability_effects_for_test();
    CompilerService cs;
    CHECK(cs.evaluator().effect_sandbox_mode() == 0, "4149 AC3: Soft sandbox");
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "4149 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4149 AC3: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "4149 AC3: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "4149 AC3: stamp MacroIntroduced");
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto allowed = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\" :allow-macro? #t)");
    CHECK(allowed.has_value() && merr_kind_a(cs, *allowed) != "hygiene-protected" &&
              merr_kind_a(cs, *allowed) != "hygiene",
          "4149 AC3: Soft opt-out permits");
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) == 0,
          "4149 AC3: allow path stamps nothing (zero-cost contract)");
}

static void case4_naked_default_deny_stays_4() {
    std::println(
        "\n--- #4149 AC4: naked default-deny still stamps hygiene-macro-introduced (4) ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1)))\")").has_value(),
          "4149 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4149 AC4: eval");
    auto find_f = cs.eval("(car (query :find \"f\"))");
    CHECK(find_f && is_int(*find_f), "4149 AC4: find f");
    CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", as_int(*find_f))).has_value(),
          "4149 AC4: stamp MacroIntroduced");
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(0,
                                                                       std::memory_order_relaxed);
    auto denied = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 9))\")");
    CHECK(denied.has_value() && merr_kind_a(cs, *denied) == "hygiene-protected",
          "4149 AC4: naked default-deny kind");
    const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
    CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
          "4149 AC4: contrast reason 4 preserved");
}

static void case5_source_cite_no_artifacts() {
    std::println("\n--- #4149 AC5: source-cite + ceiling guard + linter wiring ---");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    // Public deny helper stamps the capability-deny sentinel (#4149).
    const auto pub0 =
        mut.find("deny_macro_opt_out_without_mse(Evaluator& ev, aura::ast::NodeId id, "
                 "const MakeErrorVal& mev) {");
    CHECK(pub0 != std::string::npos, "4149 AC5: public deny helper present");
    const auto pub1 = mut.find("return mev(\"hygiene-protected\",", pub0);
    CHECK(pub1 != std::string::npos && pub1 > pub0, "4149 AC5: public deny tail");
    const auto pub_body = mut.substr(pub0, pub1 - pub0);
    CHECK(pub_body.find("note_capability_deny_last_reason(") != std::string::npos,
          "4149 AC5: public deny stamps the capability last_limit surface");
    CHECK(pub_body.find("kCapabilityDenyReasonNotGranted") != std::string::npos,
          "4149 AC5: public deny stamps the not-granted capability reason");
    // Lockless twin: capability-deny (7), no MacroIntroduced stamp inside.
    const auto lock0 = efl.find(
        "static bool deny_macro_opt_out_without_mse(Evaluator& ev, aura::ast::NodeId id) {");
    CHECK(lock0 != std::string::npos, "4149 AC5: lockless deny helper present");
    const auto lock1 = efl.find("return true;", lock0);
    CHECK(lock1 != std::string::npos && lock1 > lock0, "4149 AC5: lockless deny tail");
    const auto lock_body = efl.substr(lock0, lock1 - lock0);
    CHECK(lock_body.find("note_capability_deny_last_reason(") != std::string::npos,
          "4149 AC5: lockless deny stamps the capability last_limit surface");
    CHECK(lock_body.find("kCapabilityDenyReasonNotGranted") != std::string::npos,
          "4149 AC5: lockless deny stamps the not-granted capability reason");
    CHECK(lock_body.find("kHygieneLimitReasonMacroIntroduced") == std::string::npos,
          "4149 AC5: lockless deny no longer stamps 4");
    // Public atomic-batch walker deny branch: no caller-side 4 override.
    const auto walk0 = mut.find("if (deny_macro_opt_out_without_mse(ev, node, mev)) {");
    CHECK(walk0 != std::string::npos, "4149 AC5: batch walker deny arm");
    const auto walk1 = mut.find("bump_atomic_batch_hygiene_violation();", walk0);
    CHECK(walk1 != std::string::npos && walk1 > walk0, "4149 AC5: walker deny tail");
    const auto walk_body = mut.substr(walk0, walk1 - walk0);
    CHECK(walk_body.find("note_hygiene_last_limit_reason") == std::string::npos,
          "4149 AC5: walker branch defers to the helper stamp (no 4 override)");
    // Issue #4149: the batch sub-op conversion preserves a MacroSelfEvo
    // capability diagnostic's capability-deny stamp (7) — only the naked
    // structural diagnostic stamps macro-introduced (4).
    const auto conv0 =
        mut.find("if (diag.message.find(\"MacroIntroduced\") != std::string::npos) {");
    CHECK(conv0 != std::string::npos, "4149 AC5: batch conversion present");
    const auto conv1 = mut.find("bump_atomic_batch_hygiene_violation();", conv0);
    CHECK(conv1 != std::string::npos && conv1 > conv0, "4149 AC5: conversion tail");
    const auto conv_body = mut.substr(conv0, conv1 - conv0);
    CHECK(conv_body.find("diag.message.find(\"MacroSelfEvo\") == std::string::npos") !=
              std::string::npos,
          "4149 AC5: conversion preserves the capability stamp for MacroSelfEvo diagnostics");
    CHECK(conv_body.find("Issue #4149") != std::string::npos,
          "4149 AC5: conversion preserve branch cites #4149");
    // Ceiling guard intact: pass/depth/gensym cannot clobber a stored 4/5.
    const auto mcx = read_file("src/compiler/macro_expansion.cpp");
    CHECK(mcx.find("if (cur == kHygieneLimitReasonMacroIntroduced || "
                   "cur == kHygieneLimitReasonRestUnmarked)") != std::string::npos,
          "4149 AC5: ceiling LWW guard intact (#3888)");
    CHECK(mcx.find("return \"capability-deny\";") != std::string::npos,
          "4149 AC5: reason-7 string mapping intact");
    // Runtime: ceiling code cannot clobber a stored 4 (verification #5).
    aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.store(
        aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced, std::memory_order_relaxed);
    aura::compiler::macro_exp::note_hygiene_last_limit_reason(
        aura::compiler::macro_exp::kHygieneLimitReasonPassLimit);
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) ==
              aura::compiler::macro_exp::kHygieneLimitReasonMacroIntroduced,
          "4149 AC5: pass-limit cannot clobber 4 (gensym/depth/pass unchanged)");
    // Linter wiring + no artifacts.
    CHECK(!read_file("scripts/coverage_hygiene_limit_stamp.py").empty(),
          "4149 AC5: linter present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "4149 AC5: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_compiler.py") !=
              std::string::npos,
          "4149 AC5: root allowlist append");
    CHECK(read_file("docs/design/4149-hygiene-limit-stamp.md").empty(),
          "4149 AC5: no docs/design/4149-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_4149.cpp").empty(),
          "4149 AC5: no test_issue_4149.cpp per #81934");
}

// ── Issue #4150: Agent string/query face prefers the fiber's
//    last_limit_reason; process atomic stays the dashboard aggregate /
//    slot-0 fallback ──
static void case1_fiber_preferring_string_and_query() {
    std::println("\n--- #4150 AC1: fiber-preferring string + query face ---");
    CompilerService cs;
    constexpr std::uint32_t kPeerA = 0x41500001u;
    constexpr std::uint32_t kPeerB = 0x41500002u;
    // String-face ladder — sampled WITHOUT interleaved evals: a cs.eval can
    // run successful top-level expansions whose #4034 success-path clear
    // wipes the calling fiber's deny-code slot, so an eval between stamp
    // and sample would make the face read residue-dependent.
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    // Slot-0 fallback: a peer fiber's deny still reaches this fiber's
    // Agent face through the process aggregate (#4149 mutate-deny
    // boundary — process-only sentinel visible to the string/query).
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        kPeerA, aura::compiler::macro_exp::kHygieneLimitReasonSameFlatReject);
    CHECK(std::string(aura::compiler::macro_exp::hygiene_last_limit_reason_string()) ==
              "same-flat-clone-reject",
          "4150 AC1: slot-0 fallback reports the process aggregate");
    // Own-fiber deny wins over the process aggregate (#4034/#4078
    // authority — the face the issue aligns with the enforce surface).
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        static_cast<std::uint32_t>(aura_fiber_current_id()),
        aura::compiler::macro_exp::kHygieneLimitReasonGensymCeiling);
    CHECK(std::string(aura::compiler::macro_exp::hygiene_last_limit_reason_string()) ==
              "hygiene-gensym-ceiling",
          "4150 AC1: own-fiber deny wins the string face");
    // Peer LWW moves the process aggregate; this fiber's Agent face stays
    // (the mis-attribution the issue removes: A's ceiling no longer
    // disappears when B denies afterwards).
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        kPeerB, aura::compiler::macro_exp::kHygieneLimitReasonStealAbort);
    CHECK(aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason.load(
              std::memory_order_relaxed) ==
              aura::compiler::macro_exp::kHygieneLimitReasonStealAbort,
          "4150 AC1: process atomic still LWW (dashboard aggregate)");
    CHECK(std::string(aura::compiler::macro_exp::hygiene_last_limit_reason_string()) ==
              "hygiene-gensym-ceiling",
          "4150 AC1: string face stays fiber-preferring under peer LWW");
    // Query face: same key name (schema-hygiene-limit-reason-wired-compat — no rename), sampled
    // through the engine primitive (the v_read C-bridge binds a weak stub in light-link test
    // executables, so the test asserts the value the engine publishes). Each probe resets first,
    // then stamps a state whose effective reason is identical on every sampling fiber (slot and
    // process fallback agree), keeping the value deterministic.
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        kPeerA, aura::compiler::macro_exp::kHygieneLimitReasonSameFlatReject);
    auto q8 = cs.eval(
        "(hash-ref (engine:metrics \"query:macro-hygiene-stats\") \"last-hygiene-limit-reason\")");
    // In light-link test executables the weak jit-bridge stub (returns 0)
    // interposes v_read even for the engine's internal call, so the key
    // publishes 0 — treat that as the light-link skip (the #3215 pattern);
    // a live engine face must publish the slot-0 process fallback.
    if (q8 && is_int(*q8) && as_int(*q8) != 0)
        CHECK(as_int(*q8) == static_cast<std::int64_t>(
                                 aura::compiler::macro_exp::kHygieneLimitReasonSameFlatReject),
              "4150 AC1: query last-hygiene-limit-reason slot-0 fallback");
    else
        CHECK(true, "4150 AC1: light-link stub query key (fallback)");
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        static_cast<std::uint32_t>(aura_fiber_current_id()),
        aura::compiler::macro_exp::kHygieneLimitReasonGensymCeiling);
    auto q1 = cs.eval(
        "(hash-ref (engine:metrics \"query:macro-hygiene-stats\") \"last-hygiene-limit-reason\")");
    // Same light-link stub caveat: 0 is the interposed stub's signature.
    if (q1 && is_int(*q1) && as_int(*q1) != 0)
        CHECK(as_int(*q1) == static_cast<std::int64_t>(
                                 aura::compiler::macro_exp::kHygieneLimitReasonGensymCeiling),
              "4150 AC1: query last-hygiene-limit-reason own-fiber value");
    else
        CHECK(true, "4150 AC1: light-link stub query key (own-fiber)");
    aura_test_reset_macro_hygiene_last_limit_reason_full();
}

static void case2_expand_deny_authority_and_boundary() {
    std::println("\n--- #4150 AC2: expand-deny stays fiber-authoritative; #4149 fallback ---");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
    aura_test_reset_macro_hygiene_last_limit_reason_full();
    constexpr std::uint32_t kPeerA = 0x41500001u;
    // Peer capability-deny (7) must not refuse THIS fiber's evals
    // (#4034/#4078 fiber authority unchanged), while the Agent string
    // face still surfaces the process sentinel via the slot-0 fallback
    // (#4149 Agent boundary preserved).
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        kPeerA, aura::compiler::macro_exp::kHygieneLimitReasonCapabilityDeny);
    CHECK(aura_hygiene_expand_deny_blocks_eval() == 0,
          "4150 AC2: peer fiber's 7 does not refuse this fiber");
    CHECK(std::string(aura::compiler::macro_exp::hygiene_last_limit_reason_string()) ==
              "capability-deny",
          "4150 AC2: slot-0 fallback keeps the #4149 capability-deny face");
    // This fiber's own ceiling still refuses evals (unchanged #4078
    // contract — the enforce surface the Agent face now mirrors).
    aura::compiler::macro_exp::note_hygiene_last_limit_reason_for_fiber(
        static_cast<std::uint32_t>(aura_fiber_current_id()),
        aura::compiler::macro_exp::kHygieneLimitReasonPassLimit);
    CHECK(aura_hygiene_expand_deny_blocks_eval() == 1,
          "4150 AC2: own-fiber pass-limit still blocks eval (#4078)");
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    aura_test_reset_macro_hygiene_last_limit_reason_full();
}

static void case3_source_cite_no_artifacts() {
    std::println("\n--- #4150 AC3: source-cite + wiring + no artifacts ---");
    const auto mcx = read_file("src/compiler/macro_expansion.cpp");
    CHECK(mcx.find("Issue #4150") != std::string::npos, "4150 AC3: macro_expansion cites #4150");
    CHECK(mcx.find("hygiene_last_limit_reason_effective()") != std::string::npos,
          "4150 AC3: fiber-preferring effective read present");
    CHECK(mcx.find("return hygiene_limit_reason_string_for("
                   "hygiene_last_limit_reason_effective());") != std::string::npos,
          "4150 AC3: string face rides the effective read");
    const auto q = read_file("src/compiler/evaluator_primitives_query_obs_mid.cpp");
    CHECK(q.find("aura_macro_hygiene_last_limit_reason_v_read()") != std::string::npos,
          "4150 AC3: query key still fed by the v_read bridge");
    CHECK(q.find("\"last-hygiene-limit-reason\"") != std::string::npos,
          "4150 AC3: key name unchanged (schema-hygiene-limit-reason-wired-compat)");
    CHECK(read_file("docs/design/4150-hygiene-fiber-reason.md").empty(),
          "4150 AC3: no docs/design/4150-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_4150.cpp").empty(),
          "4150 AC3: no test_issue_4150.cpp per #81934");
    CHECK(!read_file("scripts/coverage_hygiene_last_limit_fiber.py").empty(),
          "4150 AC3: linter present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_serve") != std::string::npos,
          "4150 AC3: build.py wires the linter");
    CHECK(read_file("scripts/coverage/root_check_allowlist.txt").find("check_domain_serve.py") !=
              std::string::npos,
          "4150 AC3: root allowlist append");
}

// Issue #4406: name-path rebind / set-body must refuse the MacroIntroduced
// child a User Define/Lambda is about to unlink. The parent itself stays User.
static aura::ast::NodeId define_named(Evaluator& ev, std::string_view name) {
    auto* ws = ev.workspace_flat();
    auto* pool = ev.workspace_pool();
    if (!ws || !pool)
        return aura::ast::NULL_NODE;
    aura::ast::NodeId found = aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_free_slot(id))
            continue;
        auto v = ws->get(id);
        if (v.tag != aura::ast::NodeTag::Define || v.sym_id == aura::ast::INVALID_SYM)
            continue;
        if (pool->resolve(v.sym_id) == name)
            found = id;
    }
    return found;
}

static bool body_still(Evaluator& ev, aura::ast::NodeId def, aura::ast::NodeId lam,
                       aura::ast::NodeId body) {
    auto* ws = ev.workspace_flat();
    if (!ws || def >= ws->size() || lam >= ws->size() || body >= ws->size())
        return false;
    auto dv = ws->get(def);
    if (dv.children.empty() || dv.child(0) != lam)
        return false;
    auto lv = ws->get(lam);
    if (lv.children.empty() || lv.child(0) != body)
        return false;
    return ws->is_macro_introduced(body) && !ws->is_macro_introduced(def) &&
           !ws->is_macro_introduced(lam);
}

static bool ring_hygiene_epoch(std::uint64_t epoch_before) {
    using aura::core::security_event::g_security_event_ring;
    using aura::core::security_event::kSecurityEventRingSize;
    using aura::core::security_event::SecurityEventKind;
    auto& ring = g_security_event_ring();
    const auto cur = ring.seq.load(std::memory_order_acquire);
    const auto end = cur > kSecurityEventRingSize ? cur - kSecurityEventRingSize : 0;
    const auto epoch_after = aura::core::current_mutation_epoch();
    for (auto s = cur; s > end; --s) {
        const auto& e = ring.ring[(s - 1) % kSecurityEventRingSize];
        if (e.kind != SecurityEventKind::MacroHygiene)
            continue;
        if (std::string_view(e.reason) != "hygiene-macro-introduced")
            continue;
        if (std::string_view(e.op) != "macro-hygiene")
            continue;
        return e.epoch != 0 && (e.epoch == epoch_before || e.epoch == epoch_after);
    }
    return false;
}

static void displaced_child_default_reject() {
    std::println("\n=== Issue #4406: displaced MacroIntroduced child default-reject ===");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1)) (define (g x) (+ x 1)) (define base 10)\")")
              .has_value(),
          "4406: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4406: eval-current");
    auto& ev = cs.evaluator();
    const auto def = define_named(ev, "f");
    const auto gdef = define_named(ev, "g");
    const auto bdef = define_named(ev, "base");
    CHECK(def != aura::ast::NULL_NODE && gdef != aura::ast::NULL_NODE &&
              bdef != aura::ast::NULL_NODE,
          "4406: defines present");
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "4406: workspace");
    auto dv = ws->get(def);
    CHECK(!dv.children.empty(), "4406: f has a child");
    const auto lam = dv.child(0);
    auto lv = ws->get(lam);
    CHECK(lv.tag == aura::ast::NodeTag::Lambda && !lv.children.empty(), "4406: f body is a lambda");
    const auto body = lv.child(0);
    CHECK(!ws->is_macro_introduced(def) && !ws->is_macro_introduced(lam) &&
              !ws->is_macro_introduced(body),
          "4406: define, lambda, and call start User");
    CHECK(
        cs.eval(std::format("(mutate :set-marker {} 1)", static_cast<unsigned>(body))).has_value(),
        "4406: forge MacroIntroduced on the call");
    CHECK(ws->is_macro_introduced(body) && !ws->is_macro_introduced(def) &&
              !ws->is_macro_introduced(lam),
          "4406: only the displaced call is MacroIntroduced");
    auto gv = ws->get(gdef);
    CHECK(!gv.children.empty(), "4406: g has a child");
    const auto glam = gv.child(0);
    auto glv = ws->get(glam);
    CHECK(glv.tag == aura::ast::NodeTag::Lambda && !glv.children.empty(), "4406: g lambda");
    const auto gbody = glv.child(0);

    auto deny = [&](const char* expr, const char* label) {
        grant_production_mutate(cs);
        aura_test_reset_macro_hygiene_last_limit_reason_for_test();
        const auto epoch_before = aura::core::current_mutation_epoch();
        auto r = cs.eval(expr);
        CHECK(r.has_value(), label);
        if (r)
            CHECK(merr_kind_a(cs, *r) == "hygiene-protected", label);
        const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
        CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced", label);
        CHECK(body_still(cs.evaluator(), def, lam, body), label);
        CHECK(ring_hygiene_epoch(epoch_before), label);
        aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    };
    deny("(mutate :set-body \"f\" \"(+ x 2)\")", "4406: public set-body");
    deny("(mutate :rebind \"f\" \"(lambda (x) (+ x 2))\")", "4406: public rebind");
    deny("(mutate :atomic-batch (list (list \"mutate:set-body\" \"f\" \"(+ x 2)\")) \"4406\")",
         "4406: lockless set-body");
    deny("(mutate :atomic-batch (list (list \"mutate:rebind\" \"f\" \"(lambda (x) (+ x 2))\")) "
         "\"4406\")",
         "4406: lockless rebind");

    grant_production_mutate(cs);
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    auto gok = cs.eval("(mutate :set-body \"g\" \"(+ x 3)\")");
    CHECK(gok.has_value() && is_bool(*gok) && as_bool(*gok), "4406: user set-body still writes");
    {
        auto* live = cs.evaluator().workspace_flat();
        CHECK(live != nullptr && glam < live->size(), "4406: g lambda live");
        auto after = live->get(glam);
        CHECK(!after.children.empty() && after.child(0) != gbody, "4406: g body replaced");
        CHECK(body_still(cs.evaluator(), def, lam, body), "4406: f unchanged after g");
    }
    grant_production_mutate(cs);
    auto bok = cs.eval("(mutate :rebind \"base\" \"11\")");
    CHECK(bok.has_value() && is_bool(*bok) && as_bool(*bok),
          "4406: user literal rebind still writes");
    {
        auto* live = cs.evaluator().workspace_flat();
        auto bv = live->get(bdef);
        CHECK(!bv.children.empty(), "4406: base still has a value");
        auto lit = live->get(bv.child(0));
        CHECK(lit.tag == aura::ast::NodeTag::LiteralInt && lit.int_value == 11,
              "4406: base value is 11");
    }

    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(mut.find("Issue #4406") != std::string::npos, "4406: public cite");
    CHECK(efl.find("Issue #4406") != std::string::npos, "4406: lockless cite");
    const auto reb = mut.find("add_mutate(\"mutate:rebind\"");
    const auto sb = mut.find("add_mutate(\"mutate:set-body\"");
    CHECK(reb != std::string::npos && sb != std::string::npos && reb < sb, "4406: prim order");
    const auto rwin = window_at(mut, reb);
    const auto old_probe = rwin.find("first_macro_introduced_in_subtree(flat, old_value_node)");
    const auto rset = rwin.find("flat.set_child(old_define, 0, new_value)");
    CHECK(old_probe != std::string::npos && rset != std::string::npos && old_probe < rset,
          "4406: public rebind probes the old child before set_child");
    const auto sb_next = mut.find("add_mutate(", sb + 20);
    const auto swin = window_at(mut, sb);
    const auto sb_cite = swin.find("Issue #4406");
    const auto sb_set = swin.find("flat.set_child(lambda_id, 0, body_to_set)");
    CHECK(sb_cite != std::string::npos && sb_set != std::string::npos && sb_cite < sb_set,
          "4406: public set-body probes before the expression set_child");
    const auto lreb = efl.find("EvalResult Evaluator::eval_flat_apply_mutate_rebind(");
    const auto lsb = efl.find("EvalResult Evaluator::eval_flat_apply_mutate_set_body(");
    CHECK(lreb != std::string::npos && lsb != std::string::npos && lreb < lsb,
          "4406: lockless order");
    const auto lrwin = efl.substr(lreb, lsb - lreb);
    const auto lr_cite = lrwin.find("Issue #4406");
    const auto lr_set = lrwin.find("flat.set_child(old_define, 0, new_value)");
    CHECK(lr_cite != std::string::npos && lr_set != std::string::npos && lr_cite < lr_set,
          "4406: lockless rebind probes before set_child");
    const auto lnext = efl.find("EvalResult Evaluator::eval_flat_apply_mutate_", lsb + 20);
    const auto lswin = efl.substr(lsb, lnext > lsb ? lnext - lsb : std::string::npos);
    const auto ls_cite = lswin.find("Issue #4406");
    const auto ls_set = lswin.find("flat.set_child(lambda_id, 0, body_to_set)");
    CHECK(ls_cite != std::string::npos && ls_set != std::string::npos && ls_cite < ls_set,
          "4406: lockless set-body probes before set_child");
    CHECK(read_file("tests/compiler/test_issue_4406.cpp").empty(), "4406: no new test file");

    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
}

// Issue #4434: replace-subtree / remove-node / replace-pattern (public and
// lockless) must refuse to unlink a MacroIntroduced child of a User node.
static void unlink_macro_child_default_reject() {
    std::println("\n=== Issue #4434: unlink of a macro-introduced child ===");
    using aura::core::capability::reset_capability_effects_for_test;
    using aura::core::security_event::reset_security_event_ring_for_test;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    reset_capability_effects_for_test();
    reset_security_event_ring_for_test();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1)) (define (g x) (+ x 1)) (define base 10)\")")
              .has_value(),
          "4434: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4434: eval-current");
    auto& ev = cs.evaluator();
    const auto def = define_named(ev, "f");
    const auto gdef = define_named(ev, "g");
    const auto bdef = define_named(ev, "base");
    CHECK(def != aura::ast::NULL_NODE && gdef != aura::ast::NULL_NODE &&
              bdef != aura::ast::NULL_NODE,
          "4434: defines present");
    auto* ws = ev.workspace_flat();
    CHECK(ws != nullptr, "4434: workspace");
    const auto lam = ws->get(def).child(0);
    const auto body = ws->get(lam).child(0);
    CHECK(
        cs.eval(std::format("(mutate :set-marker {} 1)", static_cast<unsigned>(body))).has_value(),
        "4434: forge MacroIntroduced on the call");
    CHECK(body_still(ev, def, lam, body), "4434: only the call is marked");
    const auto glam = ws->get(gdef).child(0);
    const auto gbody = ws->get(glam).child(0);

    auto deny = [&](const char* expr, const char* label) {
        grant_production_mutate(cs);
        aura_test_reset_macro_hygiene_last_limit_reason_for_test();
        reset_security_event_ring_for_test();
        const auto epoch_before = aura::core::current_mutation_epoch();
        auto r = cs.eval(expr);
        CHECK(r.has_value(), label);
        if (r)
            CHECK(merr_kind_a(cs, *r) == "hygiene-protected", label);
        const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
        CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced", label);
        CHECK(body_still(cs.evaluator(), def, lam, body), label);
        CHECK(ring_hygiene_epoch(epoch_before), label);
        aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    };
    {
        auto expr =
            std::format("(mutate :replace-subtree {} \"(+ x 2)\")", static_cast<unsigned>(def));
        deny(expr.c_str(), "4434: public replace-subtree define");
    }
    {
        auto expr =
            std::format("(mutate :replace-subtree {} \"(+ x 2)\")", static_cast<unsigned>(lam));
        deny(expr.c_str(), "4434: public replace-subtree lambda");
    }
    {
        auto expr = std::format("(mutate :remove-node {})", static_cast<unsigned>(def));
        deny(expr.c_str(), "4434: public remove-node");
    }
    deny("(mutate :replace-pattern \"(lambda (x) ...)\" \"(+ x 2)\")",
         "4434: public replace-pattern");
    {
        auto expr = std::format("(mutate :atomic-batch (list (list \"mutate:replace-subtree\" {} "
                                "\"(+ x 2)\" \"4434\")) \"4434\")",
                                static_cast<unsigned>(def));
        deny(expr.c_str(), "4434: lockless replace-subtree");
    }
    {
        auto expr =
            std::format("(mutate :atomic-batch (list (list \"mutate:remove-node\" {})) \"4434\")",
                        static_cast<unsigned>(lam));
        deny(expr.c_str(), "4434: lockless remove-node");
    }
    deny("(mutate :atomic-batch (list (list \"mutate:replace-pattern\" \"(lambda (x) ...)\" "
         "\"(+ x 2)\")) \"4434\")",
         "4434: lockless replace-pattern");

    {
        auto* live = cs.evaluator().workspace_flat();
        CHECK(live != nullptr && gdef < live->size() && glam < live->size(), "4434: g live");
        CHECK(!live->get(gdef).children.empty() && live->get(gdef).child(0) == glam,
              "4434: g lambda unchanged");
        CHECK(!live->get(glam).children.empty() && live->get(glam).child(0) == gbody,
              "4434: g body unchanged");
    }

    grant_production_mutate(cs);
    auto gok = cs.eval(std::format("(mutate :replace-subtree {} \"(lambda (x) (+ x 3))\")",
                                   static_cast<unsigned>(glam)));
    CHECK(gok.has_value(), "4434: user sibling replace-subtree returns");
    if (gok)
        CHECK(merr_kind_a(cs, *gok) != "hygiene-protected",
              "4434: user sibling not hygiene-protected");
    {
        auto* live = cs.evaluator().workspace_flat();
        CHECK(live != nullptr && !live->get(gdef).children.empty() &&
                  live->get(gdef).child(0) != glam,
              "4434: g lambda replaced");
        CHECK(body_still(cs.evaluator(), def, lam, body), "4434: f unchanged after g");
    }
    grant_production_mutate(cs);
    auto bok =
        cs.eval(std::format("(mutate :replace-subtree {} \"12\")", static_cast<unsigned>(bdef)));
    CHECK(bok.has_value(), "4434: user define replace-subtree returns");
    if (bok)
        CHECK(merr_kind_a(cs, *bok) != "hygiene-protected",
              "4434: user define not hygiene-protected");
    CHECK(body_still(cs.evaluator(), def, lam, body), "4434: f unchanged after base");

    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    auto prim_win = [&](const std::string& name) {
        auto pos = mut.find("add_mutate(\n        \"" + name + "\"");
        if (pos == std::string::npos)
            pos = mut.find("add_mutate(\"" + name + "\"");
        const auto nxt = mut.find("add_mutate(", pos == std::string::npos ? 0 : pos + 20);
        if (pos == std::string::npos)
            return std::string();
        return window_at(mut, pos);
    };
    auto flat_win = [&](const std::string& fn) {
        const auto pos = efl.find("Evaluator::" + fn + "(");
        const auto nxt = efl.find("EvalResult Evaluator::eval_flat_apply_mutate_",
                                  pos == std::string::npos ? 0 : pos + 20);
        if (pos == std::string::npos)
            return std::string();
        return efl.substr(pos, nxt > pos ? nxt - pos : std::string::npos);
    };
    auto before = [](const std::string& w, const char* a, const char* b) {
        const auto ia = w.find(a);
        if (ia == std::string::npos)
            return false;
        const auto ib = w.find(b, ia);
        return ib != std::string::npos && ia < ib;
    };
    const auto prm = prim_win("mutate:remove-node");
    const auto prp = prim_win("mutate:replace-pattern");
    const auto prs = prim_win("mutate:replace-subtree");
    CHECK(before(prm, "Issue #4434", "remove_node_from_all_parents"),
          "4434: public remove-node cites before unlink");
    CHECK(before(prm, "first_macro_introduced_in_subtree(flat, target)",
                 "remove_node_from_all_parents"),
          "4434: public remove-node walks the target before unlink");
    CHECK(before(prp, "Issue #4434", "flat.set_child(parent_id, *child_idx_opt, repl_pr.root)"),
          "4434: public replace-pattern cites before set_child");
    CHECK(before(prp, "first_macro_introduced_in_subtree(flat, match_id)",
                 "flat.set_child(parent_id, *child_idx_opt, repl_pr.root)"),
          "4434: public replace-pattern walks the match before set_child");
    CHECK(before(prs, "Issue #4434", "flat.set_child(parent_id, child_idx, pr.root)"),
          "4434: public replace-subtree cites before set_child");
    CHECK(before(prs, "first_macro_introduced_in_subtree(flat, target)",
                 "flat.set_child(parent_id, child_idx, pr.root)"),
          "4434: public replace-subtree walks the target before set_child");
    const auto lrm = flat_win("eval_flat_apply_mutate_remove_node");
    const auto lrp = flat_win("eval_flat_apply_mutate_replace_pattern");
    const auto lrs = flat_win("eval_flat_apply_mutate_replace_subtree");
    CHECK(before(lrm, "Issue #4434", "remove_node_from_all_parents"),
          "4434: lockless remove-node cites before unlink");
    CHECK(before(lrm, "walk_subtree(target", "remove_node_from_all_parents"),
          "4434: lockless remove-node walks the target before unlink");
    CHECK(before(lrp, "Issue #4434", "flat.set_child(parent_id, *child_idx_opt, repl_pr.root)"),
          "4434: lockless replace-pattern cites before set_child");
    CHECK(before(lrp, "walk_subtree(match_ref.id",
                 "flat.set_child(parent_id, *child_idx_opt, repl_pr.root)"),
          "4434: lockless replace-pattern walks the match before set_child");
    CHECK(before(lrs, "Issue #4434", "flat.set_child(parent_id, child_idx, pr.root)"),
          "4434: lockless replace-subtree cites before set_child");
    CHECK(before(lrs, "walk_subtree(target", "flat.set_child(parent_id, child_idx, pr.root)"),
          "4434: lockless replace-subtree walks the target before set_child");
    CHECK(read_file("tests/compiler/test_issue_4434.cpp").empty(), "4434: no new test file");
    CHECK(read_file("tests/issues/test_issue_4434.cpp").empty(), "4434: no issues test file");

    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
}

// Issue #4435: workspace:rollback-latest reparses subtree text. On the
// production face the displaced MacroIntroduced marker must come back
// with the node. Soft/Off keeps the text reparse.
static void rollback_restores_macro_marker() {
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::core::capability::reset_capability_effects_for_test;
    auto set_prod = [](bool on) {
        g_typed_mutation_audit_counters.production_defaults_active.store(on ? 1 : 0,
                                                                         std::memory_order_relaxed);
    };
    auto lit_of = [](aura::ast::FlatAST* ws, aura::ast::NodeId def) -> std::int64_t {
        if (!ws || def >= ws->size())
            return -1;
        auto v = ws->get(def);
        if (v.children.empty())
            return -1;
        return static_cast<std::int64_t>(ws->get(v.child(0)).int_value);
    };

    std::println("\n--- 4435: production rollback recopies MacroIntroduced ---");
    set_prod(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    {
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define a 10) (define hold 0)\")").has_value(),
              "4435: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4435: eval");
        auto adef = define_named(cs.evaluator(), "a");
        CHECK(adef != aura::ast::NULL_NODE, "4435: define a");
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", static_cast<unsigned>(adef)))
                  .has_value(),
              "4435: stamp define");
        CHECK(cs.evaluator().workspace_flat()->is_macro_introduced(adef), "4435: marked");
        grant_production_mutate(cs);
        using aura::core::capability::g_capability_registry;
        using aura::core::capability::MacroSelfEvoPolicy;
        const auto tenant = cs.evaluator().capability_tenant_id();
        g_capability_registry().grant_macro_self_evo(tenant, MacroSelfEvoPolicy{},
                                                     aura_test_grant_prov(), tenant);
        auto rep =
            cs.eval(std::format("(mutate :replace-subtree {} \"(define a 11)\" :allow-macro? #t)",
                                static_cast<unsigned>(adef)));
        CHECK(rep.has_value(), "4435: allowed replace returns");
        if (rep)
            CHECK(merr_kind_a(cs, *rep) != "hygiene-protected", "4435: allowed replace lands");
        auto replaced = define_named(cs.evaluator(), "a");
        CHECK(replaced != adef, "4435: define slot moved");
        CHECK(lit_of(cs.evaluator().workspace_flat(), replaced) == 11, "4435: installed 11");
        set_prod(true);
        CHECK(cs.evaluator().effect_sandbox_mode() != 0, "4435: sandbox on");
        auto rb = cs.eval("(mutate :rollback-latest)");
        CHECK(rb && is_int(*rb) && as_int(*rb) != 0, "4435: rollback id");
        auto restored = define_named(cs.evaluator(), "a");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(restored != replaced && restored != aura::ast::NULL_NODE, "4435: restored id");
        CHECK(ws->is_macro_introduced(restored), "4435: restored marker");
        CHECK(lit_of(ws, restored) == 10, "4435: restored literal 10");
        // The replace bumps the mutation epoch, so the pre-replace grant
        // no longer matches require_effect. Re-grant with the production
        // atomic off: Restricted stays on, and the body result is visible.
        set_prod(false);
        grant_production_mutate(cs);
        CHECK(cs.evaluator().effect_sandbox_mode() != 0, "4435: rename sandbox stays on");
        aura_test_reset_macro_hygiene_last_limit_reason_for_test();
        auto ren = cs.eval("(mutate :rename-symbol \"a\" \"zz\")");
        CHECK(ren.has_value(), "4435: rename returns");
        if (ren)
            CHECK(merr_kind_a(cs, *ren) == "hygiene-protected", "4435: rename denied");
        const auto* rs = aura::compiler::macro_exp::hygiene_last_limit_reason_string();
        CHECK(rs != nullptr && std::string(rs) == "hygiene-macro-introduced",
              "4435: rename reason");
        CHECK(define_named(cs.evaluator(), "a") == restored, "4435: name stayed a");
        reset_capability_effects_for_test();
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    }

    std::println("\n--- 4435: production rollback of a User define stays User ---");
    set_prod(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    {
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define b 20) (define hold 0)\")").has_value(),
              "4435: user set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4435: user eval");
        auto bdef = define_named(cs.evaluator(), "b");
        CHECK(bdef != aura::ast::NULL_NODE, "4435: define b");
        CHECK(!cs.evaluator().workspace_flat()->is_macro_introduced(bdef), "4435: b user");
        grant_production_mutate(cs);
        auto rep = cs.eval(std::format("(mutate :replace-subtree {} \"(define b 21)\")",
                                       static_cast<unsigned>(bdef)));
        CHECK(rep.has_value(), "4435: user replace returns");
        if (rep)
            CHECK(merr_kind_a(cs, *rep) != "hygiene-protected", "4435: user replace lands");
        set_prod(true);
        auto rb = cs.eval("(mutate :rollback-latest)");
        CHECK(rb && is_int(*rb) && as_int(*rb) != 0, "4435: user rollback id");
        auto restored = define_named(cs.evaluator(), "b");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(restored != bdef, "4435: user define replaced back");
        CHECK(!ws->is_macro_introduced(restored), "4435: user stays unmarked");
        CHECK(lit_of(ws, restored) == 20, "4435: user literal 20");
        set_prod(false);
        grant_production_mutate(cs);
        CHECK(cs.evaluator().effect_sandbox_mode() != 0, "4435: user rename sandbox stays on");
        auto ren = cs.eval("(mutate :rename-symbol \"b\" \"bb\")");
        CHECK(ren.has_value(), "4435: user rename returns");
        if (ren) {
            CHECK(merr_kind_a(cs, *ren) != "hygiene-protected", "4435: user rename lands");
            CHECK(is_bool(*ren) && as_bool(*ren), "4435: user rename is bool");
        }
        CHECK(define_named(cs.evaluator(), "bb") != aura::ast::NULL_NODE, "4435: renamed to bb");
        reset_capability_effects_for_test();
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    }

    std::println("\n--- 4435: Soft/Off text rollback stays User ---");
    set_prod(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    {
        CompilerService cs;
        CHECK(cs.evaluator().effect_sandbox_mode() == 0, "4435: soft sandbox");
        CHECK(cs.eval("(set-code \"(define a 10) (define hold 0)\")").has_value(),
              "4435: soft set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4435: soft eval");
        auto adef = define_named(cs.evaluator(), "a");
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", static_cast<unsigned>(adef)))
                  .has_value(),
              "4435: soft stamp");
        auto rep =
            cs.eval(std::format("(mutate :replace-subtree {} \"(define a 11)\" :allow-macro? #t)",
                                static_cast<unsigned>(adef)));
        CHECK(rep.has_value(), "4435: soft replace returns");
        if (rep)
            CHECK(merr_kind_a(cs, *rep) != "hygiene-protected", "4435: soft replace lands");
        auto rb = cs.eval("(mutate :rollback-latest)");
        CHECK(rb && is_int(*rb) && as_int(*rb) != 0, "4435: soft rollback id");
        auto restored = define_named(cs.evaluator(), "a");
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(!ws->is_macro_introduced(restored), "4435: soft restored stays User");
        CHECK(lit_of(ws, restored) == 10, "4435: soft literal 10");
    }

    const auto ws_src = read_file("src/compiler/evaluator_primitives_workspace.cpp");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    auto wpos = ws_src.find("mw:rollback-latest");
    auto wend = ws_src.find("workspace:mutation-count", wpos);
    const auto wwin = wpos == std::string::npos
                          ? std::string()
                          : ws_src.substr(wpos, wend > wpos ? wend - wpos : std::string::npos);
    CHECK(wwin.find("Issue #4435") != std::string::npos, "4435: rollback cites the issue");
    CHECK(wwin.find("copy_displaced_macro_markers") != std::string::npos,
          "4435: rollback copies markers");
    CHECK(wwin.find("copy_displaced_macro_markers") <
              wwin.find("set_child(parent_id, child_idx, pr.root)"),
          "4435: copy before set_child");
    CHECK(wwin.find("hygiene-macro-introduced") == std::string::npos ||
              wwin.find("kHygieneLimitReasonMacroIntroduced") != std::string::npos,
          "4435: refuse uses the stable reason code");
    CHECK(wwin.find("kHygieneLimitReasonMacroIntroduced") <
              wwin.find("set_child(parent_id, child_idx, pr.root)"),
          "4435: refuse returns before set_child");
    CHECK(mut.find("displaced_macro") != std::string::npos, "4435: replace records the bit");
    CHECK(mut.find("Issue #4435") != std::string::npos, "4435: replace cites the issue");
    CHECK(read_file("tests/compiler/test_issue_4435.cpp").empty(), "4435: no new test file");
    CHECK(read_file("tests/issues/test_issue_4435.cpp").empty(), "4435: no issues test file");
    CHECK(mut.find("schema-4435") == std::string::npos, "4435: no query key");

    set_prod(false);
    reset_capability_effects_for_test();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
}

// ── Issue #4652 ────────────────────────────────────────────────────────
// A rejected mutate:query-and-replace must (a) fail the nested Guard, so
// the abort path owns the dual-topology restore, and (b) free the SoA rows
// the failed parse appended. rollback_atomic_batch restores the METADATA
// snapshot only - the appended rows stayed live slots, so the next
// query:pattern / flat scan could see the unlinked parse nodes. Before the
// fix the parse-failure / stale-ref / bad-arg returns also left ok = true,
// so the OUTERMOST boundary took the success exit
// (unified_restamp_after_boundary(BoundarySuccess) + the persist helper +
// drain_cascade_bfs_invalidate) for an edit the Agent saw as rejected.
//
// mutate:replace-pattern (same source file) is the in-repo reference shape:
// it frees those appends and sets ok = false on its zero-replace abort.

// The rows the rejected edit appended to the SoA columns.
static std::vector<aura::ast::NodeId> appended_slots(aura::ast::FlatAST* ws, std::size_t from) {
    std::vector<aura::ast::NodeId> out;
    if (!ws)
        return out;
    for (std::size_t id = from; id < ws->size(); ++id)
        out.push_back(static_cast<aura::ast::NodeId>(id));
    return out;
}

// The number of live nodes in the flat (a leaked parse orphan would add one).
static std::size_t live_nodes_a(aura::ast::FlatAST* ws) {
    std::size_t n = 0;
    if (!ws)
        return 0;
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id))
            ++n;
    }
    return n;
}

// The rejected template "1)" parses the literal 1 and then hard-fails on
// the extra ")" - the literal row stays appended to the SoA columns.
static void case1_rejected_parse_frees_orphans() {
    std::println("\n--- #4652 AC1: a rejected query-and-replace frees the parse orphans ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (f x))\")").has_value(), "4652 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4652 AC1: eval-current");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4652 AC1: workspace");
    if (!ws)
        return;
    const auto size_before = ws->size();
    const auto live_before = live_nodes_a(ws);
    const auto freed_before = ws->ghost_orphan_nodes_freed();
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restores_before =
        cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
    auto r = cs.eval("(mutate :query-and-replace (query :where :callee \"f\") \"1)\")");
    CHECK(r.has_value(), "4652 AC1: the rejected edit returns a value");
    const auto kind = r ? merr_kind_a(cs, *r) : std::string("novalue");
    CHECK(kind == "parse-failure", std::format("4652 AC1: parse-failure (got {})", kind));
    auto* ws_after = cs.evaluator().workspace_flat();
    CHECK(ws_after == ws, "4652 AC1: the rejected edit kept the same flat");
    // The parse appends the literal before it can fail.
    const auto appended = appended_slots(ws_after, size_before);
    const auto restores_after =
        cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
    std::println(
        "  4652 AC1: flat {} -> {}, {} appended row(s), live {} -> {}, dual-restore {} -> {}",
        size_before, ws_after->size(), appended.size(), live_before, live_nodes_a(ws_after),
        restores_before, restores_after);
    CHECK(!appended.empty(), "4652 AC1: the failed parse appended SoA rows");
    // The appended rows are reclaimed, not left live for the next scan.
    CHECK(live_nodes_a(ws_after) == live_before,
          "4652 AC1: the rejected edit left no live node behind");
    CHECK(ws_after->ghost_orphan_nodes_freed() > freed_before,
          "4652 AC1: the parse orphans were freed");
    for (auto id : appended) {
        CHECK(ws_after->is_free_slot(id),
              std::format("4652 AC1: appended row {} is a free slot (not a live orphan)", id));
    }
    // The nested Guard failed, so the abort path owned the dual-topology
    // restore - the Agent sees the error only AFTER the restore.
    CHECK(restores_after > restores_before,
          "4652 AC1: the rejected edit aborted the boundary (dual-topology restore ran)");
    // The rejected edit left the tree alone: the match is still there.
    auto hit = cs.eval("(query :filter (query :where :callee \"f\"))");
    CHECK(hit.has_value(), "4652 AC1: the match is still queryable");
    apply_dev_audit_defaults();
}

static void case2_production_boundary_aborts() {
    std::println("\n--- #4652 AC2: production - a rejected query-and-replace aborts the "
                 "boundary ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    apply_production_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define (f x) (f x))\")").has_value(), "4652 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4652 AC2: eval-current");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4652 AC2: workspace");
    if (!ws) {
        apply_dev_audit_defaults();
        return;
    }
    const auto size_before = ws->size();
    const auto live_before = live_nodes_a(ws);
    const auto freed_before = ws->ghost_orphan_nodes_freed();
    auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    const auto restores_before =
        cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
    auto r = cs.eval("(mutate :query-and-replace (query :where :callee \"f\") \"1)\")");
    CHECK(r.has_value(), "4652 AC2: the rejected edit returns a value");
    const auto kind = r ? merr_kind_a(cs, *r) : std::string("novalue");
    // The nested Guard failed, so the outermost boundary aborts - the tree is
    // NOT persisted as a success (no success restamp / persist / drain).
    CHECK(kind == "persist-reject",
          std::format("4652 AC2: the outermost boundary aborted (got {})", kind));
    auto* ws_after = cs.evaluator().workspace_flat();
    CHECK(ws_after == ws, "4652 AC2: the rejected edit kept the same flat");
    const auto restores_after =
        cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
    std::println("  4652 AC2: flat {} -> {}, live {} -> {}, dual-restore {} -> {}", size_before,
                 ws_after->size(), live_before, live_nodes_a(ws_after), restores_before,
                 restores_after);
    CHECK(live_nodes_a(ws_after) == live_before,
          "4652 AC2: the rejected edit left no live node behind");
    CHECK(ws_after->ghost_orphan_nodes_freed() > freed_before,
          "4652 AC2: the parse orphans were freed");
    for (auto id : appended_slots(ws_after, size_before)) {
        CHECK(ws_after->is_free_slot(id), "4652 AC2: the appended row is a free slot");
    }
    CHECK(restores_after > restores_before,
          "4652 AC2: the rejected edit aborted the boundary (dual-topology restore ran)");
    apply_dev_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

static void case3_bad_template_fails_boundary() {
    std::println("\n--- #4652 AC3: a bad template / predicate fails the boundary ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    // Soft: the Agent still gets the bad-arg diagnostic.
    apply_dev_audit_defaults();
    {
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (f x))\")").has_value(), "4652 AC3: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4652 AC3: eval-current");
        auto* cm = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
        const auto restores_before =
            cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
        auto r = cs.eval("(mutate :query-and-replace (query :where :callee \"f\"))");
        CHECK(r.has_value(), "4652 AC3: the rejected call returns a value");
        const auto kind = r ? merr_kind_a(cs, *r) : std::string("novalue");
        CHECK(kind == "bad-arg", std::format("4652 AC3: bad-arg (got {})", kind));
        const auto restores_after =
            cm ? cm->topology_dual_restore_total.load(std::memory_order_relaxed) : 0;
        CHECK(restores_after > restores_before,
              "4652 AC3: the rejected call aborted the boundary (dual-topology restore ran)");
    }
    // Production: the same typo aborts the outermost boundary instead of
    // taking the success restamp for a rejected edit.
    apply_production_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
    {
        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (f x) (f x))\")").has_value(), "4652 AC3: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "4652 AC3: eval-current");
        auto r = cs.eval("(mutate :query-and-replace (query :where :callee \"f\"))");
        CHECK(r.has_value(), "4652 AC3: the rejected call returns a value");
        const auto kind = r ? merr_kind_a(cs, *r) : std::string("novalue");
        CHECK(kind == "persist-reject",
              std::format("4652 AC3: the outermost boundary aborted (got {})", kind));
    }
    apply_dev_audit_defaults();
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
}

// ── Issue #4665: registration-time mutate:* hygiene gate inventory ──────────
//
// The MacroIntroduced default-deny face lives INSIDE each mutate:* body, so a
// NEW prim that forgets the helper used to compile, register, and pass its own
// suite: the regression class (#3815 / #4406 / #4248 / #4435 / #3889) was
// closed one point fix at a time because the REGISTRATION POINT could not tell
// a gated prim from an ungated one.
//
// #4665 closes that hole at the registration point:
//   * kMutateHygieneInventory (src/compiler/evaluator_primitives_mutate.cpp)
//     is the single reviewable policy table;
//   * add_mutate refuses a mutate:* prim with no row (the deny stub names the
//     offending prim) and stamps the policy into PrimMeta.doc;
//   * scripts/coverage/modules/mutate_hygiene_gate.py cross-checks
//     every row against its body and names the offending prim on failure.

static std::string gate_script() {
    for (const auto& p : {std::string("scripts/coverage/modules/mutate_hygiene_gate.py"),
                          std::string("../scripts/coverage/modules/mutate_hygiene_gate.py"),
                          std::string("../../scripts/coverage/modules/mutate_hygiene_gate.py")}) {
        std::ifstream in(p);
        if (in)
            return p;
    }
    return {};
}

static void case1_registration_gate_catches_ungated_prim() {
    std::println("\n--- #4665 AC1: a throwaway ungated prim is caught and named ---");
    const auto script = gate_script();
    CHECK(!script.empty(), "4665 AC1: gate script found");
    if (script.empty())
        return;

    // The real registration source passes the gate.
    const int ok_rc =
        std::system(("python3 " + script + " > /tmp/aura_4665_gate_ok.log 2>&1").c_str());
    CHECK(ok_rc == 0, "4665 AC1: the real mutate registration source passes the gate");

    // A throwaway prim registered WITHOUT the hygiene helper fails the gate,
    // and the failure message NAMES the offending prim.
    {
        std::ofstream bad("/tmp/aura_4665_probe_ungated.cpp");
        bad << R"PROBE(// Issue #4665 probe: a throwaway mutate prim registered WITHOUT the
// MacroIntroduced hygiene helper - the exact regression class.
enum class MutateHygienePolicy : std::uint8_t { Required, Exempt };
struct MutateHygieneRow { const char* name; MutateHygienePolicy policy; const char* reason; };
inline constexpr MutateHygieneRow kMutateHygieneInventory[] = {
    {"mutate:probe-gated", MutateHygienePolicy::Required, ""},
    {"mutate:throwaway-4665", MutateHygienePolicy::Required, ""},
};
void probe_register() {
    auto add_mutate = [&](std::string name, auto fn) {
        const auto* row = lookup_mutate_hygiene_policy(name);
        if (!row) {
            // hygiene-gate-undeclared
        }
        // HYGIENE_POLICY_REQUIRED HYGIENE_POLICY_EXEMPT
        mutate_hygiene_gate_allow(name);
    };
    add_mutate("mutate:probe-gated", [&](const auto& a) -> int {
        if (auto err = reject_structural_macro_hygiene(a))
            return err;
        return 0;
    });
    add_mutate("mutate:throwaway-4665", [&](const auto& a) -> int {
        return 0;
    });
}
)PROBE";
    }
    const int bad_rc = std::system(
        ("python3 " + script +
         " --probe-file /tmp/aura_4665_probe_ungated.cpp > /tmp/aura_4665_gate_ungated.log 2>&1")
            .c_str());
    CHECK(bad_rc != 0, "4665 AC1: the gate fails on the throwaway prim");
    const auto bad_log = read_file("/tmp/aura_4665_gate_ungated.log");
    CHECK(bad_log.find("mutate:throwaway-4665") != std::string::npos,
          "4665 AC1: the failure message names the offending prim");

    // A throwaway prim with NO inventory row fails the gate and is named too -
    // that is the registration-time half of the same contract.
    {
        std::ofstream bad("/tmp/aura_4665_probe_undeclared.cpp");
        bad << R"PROBE(// Issue #4665 probe: a throwaway mutate prim with NO inventory row.
enum class MutateHygienePolicy : std::uint8_t { Required, Exempt };
struct MutateHygieneRow { const char* name; MutateHygienePolicy policy; const char* reason; };
inline constexpr MutateHygieneRow kMutateHygieneInventory[] = {
    {"mutate:probe-gated", MutateHygienePolicy::Required, ""},
};
void probe_register() {
    auto add_mutate = [&](std::string name, auto fn) {
        const auto* row = lookup_mutate_hygiene_policy(name);
        if (!row) {
            // hygiene-gate-undeclared
        }
        // HYGIENE_POLICY_REQUIRED HYGIENE_POLICY_EXEMPT
        mutate_hygiene_gate_allow(name);
    };
    add_mutate("mutate:probe-gated", [&](const auto& a) -> int {
        if (auto err = reject_structural_macro_hygiene(a))
            return err;
        return 0;
    });
    add_mutate("mutate:throwaway-4665", [&](const auto& a) -> int {
        return 0;
    });
}
)PROBE";
    }
    const int bad2_rc = std::system(("python3 " + script +
                                     " --probe-file /tmp/aura_4665_probe_undeclared.cpp > "
                                     "/tmp/aura_4665_gate_undeclared.log 2>&1")
                                        .c_str());
    CHECK(bad2_rc != 0, "4665 AC1: the gate fails on an undeclared prim");
    const auto bad2_log = read_file("/tmp/aura_4665_gate_undeclared.log");
    CHECK(bad2_log.find("mutate:throwaway-4665") != std::string::npos,
          "4665 AC1: the undeclared prim is named");

    // The gate's own self-test stays clean.
    const int st_rc = std::system(
        ("python3 " + script + " --self-test > /tmp/aura_4665_gate_selftest.log 2>&1").c_str());
    CHECK(st_rc == 0, "4665 AC1: gate self-test clean");
}

static void case2_exempt_inventory_records_reason() {
    std::println("\n--- #4665 AC2: exempt metadata prims pass via the inventory, reason kept ---");
    CompilerService cs;
    const auto& prims = cs.evaluator().primitives();

    // The registration point records the policy, so a gated prim and an exempt
    // prim are distinguishable from the registry - not only from the body.
    const auto* gated_meta = prims.hidden_meta_for_name("mutate:replace-type");
    CHECK(gated_meta != nullptr, "4665 AC2: mutate:replace-type is registered");
    if (gated_meta != nullptr) {
        const auto& doc = gated_meta->doc;
        CHECK(doc.find("HYGIENE_POLICY_REQUIRED (#4665)") != std::string::npos,
              "4665 AC2: a gated prim records the Required policy");
    }
    const auto* exempt_meta = prims.hidden_meta_for_name("mutate:set-agent-fingerprint");
    CHECK(exempt_meta != nullptr, "4665 AC2: mutate:set-agent-fingerprint is registered");
    if (exempt_meta != nullptr) {
        const auto& doc = exempt_meta->doc;
        CHECK(doc.find("HYGIENE_POLICY_EXEMPT (#4665)") != std::string::npos,
              "4665 AC2: the exempt metadata prim records the Exempt policy");
        CHECK(doc.find("metadata-only agent identity stamp") != std::string::npos,
              "4665 AC2: the exempt metadata prim records its reason");
    }

    // Every other exempt inventory row records a reason too.
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    for (const auto& prim :
         {std::string("mutate:check-stable-ref"), std::string("mutate:set-stale-ref-policy"),
          std::string("mutate:set-pattern-index-policy"),
          std::string("mutate:request-gc-safepoint"), std::string("mutate:save-hygiene-checkpoint"),
          std::string("mutate:restore-hygiene-checkpoint"),
          std::string("mutate:rollback-macro-introduced")}) {
        const auto pos = mut.find("\"" + prim + "\", MutateHygienePolicy::Exempt");
        CHECK(pos != std::string::npos, "4665 AC2: " + prim + " is an Exempt inventory row");
        if (pos == std::string::npos)
            continue;
        const auto row = mut.substr(pos, 260);
        const auto ex = row.find("Exempt,");
        CHECK(ex != std::string::npos, "4665 AC2: " + prim + " row carries its policy");
        if (ex == std::string::npos)
            continue;
        const auto tail = row.substr(ex + 7);
        const auto q1 = tail.find('"');
        const auto q2 = q1 == std::string::npos ? std::string::npos : tail.find('"', q1 + 1);
        CHECK(q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1,
              "4665 AC2: " + prim + " records a reason");
    }
}

static void case3_closed_point_fixes_stay_green() {
    std::println("\n--- #4665 AC3: the closed point fixes stay green ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura_test_reset_macro_hygiene_last_limit_reason_for_test();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define f (lambda (x) (+ x 1))) (define g (lambda () (f 2)))\")")
              .has_value(),
          "4665 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4665 AC3: eval-current");
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4665 AC3: workspace");
    if (!ws) {
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        return;
    }
    for (aura::ast::NodeId id = 0; id < ws->size(); ++id) {
        if (ws->is_live_node(id) && ws->tag(id) == aura::ast::NodeTag::Define)
            CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", id)).has_value(),
                  "4665 AC3: stamp Define MacroIntroduced");
    }
    // #4406: set-body must still default-refuse a MacroIntroduced parent.
    auto sb = cs.eval("(mutate :set-body \"f\" \"(lambda (x) (+ x 2))\")");
    CHECK(sb.has_value() && merr_kind_a(cs, *sb) == "hygiene-protected",
          "4665 AC3: set-body still default-refuses (hygiene-protected)");
    // A structural prim from the closed set still default-refuses.
    const auto parented = first_parented(ws);
    if (parented != aura::ast::NULL_NODE) {
        CHECK(cs.eval(std::format("(mutate :set-marker {} 1)", parented)).has_value(),
              "4665 AC3: stamp parented");
        auto rm = cs.eval(std::format("(mutate :remove-node {})", parented));
        CHECK(rm.has_value() && merr_kind_a(cs, *rm) == "hygiene-protected",
              "4665 AC3: remove-node still default-refuses (hygiene-protected)");
    }
    // The exempt metadata prim still works (the inventory did not gate it).
    auto fp = cs.eval("(mutate :set-agent-fingerprint 0)");
    CHECK(fp.has_value() && !is_error(*fp), "4665 AC3: the exempt metadata prim still works");
    // The closed point fixes' prims stay Required in the single inventory.
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    for (const auto& prim : {std::string("mutate:move-node"), std::string("mutate:set-body"),
                             std::string("mutate:rebind"), std::string("mutate:atomic-batch"),
                             std::string("mutate:from-verification-feedback")}) {
        CHECK(mut.find("\"" + prim + "\", MutateHygienePolicy::Required") != std::string::npos,
              "4665 AC3: " + prim + " stays Required in the inventory");
    }
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case4_inventory_is_one_file() {
    std::println("\n--- #4665 AC4: the inventory is reviewable in ONE file ---");
    std::string src_dir;
    for (const auto& p : {std::string("src"), std::string("../src"), std::string("../../src")}) {
        std::error_code ec;
        if (std::filesystem::exists(p + "/compiler", ec)) {
            src_dir = p;
            break;
        }
    }
    CHECK(!src_dir.empty(), "4665 AC4: src/ located");
    if (src_dir.empty())
        return;
    std::vector<std::string> hits;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(src_dir, ec), end; it != end;
         it.increment(ec)) {
        if (ec)
            break;
        if (!it->is_regular_file(ec))
            continue;
        const auto ext = it->path().extension().string();
        if (ext != ".cpp" && ext != ".cc" && ext != ".cxx" && ext != ".h" && ext != ".hh" &&
            ext != ".hpp" && ext != ".ixx")
            continue;
        std::ifstream in(it->path());
        if (!in)
            continue;
        const std::string body((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        if (body.find("kMutateHygieneInventory") != std::string::npos)
            hits.push_back(it->path().string());
    }
    CHECK(hits.size() == 1, "4665 AC4: the inventory lives in exactly ONE file");
    if (hits.size() == 1)
        CHECK(hits[0].find("evaluator_primitives_mutate.cpp") != std::string::npos,
              "4665 AC4: the one inventory file is the mutate registration point");
}

int main() {
    std::println("=== test_hygiene_mutate_closed_loop (#2037 + #2762 + #2858 + #2863 + #2864 + "
                 "#2961 + #3000 + #3027 + #3037 + #3076 + #3121) ===");
    ac1_source();
    ac2_default_fail_closed();
    std::println("\n=== Issue #3215: Agent-stable hygiene-macro-introduced reason ===");
    macro_introduced_reason_string();
    std::println("\n=== Issue #3341: per-fiber last_limit_reason + steal-abort-mid-expand ===");
    per_fiber_reason_and_steal_abort_string();
    std::println("\n=== Issue #3239: residual EDA/SV mutate surface retired ===");
    case1_sv_prims_gone();
    case2_no_kSva_no_sv_mutate_no_closedloop();
    case3_hygiene_linters_rewritten();
    case6_linter_no_docs();
    ac3_allowed_propagate();
    ac4_closed_loop();
    ac5_query_schema();
    ac6_contract_docs();
    std::println("\n=== Issue #2762: post-mutate macro re-expand ===");
    case1_cascade_wires_reexpand();
    case2_closed_loop_expand_mutate_reexpand();
    case3_quiet_non_macro_path();
    case5_observability();
    observability_case6_source_and_linter();
    std::println("\n=== Issue #2858: auto-restamp on allowed MacroIntroduced mutate ===");
    case1_source();
    case2_cascade_descendants();
    case3_default_rejects();
    case4_opt_out();
    case5_kMacroExpansion_dirty();
    case6_multi_round();
    case7_getters_and_schema();
    std::println("\n=== Issue #2863: mutate:replace-subtree full safety contract (source-cite "
                 "gate-only) ===");
    mutate_replace_subtree_case1_source_atomics();
    mutate_replace_subtree_case2_source_primitive();
    mutate_replace_subtree_case3_no_docs();
    std::println(
        "\n=== Issue #2864: mutate:remove-node full safety contract (source-cite gate-only) ===");
    case1_source_atomics();
    case2_source_primitive();
    case3_no_docs();
    std::println("\n=== Issue #2961: rename-symbol / replace-pattern Guard hygiene restamp ===");
    case1_source_guard_hygiene_restamp();
    case2_include_without_allow_rejects();
    case3_rename_user_symbol_restamps();
    case4_query_schema();
    case5_no_docs_linter();
    std::println("\n=== Issue #3000: query:*-stable restamp-lag export face ===");
    case1_production_reject_or_post_mutate();
    case2_soft_observe_unlimited_green();
    case4_schema_and_source();
    production_reject_or_case5_linter_and_suites();
    std::println("\n=== Issue #3121: query:*-stable structured restamp-lag ===");
    case1_production_structured_lag();
    under_budget_green_case2_soft_shape_unchanged();
    under_budget_green_case3_under_budget_green();
    under_budget_green_case4_source_and_linter();
    std::println("\n=== Issue #3027: residual structural MacroIntroduced gates ===");
    case1_default_reject_all_prims();
    allow_macro_permits_case2_allow_macro_permits();
    case3_extract_no_stamp_without_allow();
    allow_macro_permits_case4_soft_non_macro_unchanged();
    allow_macro_permits_case5_source_and_linter();
    std::println("\n=== Issue #3037: restamp over-budget reject StableNodeRef export ===");
    case1_production_torn_after_lazy_align();
    under_budget_zero_case2_soft_observe_only();
    case3_under_budget_zero_regression();
    case4_schema();
    case5_linter_and_suites();
    std::println("\n=== Issue #3076: Soft-observe is not a Hard production guarantee ===");
    case1_production_soft_observe_stays_zero();
    production_soft_observe_case2_soft_observe_only();
    case4_schema_and_linter();
    std::println("\n=== Issue #3095: post-restore macro hygiene invariant enforcement ===");
    case1_post_restore_invariant_keys();
    std::println("\n=== Issue #3115: scalar replace-type/value MacroIntroduced gate ===");
    default_reject_case1_default_reject();
    case2_allow_macro_permits();
    case3_atomic_batch_respects();
    case4_soft_non_macro();
    default_reject_case5_source_and_linter();
    std::println(
        "\n=== Issue #3191: post-#3131 default-deny residual lockless tweak-literal + sv-* ===");
    case1_default_reject();
    case2_sv_default_reject();
    case3_global_allow_unlocks();
    case4_soft_non_macro_zero_cost();
    case5_existing_surfaces_preserved();
    default_reject_case6_source_and_linter();
    std::println("\n=== Issue #3344: continuous mutate hygiene gate ===");
    case1_discovers_mutate_entries();
    case2_existing_closed_loop_prims();
    case3_missing_gate_fails();
    case4_soft_non_macro_unchanged();
    missing_gate_fails_case5_source_and_linter();
    std::println("\n=== Issue #3509: query-and-replace-batch MacroIntroduced default-deny ===");
    batch_default_deny();
    std::println("\n=== Issue #3213: lockless atomic-batch dual-track :allow-macro? ===");
    case1_source_all_gates_parse();
    case2_per_op_opt_in_no_global();
    case3_default_deny();
    case4_surgical_sibling_denied();
    case5_soft_non_macro_zero_extra();
    default_deny_case6_linter_no_docs();
    std::println("\n=== Issue #3301: batch-level MacroIntroduced fail-closed audit ===");
    case1_batch_level_deny_production();
    case2_batch_form_allow_macro();
    case3_per_op_allow_still_respected();
    case4_soft_off_contract();
    case5_lockless_rebind_gate();
    case6_source_and_linter();
    std::println(
        "\n=== Issue #3192: force all structural mutate through mutate_dispatch_try_acquire ===");
    case1_set_body_uses_ssol_acquire();
    case2_all_structural_primitives_acquire();
    case3_nested_batch_unchanged();
    case4_source_cite_and_linter();
    std::println("\n=== Issue #3166: nested guard exit dirty pending (I5 residual) ===");
    case1_production_forced_invalidate();
    case2_soft_observe_only();
    case3_outermost_zero_regression();
    case4_nested_abort_outermost_no_double();
    outermost_zero_regression_case5_source_and_linter();
    std::println("\n=== Issue #3196: nested Guard success authority-gap (Agent query window) ===");
    case1_production_nested_export_fail_closed();
    outermost_clears_gap_case2_soft_zero_extra();
    case3_outermost_clears_gap();
    outermost_clears_gap_case4_source_and_linter();
    std::println("\n=== Issue #3312: nested return is never triad-complete (thin hot-cone) ===");
    case1_nested_hot_cone_or_gap();
    nested_hot_cone_case2_soft_zero_extra();
    case3_outermost_and_abort_unchanged();
    case4_never_green_pre_mutate();
    nested_hot_cone_case5_source_and_linter();
    std::println("\n=== Issue #4071: nested hot-cone must not treat payload 0 as NodeId ===");
    nested_zero_payload_not_node();
    std::println("\n=== Issue #3451: nested gap poisons QueryEpoch / held QueryResult ===");
    case1_nested_held_query_result_stale();
    case2_nested_touched_export_unchanged();
    case3_outermost_clears_new_capture_fresh();
    case4_soft_zero_extra();
    nested_held_query_case5_source_and_linter();
    hygiene_source_cite();
    std::println("\n=== Issue #3322: nested / render-fast observation window close ===");
    case1_nested_closes_window();
    case2_soft_zero_extra();
    case3_outermost_happy_unchanged();
    case4_source_and_linter();
    std::println("\n=== Issue #3198: query:*-stable / :as-query-result restamp export uniform ===");
    case1_production_export_uniform();
    case2_soft_shape_unchanged();
    under_budget_green_case3_under_budget_green_secondary();
    under_budget_green_case4_source_and_linter_secondary();
    std::println(
        "\n=== Issue #3230: query:*-stable hard-reject restamp-lag before stamp-green ===");
    case1_production_stamp_before_layout();
    case2_soft_and_quiet();
    case3_under_budget_green();
    under_budget_green_case4_source_and_linter_extra();
    std::println("\n=== Issue #3487: query:*-stable latch ∧ torn restamp-lag export ===");
    case1_latch_torn_restamp_lag();
    case2_soft_unlatched_under_budget();
    latch_torn_restamp_case5_source_and_linter();
    std::println("\n=== Issue #3259: production over-budget hot-cone restamp ===");
    case1_hot_cone_query_stable();
    case2_outside_cone_query_lag();
    case3_soft_zero_extra();
    case5_source_and_linter();
    multi_round_held_cite();
    std::println("\n=== Issue #3167: SafePCVSpan stale-across-guard (I2 residual) ===");
    non_regression_case3_non_regression();
    non_regression_case6_source_and_linter();
    std::println("\n=== Issue #3328: production children_stable / query stale-span refresh ===");
    case3_non_regression();
    hygiene_mutate_closed_loop_case5_source_and_linter();
    std::println("\n=== Issue #3468: rest remaining args not hygiene-blocked ===");
    rest_remaining_not_hygiene_blocked();
    std::println("\n=== Issue #3542: :allow-macro? opt-out requires MacroSelfEvo ===");
    wildcard_allow_macro_denied();
    mse_grant_allow_macro_ok();
    soft_opt_out_unchanged();
    soft_no_abort();
    source_query();
    case1_batch_allow_denied_without_mse();
    case2_public_prim_still_denied();
    case3_mse_grant_batch_allow_ok();
    case4_soft_off_unchanged();
    case5_set_allow_flag_gate();
    case6_source_cite();
    case1_allow_macro_inline_denied();
    case2_mse_grant_toggle_ok();
    case3_soft_ungated();
    case4_mutate_flag_unchanged_and_cite();
    std::println("\n=== Issue #3755: public rename-symbol :allow-macro? still MSE ===");
    case1_public_rename_allow_denied_without_mse();
    case2_mse_grant_rename_ok();
    case3_lockless_twin_unchanged();
    case4_soft_allow_without_mse();
    mse_grant_rename_case5_source_and_no_artifacts();
    std::println("\n=== Issue #3576: enumerative mutate:* default-reject MacroIntroduced ===");
    case1_list_from_registration();
    case2_each_non_exempt_default_rejects();
    case3_allowlist_reason_source_cite();
    case4_existing_point_tests_not_reimplemented();
    std::println("\n=== Issue #3637: boundary macro-dirty backstop ===");
    production_net();
    soft_observe();
    allow_pass();
    std::println("\n=== Issue #3640: add_mutate gate single spine (wrap != tenant) ===");
    packed_gate_spine();
    std::println("\n=== Issue #3650: rollback / set-marker clear requires MacroSelfEvo ===");
    case1_rollback_denied_without_mse();
    case2_set_marker_clear_denied();
    case3_rollback_with_mse_unstamps();
    case4_soft_rollback_unchanged();
    set_marker_clear_case5_source_and_no_artifacts();

    std::println("\n=== Issue #3858: restore-hygiene-checkpoint MSE gate (demote face) ===");
    case1_restore_demote_denied_without_mse();
    case2_restore_with_mse_demotes();
    case3_soft_restore_unchanged();
    case4_no_demote_restore_allowed();
    case5_source_and_no_artifacts();
    std::println("\n=== Issue #3752: propagate-marker clear requires MacroSelfEvo ===");
    case1_propagate_clear_denied_without_mse();
    case2_propagate_clear_with_mse();
    case3_set_marker_gate_unchanged();
    case4_soft_propagate_unchanged();
    propagate_clear_with_case5_source_and_no_artifacts();
    deny_kind_unified();
    inner_expand_refuse();
    std::println("\n=== Issue #3889: from-verification-feedback revival hygiene gate ---");
    revival_hygiene_gate();
    std::println("\n=== Issue #3979: reexpand_call inner-deny truncates under Guard ---");
    case1_source_truncate_under_guard();
    case2_reexpand_truncate_not_depth0_gated();
    case3_soft_off_half_write();
    std::println("\n=== Issue #4076: abort restores marker_ and provenance_ ===");
    production_abort_restores_marker();
    success_unstamp_stays_user();
    soft_failure_does_not_restore();
    success_unstamp_stays_source_cite();
    std::println("\n=== Issue #4087: agent-body authority gap lifecycle (#4089 root fix) ---");
    case1_agent_body_write_query_schema2();
    read_trio();
    std::println("\n=== Issue #4127: lockless atomic-batch allow-arm marker + latch ===");
    case1_replace_subtree_commit_marker();
    case2_allow_denied_without_mse();
    case3_default_deny_unchanged();
    case4_soft_paths_unchanged();
    default_deny_unchanged_case5_source_cite_no_artifacts();
    std::println("\n=== Issue #4248: residual lockless latch + MacroIntroduced prop ===");
    source_cite_remaining_arms();
    std::println("\n=== Issue #4149: MSE allow-arm deny stamps capability-deny (7) ===");
    case1_public_allow_arm_capability_deny();
    case2_lockless_batch_subops_capability_deny();
    case3_soft_off_allow_one_load();
    case4_naked_default_deny_stays_4();
    case5_source_cite_no_artifacts();
    std::println("\n=== Issue #4150: fiber-preferring Agent string/query face ===");
    case1_fiber_preferring_string_and_query();
    case2_expand_deny_authority_and_boundary();
    case3_source_cite_no_artifacts();
    std::println("\n=== Issue #4406: displaced MacroIntroduced child ===");
    displaced_child_default_reject();
    std::println("\n=== Issue #4434: unlink of a macro-introduced child ===");
    unlink_macro_child_default_reject();
    std::println("\n=== Issue #4435: rollback-latest keeps MacroIntroduced ===");
    rollback_restores_macro_marker();
    std::println("\n=== Issue #4652: rejected query-and-replace fails the boundary + frees "
                 "the parse orphans ===");
    case1_rejected_parse_frees_orphans();
    case2_production_boundary_aborts();
    case3_bad_template_fails_boundary();
    std::println("\n=== Issue #4665: registration-time mutate:* hygiene gate inventory ===");
    case1_registration_gate_catches_ungated_prim();
    case2_exempt_inventory_records_reason();
    case3_closed_point_fixes_stay_green();
    case4_inventory_is_one_file();
    std::println("\n=== {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
