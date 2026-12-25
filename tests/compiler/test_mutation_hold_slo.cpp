// @category: unit
// @reason: Issue #2349 — outermost hold SLO circuit-breaker (production
// default fail path). Bounds GC/steal tail under AI agent long mutate.
//
//   AC1: Production + hold > SLO → success_flag=false; violation counter
//   AC2: Soft / sandbox → metric only; mutate may still succeed
//   AC3: Hold ≤ SLO → zero force-fail (existing hold metrics only)
//   AC4: AURA_MUTATION_HOLD_SLO_US=0 disables; query schema-mutation-hold-slo-wired-compat keys
//   AC5: Tests + decision table + source-cite

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/mutation_hold_budget.h"
#include "compiler/typed_mutation_audit.h"
#include "compiler/observability_metrics.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::mutation_hold_slo_soft_mode;
using aura::compiler::mutation_hold_slo_us;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:mutation-boundary-hold-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void spin_us(std::int64_t min_us) {
    auto t0 = std::chrono::steady_clock::now();
    while (
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count() < min_us) {
    }
}

// ── AC1: Production force-fail on SLO breach ──
static void ac1_production_force_fail() {
    std::println("\n--- AC1: Production + hold > SLO → force-fail ---");
    // Force production path (not Soft).
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1); // 2ms SLO

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);

    const auto viol0 = metrics.mutation_hold_slo_violation_total.load();
    const auto rollback0 = metrics.mutation_boundary_rollbacks_total.load();

    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        spin_us(5'000); // > 2ms SLO
    }
    CHECK(!ok, "AC1: success_flag forced false");
    CHECK(metrics.mutation_hold_slo_violation_total.load() > viol0,
          "AC1: mutation_hold_slo_violation_total bumped");
    CHECK(metrics.mutation_boundary_rollbacks_total.load() > rollback0,
          "AC1: rollback path on success=false");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

// ── AC2: Soft metric-only ──
static void ac2_soft_metric_only() {
    std::println("\n--- AC2: Soft/sandbox → metric only ---");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_SOFT", "1", 1);
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    CHECK(mutation_hold_slo_soft_mode(), "AC2: soft mode active");

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);

    const auto viol0 = metrics.mutation_hold_slo_violation_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        spin_us(5'000);
    }
    CHECK(ok, "AC2: Soft does not force-fail");
    CHECK(metrics.mutation_hold_slo_violation_total.load() > viol0,
          "AC2: violation counter still bumps");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

// ── AC3: under SLO zero force ──
static void ac3_under_slo_no_force() {
    std::println("\n--- AC3: hold ≤ SLO → no force-fail ---");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "50000", 1); // 50ms

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);

    const auto viol0 = metrics.mutation_hold_slo_violation_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        spin_us(500); // well under 50ms
    }
    CHECK(ok, "AC3: under-SLO flag stays true");
    CHECK(metrics.mutation_hold_slo_violation_total.load() == viol0,
          "AC3: no SLO violation under threshold");
    CHECK(metrics.mutation_boundary_holds_total.load() >= 1, "AC3: hold sample still recorded");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

// ── AC4: disable + query keys ──
static void ac4_disable_and_query() {
    std::println("\n--- AC4: SLO=0 disables; query schema-mutation-hold-slo-wired-compat ---");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "0", 1);
    CHECK(mutation_hold_slo_us() == 0, "AC4: SLO 0 disables circuit");

    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_SANDBOX");

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);

    const auto viol0 = metrics.mutation_hold_slo_violation_total.load();
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        spin_us(5'000); // would exceed default 100ms if enabled; SLO=0 → no-op
    }
    CHECK(ok, "AC4: disabled SLO never force-fails");
    CHECK(metrics.mutation_hold_slo_violation_total.load() == viol0,
          "AC4: no violation when disabled");

    // Query surface (warm eval for metrics registration).
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-mutation-hold-slo-wired-compat") == 2349,
          "schema-mutation-hold-slo-wired-compat");
    CHECK(href(cs, "signature-mutation-hold-slo-wired-compat") == 2349,
          "signature-mutation-hold-slo-wired-compat");
    CHECK(href(cs, "mutation-hold-slo-wired") == 1, "slo-wired");
    CHECK(href(cs, "mutation-hold-slo-us") == 0, "slo-us=0 queryable");
    CHECK(href(cs, "mutation-hold-slo-violation-total") >= 0, "violation-total queryable");
    // Lineage retained.
    CHECK(href(cs, "schema-mutation-hold-over-budget-wired-compat") == 2313,
          "schema-mutation-hold-over-budget-wired-compat retained");
    CHECK(href(cs, "schema-hard-timeout-force-fail-wired-compat") == 2199,
          "schema-hard-timeout-force-fail-wired-compat retained");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

