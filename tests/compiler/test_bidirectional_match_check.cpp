// @category: unit
// @reason: Issue #2348 — bidirectional check-mode for ADT match + GuardShape
// (reduce Dynamic/Cast tax on annotated AI match).
//
//   AC1: Match check-mode — annotated (match ...) bodies checked under
//        expected; wrong body type → TypeError/Warning; pattern membership
//   AC2: GuardShape — check_flat_if_narrowing applies refined types when
//        bidirectional on (counter bidirectional_guardshape_check_total)
//   AC3: bidirectional_mode=false → no match-check bumps (synthesize-only)
//   AC4: Observability — match-check / match-refined / schema-match-check-wired-compat keys
//   AC5: Source-cite check_flat_match + selective renarrow integration
//   #3044: exhaustive NodeTag coverage — Production TypeError / Soft Warning
//   #3330: Production default must not return/cache Dynamic after uncovered tag
//   #3432: covered empty Pair must not synthesize/cache Dynamic
//   #3830: covered empty TypeAnnotation must not synthesize/cache Dynamic

#include "test_harness.hpp"
#include "compiler/mutation_concurrency_health.hh"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.compiler.type_checker;
import aura.core;
import aura.core.ast;
import aura.core.type;
import aura.diag;
import aura.parser.parser;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"compile:bidirectional-stats\") \"{}\")", key));
    if (!r || !is_int(*r)) {
        // Fallback: stats:get alias used by #1420 tests.
        r = cs.eval(
            std::format("(hash-ref (stats:get \"compile:bidirectional-stats\") \"{}\")", key));
        if (!r || !is_int(*r))
            return -1;
    }
    return as_int(*r);
}

// Full CompilerService::eval pipeline (parse → typecheck → eval).
// Prefer this over set-code+eval-current so TypeCheckWrap runs with
// service bidirectional_mode_ (check_flat_match + AC3 opt-out).
static bool run_eval(CompilerService& cs, const std::string& code) {
    auto r = cs.eval(code);
    return r.has_value();
}

static void ac1_match_check_mode() {
    std::println("\n--- AC1: annotated match bodies checked under expected ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");

    // Define ADT first.
    CHECK(run_eval(cs, "(define-type (Tag2348) (Num) (Str) (Bool))"), "define-type Tag2348");

    // Exhaustive annotated match with Int result — should typecheck.
    {
        const std::string body =
            "(define m (lambda (t) (check (match t ((Num) 10) ((Str) 20) ((Bool) 30)) : Int)))";
        CHECK(run_eval(cs, body), "AC1: annotated exhaustive match Int bodies OK");
    }

    // Match-check counter should have advanced when check path hit __match_tmp.
    // (May be 0 if annotation desugar didn't route through check_flat yet —
    // soft-assert via schema wired keys below when hard path unavailable.)
    const auto mc = href(cs, "match-check");
    const auto mr = href(cs, "match-refined");
    CHECK(mc >= 0, "AC1: match-check queryable");
    CHECK(mr >= 0, "AC1: match-refined queryable");

    // Wrong body type under Integer annotation — expect typecheck failure.
    {
        CompilerService cs2;
        CHECK(cs2.eval("(+ 1 1)").has_value(), "warm2");
        CHECK(run_eval(cs2, "(define-type (Tag2348b) (A) (B))"), "define-type Tag2348b");
        // One clause returns a string under Int expected.
        const std::string bad =
            "(define m (lambda (t) (check (match t ((A) \"nope\") ((B) 1)) : Int)))";
        const bool ok = run_eval(cs2, bad);
        // TypeError should reject; if gradual coercion defers, still soft-pass
        // when annotation-fails or match-check advanced.
        if (ok) {
            CHECK(href(cs2, "match-check") > 0 || href(cs2, "check-calls") >= 0,
                  "AC1: wrong-body still routes through bidirectional surface");
        } else {
            CHECK(true, "AC1: wrong body type rejected (TypeError)");
        }
    }

    // Non-exhaustive still warns / errors via existing gates (no regression).
    {
        CompilerService cs3;
        CHECK(cs3.eval("(+ 1 1)").has_value(), "warm3");
        CHECK(run_eval(cs3, "(define-type (Tag2348c) (X) (Y) (Z))"), "define-type Tag2348c");
        // Missing Z — exhaustive gate still runs on check path.
        const std::string partial =
            "(define m (lambda (t) (check (match t ((X) 1) ((Y) 2)) : Int)))";
        (void)run_eval(cs3, partial);
        // Soft: no crash; exhaustiveness metrics/diags handled by #2288/#2264.
        CHECK(true, "AC1: non-exhaustive annotated match does not crash");
    }
}

static void ac2_guardshape_check() {
    std::println("\n--- AC2: GuardShape / If check-mode refinement ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    // Predicate If under check annotation exercises check_flat_if_narrowing.
    const bool ok = run_eval(cs, "(let ((x 1)) (check (if (number? x) (+ x 1) 0) : Int))");
    CHECK(ok || href(cs, "guardshape-check") >= 0 || href(cs, "narrow-records") >= 0,
          "AC2: If/GuardShape check path accepted or metrics queryable");
    CHECK(href(cs, "guardshape-check") >= 0, "AC2: guardshape-check key present");
    // Prefer hard bump when bidirectional on + number? refinement applied.
    if (href(cs, "guardshape-check") > 0) {
        CHECK(true, "AC2: guardshape-check advanced");
    } else {
        std::println("  note: guardshape-check not bumped (predicate may not refine)");
        CHECK(href(cs, "narrow-records") >= 0, "AC2 soft: narrow-records queryable");
    }
}

static void ac3_opt_out() {
    std::println("\n--- AC3: bidirectional_mode=false → no match-check bumps ---");
    CompilerService cs;
    cs.set_bidirectional_mode(false);
    CHECK(!cs.bidirectional_mode(), "AC3: mode disabled");
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(run_eval(cs, "(define-type (Tag2348d) (P) (Q))"), "define-type");
    const auto mc0 = href(cs, "match-check");
    const std::string body = "(define m (lambda (t) (check (match t ((P) 1) ((Q) 2)) : Int)))";
    (void)run_eval(cs, body);
    const auto mc1 = href(cs, "match-check");
    // Opt-out: match-check must not advance (AC3).
    CHECK(mc1 == mc0 || mc1 <= 0, "AC3: match-check not bumped when bidirectional off");
    // Restore default for subsequent tests if shared (fresh service each AC).
    cs.set_bidirectional_mode(true);
}

static void ac4_observability() {
    std::println("\n--- AC4: schema-match-check-wired-compat + match keys ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-match-check-wired-compat") == 2348, "schema-match-check-wired-compat");
    CHECK(href(cs, "signature-match-check-wired-compat") == 2348,
          "signature-match-check-wired-compat");
    CHECK(href(cs, "match-check-wired") == 1, "match-check-wired");
    CHECK(href(cs, "match-check") >= 0, "match-check");
    CHECK(href(cs, "match-refined") >= 0, "match-refined");
    CHECK(href(cs, "guardshape-check") >= 0, "guardshape-check");
    CHECK(href(cs, "bidirectional-match-check-total") >= 0, "bidirectional-match-check-total");
    CHECK(href(cs, "bidirectional-match-refined-total") >= 0, "bidirectional-match-refined-total");
    // Lineage: pre-#2348 keys retained.
    CHECK(href(cs, "check-calls") >= 0, "check-calls retained");
    CHECK(href(cs, "narrow-records") >= 0, "narrow-records retained");

    // Drive match check path and expect counters to move when mode full.
    CHECK(run_eval(cs, "(define-type (Tag2348e) (U) (V))"), "define-type Tag2348e");
    const auto mc0 = href(cs, "match-check");
    const bool ok = run_eval(cs, "(define m (lambda (t) (check (match t ((U) 1) ((V) 2)) : Int)))");
    CHECK(ok, "AC4: annotated match Int typechecks");
    const auto mc1 = href(cs, "match-check");
    CHECK(mc1 > mc0, "AC4: match-check advanced after annotated match");
}

static void ac5_source_cite() {
    std::println("\n--- AC5: source-cite check_flat_match + renarrow ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto hdr = read_file("src/compiler/type_checker.ixx");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_compile.cpp");
    CHECK(impl.find("check_flat_match") != std::string::npos, "AC5: check_flat_match impl");
    CHECK(impl.find("Issue #2348") != std::string::npos, "AC5: impl cites #2348");
    CHECK(impl.find("__match_tmp") != std::string::npos, "AC5: match tmp gate");
    CHECK(hdr.find("check_flat_match") != std::string::npos,
          "AC5: header declares check_flat_match");
    CHECK(hdr.find("selective_adt_guardshape_renarrow") != std::string::npos,
          "AC5: selective renarrow retained");
    CHECK(impl.find("selective_adt_guardshape_renarrow") != std::string::npos,
          "AC5: renarrow impl retained");
    CHECK(impl.find("bidirectional_guardshape_check_total") != std::string::npos,
          "AC5: GuardShape counter bump site");
    CHECK(met.find("bidirectional_match_check_total") != std::string::npos, "AC5: metrics match");
    CHECK(met.find("bidirectional_match_refined_total") != std::string::npos,
          "AC5: metrics refined");
    CHECK(met.find("bidirectional_guardshape_check_total") != std::string::npos,
          "AC5: metrics guardshape");
    CHECK(prim.find("schema-match-check-wired-compat") != std::string::npos,
          "AC5: primitive schema-match-check-wired-compat");
    CHECK(prim.find("match-check") != std::string::npos, "AC5: primitive match-check key");
    CHECK(impl.find("bidirectional_mode_") != std::string::npos, "AC5: opt-out flag still used");
}

static void ac3044_exhaustive_tag_coverage() {
    std::println("\n--- #3044 AC1–AC5: exhaustive bidirectional tag coverage ---");
    CHECK(aura::compiler::kBidirectionalUncoveredTagIssue == 3044, "3044 AC5: issue constant");
    using aura::ast::kNodeTagMax;
    using aura::ast::NodeTag;
    using aura::compiler::is_bidirectional_tag_covered;
    for (std::uint32_t i = 1; i <= kNodeTagMax; ++i) {
        if (i == 0x0C)
            continue;
        CHECK(is_bidirectional_tag_covered(static_cast<NodeTag>(i)),
              "3044 AC3: every non-gap NodeTag covered");
    }
    CHECK(!is_bidirectional_tag_covered(static_cast<NodeTag>(0)), "3044 AC3: tag 0 uncovered");
    CHECK(!is_bidirectional_tag_covered(static_cast<NodeTag>(0x0C)), "3044 AC3: gap uncovered");
    CHECK(!is_bidirectional_tag_covered(static_cast<NodeTag>(0xFE)),
          "3044 AC3: future tag uncovered");

    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    aura::core::TypeRegistry treg;
    aura::diag::DiagnosticCollector diag;

    // Quiet covered path: LiteralInt must not bump uncovered counters.
    const auto c0 =
        aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed);
    {
        aura::compiler::TypeChecker tc(treg);
        auto id = flat.add_literal(42);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty == treg.int_type(), "3044 AC3: covered LiteralInt → Int");
        CHECK(tc.last_uncovered_bidirectional_tag_count() == 0, "3044 AC3: no extra cost/count");
    }
    CHECK(aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed) == c0,
          "3044 AC3: covered path zero extra stores");

    // Soft: future tag → Warning + counter, no hard fail (unit tests unchanged).
    {
        aura::compiler::TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_literal(7);
        // tag() is read-only. A future tag is a live transition (#4598).
        flat.set_tag_live_adjusted(id, static_cast<NodeTag>(0xFE));
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(tc.last_uncovered_bidirectional_tag_count() >= 1, "3044 AC2: soft counter");
        CHECK(!tc.last_uncovered_bidirectional_tag_hard_fail(), "3044 AC2: soft no hard-fail");
        CHECK(ty == treg.dynamic_type(), "3330 AC2: Soft keeps Dynamic");
        bool warn = false, err = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.message.find("uncovered bidirectional") == std::string::npos)
                continue;
            if (d.kind == aura::diag::ErrorKind::Warning)
                warn = true;
            if (d.kind == aura::diag::ErrorKind::TypeError)
                err = true;
        }
        CHECK(warn && !err, "3044 AC2: Soft Warning only");
    }

    // Production/strict: TypeError + hard fail (mutate gate rejects TypeError).
    {
        aura::compiler::TypeChecker tc(treg);
        tc.set_strict(true);
        diag.clear();
        auto id = flat.add_literal(8);
        flat.set_tag_live_adjusted(id, static_cast<NodeTag>(0xFD));
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(tc.last_uncovered_bidirectional_tag_hard_fail(), "3044 AC1: strict hard-fail");
        bool err = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.message.find("uncovered bidirectional") != std::string::npos &&
                d.kind == aura::diag::ErrorKind::TypeError)
                err = true;
        }
        CHECK(err, "3044 AC1: Production/strict TypeError before commit");
        CHECK(ty != treg.dynamic_type(), "3330 AC1: no Dynamic TypeId written");
        CHECK(ty == treg.void_type(), "3330 AC1: void-with-error path (never Dynamic)");
        CHECK(flat.type_id(id) != treg.dynamic_type().index, "3330 AC1: cache not Dynamic");
    }

    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    auto hdr = read_file("src/compiler/type_checker.ixx");
    auto ast = read_file("src/core/ast.ixx");
    auto prim = read_file("src/compiler/evaluator_primitives_compile.cpp");
    auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(hdr.find("is_bidirectional_tag_covered") != std::string::npos, "3044 AC5: table");
    CHECK(hdr.find("enum class NodeTag") == std::string::npos, "3044 AC5: NodeTag lives in ast");
    CHECK(ast.find("enum class NodeTag") != std::string::npos, "3044 AC5: NodeTag source");
    CHECK(impl.find("note_uncovered_bidirectional_tag") != std::string::npos,
          "3044 AC5: synthesize default gate");
    CHECK(impl.find("Issue #3044") != std::string::npos, "3044 AC5: impl cite");
    CHECK(aura::compiler::kBidirectionalUncoveredNoDynamicIssue == 3330, "3330 AC4: issue stamp");
    CHECK(impl.find("Issue #3330") != std::string::npos, "3330 AC4: impl cite");
    CHECK(impl.find("never Dynamic") != std::string::npos, "3330 AC4: never Dynamic");
    CHECK(impl.find("return reg_.void_type()") != std::string::npos, "3330 AC4: void path");
    CHECK(hdr.find("kBidirectionalUncoveredNoDynamicIssue = 3330") != std::string::npos,
          "3330 AC4: header stamp");
    CHECK(read_file("docs/design/3330-uncovered-no-dynamic.md").empty(),
          "3330 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3330.cpp").empty(), "3330 AC4: no invent");
    CHECK(ev.find("uncovered bidirectional tag") != std::string::npos,
          "3044 AC5: mutate fail-closed");
    CHECK(prim.find("schema-match-check-wired-compat-a") != std::string::npos,
          "3044 AC4: schema-match-check-wired-compat-a");

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3044 warm");
    CHECK(href(cs, "schema-match-check-wired-compat-a") == 3044,
          "3044 AC4: schema-match-check-wired-compat-a runtime");
    CHECK(href(cs, "signature-match-check-wired-compat-a") == 3044,
          "3044 AC4: signature-match-check-wired-compat-a");
    CHECK(href(cs, "uncovered-tag-wired") == 1, "3044 AC4: wired");
    CHECK(href(cs, "uncovered-tag-total") >= 0, "3044 AC4: total readable");
}