// ── AC5: source-cite + decision table ──
static void ac5_source_cite() {
    std::println("\n--- AC5: source-cite + decision table ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto bud = read_file("src/compiler/mutation_hold_budget.h");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(emb.find("Issue #2349") != std::string::npos, "AC5: dtor cites #2349");
    CHECK(emb.find("mutation_hold_slo_us") != std::string::npos, "AC5: dtor uses SLO accessor");
    CHECK(emb.find("mutation_hold_slo_violation_total") != std::string::npos,
          "AC5: dtor bumps violation");
    CHECK(emb.find("Decision table") != std::string::npos ||
              emb.find("decision table") != std::string::npos ||
              bud.find("Decision table") != std::string::npos,
          "AC5: decision table documented");
    CHECK(bud.find("AURA_MUTATION_HOLD_SLO_US") != std::string::npos, "AC5: SLO env");
    CHECK(bud.find("mutation_hold_slo_soft_mode") != std::string::npos, "AC5: soft helper");
    CHECK(met.find("mutation_hold_slo_violation_total") != std::string::npos, "AC5: metrics");
    CHECK(q.find("schema-mutation-hold-slo-wired-compat") != std::string::npos,
          "AC5: query schema-mutation-hold-slo-wired-compat");
    CHECK(q.find("mutation-hold-slo-violation-total") != std::string::npos, "AC5: query key");
    // Does not invent a second timer — reuses outermost dtor hold sample.
    CHECK(emb.find("no second timer") != std::string::npos ||
              emb.find("Reuses this outermost dtor hold sample") != std::string::npos,
          "AC5: no second timer");
}

// ── AC6 (#5275): the SLO refusal names its gate; success clears it ──
static void ac6_deny_gate_named() {
    std::println("\n--- AC6: hold-SLO deny is named, not anonymous (#5275) ---");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1); // 2ms SLO
    aura::compiler::typed_audit::clear_boundary_deny_op();
    aura::compiler::typed_audit::clear_last_boundary_deny_op();

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);

    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        spin_us(5'000); // > SLO
    }
    CHECK(!ok, "AC6: SLO breaker still fails closed");
    // The gate token is first-wins and consumed by exit_mutation_boundary;
    // the consumed copy is what the mutate:* wrapper names in its error.
    CHECK(std::string_view(aura::compiler::typed_audit::last_boundary_deny_op()) == "hold-slo",
          "AC6: refused boundary reports gate=hold-slo (was anonymous 'rollback')");

    // A committed boundary must not leave a token for the next one: the
    // wrapper would otherwise label an unrelated refusal with this gate.
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "50000", 1); // 50ms, stay under
    ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
    }
    CHECK(ok, "AC6: fast boundary commits");
    CHECK(std::string_view(aura::compiler::typed_audit::take_boundary_deny_op()) == "rollback",
          "AC6: a committed boundary leaves no deny token behind");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

// ── AC7 (#5275): the wrapper names the gate in the returned error ──
static void ac7_wrapper_names_gate() {
    std::println("\n--- AC7: mutate wrapper surfaces the gate (#5275) ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto prim = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(emb.find("note_boundary_deny_op(\"hold-slo\")") != std::string::npos,
          "AC7: the hold-SLO arm names its gate");
    CHECK(prim.find("last_boundary_deny_op()") != std::string::npos,
          "AC7: the mutate wrapper reads the consumed gate");
    CHECK(prim.find("\"; topology restored\"") != std::string::npos ||
              prim.find("topology restored") != std::string::npos,
          "AC7: legacy message tail kept");
}

// ── AC8 (#5275): an observe boundary is not force-failed ──
static void ac8_rebind_observe_not_failed() {
    std::println("\n--- AC8: observe boundary past SLO is not failed (#5275) ---");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_SOFT");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1); // 2ms SLO

    CompilerService cs;
    CompilerMetrics metrics;
    cs.evaluator().set_compiler_metrics(&metrics);
    const auto viol0 = metrics.mutation_hold_slo_violation_total.load();

    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        g.set_hold_slo_observe(true); // what the mutate:rebind wrapper does
        spin_us(5'000);               // > SLO
    }
    CHECK(ok, "AC8: observe boundary keeps success past SLO");
    CHECK(metrics.mutation_hold_slo_violation_total.load() > viol0,
          "AC8: the slow commit is still counted");

    cs.evaluator().set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
}

} // namespace

int run_test_mutation_hold_slo() {
    std::println("=== Issue #2349: outermost hold SLO circuit-breaker ===");
    ac1_production_force_fail();
    ac2_soft_metric_only();
    ac3_under_slo_no_force();
    ac4_disable_and_query();
    ac5_source_cite();
    ac6_deny_gate_named();
    ac7_wrapper_names_gate();
    ac8_rebind_observe_not_failed();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutation_hold_slo();
}
#endif