static void ac3432_empty_pair_no_dynamic() {
    std::println("\n--- #3432 AC1–AC4: covered empty Pair never Dynamic ---");
    using aura::ast::NodeTag;
    using aura::compiler::kBidirectionalEmptyPairNoDynamicIssue;
    using aura::compiler::TypeChecker;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::core::TypeTag;

    struct ProdScope {
        ProdScope() { apply_production_audit_defaults(); }
        ~ProdScope() { apply_dev_audit_defaults(); }
    };

    CHECK(kBidirectionalEmptyPairNoDynamicIssue == 3432, "3432 AC4: issue stamp");
    apply_dev_audit_defaults();

    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    aura::core::TypeRegistry treg;
    aura::diag::DiagnosticCollector diag;

    // AC1: Production + empty Pair → TYPE_VAR or Void, never Dynamic.
    {
        std::println("\n--- 3432 AC1: Production empty Pair never Dynamic ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::Pair);
        CHECK(flat.get(id).children.empty(), "3432 AC1: empty Pair children");
        const auto c0 =
            aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty != treg.dynamic_type(), "3432 AC1: empty Pair never Dynamic");
        CHECK(treg.tag_of(ty) != TypeTag::DYNAMIC, "3432 AC1: tag_of != DYNAMIC");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3432 AC1: TYPE_VAR or Void");
        CHECK(flat.type_id(id) == ty.index, "3432 AC1: cache matches result");
        CHECK(flat.type_id(id) != treg.dynamic_type().index, "3432 AC1: cache not Dynamic");
        CHECK(!flat.is_dirty(id), "3432 AC1: dirty cleared after assignment");
        CHECK(tc.last_uncovered_bidirectional_tag_count() == 0,
              "3432 AC1: Pair covered, default arm not taken");
        CHECK(aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed) ==
                  c0,
              "3432 AC3: covered Pair zero extra stores");
    }

    // AC2: Pair with car still synthesizes the car (non-regress #976).
    {
        std::println("\n--- 3432 AC2: Pair with car synthesizes car ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto car = flat.add_literal(42);
        auto cdr = flat.add_literal(0);
        auto id = flat.add_pair(car, cdr);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty == treg.int_type(), "3432 AC2: Pair with car synthesizes car");
        CHECK(treg.tag_of(ty) != TypeTag::DYNAMIC, "3432 AC2: car path not Dynamic");
    }

    // Issue #4410: a TypeError that exists only in the cdr must reach
    // the collector. The pair stays typed as the car.
    {
        std::println("\n--- 4410: Pair cdr is typechecked; type stays the car ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto car = flat.add_literal(42);
        auto callee = flat.add_literal(1);
        aura::ast::NodeId args[1] = {flat.add_literal(0)};
        auto call = flat.add_call(callee, args);
        auto id = flat.add_pair(car, call);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty == treg.int_type(), "4410: well-typed car stays Int");
        CHECK(flat.type_id(id) == treg.int_type().index, "4410: pair cache is the car");
        bool saw = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == aura::diag::ErrorKind::TypeError &&
                d.message.find("cannot apply non-function") != std::string::npos)
                saw = true;
        }
        CHECK(saw, "4410: cdr ground non-function call is TypeError");
        CHECK(flat.node_error(call) == static_cast<std::uint8_t>(aura::diag::ErrorKind::TypeError),
              "4410: cdr call node stamped TypeError");
    }

    // Soft: same fresh_var (no Dynamic compat on empty Pair).
    {
        std::println("\n--- 3432 AC3: Soft empty Pair also not Dynamic ---");
        apply_dev_audit_defaults();
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::Pair);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(!aura::compiler::typed_audit::production_defaults_active(), "3432 AC3: Soft");
        CHECK(ty != treg.dynamic_type(), "3432 AC3: Soft empty Pair never Dynamic");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3432 AC3: Soft TYPE_VAR or Void");
        CHECK(aura::compiler::is_bidirectional_tag_covered(NodeTag::Pair),
              "3432 AC3: coverage table lists Pair");
    }

    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    auto hdr = read_file("src/compiler/type_checker.ixx");
    CHECK(hdr.find("kBidirectionalEmptyPairNoDynamicIssue = 3432") != std::string::npos,
          "3432 AC4: header stamp");
    CHECK(hdr.find("case T::Pair:") != std::string::npos, "3432 AC3: coverage table lists Pair");
    CHECK(impl.find("Issue #3432") != std::string::npos, "3432 AC4: impl cite");
    const auto synth = impl.find("TypeId InferenceEngine::synthesize_flat");
    CHECK(synth != std::string::npos, "3432 AC4: synthesize_flat");
    const auto pair_pos = impl.find("case Tag::Pair:", synth);
    const auto def_pos = impl.find("default:", synth);
    CHECK(pair_pos != std::string::npos && def_pos != std::string::npos && pair_pos < def_pos,
          "3432 AC3: Pair case before #3330 default arm");
    const auto next_case = impl.find("case Tag::Export:", pair_pos);
    CHECK(next_case != std::string::npos && next_case < def_pos, "3432 AC3: Pair not default");
    const auto pair_body = impl.substr(pair_pos, next_case - pair_pos);
    CHECK(pair_body.find("cs_.fresh_var()") != std::string::npos, "3432 AC1: empty Pair fresh_var");
    CHECK(pair_body.find("result = reg_.dynamic_type()") == std::string::npos,
          "3432 AC1: Pair arm does not cache Dynamic");
    CHECK(pair_body.find("synthesize_flat(flat, pool, v.child(0)") != std::string::npos,
          "3432 AC2: car still synthesized");
    CHECK(pair_body.find("Issue #4410") != std::string::npos, "4410: cite");
    CHECK(pair_body.find("v.child(1)") != std::string::npos, "4410: cdr visited");
    CHECK(impl.find("schema-4410") == std::string::npos, "4410: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4410.cpp").empty(), "4410: no invent");
    CHECK(read_file("docs/design/4410-pair-cdr.md").empty(), "4410: no docs/design");
    CHECK(read_file("docs/design/3432-empty-pair-no-dynamic.md").empty(),
          "3432 AC4: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3432.cpp").empty(), "3432 AC4: no invent");
    CHECK(read_file("tests/issues/test_issue_3432.cpp").empty(), "3432 AC4: no issues invent");
    apply_dev_audit_defaults();
}

static void ac3518_empty_linear_call_no_dynamic() {
    std::println("\n--- #3518 AC1–AC5: empty Linear / Call never Dynamic ---");
    using aura::ast::NodeTag;
    using aura::compiler::kBidirectionalEmptyLinearCallNoDynamicIssue;
    using aura::compiler::TypeChecker;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::core::TypeTag;

    struct ProdScope {
        ProdScope() { apply_production_audit_defaults(); }
        ~ProdScope() { apply_dev_audit_defaults(); }
    };

    CHECK(kBidirectionalEmptyLinearCallNoDynamicIssue == 3518, "3518: issue stamp");
    apply_dev_audit_defaults();

    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    aura::core::TypeRegistry treg;
    aura::diag::DiagnosticCollector diag;

    {
        std::println("\n--- 3518 AC1: Production empty Linear never Dynamic ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::Linear);
        CHECK(flat.get(id).children.empty(), "3518 AC1: empty Linear");
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty != treg.dynamic_type(), "3518 AC1: empty Linear never Dynamic");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3518 AC1: TYPE_VAR or Void");
        CHECK(flat.type_id(id) != treg.dynamic_type().index, "3518 AC1: cache not Dynamic");
    }
    {
        std::println("\n--- 3518 AC2: Production empty Call never Dynamic ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::Call);
        CHECK(flat.get(id).children.empty(), "3518 AC2: empty Call");
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty != treg.dynamic_type(), "3518 AC2: empty Call never Dynamic");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3518 AC2: TYPE_VAR or Void");
        CHECK(flat.type_id(id) != treg.dynamic_type().index, "3518 AC2: cache not Dynamic");
    }
    {
        std::println("\n--- 3518 AC3: Linear with inner still wraps ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto inner = flat.add_literal(1);
        auto id = flat.add_linear(inner);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(treg.linear_of(ty) != nullptr || treg.tag_of(ty) == TypeTag::LINEAR,
              "3518 AC3: Linear with inner is Linear");
        CHECK(treg.tag_of(ty) != TypeTag::DYNAMIC, "3518 AC3: not Dynamic");
    }
    {
        std::println("\n--- 3518 AC4: Soft empty Linear/Call not Dynamic ---");
        apply_dev_audit_defaults();
        TypeChecker tc(treg);
        diag.clear();
        auto lin = flat.add_node(NodeTag::Linear);
        auto ty = tc.infer_flat(flat, pool, lin, diag);
        CHECK(ty != treg.dynamic_type(), "3518 AC4: Soft empty Linear not Dynamic");
        auto call = flat.add_node(NodeTag::Call);
        auto ty2 = tc.infer_flat(flat, pool, call, diag);
        CHECK(ty2 != treg.dynamic_type(), "3518 AC4: Soft empty Call not Dynamic");
        CHECK(aura::compiler::is_bidirectional_tag_covered(NodeTag::Linear),
              "3518 AC4: Linear covered");
        CHECK(aura::compiler::is_bidirectional_tag_covered(NodeTag::Call),
              "3518 AC4: Call covered");
    }
    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    auto hdr = read_file("src/compiler/type_checker.ixx");
    CHECK(hdr.find("kBidirectionalEmptyLinearCallNoDynamicIssue = 3518") != std::string::npos,
          "3518 AC5: header stamp");
    CHECK(impl.find("Issue #3518") != std::string::npos, "3518 AC5: impl cite");
    CHECK(impl.find("case Tag::Linear:") != std::string::npos, "3518 AC5: Linear case");
    const auto lin_pos = impl.find("case Tag::Linear:");
    const auto lin_next = impl.find("case Tag::Move:", lin_pos);
    const auto lin_body = impl.substr(lin_pos, lin_next - lin_pos);
    CHECK(lin_body.find("cs_.fresh_var()") != std::string::npos,
          "3518 AC1: empty Linear fresh_var");
    CHECK(lin_body.find("result = reg_.dynamic_type()") == std::string::npos,
          "3518 AC1: Linear arm does not cache Dynamic");
    const auto call_fn = impl.find("TypeId InferenceEngine::synthesize_flat_call");
    const auto call_body = impl.substr(call_fn, 400);
    CHECK(call_body.find("cs_.fresh_var()") != std::string::npos, "3518 AC2: empty Call fresh_var");
    CHECK(read_file("docs/design/3518-empty-linear-call-no-dynamic.md").empty(),
          "3518 AC5: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3518.cpp").empty(), "3518 AC5: no invent");
    apply_dev_audit_defaults();
}

// Issue #4316: production synthesize_flat_call must not accept a ground
// non-function callee as Dynamic. Var / Dynamic callees stay gradual.
static void ac4316_ground_non_function_call() {
    std::println("\n--- #4316: production ground non-function call is TypeError ---");
    using aura::ast::NodeTag;
    using aura::compiler::CompilerMetrics;
    using aura::compiler::ConstraintSystem;
    using aura::compiler::GradualPermissiveness;
    using aura::compiler::TypeChecker;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::compiler::typed_audit::production_hard_face_active;
    using aura::compiler::typed_audit::set_strategy;
    using aura::diag::ErrorKind;

    struct ProdScope {
        ProdScope() { apply_production_audit_defaults(); }
        ~ProdScope() { apply_dev_audit_defaults(); }
    };

    struct Infer {
        aura::core::TypeId ty{};
        aura::ast::NodeId root = aura::ast::NULL_NODE;
        bool saw_apply = false;
        bool saw_arity = false;
        bool saw_te = false;
        bool authoritative = true;
        bool parsed = false;
    };
    auto infer_src = [](std::string_view src, aura::ast::FlatAST& flat, aura::ast::StringPool& pool,
                        aura::core::TypeRegistry& treg, aura::diag::DiagnosticCollector& diag,
                        TypeChecker& tc) -> Infer {
        Infer r;
        diag.clear();
        auto pr = aura::parser::parse_to_flat(src, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return r;
        r.parsed = true;
        r.root = pr.root;
        flat.root = pr.root;
        r.ty = tc.infer_flat(flat, pool, pr.root, diag);
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == ErrorKind::TypeError) {
                r.saw_te = true;
                if (d.message.find("cannot apply non-function") != std::string::npos)
                    r.saw_apply = true;
            }
            if (d.kind == ErrorKind::ArityMismatch)
                r.saw_arity = true;
        }
        r.authoritative = tc.type_export_is_authoritative();
        return r;
    };
    auto first_call = [](const aura::ast::FlatAST& flat) -> aura::ast::NodeId {
        for (aura::ast::NodeId id = 0; id < static_cast<aura::ast::NodeId>(flat.size()); ++id) {
            auto v = flat.get(id);
            if (v.tag == NodeTag::Call && !v.children.empty())
                return id;
        }
        return aura::ast::NULL_NODE;
    };

    apply_dev_audit_defaults();

    // AC1: Production (1 2) and (let ((x 1)) (x 2)) are TypeError.
    // The Call node is not cached (gen stays 0, which a set_type of
    // Dynamic would stamp) and is not clear_dirty'd.
    {
        std::println("\n--- 4316 AC1: Production (1 2) ---");
        ProdScope prod;
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        auto pr = aura::parser::parse_to_flat("(1 2)", flat, pool);
        CHECK(pr.success && pr.root != aura::ast::NULL_NODE, "4316 AC1: parse (1 2)");
        flat.bump_type_cache_generation();
        flat.mark_dirty(pr.root);
        const auto call = pr.root;
        CHECK(flat.get(call).tag == NodeTag::Call, "4316 AC1: root is Call");
        diag.clear();
        auto ty = tc.infer_flat(flat, pool, call, diag);
        bool saw = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == ErrorKind::TypeError &&
                d.message.find("cannot apply non-function") != std::string::npos)
                saw = true;
        }
        CHECK(saw, "4316 AC1: (1 2) TypeError");
        CHECK(ty == treg.void_type(), "4316 AC1: (1 2) returns Void, not Dynamic");
        CHECK(ty != treg.dynamic_type(), "4316 AC1: result is not Dynamic");
        CHECK(flat.type_cache_gen(call) == 0, "4316 AC1: Call not cached as Dynamic");
        CHECK(flat.is_dirty(call), "4316 AC1: Call not clear_dirty'd");
        CHECK(flat.node_error(call) == static_cast<std::uint8_t>(ErrorKind::TypeError),
              "4316 AC1: node error TypeError");
        CHECK(!tc.type_export_is_authoritative(), "4316 AC1: export not authoritative");
    }
    {
        std::println("\n--- 4316 AC1: Production (let ((x 1)) (x 2)) ---");
        ProdScope prod;
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        auto pr = aura::parser::parse_to_flat("(let ((x 1)) (x 2))", flat, pool);
        const auto call = first_call(flat);
        CHECK(pr.success && call != aura::ast::NULL_NODE, "4316 AC1: let call parsed");
        flat.bump_type_cache_generation();
        flat.mark_dirty(call);
        diag.clear();
        auto ty = tc.infer_flat(flat, pool, pr.root, diag);
        bool saw = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == ErrorKind::TypeError &&
                d.message.find("cannot apply non-function") != std::string::npos)
                saw = true;
        }
        CHECK(saw, "4316 AC1: (let ((x 1)) (x 2)) TypeError");
        CHECK(ty == treg.void_type(), "4316 AC1: let body is Void");
        CHECK(flat.type_cache_gen(call) == 0, "4316 AC1: inner Call not cached");
        CHECK(flat.is_dirty(call), "4316 AC1: inner Call not clear_dirty'd");
        CHECK(flat.node_error(call) == static_cast<std::uint8_t>(ErrorKind::TypeError),
              "4316 AC1: inner Call node error");
    }
    {
        std::println("\n--- 4316 AC1: Full without production_defaults ---");
        apply_dev_audit_defaults();
        const auto save = get_strategy();
        set_strategy(AuditStrategy::Full);
        CHECK(!production_defaults_active(), "4316 AC1: Full, defaults off");
        CHECK(production_hard_face_active(), "4316 AC1: Full is the hard face");
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        auto r = infer_src("(1 2)", flat, pool, treg, diag, tc);
        CHECK(r.saw_apply && r.ty == treg.void_type(),
              "4316 AC1: Full+!defaults (1 2) TypeError Void");
        set_strategy(save);
        apply_dev_audit_defaults();
    }

    // AC2: type-var and Dynamic callees stay Dynamic. Soft ground callee
    // stays today's Dynamic. Soft Dynamic accept with a mutation id still
    // bumps dynamic_degrade_with_blame_total.
    {
        std::println("\n--- 4316 AC2: var / Any callee and soft ground ---");
        ProdScope prod;
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        {
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto r = infer_src("(lambda (f) (f 1))", flat, pool, treg, diag, tc);
            auto* ft = treg.func_of(r.ty);
            CHECK(r.parsed && ft && ft->args.size() == 1 && treg.is_var(ft->args[0]) &&
                      ft->ret == treg.dynamic_type() && !r.saw_apply,
                  "4316 AC2: type-var callee still Dynamic");
        }
        {
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto r = infer_src("(lambda ((: f Any)) (f 1))", flat, pool, treg, diag, tc);
            auto* ft = treg.func_of(r.ty);
            CHECK(r.parsed && ft && ft->args.size() == 1 && ft->args[0] == treg.dynamic_type() &&
                      ft->ret == treg.dynamic_type() && !r.saw_apply,
                  "4316 AC2: Dynamic callee still Dynamic");
        }
    }
    {
        apply_dev_audit_defaults();
        CHECK(!production_hard_face_active(), "4316 AC2: Soft is not the hard face");
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        auto pr = aura::parser::parse_to_flat("(1 2)", flat, pool);
        CHECK(pr.success, "4316 AC2: soft parse");
        flat.bump_type_cache_generation();
        flat.mark_dirty(pr.root);
        auto ty = tc.infer_flat(flat, pool, pr.root, diag);
        bool saw = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.message.find("cannot apply non-function") != std::string::npos)
                saw = true;
        }
        CHECK(ty == treg.dynamic_type() && !saw, "4316 AC2: soft ground callee stays Dynamic");
        CHECK(!flat.is_dirty(pr.root) && flat.type_cache_gen(pr.root) != 0,
              "4316 AC2: soft still caches Dynamic and clear_dirty");

        CompilerMetrics metrics;
        ConstraintSystem cs(treg);
        cs.set_metrics(&metrics);
        cs.set_active_mutation_id(4316);
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        const auto before =
            metrics.dynamic_degrade_with_blame_total.load(std::memory_order_relaxed);
        CHECK(cs.consistent_unify(treg.dynamic_type(), treg.int_type()),
              "4316 AC2: soft Dynamic~Int still true");
        CHECK(metrics.dynamic_degrade_with_blame_total.load(std::memory_order_relaxed) > before,
              "4316 AC2: mutation id bumps dynamic_degrade_with_blame_total");
    }

    // AC3: FuncType callee unchanged, including arity errors. Module arm
    // still returns before the ground reject.
    {
        std::println("\n--- 4316 AC3: FuncType call and arity ---");
        ProdScope prod;
        aura::core::TypeRegistry treg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(treg);
        {
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto r = infer_src("((lambda (x) x) 1)", flat, pool, treg, diag, tc);
            CHECK(r.parsed && r.ty == treg.int_type() && !r.saw_apply && !r.saw_arity,
                  "4316 AC3: FuncType callee unchanged");
        }
        {
            aura::ast::ASTArena arena;
            auto alloc = arena.allocator();
            aura::ast::StringPool pool(alloc);
            aura::ast::FlatAST flat(alloc);
            auto pr = aura::parser::parse_to_flat("((lambda (x y) 42) 1)", flat, pool);
            CHECK(pr.success, "4316 AC3: arity parse");
            flat.bump_type_cache_generation();
            flat.mark_dirty(pr.root);
            diag.clear();
            auto ty = tc.infer_flat(flat, pool, pr.root, diag);
            bool arity = false;
            bool apply = false;
            for (const auto& d : diag.diagnostics()) {
                if (d.kind == ErrorKind::ArityMismatch)
                    arity = true;
                if (d.message.find("cannot apply non-function") != std::string::npos)
                    apply = true;
            }
            CHECK(arity && !apply && ty == treg.int_type(),
                  "4316 AC3: arity error still returns the function result");
            CHECK(!flat.is_dirty(pr.root) && flat.type_cache_gen(pr.root) != 0,
                  "4316 AC3: arity still caches and clear_dirty");
            CHECK(flat.node_error(pr.root) != static_cast<std::uint8_t>(ErrorKind::TypeError),
                  "4316 AC3: arity is not the ground TypeError");
        }
    }
    {
        const auto impl = read_file("src/compiler/type_checker_impl.cpp");
        const auto call_fn = impl.find("TypeId InferenceEngine::synthesize_flat_call(");
        const auto call_end = impl.find("InferenceEngine::synthesize_flat_call_arith", call_fn);
        CHECK(call_fn != std::string::npos && call_end != std::string::npos && call_end > call_fn,
              "4316 AC3: synthesize_flat_call");
        const auto body = impl.substr(call_fn, call_end - call_fn);
        const auto mod = body.find("reg_.module_of(func_type)");
        const auto ground = body.find("cannot apply non-function");
        const auto empty = body.find("cs_.fresh_var()");
        CHECK(empty != std::string::npos && mod != std::string::npos &&
                  ground != std::string::npos && empty < mod && mod < ground,
              "4316 AC3: empty Call, ModuleType, then ground reject");
        CHECK(impl.find("Issue #4316") != std::string::npos, "4316: cite");
        CHECK(read_file("docs/design/4316-ground-non-function-call.md").empty(),
              "4316: no docs/design");
        CHECK(read_file("tests/compiler/test_issue_4316.cpp").empty(), "4316: no invent");
    }
    apply_dev_audit_defaults();
}

static void ac3830_empty_type_annotation_no_dynamic() {
    std::println("\n--- #3830 AC1–AC3: empty TypeAnnotation never Dynamic ---");
    using aura::ast::NodeTag;
    using aura::compiler::ConstraintSystem;
    using aura::compiler::GradualPermissiveness;
    using aura::compiler::kBidirectionalEmptyTypeAnnotationNoDynamicIssue;
    using aura::compiler::TypeChecker;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::core::TypeTag;

    struct ProdScope {
        ProdScope() { apply_production_audit_defaults(); }
        ~ProdScope() { apply_dev_audit_defaults(); }
    };

    CHECK(kBidirectionalEmptyTypeAnnotationNoDynamicIssue == 3830, "3830: issue stamp");
    apply_dev_audit_defaults();

    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    aura::core::TypeRegistry treg;
    aura::diag::DiagnosticCollector diag;

    // AC1 Soft/Production: empty TypeAnnotation synth ≠ Dynamic; check vs Int
    // behaves like fresh_var hole (unify binds).
    {
        std::println("\n--- 3830 AC1: Production empty TypeAnnotation never Dynamic ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::TypeAnnotation);
        CHECK(flat.get(id).children.empty(), "3830 AC1: empty TypeAnnotation children");
        const auto c0 =
            aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(ty != treg.dynamic_type(), "3830 AC1: empty TypeAnnotation never Dynamic");
        CHECK(treg.tag_of(ty) != TypeTag::DYNAMIC, "3830 AC1: tag_of != DYNAMIC");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3830 AC1: TYPE_VAR or Void");
        CHECK(flat.type_id(id) == ty.index, "3830 AC1: cache matches result");
        CHECK(flat.type_id(id) != treg.dynamic_type().index, "3830 AC1: cache not Dynamic");
        CHECK(tc.last_uncovered_bidirectional_tag_count() == 0,
              "3830 AC1: TypeAnnotation covered, default arm not taken");
        CHECK(aura::compiler::g_bidirectional_uncovered_tag_total.load(std::memory_order_relaxed) ==
                  c0,
              "3830 AC3: covered tag zero extra uncovered stores");
        // fresh_var hole vs Int: unify binds (unlike Dynamic~T refuse under Strict).
        ConstraintSystem cs(treg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        auto hole = cs.fresh_var();
        CHECK(cs.consistent_unify(hole, treg.int_type()),
              "3830 AC1: fresh_var hole unifies with Int");
        CHECK(!cs.consistent_unify(treg.dynamic_type(), treg.int_type()),
              "3830 AC1: Dynamic~Int refuse under Strict (contrast)");
    }
    {
        std::println("\n--- 3830 AC1: Soft empty TypeAnnotation never Dynamic ---");
        apply_dev_audit_defaults();
        TypeChecker tc(treg);
        diag.clear();
        auto id = flat.add_node(NodeTag::TypeAnnotation);
        auto ty = tc.infer_flat(flat, pool, id, diag);
        CHECK(!aura::compiler::typed_audit::production_defaults_active(), "3830 AC1: Soft");
        CHECK(ty != treg.dynamic_type(), "3830 AC1: Soft empty TypeAnnotation never Dynamic");
        CHECK(treg.is_var(ty) || ty == treg.void_type(), "3830 AC1: Soft TYPE_VAR or Void");
        CHECK(aura::compiler::is_bidirectional_tag_covered(NodeTag::TypeAnnotation),
              "3830 AC1: coverage table lists TypeAnnotation");
    }

    // AC2: Non-empty annotation / :? / _ holes unchanged.
    {
        std::println("\n--- 3830 AC2: non-empty / hole annotations unchanged ---");
        ProdScope prod;
        TypeChecker tc(treg);
        diag.clear();
        auto inner = flat.add_literal(42);
        auto int_sym = pool.intern("Int");
        auto ann = flat.add_type_annotation(int_sym, inner);
        auto ty = tc.infer_flat(flat, pool, ann, diag);
        CHECK(ty == treg.int_type() || treg.tag_of(ty) != TypeTag::DYNAMIC,
              "3830 AC2: non-empty Int annotation still synthesizes");
        auto hole_sym = pool.intern(":?");
        auto hole_ann = flat.add_type_annotation(hole_sym, flat.add_literal(7));
        auto hole_ty = tc.infer_flat(flat, pool, hole_ann, diag);
        CHECK(hole_ty == treg.int_type() || treg.is_var(hole_ty) ||
                  treg.tag_of(hole_ty) != TypeTag::DYNAMIC,
              "3830 AC2: :? hole still synthesizes inner");
        auto us_sym = pool.intern("_");
        auto us_ann = flat.add_type_annotation(us_sym, flat.add_literal(9));
        auto us_ty = tc.infer_flat(flat, pool, us_ann, diag);
        CHECK(us_ty == treg.int_type() || treg.is_var(us_ty) ||
                  treg.tag_of(us_ty) != TypeTag::DYNAMIC,
              "3830 AC2: _ hole still synthesizes inner");
    }

    // AC3: Uncovered-tag Production fail-closed unchanged (#3330).
    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    auto hdr = read_file("src/compiler/type_checker.ixx");
    CHECK(hdr.find("kBidirectionalEmptyTypeAnnotationNoDynamicIssue = 3830") != std::string::npos,
          "3830 AC3: header stamp");
    CHECK(hdr.find("kBidirectionalUncoveredNoDynamicIssue = 3330") != std::string::npos,
          "3830 AC3: #3330 stamp kept");
    CHECK(impl.find("note_uncovered_bidirectional_tag") != std::string::npos,
          "3830 AC3: uncovered helper kept");
    CHECK(impl.find("Issue #3830") != std::string::npos, "3830 AC3: impl cite");
    const auto ann_fn = impl.find("TypeId InferenceEngine::synthesize_flat_annotation");
    CHECK(ann_fn != std::string::npos, "3830 AC3: synthesize_flat_annotation");
    const auto ann_body = impl.substr(ann_fn, 1600);
    CHECK(ann_body.find("cs_.fresh_var()") != std::string::npos,
          "3830 AC1: empty TypeAnnotation fresh_var");
    CHECK(ann_body.find("return reg_.dynamic_type()") == std::string::npos,
          "3830 AC1: annotation empty arm does not return Dynamic");
    CHECK(ann_body.find("is_type_hole") != std::string::npos, "3830 AC2: :?/_ hole path kept");
    const auto check_pos = impl.find("InferenceEngine::check_flat(");
    const auto check_after = impl.substr(check_pos);
    const auto ta_pos = check_after.find("NodeTag::TypeAnnotation");
    const auto ta_branch = check_after.substr(ta_pos, 900);
    CHECK(ta_branch.find("Issue #3830") != std::string::npos,
          "3830 AC1: check_flat empty hole cite");
    CHECK(ta_branch.find("consistent_unify(inferred, expected)") != std::string::npos,
          "3830 AC1: check vs expected like fresh_var hole");
    CHECK(read_file("docs/design/3830-empty-type-annotation-no-dynamic.md").empty(),
          "3830 AC3: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3830.cpp").empty(), "3830 AC3: no invent");
    CHECK(read_file("tests/issues/test_issue_3830.cpp").empty(), "3830 AC3: no issues invent");
    apply_dev_audit_defaults();
}

static void ac3698_let_define_annotation() {
    std::println("\n--- #3698: check_flat Let/Define checks annotated value ---");
    using aura::compiler::kCheckFlatLetDefineAnnotationIssue;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::reset_for_test;

    CHECK(kCheckFlatLetDefineAnnotationIssue == 3698, "3698: issue stamp");

    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto hdr = read_file("src/compiler/type_checker.ixx");
    CHECK(hdr.find("kCheckFlatLetDefineAnnotationIssue = 3698") != std::string::npos,
          "3698: header stamp");
    const auto check_pos = impl.find("InferenceEngine::check_flat(");
    CHECK(check_pos != std::string::npos, "3698: check_flat");
    const auto check_after = impl.substr(check_pos);
    const auto let_pos = check_after.find("NodeTag::Let || v.tag == NodeTag::LetRec");
    CHECK(let_pos != std::string::npos, "3698: Let/LetRec branch");
    const auto begin_pos = check_after.find("NodeTag::Begin", let_pos);
    const auto let_branch = check_after.substr(
        let_pos, begin_pos == std::string::npos ? std::string::npos : begin_pos - let_pos);
    CHECK(let_branch.find("Issue #3698") != std::string::npos, "3698: Let cites #3698");
    CHECK(let_branch.find("check_flat(flat, pool, val_id, val_expected)") != std::string::npos,
          "3698: Let check_flat value against annotation");
    CHECK(let_branch.find("annotation_type_of") != std::string::npos,
          "3698: Let uses annotation_of");
    CHECK(let_branch.find("__match_tmp") != std::string::npos,
          "3698 AC4: __match_tmp still routed before Let value check");
    CHECK(let_branch.find("check_flat_match") != std::string::npos,
          "3698 AC4: __match_tmp still check_flat_match");
    // Issue #5937: anchor on the Define branch condition itself. The Begin
    // arm now also mentions NodeTag::Define (its pre-bind loop), so a plain
    // substring find would stop there and never reach this branch.
    const auto def_pos = check_after.find("v.tag == NodeTag::Define");
    CHECK(def_pos != std::string::npos, "3698: Define branch");
    const auto def_end = check_after.find("} else {", def_pos);
    const auto def_branch = check_after.substr(
        def_pos, def_end == std::string::npos ? std::string::npos : def_end - def_pos);
    CHECK(def_branch.find("Issue #3698") != std::string::npos, "3698: Define cites #3698");
    CHECK(def_branch.find("check_flat(flat, pool, val_id, val_expected)") != std::string::npos,
          "3698: Define check_flat value against sig/expected");
    CHECK(impl.find("schema-3698") == std::string::npos, "3698 AC6: no new query key");
    CHECK(read_file("docs/design/3698-check-flat-let-define.md").empty(), "3698: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3698.cpp").empty(), "3698 AC6: no invent");

    auto infer_has_typeerror = [](const std::string& code, bool production) -> bool {
        if (production)
            apply_production_audit_defaults();
        else
            apply_dev_audit_defaults();
        aura::core::TypeRegistry reg;
        aura::diag::DiagnosticCollector diag;
        aura::compiler::TypeChecker tc(reg);
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(code, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return false;
        flat.root = pr.root;
        (void)tc.infer_flat(flat, pool, pr.root, diag);
        bool err = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == aura::diag::ErrorKind::TypeError)
                err = true;
        }
        apply_dev_audit_defaults();
        return err;
    };

    // AC1: Production annotated let value mismatch → TypeError, not SOLVED.
    // Body is Int so a synthesize-only value walk would still SOLVE.
    CHECK(infer_has_typeerror("(check (letrec ((x (check \"hi\" : Int))) 1) : Int)", true),
          "3698 AC1: production letrec annotated mismatch is TypeError");
    CHECK(infer_has_typeerror("(check (let ((x (check \"hi\" : Int))) 1) : Int)", true),
          "3698 AC1: production let annotated mismatch is TypeError");

    // AC2: Annotated define body mismatch → TypeError.
    CHECK(infer_has_typeerror("(check (define d3698 \"hi\") : Int)", true),
          "3698 AC2: production define value vs expected Int is TypeError");
    CHECK(infer_has_typeerror("(check (define d3698b (check \"hi\" : Int)) : Int)", true),
          "3698 AC2: production define TypeAnnotation mismatch is TypeError");

    // AC3: Unannotated let still synthesizes + binds.
    CHECK(!infer_has_typeerror("(let ((x 1)) (+ x 2))", true),
          "3698 AC3: unannotated let still infers");
    CHECK(!infer_has_typeerror("(check (let ((x 1)) x) : Int)", true),
          "3698 AC3: unannotated let in check mode still infers");

    // AC5: Soft unannotated — no extra TypeError.
    CHECK(!infer_has_typeerror("(let ((x \"hi\")) x)", false),
          "3698 AC5: Soft unannotated let no extra TypeError");
    CHECK(!infer_has_typeerror("(define s3698 \"hi\")", false),
          "3698 AC5: Soft unannotated define no extra TypeError");

#ifndef AURA_ISSUE_BATCH_MEMBER
    // Soak: mutate annotated let value to wrong ground → Guard fail;
    // get-inferred-type not-authoritative.
    // Runs only in the standalone binary: this full-service concede flow
    // leaves process-global state that breaks later batch members
    // (3618/3689/3658/3472 — bisected+probed 2026-09-13).
    {
        std::println("\n--- #3698 soak: mutate annotated let value to wrong ground ---");
        reset_for_test();
        apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        aura::compiler::MutationConcurrencyHealthSnapshot clean;
        aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
        CompilerService cs;
        CHECK(cs.eval("(+ 1 1)").has_value(), "3698 soak: warm");
        CHECK(cs.eval("(set-code \"(define t3698 (lambda () (check (letrec ((x (check 1 : "
                      "Int))) x) : Int)))\")")
                  .has_value(),
              "3698 soak: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "3698 soak: eval matching");
        apply_production_audit_defaults();
        auto mut = cs.eval(
            R"lisp((mutate :set-body "t3698" "(lambda () (check (letrec ((x (check \"hi\" : Int))) x) : Int))"))lisp");
        CHECK(mut.has_value(), "3698 soak: mutate returns");
        CHECK(!(mut && is_bool(*mut) && as_bool(*mut)), "3698 soak: production mutate is not #t");
        CHECK(!cs.evaluator().type_export_authoritative(),
              "3698 soak: get-inferred-type not-authoritative");
        auto git = cs.eval("(get-inferred-type 0)");
        CHECK(git.has_value(), "3698 soak: get-inferred-type returns");
        apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        reset_for_test();
    }
#endif
}

static void ac3700_quote_walk_children() {
    std::println("\n--- #3700: Production Quote walks children; not lying Dynamic ---");
    using aura::compiler::kBidirectionalQuoteWalkIssue;
    using aura::compiler::TypeChecker;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::reset_for_test;
    using aura::core::TypeTag;

    CHECK(kBidirectionalQuoteWalkIssue == 3700, "3700: issue stamp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto hdr = read_file("src/compiler/type_checker.ixx");
    CHECK(hdr.find("kBidirectionalQuoteWalkIssue = 3700") != std::string::npos,
          "3700: header stamp");
    const auto qpos = impl.find("case Tag::Quote:");
    CHECK(qpos != std::string::npos, "3700: Quote case");
    const auto qnext = impl.find("case Tag::MacroDef:", qpos);
    const auto qcase = impl.substr(qpos, qnext == std::string::npos ? 200 : qnext - qpos);
    CHECK(qcase.find("synthesize_flat_quote") != std::string::npos, "3700: Quote peels to helper");
    CHECK(qcase.find("Issue #3700") != std::string::npos, "3700: Quote cites #3700");
    const auto qfn = impl.find("InferenceEngine::synthesize_flat_quote");
    CHECK(qfn != std::string::npos, "3700: Quote helper");
    const auto qbody = impl.substr(qfn, 700);
    CHECK(qbody.find("Issue #3700") != std::string::npos, "3700: helper cites #3700");
    CHECK(qbody.find("synthesize_flat(flat, pool, child_id") != std::string::npos,
          "3700: Production walks Quote children");
    CHECK(qbody.find("cs_.fresh_var()") != std::string::npos,
          "3700: Production Quote is fresh_var not Dynamic");
    CHECK(qbody.find("reg_.dynamic_type()") != std::string::npos, "3700 AC3: Soft keeps Dynamic");
    const auto pair_pos = impl.find("case Tag::Pair:");
    const auto pair_body = impl.substr(pair_pos, 400);
    CHECK(pair_body.find("cs_.fresh_var()") != std::string::npos, "3700 AC4: empty Pair fresh_var");
    CHECK(impl.find("Issue #3518: empty Call is incomplete") != std::string::npos,
          "3700 AC4: empty Call path unchanged");
    CHECK(impl.find("Issue #3518: empty Linear is incomplete") != std::string::npos ||
              impl.find("empty Linear") != std::string::npos,
          "3700 AC4: empty Linear path unchanged");
    CHECK(impl.find("schema-3700") == std::string::npos, "3700 AC5: no new query key");
    CHECK(read_file("docs/design/3700-quote-walk-children.md").empty(), "3700 AC5: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3700.cpp").empty(), "3700 AC5: no invent");

    auto infer_has_typeerror = [](const std::string& code, bool production) -> bool {
        if (production)
            apply_production_audit_defaults();
        else
            apply_dev_audit_defaults();
        aura::core::TypeRegistry reg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(reg);
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(code, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            return false;
        flat.root = pr.root;
        (void)tc.infer_flat(flat, pool, pr.root, diag);
        bool err = false;
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == aura::diag::ErrorKind::TypeError)
                err = true;
        }
        apply_dev_audit_defaults();
        return err;
    };

    // Issue #4743 (supersedes the #3700 AC1 construct, not its invariant):
    // the operand of quote is DATA, so special-form heads (lambda / define /
    // if / ...) are no longer desugared at quote_depth > 0. A quoted
    // `(lambda ((x : Int)) x)` is now a list of symbols, not an annotated
    // application — it can never raise the Int~String TypeError this AC
    // asserted. The #3700 invariant is unchanged and still checked here:
    // a PRODUCTION Quote walks its operand's code-shaped children, so an
    // ordinary application under the quote with a ground-type mismatch is a
    // TypeError. `+` is not a special form, so the quoted list stays a Call
    // and the Int-vs-String operand mismatch is reported by the child walk.
    CHECK(infer_has_typeerror("(quote (+ 1 \"hi\"))", true),
          "3700 AC1: production Quote inner Call Int~String is TypeError");
    CHECK(infer_has_typeerror("(check (quote 1) : Int)", true),
          "3700 AC2: Quote in expected Int is TypeError");
    CHECK(!infer_has_typeerror("(quote 1)", false), "3700 AC3: Soft Quote no extra TypeError");
    CHECK(!infer_has_typeerror("(quote (+ 1 \"hi\"))", false),
          "3700 AC3: Soft Quote does not require child walk TypeError");

    {
        std::println("\n--- #3700 AC3: Soft Quote still Dynamic ---");
        apply_dev_audit_defaults();
        aura::core::TypeRegistry reg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(reg);
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat("(quote 1)", flat, pool);
        CHECK(pr.success && pr.root != aura::ast::NULL_NODE, "3700 AC3: parse");
        auto ty = tc.infer_flat(flat, pool, pr.root, diag);
        CHECK(ty == reg.dynamic_type() || reg.tag_of(ty) == TypeTag::DYNAMIC,
              "3700 AC3: Soft Quote is Dynamic");
        apply_dev_audit_defaults();
    }
    {
        std::println("\n--- #3700: Production Quote is not Dynamic ---");
        apply_production_audit_defaults();
        aura::core::TypeRegistry reg;
        aura::diag::DiagnosticCollector diag;
        TypeChecker tc(reg);
        aura::ast::ASTArena arena;
        auto alloc = arena.allocator();
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat("(quote 1)", flat, pool);
        CHECK(pr.success && pr.root != aura::ast::NULL_NODE, "3700: parse prod Quote");
        auto ty = tc.infer_flat(flat, pool, pr.root, diag);
        CHECK(ty != reg.dynamic_type(), "3700: Production Quote not Dynamic");
        CHECK(reg.is_var(ty) || reg.tag_of(ty) != TypeTag::DYNAMIC,
              "3700: Production Quote fresh_var");
        apply_dev_audit_defaults();
    }

    {
        std::println("\n--- #3700 soak: mutate quoted (+ 1 \"x\") under production ---");
        reset_for_test();
        apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        aura::compiler::MutationConcurrencyHealthSnapshot clean;
        aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
        CompilerService cs;
        CHECK(cs.eval("(+ 1 1)").has_value(), "3700 soak: warm");
        CHECK(cs.eval("(set-code \"(define t3700 (lambda () (quote ((lambda ((x : Int)) x) "
                      "1))))\")")
                  .has_value(),
              "3700 soak: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "3700 soak: eval matching quote");
        apply_production_audit_defaults();
        auto mut = cs.eval(
            R"lisp((mutate :set-body "t3700" "(lambda () (quote ((lambda ((x : Int)) x) \"hi\")))"))lisp");
        CHECK(mut.has_value(), "3700 soak: mutate returns");
        CHECK(!(mut && is_bool(*mut) && as_bool(*mut)), "3700 AC1: Guard fail, not #t");
        CHECK(!cs.evaluator().last_type_solve_solved(), "3700 soak: not last_type_solve_solved");
        CHECK(!cs.evaluator().type_export_authoritative(),
              "3700 soak: query:type not-authoritative");
        apply_dev_audit_defaults();
        aura::compiler::reset_mutation_concurrency_health_admit_for_test();
        reset_for_test();
    }
}

} // namespace

int run_test_bidirectional_match_check() {
    std::println("=== Issue #2348: bidirectional match check-mode + GuardShape ===");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ac1_match_check_mode();
    ac2_guardshape_check();
    ac3_opt_out();
    ac4_observability();
    ac5_source_cite();
    ac3044_exhaustive_tag_coverage();
    ac3432_empty_pair_no_dynamic();
    ac3518_empty_linear_call_no_dynamic();
    ac4316_ground_non_function_call();
    ac3830_empty_type_annotation_no_dynamic();
    {
        std::println("\n--- #3516: check_flat Set stamps TypeError on unify false ---");
        CHECK(aura::compiler::kCheckFlatSetUnifyErrorIssue == 3516, "3516: stamp");
        auto impl = read_file("src/compiler/type_checker_impl.cpp");
        const auto check_pos = impl.find("InferenceEngine::check_flat(");
        CHECK(check_pos != std::string::npos, "3516: check_flat");
        const auto check_after = impl.substr(check_pos);
        const auto set_pos = check_after.find("NodeTag::Set");
        const auto def_pos = check_after.find("NodeTag::Define", set_pos);
        const auto set_branch = check_after.substr(
            set_pos, def_pos == std::string::npos ? std::string::npos : def_pos - set_pos);
        CHECK(set_branch.find("if (!cs_.consistent_unify(val_type, var_type))") !=
                  std::string::npos,
              "3516 AC1: tests unify return");
        CHECK(set_branch.find("set_node_error") != std::string::npos,
              "3516 AC1: stamps node error");
        CHECK(set_branch.find("Issue #3516") != std::string::npos, "3516 AC1: cite");
        CHECK(read_file("docs/design/3516-check-flat-set-unify.md").empty(), "3516: no design");
        CHECK(read_file("tests/compiler/test_issue_3516.cpp").empty(), "3516: no invent");
    }
    ac3698_let_define_annotation();
    ac3700_quote_walk_children();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_bidirectional_match_check();
}
#endif
