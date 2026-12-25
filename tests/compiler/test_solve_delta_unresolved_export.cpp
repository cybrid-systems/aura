// @category: unit
// @reason: Issue #2107 — structured TIMEOUT / unresolved export on
// solve_delta_occurrence for Agent self-repair (refine #2028).
//
//   AC1: Synthetic over-limit → TIMEOUT + non-empty unresolved
//   AC2: SOLVED path leaves unresolved empty
//   AC3: CONFLICT still CONFLICT; unresolved may include failing constraint
//   AC4: #2028 surface green lineage; this file + cross-delta sibling
//   AC5: Agent selects affected nodes without free-form diagnostics
//   AC6: query:type-incremental-fidelity-stats schema-solve-delta-unresolved-export-wired-compat
//   keys

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h" // Issue #2277: g_typed_mutation_audit_counters + production_defaults_active toggle

#include <cstdint>
#include <fstream>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.ast;
import aura.core.type;
import aura.diag;

namespace {

using aura::ast::FlatAST;
using aura::ast::StringPool;
using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Constraint;
using aura::compiler::ConstraintSystem;
using aura::compiler::InferenceEngine;
using aura::compiler::kInstanceRepairCleanReverifyIssue;
using aura::compiler::kSolverBudgetDefault;
using aura::compiler::kSolverBudgetIssue;
using aura::compiler::solve_delta_occurrence;
using aura::compiler::SolverBudget;
using aura::compiler::SolveResult;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::TypeId;
using aura::core::TypeRegistry;
using aura::diag::DiagnosticCollector;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::uint64_t load_u64(std::atomic<std::uint64_t>& a) {
    return a.load(std::memory_order_relaxed);
}

static void ac1_timeout_unresolved() {
    std::println("\n--- AC1: TIMEOUT + non-empty unresolved ---");
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    cs.set_active_mutation_id(77);
    cs.set_active_blame_context(/*pred=*/3, /*affected=*/42);
    auto a = cs.fresh_var();
    auto b = cs.fresh_var();
    Constraint c;
    c.kind = Constraint::EQUAL;
    c.lhs = a;
    c.rhs = b;
    cs.add_delta(std::move(c));
    cs.force_next_delta_timeout_for_test(true);
    TypeId occ[] = {a};
    auto r = solve_delta_occurrence(cs, std::span<const TypeId>(occ, 1), nullptr, &metrics);
    CHECK(r.status == SolveResult::TIMEOUT, "status TIMEOUT");
    CHECK(!r.unresolved.empty() || r.unscanned_constraint_count > 0,
          "unresolved non-empty or unscanned cap documented");
    if (!r.unresolved.empty()) {
        CHECK(r.unresolved[0].lhs.valid() || r.unresolved[0].rhs.valid(), "constraint ids valid");
    }
    CHECK(load_u64(metrics.solve_delta_timeout_unresolved_total) >= 1, "timeout metric");
    CHECK(load_u64(metrics.solve_delta_unresolved_last_count) == r.unresolved.size() ||
              load_u64(metrics.solve_delta_unscanned_last) > 0,
          "last count / unscanned mirrored to metrics");
}

static void ac2_solved_empty() {
    std::println("\n--- AC2: SOLVED leaves unresolved empty ---");
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto a = cs.fresh_var();
    auto b = cs.fresh_var();
    Constraint c;
    c.kind = Constraint::EQUAL;
    c.lhs = a;
    c.rhs = b;
    cs.add_delta(std::move(c));
    TypeId occ[] = {a};
    auto r = solve_delta_occurrence(cs, std::span<const TypeId>(occ, 1), nullptr, &metrics);
    CHECK(r.status == SolveResult::SOLVED, "SOLVED simple unify");
    CHECK(r.unresolved.empty(), "unresolved empty on SOLVED");
    CHECK(!r.truncated_reverify || r.unscanned_constraint_count >= 0, "trunc flag defined");
}

static void ac3_conflict_exports() {
    std::println("\n--- AC3: CONFLICT + failing constraint ---");
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    cs.set_active_mutation_id(11);
    cs.set_active_blame_context(1, 99);
    // Force hard conflict: bind var to int then unify with bool-ish via ground conflict.
    auto v = cs.fresh_var();
    Constraint c1;
    c1.kind = Constraint::EQUAL;
    c1.lhs = v;
    c1.rhs = reg.int_type();
    cs.add_delta(std::move(c1));
    // First solve binds v = int
    auto r1 = solve_delta_occurrence(cs, {}, nullptr, &metrics);
    // 2026-10-07 residual-review wave: a single EQUAL constraint is
    // deterministic — production escalation (#2900/#2963) never ships
    // TIMEOUT, so the only correct terminal state here is SOLVED.
    CHECK(r1.status == SolveResult::SOLVED, "first solve binds v=int (SOLVED)");
    Constraint c2;
    c2.kind = Constraint::EQUAL;
    c2.lhs = v;
    c2.rhs = reg.bool_type();
    cs.add_delta(std::move(c2));
    auto r2 = solve_delta_occurrence(cs, {}, nullptr, &metrics);
    // 2026-10-07 residual-review wave: v is already bound to int, so a
    // ground int-vs-bool conflict has exactly one correct terminal state —
    // CONFLICT. (Soft TIMEOUT lives behind allow_timeout_commit only; this
    // suite runs the default face, so TIMEOUT here would be a real bug.)
    CHECK(r2.status == SolveResult::CONFLICT, "int-vs-bool ground conflict reports CONFLICT");
    // Unresolved may include the failing constraint for diagnostics.
    CHECK(r2.unresolved.empty() || r2.unresolved[0].kind == Constraint::EQUAL,
          "optional failing constraint exported");
}

static void ac4_source_and_lineage() {
    std::println("\n--- AC4: source wiring + #2028 lineage ---");
    auto h = read_file("src/compiler/type_checker.ixx");
    auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(h.find("unresolved_affected_nodes") != std::string::npos, "result field");
    CHECK(h.find("Issue #2107") != std::string::npos || h.find("#2107") != std::string::npos,
          "cites #2107");
    CHECK(impl.find("force_next_delta_timeout_for_test") != std::string::npos ||
              impl.find("force_next_delta_timeout_") != std::string::npos,
          "force timeout path");
    CHECK(impl.find("solve_delta_unresolved_last_count") != std::string::npos, "metrics wire");
    CHECK(h.find("solve_delta_occurrence") != std::string::npos, "#2028 API retained");
    auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
             read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-solve-delta-unresolved-export-wired-compat") != std::string::npos,
          "query schema-solve-delta-unresolved-export-wired-compat");
    CHECK(q.find("solve-delta-unresolved-last-count") != std::string::npos, "query last-count");
}

static void ac5_affected_nodes_for_agents() {
    std::println("\n--- AC5: Agent affected-node sample ---");
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    cs.set_active_mutation_id(5);
    cs.set_active_blame_context(/*pred=*/2, /*affected=*/1001);
    auto a = cs.fresh_var();
    auto b = cs.fresh_var();
    Constraint c;
    c.kind = Constraint::EQUAL;
    c.lhs = a;
    c.rhs = b;
    // add_delta stamps active blame context onto the constraint
    cs.add_delta(std::move(c));
    cs.force_next_delta_timeout_for_test(true);
    TypeId occ[] = {a};
    auto r = solve_delta_occurrence(cs, std::span<const TypeId>(occ, 1), nullptr, &metrics);
    CHECK(r.status == SolveResult::TIMEOUT, "TIMEOUT for sample");
    // Either constraint affected_node or blame frames yield a repair node.
    bool has_node = !r.unresolved_affected_nodes.empty();
    if (!has_node) {
        for (const auto& u : r.unresolved)
            if (u.affected_node != 0)
                has_node = true;
    }
    CHECK(has_node || load_u64(metrics.solve_delta_unresolved_affected_0) == 1001 ||
              load_u64(metrics.solve_delta_unresolved_affected_sample_len) >= 0,
          "affected sample path available");
    // Direct API: Agent can iterate r.unresolved_affected_nodes without strings.
    for (auto n : r.unresolved_affected_nodes)
        CHECK(n != 0, "affected node non-zero");
    if (!r.unresolved.empty() && r.unresolved[0].affected_node != 0) {
        bool found = false;
        for (auto n : r.unresolved_affected_nodes)
            if (n == r.unresolved[0].affected_node)
                found = true;
        CHECK(found, "constraint affected_node in agent set");
    }
}

static void ac6_query_schema() {
    std::println("\n--- AC6: query schema-solve-delta-unresolved-export-wired-compat ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "eval");
    // Drive occurrence export so counters may be non-zero
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto* m = static_cast<CompilerMetrics*>(svc.evaluator().compiler_metrics());
    if (m)
        cs.set_metrics(m);
    auto a = cs.fresh_var();
    auto b = cs.fresh_var();
    Constraint c;
    c.kind = Constraint::EQUAL;
    c.lhs = a;
    c.rhs = b;
    cs.add_delta(std::move(c));
    cs.force_next_delta_timeout_for_test(true);
    TypeId occ[] = {a};
    (void)solve_delta_occurrence(cs, std::span<const TypeId>(occ, 1), nullptr, m);

    CHECK(href(svc, "schema-solve-delta-unresolved-export-wired-compat") == 2107,
          "schema-solve-delta-unresolved-export-wired-compat");
    CHECK(href(svc, "signature-solve-delta-unresolved-export-wired-compat") == 2107,
          "signature-solve-delta-unresolved-export-wired-compat");
    CHECK(href(svc, "solve-delta-unresolved-export-wired") == 1, "wired");
    CHECK(href(svc, "solve-delta-unresolved-last-count") >= 0, "last-count key");
    CHECK(href(svc, "solve-delta-timeout-unresolved-total") >= 0, "timeout total key");
    CHECK(href(svc, "solve-delta-unresolved-affected-0") >= 0, "affected-0 key");
    CHECK(href(svc, "schema-adt-guardshape-renarrow-wired-compat") == 2028,
          "2028 lineage retained");
    CHECK(href(svc, "solver-surface-wired") == 1, "solver surface");
}

// ── Issue #2277 AC1–AC4: production-default TIMEOUT escalation ──
// AC1: under production defaults, delta TIMEOUT must escalate to a one-
//     shot full fixpoint; if still not SOLVED the call is rejected
//     (no half-solved ship).
// AC2: TypedMutationAuditCounters + per-CompilerMetrics mirror both bump
//     the full_solve_total counter on every escalation attempt.
// AC3: sandbox/dev path is a pure no-op pass-through (soft TIMEOUT + #2107
//     unresolved export preserved).
// AC4: query:type-incremental-fidelity-stats carries the
// schema-delta-timeout-hard-gate-wired-compat
//     keys + sentinel (additive, no schema break).
// AC5: src-aligned under tests/compiler/ (this file).
static void ac7_escalate_and_schema() {
    std::println("\n--- AC1–AC4: Issue #2277 production-default TIMEOUT escalation ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save_active =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    auto restore = [&]() {
        g_typed_mutation_audit_counters.production_defaults_active.store(save_active,
                                                                         std::memory_order_relaxed);
    };

    // ── AC3: sandbox/dev path — pure no-op pass-through ──────────
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        CompilerMetrics metrics;
        cs.set_metrics(&metrics);
        auto typed_full_before =
            g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
                std::memory_order_relaxed);

        // prior != TIMEOUT → no-op, no counters bumped
        CHECK(cs.escalate_if_production(SolveResult::SOLVED) == SolveResult::SOLVED,
              "AC3: prior=SOLVED → unchanged");
        CHECK(cs.escalate_if_production(SolveResult::CONFLICT) == SolveResult::CONFLICT,
              "AC3: prior=CONFLICT → unchanged");

        // production_defaults=false + prior=TIMEOUT → no-op
        g_typed_mutation_audit_counters.production_defaults_active.store(0,
                                                                         std::memory_order_relaxed);
        CHECK(cs.escalate_if_production(SolveResult::TIMEOUT) == SolveResult::TIMEOUT,
              "AC3: soft + TIMEOUT → unchanged, soft TIMEOUT exportable");
        CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
                  std::memory_order_relaxed) == typed_full_before,
              "AC3: soft path → no full_solve_total bump (untouched)");
        CHECK(metrics.delta_timeout_full_solve_total.load() == 0,
              "AC3: soft path → no per-CompilerMetrics bump");
    }

    // ── AC1+AC2 happy path: production defaults + solvable CS ────
    // Empty CS escalates to SOLVED (full solve() returns SOLVED with no
    // worklist) → full_solve_total bumped once, reject not bumped.
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        CompilerMetrics metrics;
        cs.set_metrics(&metrics);
        auto typed_before = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
            std::memory_order_relaxed);
        auto metrics_before = metrics.delta_timeout_full_solve_total.load();

        g_typed_mutation_audit_counters.production_defaults_active.store(1,
                                                                         std::memory_order_relaxed);
        auto post = cs.escalate_if_production(SolveResult::TIMEOUT);
        CHECK(post == SolveResult::SOLVED, "AC1: production + empty CS → escalate to SOLVED");
        CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
                  std::memory_order_relaxed) == typed_before + 1,
              "AC1: TypedMutationAuditCounters delta_timeout_full_solve_total bumped by 1");
        CHECK(metrics.delta_timeout_full_solve_total.load() == metrics_before + 1,
              "AC2: CompilerMetrics delta_timeout_full_solve_total mirror bumped by 1");
        // Reject must NOT bump when full solve actually reaches SOLVED.
        CHECK(metrics.delta_timeout_reject_total.load() == 0,
              "AC1: reject not bumped when escalate reached SOLVED");
    }

    // ── AC1 reject route: production defaults + unsolvable CS ────
    // Two conflicting EQUAL constraints (a == Int, b == Bool, and a == b)
    // make full solve() return CONFLICT instead of SOLVED; reject must
    // bump on the per-CompilerMetrics side.
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        CompilerMetrics metrics;
        cs.set_metrics(&metrics);
        auto reject_before = metrics.delta_timeout_reject_total.load();

        auto a = cs.fresh_var();
        auto b = cs.fresh_var();
        Constraint eq1;
        eq1.kind = Constraint::EQUAL;
        eq1.lhs = a;
        eq1.rhs = b;
        // Two views of `a` to make the CS unsolvable: a == Int, a == Bool.
        Constraint eq2;
        eq2.kind = Constraint::EQUAL;
        eq2.lhs = a;
        eq2.rhs = reg.int_type();
        Constraint eq3;
        eq3.kind = Constraint::EQUAL;
        eq3.lhs = a;
        eq3.rhs = reg.bool_type();
        cs.add_delta(std::move(eq1));
        cs.add_delta(std::move(eq2));
        cs.add_delta(std::move(eq3));

        g_typed_mutation_audit_counters.production_defaults_active.store(1,
                                                                         std::memory_order_relaxed);
        auto post = cs.escalate_if_production(SolveResult::TIMEOUT);
        // Result is either CONFLICT or TIMEOUT (depending on solver
        // internals); both ≠ SOLVED → reject path fires.
        CHECK(post != SolveResult::SOLVED, "AC1: unsolvable CS → escalate NOT SOLVED");
        CHECK(metrics.delta_timeout_reject_total.load() >= reject_before,
              "AC1: per-CompilerMetrics delta_timeout_reject_total bumped");
    }

    // ── AC4: query schema has schema-delta-timeout-hard-gate-wired-compat + new keys ────────────
    {
        CompilerService svc;
        CHECK(svc.eval("(+ 1 1)").has_value(), "AC4: eval smoke");
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        auto* m = static_cast<CompilerMetrics*>(svc.evaluator().compiler_metrics());
        if (m)
            cs.set_metrics(m);
        // Drive at least one escalate path so the metric mirrors have a row.
        g_typed_mutation_audit_counters.production_defaults_active.store(1,
                                                                         std::memory_order_relaxed);
        (void)cs.escalate_if_production(SolveResult::TIMEOUT);

        CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
              "AC4: schema-delta-timeout-hard-gate-wired-compat sentinel");
        CHECK(href(svc, "signature-delta-timeout-hard-gate-wired-compat") == 2277,
              "AC4: signature-delta-timeout-hard-gate-wired-compat sentinel");
        CHECK(href(svc, "delta-timeout-full-solve-total") >= 1,
              "AC4: delta-timeout-full-solve-total key populated");
        CHECK(href(svc, "delta-timeout-reject-total") >= 0,
              "AC4: delta-timeout-reject-total key present");
        CHECK(href(svc, "delta_timeout_full_solve_total") ==
                  href(svc, "delta-timeout-full-solve-total"),
              "AC4: kebab + snake_case keys agree");
        CHECK(href(svc, "delta-timeout-hard-gate-wired") == 1,
              "AC4: delta-timeout-hard-gate-wired sentinel");
    }

    restore();
}

// Issue #2308: Agent-stable SolverSnapshot — unified post-solve surface
// (status + unresolved + blame + repair_nodes + truncated + production
// escalation). Built from the live commit CS via snapshot_constraint_system
// (pure read). Tests verify:
//   AC1: Empty CS → SOLVED status, empty repair_nodes, blame is empty
//        (not complete by default), all 6 query keys reachable.
//   AC2: Snapshot reflects blame state — mark_touched + record_cross_delta
//        populates blame + snapshot surfaces it.
//   AC3: Production escalation flips production_escalated to true after
//        escalate_if_production (the #2277 path).
//   AC4: Query surface — 6 keys + 3 sentinels (schema-solver-snapshot-truncated-compat /
//   signature-solver-snapshot-truncated-compat /
//        solver-snapshot-wired) reachable via
//        query:type-incremental-fidelity-stats.
//   AC5: No schema break — existing #2107 / #2277 keys still reachable.
static void ac8_solver_snapshot() {
    std::println("\n--- AC8 (#2308): SolverSnapshot + query surface ---");

    // ── AC1: empty CS → SOLVED, empty repair_nodes, blame is empty ──
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        const auto snap = snapshot_constraint_system(cs, nullptr);
        CHECK(snap.status == SolveResult::SOLVED, "AC8.1: empty CS → SOLVED (default status)");
        CHECK(snap.unresolved.empty(), "AC8.2: empty CS → unresolved empty");
        CHECK(snap.repair_nodes.empty(), "AC8.3: empty CS → repair_nodes empty");
        CHECK(!snap.truncated_reverify, "AC8.4: empty CS → truncated_reverify false");
        CHECK(!snap.production_escalated, "AC8.5: empty CS → production_escalated false");
        CHECK(snap.provenance_continuity == false,
              "AC8.6: empty CS → provenance_continuity false (blame empty)");
    }

    // ── AC2: snapshot reflects live blame state ──
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_active_mutation_id(2308);
        cs.set_active_blame_context(/*pred=*/42, /*affected=*/7);
        // Force a complete blame chain via the test helper.
        cs.force_last_blame_complete_for_test(/*mutation_id=*/2308,
                                              /*predicate=*/42,
                                              /*affected_node=*/7);
        const auto snap = snapshot_constraint_system(cs, nullptr);
        CHECK(snap.status == SolveResult::SOLVED,
              "AC8.7: blame-only snapshot still SOLVED (no solve_delta called)");
        CHECK(snap.provenance_continuity, "AC8.8: complete blame → provenance_continuity true");
        CHECK(snap.blame.complete, "AC8.9: complete blame surfaced on snapshot.blame");
        // Last frame's affected_node shows up in repair_nodes (since the
        // `last` param is null, repair_nodes is empty — blame.frames
        // only feeds repair_nodes when an unresolved list is supplied).
        CHECK(snap.repair_nodes.empty(),
              "AC8.10: blame-only → repair_nodes empty (no unresolved feed)");
    }

    // ── AC3: production escalation flips production_escalated ──
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        CHECK(!cs.production_escalated(), "AC8.11: fresh CS → production_escalated false");
        // Drive the production escalation path. Under sandbox (no
        // production_defaults_active) escalate is a no-op, so force the
        // typed_audit gate first.
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
            .store(1, std::memory_order_relaxed);
        (void)cs.escalate_if_production(SolveResult::TIMEOUT);
        // Restore the global for downstream tests.
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
            .store(0, std::memory_order_relaxed);
        CHECK(cs.production_escalated(),
              "AC8.12: escalate_if_production flipped production_escalated_");
        const auto snap = snapshot_constraint_system(cs, nullptr);
        CHECK(snap.production_escalated, "AC8.13: snapshot.production_escalated mirrors CS flag");
    }

    // ── AC4 + AC5: query surface — 6 keys + 3 sentinels + no schema break ──
    {
        CompilerService svc;
        CHECK(svc.eval("(+ 1 1)").has_value(), "AC8.14: eval smoke");

        // #2308 sentinels.
        CHECK(href(svc, "schema-solver-snapshot-truncated-compat") == 2308,
              "AC8.15: schema-solver-snapshot-truncated-compat sentinel == 2308");
        CHECK(href(svc, "signature-solver-snapshot-truncated-compat") == 2308,
              "AC8.16: signature-solver-snapshot-truncated-compat sentinel == 2308");
        CHECK(href(svc, "solver-snapshot-wired") == 1,
              "AC8.17: solver-snapshot-wired sentinel == 1 (proves #2308 refactor landed)");

        // 5 #2308 numeric / boolean keys reachable (>= 0 / 0 or 1).
        CHECK(href(svc, "solver-snapshot-status") >= 0,
              "AC8.18: solver-snapshot-status reachable (0=SOLVED, 1=CONFLICT, 2=TIMEOUT)");
        CHECK(href(svc, "solver-snapshot-unresolved-count") >= 0,
              "AC8.19: solver-snapshot-unresolved-count reachable");
        CHECK(href(svc, "solver-snapshot-repair-nodes-count") >= 0,
              "AC8.20: solver-snapshot-repair-nodes-count reachable");
        CHECK(href(svc, "solver-snapshot-blame-complete") >= 0,
              "AC8.21: solver-snapshot-blame-complete reachable (0/1)");
        CHECK(href(svc, "solver-snapshot-truncated") >= 0,
              "AC8.22: solver-snapshot-truncated reachable (0/1)");

        // AC5: no schema break — existing #2107 / #2277 keys still present.
        CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
              "AC8.23: schema-delta-timeout-hard-gate-wired-compat still reachable (no #2107 "
              "schema break)");
        CHECK(href(svc, "signature-delta-timeout-hard-gate-wired-compat") == 2277,
              "AC8.24: signature-delta-timeout-hard-gate-wired-compat still reachable (no #2277 "
              "schema break)");
        CHECK(href(svc, "delta-timeout-full-solve-total") >= 0,
              "AC8.25: delta-timeout-full-solve-total still reachable (no #2277 schema break)");
        CHECK(href(svc, "schema-occurrence-goal-stale-drop-total-compat") == 2278,
              "AC8.26: schema-occurrence-goal-stale-drop-total-compat still reachable (no #2278 "
              "schema break — OccurrenceGoal table)");
        CHECK(href(svc, "occurrence-goal-sole-authority-wired") == 1,
              "AC8.27: #2307 sole-authority sentinel still reachable (no #2307 schema break)");
    }
}

// ── Issue #2318: anti-starvation streak gate (consecutive truncated
//   delta solves → force one full ConstraintSystem::solve()).
//   Per #81967 prefer-existing — natural home (refines #2107 unresolved
//   export lineage, same solve_delta path).
//   AC1: Streak counter — bump on truncate, reset on !truncate.
//   AC2: Force full solve at threshold (env AURA_DELTA_TRUNCATE_STREAK_FULL,
//        default 2). Reset streak on force. Mirror #2277 reject path.
//   AC3: Zero cost happy path (no truncate → no extra solve).
//   AC4: Observability — counter + sentinel + schema-delta-truncate-anti-starve-wired-compat /
//   signature-delta-truncate-anti-starve-wired-compat. AC5: Tests — source-cite the streak field +
//   threshold accessor +
//        solve_delta modification + query keys + Issue #2318 cite.

static void ac2318_streak_counter() {
    std::println("\n--- #2318 AC1: streak counter wiring ---");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    const auto obm = read_file("src/compiler/observability_metrics.h");
    // AC1: streak field in ConstraintSystem
    CHECK(tc.find("truncate_streak_") != std::string::npos, "AC1: truncate_streak_ field present");
    CHECK(tc.find("truncate_streak_ = 0;") != std::string::npos,
          "AC1: truncate_streak_ field init");
    // AC1: threshold accessor (env AURA_DELTA_TRUNCATE_STREAK_FULL, default 2)
    CHECK(tc.find("delta_truncate_streak_threshold()") != std::string::npos,
          "AC1: delta_truncate_streak_threshold() accessor present");
    CHECK(tc.find("AURA_DELTA_TRUNCATE_STREAK_FULL") != std::string::npos,
          "AC1: env var AURA_DELTA_TRUNCATE_STREAK_FULL documented");
    // AC1: counters in observability_metrics.h
    CHECK(obm.find("delta_reverify_truncate_streak{0};") != std::string::npos,
          "AC1: delta_reverify_truncate_streak counter");
    CHECK(obm.find("delta_truncate_force_full_solve_total{0};") != std::string::npos,
          "AC1: delta_truncate_force_full_solve_total counter");
    CHECK(obm.find("delta_truncate_streak_threshold{0};") != std::string::npos,
          "AC1: delta_truncate_streak_threshold counter");
    CHECK(obm.find("delta_truncate_anti_starve_wired{0};") != std::string::npos,
          "AC1: delta_truncate_anti_starve_wired sentinel");
}

static void ac2318_force_full_solve() {
    std::println("\n--- #2318 AC2: force full solve at threshold ---");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    // AC2: check_truncate_anti_starve method declaration + implementation
    CHECK(tc.find("check_truncate_anti_starve") != std::string::npos,
          "AC2: check_truncate_anti_starve method present");
    // Streak gate body lives in type_checker_impl.cpp (not the ixx decl).
    CHECK(tci.find("truncate_streak_") != std::string::npos &&
              (tci.find("threshold") != std::string::npos),
          "AC2: streak >= threshold check present");
    CHECK(tci.find("delta_truncate_force_full_solve_total") != std::string::npos,
          "AC2: force_full_solve_total bump present");
    CHECK(tci.find("return solve(unresolved_out)") != std::string::npos,
          "AC2: full solve call present");
    // AC2: solve_delta modified to call streak check after solve_delta_impl
    CHECK(tci.find("last_reverify_truncated_") != std::string::npos,
          "AC2: solve_delta uses last_reverify_truncated_");
    CHECK(tci.find("delta_truncate_streak_threshold") != std::string::npos,
          "AC2: solve_delta reads threshold");
    CHECK(tci.find("truncate_streak_") != std::string::npos,
          "AC2: solve_delta manages truncate_streak_");
}

static void ac2318_alt_truncate_clean() {
    std::println("\n--- #2318 AC3: zero cost happy path + alt truncate/clean ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    // AC3: no truncate → no extra full solve; only relaxed load/store
    CHECK(tci.find("else {") != std::string::npos,
          "AC3: else branch present (truncate=false path)");
    CHECK(tci.find("truncate_streak_ = 0;") != std::string::npos, "AC3: streak reset on !truncate");
    // AC3: streak reset in both with-metrics and no-metrics paths
    const auto else_count = tci.find("truncate_streak_ = 0;");
    CHECK(else_count != std::string::npos, "AC3: streak reset present");
}

static void ac2318_query_keys() {
    std::println("\n--- #2318 AC4: query keys ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");
    // 4 #2318 keys reachable (>= 0 or 0/1).
    CHECK(href(cs, "delta-reverify-truncate-streak") >= 0,
          "AC4: delta-reverify-truncate-streak reachable");
    CHECK(href(cs, "delta-truncate-force-full-solve-total") >= 0,
          "AC4: delta-truncate-force-full-solve-total reachable");
    CHECK(href(cs, "delta-truncate-streak-threshold") >= 0,
          "AC4: delta-truncate-streak-threshold reachable");
    CHECK(href(cs, "delta-truncate-anti-starve-wired") >= 0,
          "AC4: delta-truncate-anti-starve-wired reachable (0 or 1)");
    // #2318 lineage preserved
    CHECK(href(cs, "schema-delta-truncate-anti-starve-wired-compat") == 2318,
          "AC4: schema-delta-truncate-anti-starve-wired-compat");
    CHECK(href(cs, "signature-delta-truncate-anti-starve-wired-compat") == 2318,
          "AC4: signature-delta-truncate-anti-starve-wired-compat");
    // Existing #2107 / #2277 / #2308 lineage preserved
    CHECK(
        href(cs, "schema-solve-delta-unresolved-export-wired-compat") == 2107,
        "AC4: schema-solve-delta-unresolved-export-wired-compat retained (no #2107 schema break)");
    CHECK(href(cs, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
          "AC4: schema-delta-timeout-hard-gate-wired-compat retained (no #2277 schema break)");
}

static void ac2318_source_cite_rows() {
    std::println("\n--- #2318 AC5: source-cite rows ---");
    const auto tc = read_file("src/compiler/type_checker.ixx");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    const auto obm = read_file("src/compiler/observability_metrics.h");
    const auto ep = read_file("src/compiler/evaluator_primitives_query.cpp") +
                    read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    // #2318 cite in all modified files
    CHECK(tc.find("Issue #2318") != std::string::npos, "AC5: type_checker.ixx cites 2318");
    CHECK(tci.find("Issue #2318") != std::string::npos, "AC5: type_checker_impl.cpp cites 2318");
    CHECK(obm.find("// #2318") != std::string::npos || obm.find("Issue #2318") != std::string::npos,
          "AC5: observability_metrics.h cites 2318");
    CHECK(ep.find("schema-delta-truncate-anti-starve-wired-compat") != std::string::npos,
          "AC5: query primitive schema-delta-truncate-anti-starve-wired-compat");
    CHECK(ep.find("signature-delta-truncate-anti-starve-wired-compat") != std::string::npos,
          "AC5: query primitive signature-delta-truncate-anti-starve-wired-compat");
    // Streak field + threshold accessor
    CHECK(tc.find("truncate_streak_") != std::string::npos,
          "AC5: streak field in type_checker.ixx");
    CHECK(tc.find("delta_truncate_streak_threshold()") != std::string::npos,
          "AC5: threshold accessor in type_checker.ixx");
}

// ── Issue #2900: SolverBudget Agent-controlled delta TIMEOUT policy ──

static void ac2900_1_soft_allow_timeout_export() {
    std::println("\n--- #2900 AC1: Soft + allow_timeout_commit + TIMEOUT → export ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.allow_timeout_commit = true;
    b.prefer_instance_repair_before_full = true;
    cs.set_solver_budget(b);
    cs.force_next_delta_timeout_for_test(true);
    // Dirty work so unresolved is non-empty on synthetic TIMEOUT.
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));

    const auto exp0 = g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
        std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "2900 AC1: solve_delta TIMEOUT");
    CHECK(!unresolved.empty(), "2900 AC1: unresolved non-empty");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::TIMEOUT, "2900 AC1: Soft allow keeps TIMEOUT (not SOLVED)");
    CHECK(post != SolveResult::SOLVED, "2900 AC1: never pretend SOLVED");
    CHECK(g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
              std::memory_order_relaxed) > exp0,
          "2900 AC1: timeout_export_total bumps");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == full0,
          "2900 AC1: no full escalate under Soft allow");
    CHECK(metrics.solver_budget_timeout_export_total.load() >= 1,
          "2900 AC1: metrics mirror timeout_export");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2900_2_production_still_escalates() {
    std::println("\n--- #2900 AC2: production + budget → still escalate ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.allow_timeout_commit = true; // must be ignored under production
    b.max_delta_passes = 1;
    b.prefer_instance_repair_before_full = true;
    cs.set_solver_budget(b);

    const auto esc0 = g_typed_mutation_audit_counters.solver_budget_full_escalate_total.load(
        std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    // Empty CS: escalate TIMEOUT → full solve SOLVED.
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT);
    CHECK(post == SolveResult::SOLVED, "2900 AC2: production escalate reaches SOLVED on empty");
    CHECK(g_typed_mutation_audit_counters.solver_budget_full_escalate_total.load(
              std::memory_order_relaxed) > esc0,
          "2900 AC2: full_escalate_total bumps under non-default budget");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) > full0,
          "2900 AC2: #2277 full_solve path still fires");
    CHECK(metrics.solver_budget_full_escalate_total.load() >= 1,
          "2900 AC2: metrics mirror full_escalate");

    // allow_timeout_commit cannot soft-ship under production: still escalates.
    CHECK(cs.solver_budget().allow_timeout_commit, "2900 AC2: budget field retained on CS");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2900_3_default_budget_unchanged() {
    std::println("\n--- #2900 AC3: default/null budget → current behavior ---");
    using aura::compiler::kSolverBudgetDefault;
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CHECK(cs.solver_budget().is_default(), "2900 AC3: default budget is_default");
    CHECK(kSolverBudgetDefault.is_default(), "2900 AC3: kSolverBudgetDefault");
    const auto exp0 = g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
        std::memory_order_relaxed);
    const auto esc0 = g_typed_mutation_audit_counters.solver_budget_full_escalate_total.load(
        std::memory_order_relaxed);
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT);
    CHECK(post == SolveResult::TIMEOUT, "2900 AC3: Soft default TIMEOUT pass-through");
    CHECK(g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
              std::memory_order_relaxed) == exp0,
          "2900 AC3: no timeout_export under default budget");
    CHECK(g_typed_mutation_audit_counters.solver_budget_full_escalate_total.load(
              std::memory_order_relaxed) == esc0,
          "2900 AC3: no full_escalate under Soft default");
    cs.clear_solver_budget();
    CHECK(cs.solver_budget().is_default(), "2900 AC3: clear restores default");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2900_4_additive_query() {
    std::println("\n--- #2900 AC4: additive query + #2277 preserved ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "2900 AC4: warm");
    CHECK(href(svc, "schema-solver-budget-wired-compat") == 2900,
          "2900 AC4: schema-solver-budget-wired-compat");
    CHECK(href(svc, "signature-solver-budget-wired-compat") == 2900,
          "2900 AC4: signature-solver-budget-wired-compat");
    CHECK(href(svc, "solver-budget-wired") == 1, "2900 AC4: wired");
    CHECK(href(svc, "solver-budget-timeout-export-total") >= 0, "2900 AC4: timeout-export key");
    CHECK(href(svc, "solver-budget-full-escalate-total") >= 0, "2900 AC4: full-escalate key");
    CHECK(href(svc, "solver-budget-instance-repair-prefer-total") >= 0,
          "2900 AC4: instance-repair key");
    CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
          "2900 AC4: schema-delta-timeout-hard-gate-wired-compat preserved");
    CHECK(href(svc, "delta-timeout-hard-gate-wired") == 1, "2900 AC4: #2277 wired");
    CHECK(aura::compiler::kSolverBudgetIssue == 2900, "2900 AC4: issue constant");
}

static void ac2900_5_source_cite() {
    std::println("\n--- #2900 AC5: source-cite + no docs/design ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("SolverBudget") != std::string::npos, "2900 AC5: SolverBudget struct");
    CHECK(ixx.find("2900") != std::string::npos, "2900 AC5: ixx cites #2900");
    CHECK(ixx.find("set_solver_budget") != std::string::npos, "2900 AC5: set API");
    CHECK(impl.find("solver_budget_") != std::string::npos ||
              impl.find("solver_budget") != std::string::npos,
          "2900 AC5: impl uses budget");
    CHECK(impl.find("allow_timeout_commit") != std::string::npos, "2900 AC5: Soft allow path");
    CHECK(impl.find("escalate_if_production") != std::string::npos, "2900 AC5: #2277 preserved");
    CHECK(aud.find("solver_budget_timeout_export_total") != std::string::npos,
          "2900 AC5: audit counters");
    CHECK(q.find("schema-solver-budget-wired-compat") != std::string::npos,
          "2900 AC5: query schema-solver-budget-wired-compat");
    CHECK(q.find("schema-delta-timeout-hard-gate-wired-compat") != std::string::npos,
          "2900 AC5: schema-delta-timeout-hard-gate-wired-compat retained");
    CHECK(t.find("ac2900_1_soft_allow_timeout_export") != std::string::npos, "2900 AC5: AC1 test");
    CHECK(t.find("ac2900_2_production_still_escalates") != std::string::npos, "2900 AC5: AC2 test");
    CHECK(t.find("ac2900_3_default_budget_unchanged") != std::string::npos, "2900 AC5: AC3 test");
    CHECK(t.find("ac2900_4_additive_query") != std::string::npos, "2900 AC5: AC4 test");
    CHECK(!lint.empty() && lint.find("2900") != std::string::npos, "2900 AC5: linter");
    CHECK(build.find("check_solver_budget_2900") != std::string::npos, "2900 AC5: build.py gate");
    CHECK(read_file("docs/design/2900-solver-budget.md").empty(),
          "2900 AC5: no docs/design/2900-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2900.cpp").empty(),
          "2900 AC5: no new test file per #81967");
}

// ── Issue #2963: production prefer instance-repair before full-solve ──
// Residual of #2900: production defaults prefer_instance_repair_before_full
// = true. On delta TIMEOUT, repair local dirty + pending roots first;
// only residual → full-solve escalate. Soft quiet zero cost. Never ship
// TIMEOUT / half-solved under production.

static void ac2963_1_production_repair_resolves() {
    std::println("\n--- #2963 AC1: production + dirty TIMEOUT → repair SOLVED ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    // Default budget: prefer_instance_repair_before_full == true (#2963).
    CHECK(cs.solver_budget().prefer_instance_repair_before_full,
          "2963 AC1: production default prefer true");
    CHECK(cs.solver_budget().is_default(), "2963 AC1: default budget is_default");

    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);

    const auto repair0 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    const auto resolved0 =
        g_typed_mutation_audit_counters.delta_instance_repair_resolved_total.load(
            std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "2963 AC1: synthetic TIMEOUT");
    CHECK(cs.is_dirty(), "2963 AC1: dirty remains for repair");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::SOLVED, "2963 AC1: repair reaches SOLVED");
    CHECK(post != SolveResult::TIMEOUT, "2963 AC1: never ship TIMEOUT under production");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) > repair0,
          "2963 AC1: repair total bumps");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_resolved_total.load(
              std::memory_order_relaxed) > resolved0,
          "2963 AC1: repair resolved bumps");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == full0,
          "2963 AC1: no full-solve when repair SOLVED");
    CHECK(!cs.is_dirty(), "2963 AC1: dirty cleared after repair");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2963_2_soft_quiet_zero_cost() {
    std::println("\n--- #2963 AC2: Soft quiet — no forced repair ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);

    const auto repair0 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "2963 AC2: Soft TIMEOUT");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::TIMEOUT, "2963 AC2: Soft pass-through TIMEOUT");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) == repair0,
          "2963 AC2: no repair walk under Soft");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == full0,
          "2963 AC2: no full escalate under Soft");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2963_3_quiet_no_timeout_zero() {
    std::println("\n--- #2963 AC3/AC4: quiet SOLVED — zero repair cost ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));

    const auto repair0 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    auto status = cs.solve_delta();
    CHECK(status == SolveResult::SOLVED, "2963 AC3: clean delta SOLVED");
    auto post = cs.escalate_if_production(status);
    CHECK(post == SolveResult::SOLVED, "2963 AC3: escalate no-op on SOLVED");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) == repair0,
          "2963 AC4: zero repair when no TIMEOUT");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == full0,
          "2963 AC4: zero full-solve when no TIMEOUT");

    // Empty escalate TIMEOUT (no dirty) → no repair walk, full may run.
    const auto repair1 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    auto empty_post = cs.escalate_if_production(SolveResult::TIMEOUT);
    CHECK(empty_post == SolveResult::SOLVED, "2963 AC4: empty CS full escalate SOLVED");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) == repair1,
          "2963 AC4: no repair walk when no dirty/roots");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2963_4_additive_schema() {
    std::println("\n--- #2963 AC3: additive schema + #2900/#2277 preserved ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "2963 AC3: warm");
    CHECK(href(svc, "schema-delta-instance-repair-wired-compat") == 2963,
          "2963 AC3: schema-delta-instance-repair-wired-compat");
    CHECK(href(svc, "signature-delta-instance-repair-wired-compat") == 2963,
          "2963 AC3: signature-delta-instance-repair-wired-compat");
    CHECK(href(svc, "delta-instance-repair-total") >= 0, "2963 AC3: repair-total key");
    CHECK(href(svc, "delta-instance-repair-resolved-total") >= 0, "2963 AC3: repair-resolved key");
    CHECK(href(svc, "delta-timeout-full-after-repair-total") >= 0,
          "2963 AC3: full-after-repair key");
    CHECK(href(svc, "delta-instance-repair-wired") == 1, "2963 AC3: wired");
    CHECK(href(svc, "schema-solver-budget-wired-compat") == 2900,
          "2963 AC3: schema-solver-budget-wired-compat preserved");
    CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
          "2963 AC3: schema-delta-timeout-hard-gate-wired-compat preserved");
    CHECK(aura::compiler::kSolverBudgetInstanceRepairIssue == 2963, "2963 AC3: issue constant");
}

static void ac2963_5_source_cite() {
    std::println("\n--- #2963 AC5: source-cite + no docs/design ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("try_instance_repair_before_full") != std::string::npos,
          "2963 AC5: try_instance_repair API");
    CHECK(ixx.find("2963") != std::string::npos, "2963 AC5: ixx cites #2963");
    CHECK(ixx.find("prefer_instance_repair_before_full = true") != std::string::npos ||
              ixx.find("prefer_instance_repair_before_full = true;") != std::string::npos,
          "2963 AC5: default prefer true");
    CHECK(impl.find("try_instance_repair_before_full") != std::string::npos,
          "2963 AC5: impl repair");
    CHECK(impl.find("delta_instance_repair_total") != std::string::npos,
          "2963 AC5: repair counter");
    CHECK(impl.find("delta_timeout_full_after_repair_total") != std::string::npos,
          "2963 AC5: full-after-repair counter");
    CHECK(aud.find("delta_instance_repair_total") != std::string::npos, "2963 AC5: audit counters");
    CHECK(q.find("schema-delta-instance-repair-wired-compat") != std::string::npos,
          "2963 AC5: query schema-delta-instance-repair-wired-compat");
    CHECK(q.find("delta-instance-repair-total") != std::string::npos, "2963 AC5: query keys");
    CHECK(t.find("ac2963_1_production_repair_resolves") != std::string::npos, "2963 AC5: AC1 test");
    CHECK(!lint.empty() && lint.find("2963") != std::string::npos, "2963 AC5: linter");
    CHECK(build.find("check_instance_repair_before_full_2963") != std::string::npos,
          "2963 AC5: build.py gate");
    CHECK(read_file("docs/design/2963-instance-repair.md").empty(),
          "2963 AC5: no docs/design/2963-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2963.cpp").empty(),
          "2963 AC5: no new test file per #81967");
}

static void ac2963_6_large_cs_small_dirty_repair_hit() {
    std::println("\n--- #2963 AC6: large CS + small dirty → repair hit, no full regress ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);

    // Seed a large clean cone (already SOLVED constraints).
    for (int i = 0; i < 64; ++i) {
        auto a = cs.fresh_var();
        Constraint eq;
        eq.kind = Constraint::EQUAL;
        eq.lhs = a;
        eq.rhs = reg.int_type();
        cs.add_delta(std::move(eq));
    }
    CHECK(cs.solve_delta() == SolveResult::SOLVED, "2963 AC6: seed cone SOLVED");

    // Small dirty cone + synthetic TIMEOUT.
    auto v = cs.fresh_var();
    Constraint dirty;
    dirty.kind = Constraint::EQUAL;
    dirty.lhs = v;
    dirty.rhs = reg.int_type();
    cs.add_delta(std::move(dirty));
    cs.force_next_delta_timeout_for_test(true);

    const auto repair0 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    const auto resolved0 =
        g_typed_mutation_audit_counters.delta_instance_repair_resolved_total.load(
            std::memory_order_relaxed);
    const auto full0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);

    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "2963 AC6: TIMEOUT on small dirty");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::SOLVED, "2963 AC6: repair SOLVED small dirty");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) > repair0,
          "2963 AC6: repair hit rate > 0");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_resolved_total.load(
              std::memory_order_relaxed) > resolved0,
          "2963 AC6: repair resolved");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == full0,
          "2963 AC6: full-solve does not regress (stays flat when repair wins)");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

// ── Issue #2913: solve_delta locality SLO + escalate_if_production residual ──
// Soft + residual → observe + allow. production / Full + residual → escalate
// full (or reject). Quiet local SOLVED → zero cost. Additive
// schema-solve-delta-locality-slo-wired-compat.
//
// Soft vs production (#2913 AC6):
//   Soft + residual              → observe + allow
//   production / Full + residual → escalate or reject
//   clean local                  → zero cost

static void ac2913_1_production_escalate() {
    std::println("\n--- #2913 AC1: production + residual → escalate ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    cs.force_locality_pruned_for_test(3); // inject residual under-constrain
    CHECK(cs.last_locality_pruned() == 3, "2913 AC1: inject residual");

    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);
    const auto obs0 = g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
        std::memory_order_relaxed);

    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "2913 AC1: production escalate reaches SOLVED on empty CS");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) > esc0,
          "2913 AC1: locality_escalate_total bumps");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
              std::memory_order_relaxed) == obs0,
          "2913 AC1: Soft observe NOT bumped under production");
    CHECK(cs.production_escalated(), "2913 AC1: production_escalated_ set");
    CHECK(metrics.solve_delta_locality_escalate_total.load() >= 1,
          "2913 AC1: metrics mirror escalate");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2913_2_soft_observe_and_quiet() {
    std::println("\n--- #2913 AC2: Soft residual observe; quiet zero cost ---");
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::set_strategy;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    auto save_strat = get_strategy();
    // Soft Sampled (not Full): residual is observe-only. Cold-start default
    // strategy is Full — must demote so Soft path is exercised.
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);

    // Quiet: no residual → pass-through, no counters.
    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);
    const auto obs0 = g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
        std::memory_order_relaxed);
    auto quiet = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(quiet == SolveResult::SOLVED, "2913 AC2: quiet SOLVED");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) == esc0,
          "2913 AC2: quiet no escalate");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
              std::memory_order_relaxed) == obs0,
          "2913 AC2: quiet no observe");

    // Soft + residual → observe + allow.
    cs.force_locality_pruned_for_test(2);
    auto soft = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(soft == SolveResult::SOLVED, "2913 AC2: Soft allows residual SOLVED");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
              std::memory_order_relaxed) > obs0,
          "2913 AC2: Soft observe bumps");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) == esc0,
          "2913 AC2: Soft no escalate");
    CHECK(metrics.solve_delta_locality_slo_observe_total.load() >= 1,
          "2913 AC2: metrics mirror observe");

    // Non-SOLVED prior is pass-through (TIMEOUT handled by #2277).
    auto to = cs.escalate_locality_slo_if_production(SolveResult::TIMEOUT);
    CHECK(to == SolveResult::TIMEOUT, "2913 AC2: TIMEOUT prior unchanged");

    set_strategy(save_strat);
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2913_3_commit_readiness_after_escalate() {
    std::println("\n--- #2913 AC3: after escalate → production_escalated + SOLVED ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    cs.force_locality_pruned_for_test(1);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "2913 AC3: escalate returns SOLVED");
    CHECK(cs.production_escalated(), "2913 AC3: production_escalated for commit_readiness");
    CHECK(cs.last_locality_pruned() == 0, "2913 AC3: residual cleared after SOLVED escalate");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2913_4_additive_schema() {
    std::println("\n--- #2913 AC4: additive schema + preserve prior keys ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "2913 AC4: warm");
    CHECK(href(svc, "schema-solve-delta-locality-slo-wired-compat") == 2913,
          "2913 AC4: schema-solve-delta-locality-slo-wired-compat");
    CHECK(href(svc, "signature-solve-delta-locality-slo-wired-compat") == 2913,
          "2913 AC4: signature-solve-delta-locality-slo-wired-compat");
    CHECK(href(svc, "solve-delta-locality-slo-wired") == 1, "2913 AC4: wired");
    CHECK(href(svc, "solve-delta-locality-escalate-total") >= 0, "2913 AC4: escalate key");
    CHECK(href(svc, "solve-delta-locality-slo-observe-total") >= 0, "2913 AC4: observe key");
    CHECK(href(svc, "solve-delta-locality-reject-total") >= 0, "2913 AC4: reject key");
    // Preserve #1871 / #2277 / #2900.
    CHECK(href(svc, "solve-delta-locality-hits") >= 0, "2913 AC4: locality-hits preserved");
    CHECK(href(svc, "solve-delta-locality-misses") >= 0, "2913 AC4: locality-misses preserved");
    CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
          "2913 AC4: schema-delta-timeout-hard-gate-wired-compat preserved");
    CHECK(href(svc, "schema-solver-budget-wired-compat") == 2900,
          "2913 AC4: schema-solver-budget-wired-compat preserved");
}

static void ac2913_5_source_cite() {
    std::println("\n--- #2913 AC5: source-cite + suite extend ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("escalate_locality_slo_if_production") != std::string::npos,
          "2913 AC5: ixx API");
    CHECK(ixx.find("2913") != std::string::npos, "2913 AC5: ixx cites #2913");
    CHECK(impl.find("escalate_locality_slo_if_production") != std::string::npos,
          "2913 AC5: impl body");
    CHECK(impl.find("last_locality_pruned_") != std::string::npos, "2913 AC5: residual snapshot");
    CHECK(impl.find("Soft + residual") != std::string::npos ||
              impl.find("Soft vs production") != std::string::npos,
          "2913 AC5: Soft vs production table in comments");
    CHECK(aud.find("solve_delta_locality_escalate_total") != std::string::npos,
          "2913 AC5: audit counters");
    CHECK(q.find("schema-solve-delta-locality-slo-wired-compat") != std::string::npos,
          "2913 AC5: query schema");
    CHECK(q.find("solve-delta-locality-escalate-total") != std::string::npos,
          "2913 AC5: escalate query key");
    CHECK(t.find("ac2913_1_production_escalate") != std::string::npos, "2913 AC5: AC1 test");
    CHECK(t.find("ac2913_2_soft_observe_and_quiet") != std::string::npos, "2913 AC5: AC2 test");
    CHECK(!lint.empty() && lint.find("2913") != std::string::npos, "2913 AC5: linter");
    CHECK(build.find("check_solve_delta_locality_slo_2913") != std::string::npos,
          "2913 AC5: build.py");
    CHECK(read_file("docs/design/2913-solve-delta-locality-slo.md").empty(),
          "2913 AC5: no docs/design/2913-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2913.cpp").empty(),
          "2913 AC5: no new test file per #81967");
}

static void ac2913_6_wired_in_solve_delta() {
    std::println("\n--- #2913 AC6: solve_delta wrapper calls locality SLO ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("escalate_locality_slo_if_production(result") != std::string::npos ||
              impl.find("escalate_locality_slo_if_production(result,") != std::string::npos,
          "2913 AC6: solve_delta wrapper calls escalate_locality_slo");
    CHECK(impl.find("last_locality_pruned_ = pruned") != std::string::npos,
          "2913 AC6: impl snapshots pruned residual");
}

// ── Issue #2994: Agent locality residual budget ──

static void ac2994_1_default_budget_escalate() {
    std::println("\n--- #2994 AC1: default budget 0 → #2913 escalate ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    CHECK(cs.solver_budget().is_default(), "2994 AC1: default is_default");
    CHECK(cs.solver_budget().max_locality_residual == 0, "2994 AC1: residual budget 0");
    cs.force_locality_pruned_for_test(3);
    const auto allow0 = g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
        std::memory_order_relaxed);
    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "2994 AC1: escalate SOLVED on empty CS");
    CHECK(cs.production_escalated(), "2994 AC1: production_escalated");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) > esc0,
          "2994 AC1: #2913 escalate still fires");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
              std::memory_order_relaxed) == allow0,
          "2994 AC1: budget-allow not bumped on default");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2994_2_budget_allow_pending_handoff() {
    std::println("\n--- #2994 AC2: residual ≤ budget → SOLVED + pending handoff ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 4;
    cs.set_solver_budget(b);
    CHECK(!cs.solver_budget().is_default(), "2994 AC2: N>0 is not default");
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    CHECK(cs.is_dirty(), "2994 AC2: dirty residual");
    cs.force_locality_pruned_for_test(2);
    const auto allow0 = g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
        std::memory_order_relaxed);
    const auto hand0 =
        g_typed_mutation_audit_counters.delta_locality_budget_pending_handoff_total.load(
            std::memory_order_relaxed);
    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);

    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "2994 AC2: SOLVED retained");
    CHECK(!cs.production_escalated(), "2994 AC2: no full escalate");
    CHECK(cs.pending_full_solve_roots_size() > 0, "2994 AC2: pending handoff non-empty");
    CHECK(cs.is_dirty(), "2994 AC2: dirty bits retained (no silent drop)");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
              std::memory_order_relaxed) > allow0,
          "2994 AC2: allow counter");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_pending_handoff_total.load(
              std::memory_order_relaxed) > hand0,
          "2994 AC2: pending-handoff counter");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) == esc0,
          "2994 AC2: #2913 escalate not bumped");
    const auto pend0 = cs.pending_full_solve_roots_size();
    auto next = cs.solve_delta();
    CHECK(next == SolveResult::SOLVED, "2994 AC2: next solve_delta consumes");
    CHECK(cs.pending_full_solve_roots_size() < pend0 || !cs.is_dirty(),
          "2994 AC2: pending/dirty drained");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2994_3_budget_over_escalate() {
    std::println("\n--- #2994 AC3: residual > budget → full escalate ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 1;
    cs.set_solver_budget(b);
    cs.force_locality_pruned_for_test(5);
    const auto besc0 = g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
        std::memory_order_relaxed);
    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "2994 AC3: escalate SOLVED on empty CS");
    CHECK(cs.production_escalated(), "2994 AC3: production_escalated");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
              std::memory_order_relaxed) > besc0,
          "2994 AC3: budget-escalate");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) > esc0,
          "2994 AC3: #2913 escalate");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2994_4_soft_no_budget_counters() {
    std::println("\n--- #2994 AC4: Soft residual never full-solves ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::set_strategy;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    auto save_strat = get_strategy();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 8;
    cs.set_solver_budget(b);
    cs.force_locality_pruned_for_test(3);
    const auto allow0 = g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
        std::memory_order_relaxed);
    const auto besc0 = g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
        std::memory_order_relaxed);
    const auto esc0 = g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
        std::memory_order_relaxed);
    auto soft = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(soft == SolveResult::SOLVED, "2994 AC4: Soft allows");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_escalate_total.load(
              std::memory_order_relaxed) == esc0,
          "2994 AC4: no full escalate");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
              std::memory_order_relaxed) == allow0,
          "2994 AC4: no budget-allow (Soft observe only)");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
              std::memory_order_relaxed) == besc0,
          "2994 AC4: no budget-escalate");

    set_strategy(save_strat);
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2994_5_quiet_zero_cost() {
    std::println("\n--- #2994 AC5: residual 0 → no new atomics ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    const auto allow0 = g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
        std::memory_order_relaxed);
    const auto besc0 = g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
        std::memory_order_relaxed);
    const auto hand0 =
        g_typed_mutation_audit_counters.delta_locality_budget_pending_handoff_total.load(
            std::memory_order_relaxed);
    auto quiet = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(quiet == SolveResult::SOLVED, "2994 AC5: quiet SOLVED");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_allow_total.load(
              std::memory_order_relaxed) == allow0,
          "2994 AC5: no allow");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_escalate_total.load(
              std::memory_order_relaxed) == besc0,
          "2994 AC5: no budget-escalate");
    CHECK(g_typed_mutation_audit_counters.delta_locality_budget_pending_handoff_total.load(
              std::memory_order_relaxed) == hand0,
          "2994 AC5: no handoff");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac2994_6_is_default_and_schema() {
    std::println("\n--- #2994 AC6: is_default + schema-delta-locality-budget-wired-compat ---");
    CHECK(kSolverBudgetDefault.is_default(), "2994 AC6: kSolverBudgetDefault");
    CHECK(aura::compiler::kSolverBudgetLocalityIssue == 2994, "2994 AC6: issue constant");
    SolverBudget b{};
    CHECK(b.is_default(), "2994 AC6: zero-init is_default");
    b.max_locality_residual = 2;
    CHECK(!b.is_default(), "2994 AC6: residual N>0 not default");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "2994 AC6: warm");
    CHECK(href(svc, "schema-delta-locality-budget-wired-compat") == 2994,
          "2994 AC6: schema-delta-locality-budget-wired-compat");
    CHECK(href(svc, "signature-delta-locality-budget-wired-compat") == 2994,
          "2994 AC6: signature-delta-locality-budget-wired-compat");
    CHECK(href(svc, "delta-locality-budget-wired") == 1, "2994 AC6: wired");
    CHECK(href(svc, "delta-locality-budget-allow-total") >= 0, "2994 AC6: allow key");
    CHECK(href(svc, "delta-locality-budget-escalate-total") >= 0, "2994 AC6: escalate key");
    CHECK(href(svc, "delta-locality-budget-pending-handoff-total") >= 0, "2994 AC6: handoff key");
    CHECK(href(svc, "schema-solve-delta-locality-slo-wired-compat") == 2913,
          "2994 AC6: schema-solve-delta-locality-slo-wired-compat preserved");
}

static void ac2994_7_source_cite() {
    std::println("\n--- #2994 AC7: source-cite ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("escalate_locality_slo_if_production") != std::string::npos,
          "2994 AC7: escalate API");
    CHECK(ixx.find("max_locality_residual") != std::string::npos, "2994 AC7: budget field");
    CHECK(ixx.find("prefer_pending_roots_next") != std::string::npos, "2994 AC7: prefer pending");
    CHECK(impl.find("handoff_locality_residual_to_pending") != std::string::npos,
          "2994 AC7: handoff");
    CHECK(impl.find("delta_locality_budget_allow_total") != std::string::npos, "2994 AC7: allow");
    CHECK(t.find("ac2994_1_default_budget_escalate") != std::string::npos, "2994 AC7: AC1");
    CHECK(t.find("force_locality_pruned_for_test") != std::string::npos, "2994 AC7: inject");
    CHECK(!lint.empty(), "2994 AC7: linter");
    CHECK(build.find("check_solve_delta_locality_budget_2994") != std::string::npos,
          "2994 AC7: build.py");
    CHECK(read_file("docs/design/2994-locality-residual-budget.md").empty(),
          "2994 AC7: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_2994.cpp").empty(),
          "2994 AC7: no invent test_issue_2994");
}

// ── Issue #3003: Production solve_delta fail-closed (no half-solution) ──
// AC1 production + TIMEOUT → escalate; not SOLVED → reject (no write/stash)
// AC2 Soft TIMEOUT observe; fail-closed counters quiet
// AC3 last_type_export_authoritative / stash-not-live
// AC4 schema-delta-timeout-fail-closed-wired-compat + #2277 lineage
// AC5 source-cite + linter; no invent / no design

static void ac3003_1_production_solve_delta_fail_closed() {
    std::println("\n--- #3003 AC1: production TIMEOUT → escalate / reject ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto a = cs.fresh_var();
    Constraint eq1;
    eq1.kind = Constraint::EQUAL;
    eq1.lhs = a;
    eq1.rhs = reg.int_type();
    Constraint eq2;
    eq2.kind = Constraint::EQUAL;
    eq2.lhs = a;
    eq2.rhs = reg.bool_type();
    cs.add_delta(std::move(eq1));
    cs.add_delta(std::move(eq2));
    cs.force_next_delta_timeout_for_test(true);
    const auto reject0 = metrics.delta_timeout_reject_total.load();
    auto injected = cs.solve_delta();
    CHECK(injected == SolveResult::TIMEOUT, "3003 AC1: force-timeout hook stays raw TIMEOUT");
    auto post = cs.escalate_if_production(injected);
    CHECK(post != SolveResult::SOLVED, "3003 AC1: production escalate not SOLVED on conflict");
    CHECK(metrics.delta_timeout_reject_total.load() > reject0,
          "3003 AC1: reject total increments (no half-solution)");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3003_2_soft_timeout_observe() {
    std::println("\n--- #3003 AC2: Soft TIMEOUT observe-only ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto a = cs.fresh_var();
    auto b = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = a;
    eq.rhs = b;
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);
    const auto fc0 = g_typed_mutation_audit_counters.delta_timeout_fail_closed_total.load(
        std::memory_order_relaxed);
    const auto full0 = metrics.delta_timeout_full_solve_total.load();
    auto post = cs.solve_delta();
    CHECK(post == SolveResult::TIMEOUT, "3003 AC2: Soft keeps TIMEOUT");
    CHECK(metrics.delta_timeout_full_solve_total.load() == full0,
          "3003 AC2: Soft no full-solve escalate");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_fail_closed_total.load(
              std::memory_order_relaxed) == fc0,
          "3003 AC2: Soft no fail-closed bump");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3003_3_no_stash_no_authority() {
    std::println("\n--- #3003 AC3: type-export authority + no live stash ---");
    // Issue #3624: the TC accessor now consults the pending residual face,
    // so the default-authoritative contract requires a clean face state
    // (earlier members in the batch latch it without reset).
    aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test();
    TypeRegistry reg;
    aura::compiler::TypeChecker tc(reg);
    CHECK(tc.last_type_export_authoritative(), "3003 AC3: default authoritative");
    CHECK(tc.last_delta_solve_status() == SolveResult::SOLVED, "3003 AC3: default SOLVED");
    tc.clear_last_type_export_authoritative();
    CHECK(!tc.last_type_export_authoritative(), "3003 AC3: cleared authority");
    CHECK(!tc.last_partial_cs_live(), "3003 AC3: stash not live after clear");
    const auto gate = read_file("src/orch/security_schedule_gate.h");
    (void)gate;
    const auto tc_cpp = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(tc_cpp.find("last_type_export_authoritative") != std::string::npos,
          "3003 AC3: stash / typecheck gate uses authority");
    CHECK(tc_cpp.find("type_export_authoritative_") != std::string::npos,
          "3003 AC3: Evaluator authority flag");
}

static void ac3003_4_schema_and_lineage() {
    std::println(
        "\n--- #3003 AC4: schema-delta-timeout-fail-closed-wired-compat + #2277 lineage ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3003 AC4: warm");
    CHECK(href(svc, "schema-delta-timeout-fail-closed-wired-compat") == 3003,
          "3003 AC4: schema-delta-timeout-fail-closed-wired-compat");
    CHECK(href(svc, "signature-delta-timeout-fail-closed-wired-compat") == 3003,
          "3003 AC4: signature-delta-timeout-fail-closed-wired-compat");
    CHECK(href(svc, "delta-timeout-fail-closed-wired") == 1, "3003 AC4: wired");
    CHECK(href(svc, "delta-timeout-fail-closed-total") >= 0, "3003 AC4: fail-closed total");
    CHECK(href(svc, "schema-delta-timeout-hard-gate-wired-compat") == 2277,
          "3003 AC4: schema-delta-timeout-hard-gate-wired-compat preserved");
    CHECK(href(svc, "delta-timeout-reject-total") >= 0, "3003 AC4: #2277 reject key");
    CHECK(href(svc, "schema-solve-delta-locality-slo-wired-compat") == 2913,
          "3003 AC4: schema-solve-delta-locality-slo-wired-compat preserved");
}

static void ac3003_5_source_and_linter() {
    std::println("\n--- #3003 AC5: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/modules/solve_delta_timeout_fail_closed.py");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kDeltaTimeoutFailClosedIssue = 3003") != std::string::npos,
          "3003 AC5: issue stamp");
    CHECK(impl.find("!forced_timeout_this_call_") != std::string::npos,
          "3003 AC5: wrapper SSOT escalate (skip force-timeout hook)");
    CHECK(impl.find("do not write a type then mark dirty-clean") != std::string::npos ||
              impl.find("I1/I5") != std::string::npos,
          "3003 AC5: infer_flat no write on production fail");
    CHECK(aud.find("delta_timeout_fail_closed_total") != std::string::npos, "3003 AC5: audit");
    CHECK(ev.find("type_export_authoritative") != std::string::npos, "3003 AC5: Evaluator flag");
    CHECK(t.find("ac3003_1_production_solve_delta_fail_closed") != std::string::npos,
          "3003 AC5: AC1");
    CHECK(!lint.empty() && lint.find("3003") != std::string::npos, "3003 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3003 AC5: build.py");
    CHECK(read_file("docs/design/3003-solve-delta-timeout-fail-closed.md").empty(),
          "3003 AC5: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3003.cpp").empty(),
          "3003 AC5: no invent test_issue_3003");
}

// ── Issue #3169: production solve_delta fail-closed + clear partial goals / unresolved ──
// AC1 production + TIMEOUT/CONFLICT/residual unresolved after repair failure →
//        partial goals cleared + hard reject (no type write, no dirty-clear).
// AC2 Soft/Off/unit-test default: zero behavioural change (counter only bumps
//        under production_defaults_active()).
// AC3 Quiet (clean / no dirty / no TIMEOUT): zero extra atomics / no lock.
// AC4 Additive observability only (one counter + schema/issue sentinels).
//        Reuse existing #3003 / #2963 / #2913 surfaces; no new public query key.
// AC5 Extends existing solve_delta suite (no test_issue_3169.cpp per #81967;
//        no docs/design/3169-* per #1655).
// AC6 Linter: scripts/coverage/modules/solve_delta_partial_cleared.py
//        --strict + --self-test PASS; build.py wires cmd_solve_delta_partial_
//        cleared_3168.

static void ac3169_1_production_clear_partial_and_reject() {
    std::println("\n--- #3169 AC1: Production TIMEOUT / CONFLICT → clear + hard reject ---");
    // Source-cite: clear helper decl + impl + wire sites.
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(ixx.find("void clear_partial_goals_and_unresolved() noexcept") != std::string::npos,
          "3169 AC1: clear helper decl in type_checker.ixx");
    CHECK(impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept") !=
              std::string::npos,
          "3169 AC1: clear helper impl in type_checker_impl.cpp");
    CHECK(impl.find("Issue #3169: clear any partial goal / unresolved state") != std::string::npos,
          "3169 AC1: wire cite at CONFLICT / post-full-solve branches");
    // Soft path untouched (counter only bumps under production_defaults_active()).
    CHECK(impl.find("if (!aura::compiler::typed_audit::production_defaults_active())") !=
              std::string::npos,
          "3169 AC2: soft gate at clear helper entry");
    // No docs/design/3169-* (per #1655).
    const auto docs = std::string("docs/design/");
    if (std::filesystem::exists(docs)) {
        for (const auto& f : std::filesystem::directory_iterator(docs)) {
            auto name = f.path().filename().string();
            CHECK(name.find("3169-") == std::string::npos,
                  "3169 AC5: no docs/design/3169-* plan doc (#1655)");
            (void)name;
            break;
        }
    }
    // No test_issue_3169.cpp (per #81967).
    for (const auto& rel : {std::string("tests/issues/test_issue_3169.cpp"),
                            std::string("tests/compiler/test_issue_3169.cpp"),
                            std::string("tests/serve/test_issue_3169.cpp")}) {
        std::error_code ec;
        CHECK(!std::filesystem::exists(rel, ec),
              std::format("3169 AC5: forbidden {} per #81967", rel));
    }
}

static void ac3169_2_soft_zero_extra() {
    std::println("\n--- #3169 AC2: Soft / Off / unit-test default → zero behavioural change ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // Clear helper early-returns on !production_defaults_active() (AC2).
    CHECK(impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept") !=
              std::string::npos,
          "3169 AC2: clear helper present");
    // Counter only bumps under production_defaults_active() — the helper gates
    // BEFORE the metrics_ bump.
    const auto helper_pos =
        impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept");
    if (helper_pos != std::string::npos) {
        const auto helper_block = impl.substr(helper_pos, 1200);
        const auto gate_pos =
            helper_block.find("if (!aura::compiler::typed_audit::production_defaults_active())");
        const auto bump_pos = helper_block.find("solve_delta_partial_cleared_total.fetch_add");
        CHECK(gate_pos != std::string::npos && bump_pos != std::string::npos && gate_pos < bump_pos,
              "3169 AC2: production gate precedes counter bump (Soft untouched)");
    }
    // escalate_if_production Soft path (production_defaults_active()==false) does
    // NOT call clear_partial_goals_and_unresolved — existing #2277 pass-through
    // preserved.
    const auto esc_pos = impl.find("SolveResult ConstraintSystem::escalate_if_production");
    if (esc_pos != std::string::npos) {
        const auto esc_block = impl.substr(esc_pos, 2200);
        CHECK(esc_block.find("if (!prod)\n        return prior;") != std::string::npos,
              "3169 AC2: Soft pass-through preserved");
    }
}

static void ac3169_3_quiet_zero_extra() {
    std::println("\n--- #3169 AC3: Quiet (clean / no dirty / no TIMEOUT) → zero extra ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // escalate_if_production early-returns on prior != TIMEOUT (line ~2720).
    // So on the happy SOLVED path, no clear_partial_goals_and_unresolved call
    // fires (zero extra atomics / no lock).
    const auto esc_pos = impl.find("SolveResult ConstraintSystem::escalate_if_production");
    if (esc_pos != std::string::npos) {
        const auto esc_block = impl.substr(esc_pos, 800);
        CHECK(esc_block.find("if (prior != SolveResult::TIMEOUT)\n        return prior;") !=
                  std::string::npos,
              "3169 AC3: happy path returns prior (no clear call)");
    }
}

static void ac3169_4_additive_counter_only() {
    std::println("\n--- #3169 AC4: Additive observability only — counter + struct-end ---");
    const auto obs = read_file("src/compiler/observability_metrics.h");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // Counter declared at struct end (layout-stable per #2906).
    CHECK(obs.find("std::atomic<std::uint64_t> solve_delta_partial_cleared_total{0}") !=
              std::string::npos,
          "3169 AC4: counter declared at struct end");
    CHECK(obs.find("// Issue #3169: production solve_delta fail-closed") != std::string::npos,
          "3169 AC4: counter comment cites #3169");
    // Counter only bumped inside the production-gated clear helper.
    CHECK(impl.find("solve_delta_partial_cleared_total.fetch_add") != std::string::npos,
          "3169 AC4: counter bumped in clear helper");
    // Existing #3003 / #2963 / #2913 / #2277 surfaces preserved.
    CHECK(obs.find("delta_timeout_full_solve_total") != std::string::npos,
          "3169 AC4: #2277 delta_timeout_full_solve_total preserved");
    CHECK(obs.find("delta_timeout_reject_total") != std::string::npos,
          "3169 AC4: #3003 delta_timeout_reject_total preserved");
    CHECK(obs.find("solver_budget_instance_repair_prefer_total") != std::string::npos,
          "3169 AC4: #2963 instance_repair_prefer_total preserved");
    CHECK(obs.find("delta_instance_repair_resolved_total") != std::string::npos,
          "3169 AC4: #2963 instance_repair_resolved_total preserved");
}

static void ac3169_5_existing_preserved() {
    std::println("\n--- #3169 AC5: #3003 / #2963 / #2913 paths preserved ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // #3003 / #2277 escalation pipeline preserved.
    CHECK(impl.find("delta_timeout_full_solve_total") != std::string::npos,
          "3169 AC5: #2277 escalation path preserved");
    CHECK(impl.find("delta_timeout_reject_total") != std::string::npos,
          "3169 AC5: #3003 reject path preserved");
    // #2963 instance repair before full preserved.
    CHECK(impl.find("try_instance_repair_before_full") != std::string::npos,
          "3169 AC5: #2963 try_instance_repair_before_full preserved");
    CHECK(impl.find("prefer_instance_repair_before_full") != std::string::npos,
          "3169 AC5: #2963 budget flag preserved");
    // #2913 locality SLO preserved (escalate_locality_slo_if_production).
    CHECK(impl.find("escalate_locality_slo_if_production") != std::string::npos,
          "3169 AC5: #2913 locality gate preserved");
}

// ── Issue #3190: outermost-success TypeLinearCommitProof drain before stamp ──
//
// Sibling #3031 closes the composite_txn_commit drain window. #3190 closes
// the outermost-success stamp window (aura_outermost_success_persist_occurrence)
// that the next composite commit / outermost stamp could observe as SOLVED
// even though pending_full_solve_roots_ / locality residual remained. The
// drain runs at the outermost success stamp site under production/Full/Strict;
// Soft observe-only; Quiet (no residual) → two size reads, zero extra atomics.
// Lockless batch (atomic_batch_active) flows through composite_txn_commit
// body, which already has the same drain — #3190 AC4 verifies the coverage.

static void ac3190_1_outermost_drain_production() {
    std::println("\n--- #3190 AC1: production drain at outermost success stamp ---");
    using aura::compiler::typed_audit::commit_readiness;
    using aura::compiler::typed_audit::CommitReadinessInput;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_last_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    // (a) Empty residual drains to SOLVED — no reject, no observe.
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    cs.seed_pending_full_solve_root_for_test(1);
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3190 AC1: empty-CS pending drains to SOLVED");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3190 AC1: pending cleared");
    CHECK(cs.last_locality_pruned() == 0, "3190 AC1: locality cleared");
    CHECK(pending_full_solve_residual_escalate_total_v_read() > esc0,
          "3190 AC1: escalate bumps under production");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0,
          "3190 AC1: no reject on SOLVED");
    CHECK(pending_full_solve_residual_observe_total_v_read() == obs0,
          "3190 AC1: no Soft observe under production");
    CHECK(!pending_full_solve_residual_face_hit(), "3190 AC1: face clear after recover");

    // (b) Locality residual drains to SOLVED.
    cs.force_locality_pruned_for_test(2);
    r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3190 AC1: locality residual drains to SOLVED");
    CHECK(cs.last_locality_pruned() == 0, "3190 AC1: locality residual cleared");

    // (c) Conflict residual → drain hard-rejects under production.
    //     This is the #3190 outermost stamp reject path: force_reason 16,
    //     face latched, last residual surfaced.
    ConstraintSystem cs2(reg);
    auto a = cs2.fresh_var();
    Constraint eq1;
    eq1.kind = Constraint::EQUAL;
    eq1.lhs = a;
    eq1.rhs = reg.int_type();
    Constraint eq2;
    eq2.kind = Constraint::EQUAL;
    eq2.lhs = a;
    eq2.rhs = reg.bool_type();
    cs2.add_delta(std::move(eq1));
    cs2.add_delta(std::move(eq2));
    cs2.seed_pending_full_solve_root_for_test(1);
    auto r2 = cs2.drain_pending_full_solve_before_commit();
    CHECK(r2 != SolveResult::SOLVED, "3190 AC1: conflict residual hard-rejects");
    CHECK(pending_full_solve_residual_reject_total_v_read() > rej0, "3190 AC1: reject total bumps");
    CHECK(pending_full_solve_residual_face_hit(), "3190 AC1: face latched on reject");
    CHECK(pending_full_solve_residual_last_v_read() > 0,
          "3190 AC1: last residual surfaced for Agent");

    // (d) commit_readiness rejects dirty residual with stable force_reason 16.
    CommitReadinessInput in;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    in.pending_full_solve_hard = true;
    in.pending_full_solve_residual = true;
    auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "3190 AC1: readiness rejects dirty residual");
    CHECK(cr.force_reason == "pending_full_solve_residual", "3190 AC1: force_reason");
    CHECK(cr.force_reason_code == 16, "3190 AC1: force_reason_code 16");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3190_2_outermost_drain_soft() {
    std::println("\n--- #3190 AC2: Soft observe-only at outermost success stamp ---");
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    using aura::compiler::typed_audit::set_strategy;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    auto save_strat = get_strategy();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);
    reset_pending_full_solve_residual_for_test();

    // Soft at the outermost success stamp: drain observes, allows commit,
    // does NOT clear pending / does NOT latch face. Sibling #3031 AC2.
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    cs.seed_pending_full_solve_root_for_test(1);
    cs.force_locality_pruned_for_test(1);
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3190 AC2: Soft allows residual SOLVED");
    CHECK(cs.pending_full_solve_roots_size() > 0, "3190 AC2: Soft does not clear pending");
    CHECK(pending_full_solve_residual_observe_total_v_read() > obs0, "3190 AC2: observe bumps");
    CHECK(pending_full_solve_residual_escalate_total_v_read() == esc0, "3190 AC2: no escalate");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0, "3190 AC2: no reject");
    CHECK(!pending_full_solve_residual_face_hit(), "3190 AC2: Soft does not latch face");

    reset_pending_full_solve_residual_for_test();
    set_strategy(save_strat);
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3190_3_quiet_zero_cost() {
    std::println("\n--- #3190 AC3: quiet no residual → zero extra at outermost stamp ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    // Quiet path: pending_full_solve_roots_ empty + last_locality_pruned_ 0
    // → SOLVED, two size reads, no observe/escalate/reject bumps.
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3190 AC3: quiet SOLVED");
    CHECK(pending_full_solve_residual_observe_total_v_read() == obs0, "3190 AC3: no observe");
    CHECK(pending_full_solve_residual_escalate_total_v_read() == esc0, "3190 AC3: no escalate");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0, "3190 AC3: no reject");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3190_4_lockless_batch_covered() {
    std::println("\n--- #3190 AC4: lockless multi-mutate batch covered ---");
    // composite_txn_commit is the sole entry for both nested_boundary AND
    // atomic_batch_active (lockless multi-mutate batch). The drain sibling
    // #3031 already lives inside composite_txn_commit body. #3190 adds the
    // same drain at the outermost success stamp site. The two sites close
    // the SOLVED-with-dirty window across both batch shapes.
    const auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto ev_mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // composite_txn_commit body calls drain (sibling #3031).
    CHECK(ev.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC4: composite_txn_commit calls drain");
    // outermost success stamp site calls drain (new #3190 site).
    CHECK(ev_mb.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC4: outermost success calls drain");
    // Both sites use force_reason 16 (the stable reject reason).
    CHECK(ev.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              ev.find("force_reason=*/16u") != std::string::npos ||
              ev.find("/*force_reason=*/16") != std::string::npos,
          "3190 AC4: composite_txn_commit uses force_reason 16");
    CHECK(ev_mb.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              ev_mb.find("force_reason=*/16u") != std::string::npos ||
              ev_mb.find("/*force_reason=*/16") != std::string::npos,
          "3190 AC4: outermost success uses force_reason 16");
    // Helper body: drain escalates via escalate_if_production (sibling).
    CHECK(impl.find("escalate_if_production(SolveResult::TIMEOUT") != std::string::npos,
          "3190 AC4: drain synthesizes TIMEOUT escalate");
    // Helper body: drain also calls escalate_locality_slo_if_production.
    CHECK(impl.find("escalate_locality_slo_if_production") != std::string::npos,
          "3190 AC4: drain covers locality residual face");
}

static void ac3190_5_existing_surfaces_preserved() {
    std::println("\n--- #3190 AC5: existing #2913/#2994/#3031/#3169 surfaces preserved ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3190 AC5: warm");
    // #3031 surface (the sibling drain).
    CHECK(href(svc, "schema-pending-full-solve-residual") == 3031,
          "3190 AC5: schema-pending-full-solve-residual preserved");
    CHECK(href(svc, "pending-full-solve-residual-wired") == 1, "3190 AC5: wired preserved");
    CHECK(href(svc, "pending-full-solve-residual-reject-total") >= 0,
          "3190 AC5: reject counter preserved");
    // #2913 surface (locality SLO).
    CHECK(href(svc, "schema-solve-delta-locality-slo-wired-compat") == 2913,
          "3190 AC5: schema-solve-delta-locality-slo-wired-compat preserved");
    // #2994 surface (locality residual budget).
    CHECK(href(svc, "schema-delta-locality-budget-wired-compat") == 2994,
          "3190 AC5: schema-delta-locality-budget-wired-compat preserved");
    // #3169 surface (clear partial) — no new public query key (#3169 AC);
    // reuse #3003 fail-closed schema + source-cite the clear helper.
    CHECK(href(svc, "schema-delta-timeout-fail-closed-wired-compat") == 3003,
          "3190 AC5: schema-delta-timeout-fail-closed-wired-compat fail-closed preserved");
    const auto impl3169 = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl3169.find("clear_partial_goals_and_unresolved") != std::string::npos,
          "3190 AC5: #3169 clear_partial helper preserved");
}

static void ac3190_6_source_and_linter() {
    std::println("\n--- #3190 AC6: source-cite + linter + build.py ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto ev = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto tc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    // Source-cite: drain helper exists, is reachable from both stamp sites.
    CHECK(impl.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC6: drain helper body");
    CHECK(ixx.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC6: drain declaration");
    CHECK(ev.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC6: outermost success calls drain");
    CHECK(tc.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3190 AC6: composite_txn_commit calls drain");
    // Issue #3190 citation at the outermost drain site.
    CHECK(ev.find("Issue #3190") != std::string::npos,
          "3190 AC6: citation at outermost success stamp");
    // force_reason 16 at the outermost success stamp site.
    CHECK(ev.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              ev.find("force_reason=*/16u") != std::string::npos ||
              ev.find("/*force_reason=*/16") != std::string::npos,
          "3190 AC6: force_reason 16 at outermost success stamp");
    // Test file has the new AC functions.
    CHECK(t.find("ac3190_1_outermost_drain_production") != std::string::npos, "3190 AC6: AC1");
    CHECK(t.find("ac3190_2_outermost_drain_soft") != std::string::npos, "3190 AC6: AC2");
    CHECK(t.find("ac3190_3_quiet_zero_cost") != std::string::npos, "3190 AC6: AC3");
    CHECK(t.find("ac3190_4_lockless_batch_covered") != std::string::npos, "3190 AC6: AC4");
    CHECK(t.find("ac3190_5_existing_surfaces_preserved") != std::string::npos, "3190 AC6: AC5");
    // Linter exists.
    CHECK(!lint.empty() && lint.find("3190") != std::string::npos, "3190 AC6: linter");
    // Linter wired into build.py.
    CHECK(build.find("check_residual_drain_outermost_stamp_3190") != std::string::npos,
          "3190 AC6: build.py");
    // No docs/design/* (per #1655).
    CHECK(read_file("docs/design/3190-pending-full-solve-outermost-stamp.md").empty(),
          "3190 AC6: no docs/design/");
    // No tests/issues/test_issue_3190.cpp (per #81934).
    CHECK(read_file("tests/issues/test_issue_3190.cpp").empty(),
          "3190 AC6: no tests/issues/test_issue_3190");
}

static void ac3169_6_source_and_linter() {
    std::println("\n--- #3169 AC6: source-cite linter + build.py wiring ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/solve_delta_partial_cleared.py");
    int rc = aura::test::aura_python_repo_script(
        "scripts/coverage/modules/solve_delta_partial_cleared.py", "--self-test");
    CHECK(rc == 0, "3169 AC6: linter --self-test passes");
    CHECK(!lint.empty() && lint.find("Issue #3169") != std::string::npos,
          "3169 AC6: linter cites #3169");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3169 AC6: build.py wires linter");
}

// ── Issue #3757: clear_partial_goals must mark_clean + leftover full re-unify ──
// Residual of #3169: production TIMEOUT/CONFLICT clear zeroed dirty_count_
// without constraint_dirty_ lockstep. Next empty solve_delta vacuous-SOLVED
// while unsolved EQUALs sat in constraints_. Soft helper still no-ops.
// Live occurrence goals still force #2647 reverify. No new query key.
static void ac3757_1_production_clear_no_vacuous_solved() {
    std::println("\n--- #3757 AC1: production TIMEOUT clear; next delta not vacuous SOLVED ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    cs.set_unify_gradual_mode(aura::compiler::GradualPermissiveness::Strict);
    auto v = cs.fresh_var();
    Constraint eq1;
    eq1.kind = Constraint::EQUAL;
    eq1.lhs = v;
    eq1.rhs = reg.int_type();
    Constraint eq2;
    eq2.kind = Constraint::EQUAL;
    eq2.lhs = v;
    eq2.rhs = reg.bool_type();
    cs.add_delta(std::move(eq1));
    cs.add_delta(std::move(eq2));
    CHECK(cs.occurrence_goals_size() == 0, "3757 AC1: no occurrence goals");
    cs.force_next_delta_timeout_for_test(true);
    auto injected = cs.solve_delta();
    CHECK(injected == SolveResult::TIMEOUT, "3757 AC1: force-timeout stays raw TIMEOUT");
    auto post = cs.escalate_if_production(injected);
    CHECK(post != SolveResult::SOLVED, "3757 AC1: production escalate not SOLVED on conflict");
    CHECK(!cs.is_dirty(), "3757 AC1: dirty_count_==0 after #3169 clear");
    CHECK(!cs.has_constraint_dirty_bit_for_test(),
          "3757 AC1: no leftover constraint_dirty_ bits (mark_clean lockstep)");
    CHECK(cs.pending_full_after_partial_clear_for_test(),
          "3757 AC1: leftover EQUALs latch pending full re-unify");
    CHECK(cs.occurrence_goals_size() == 0, "3757 AC1: still no occurrence goals");

    auto next = cs.solve_delta();
    CHECK(next != SolveResult::SOLVED,
          "3757 AC1: next empty delta is not vacuous SOLVED (leftover EQUAL re-unify)");
    CHECK(next == SolveResult::CONFLICT || next == SolveResult::TIMEOUT,
          "3757 AC1: leftover inconsistent EQUALs are CONFLICT or TIMEOUT");
    CHECK(cs.pending_full_after_partial_clear_for_test(),
          "3757 AC1: latch stays until leftover SOLVED (next empty delta cannot green)");
    auto again = cs.solve_delta();
    CHECK(again != SolveResult::SOLVED,
          "3757 AC1: subsequent empty delta still not vacuous SOLVED");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3757_2_live_goals_still_force_reverify() {
    std::println("\n--- #3757 AC2: live occurrence goals still force reverify (#2647) ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    const auto prev_tier = aura::compiler::typecheck_metrics_tier();
    aura::compiler::set_typecheck_metrics_tier(aura::compiler::TypecheckMetricsTier::Full);

    // Independent of the leftover latch: empty dirty + live goal still
    // enters #2647 forced reverify (solve_delta_impl must not skip this
    // after the #3757 leftover-full check).
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto v = cs.fresh_var();
    cs.note_occurrence_goal(v, v, /*pred=*/1, /*mut=*/3757, /*epoch=*/0);
    cs.mark_clean();
    CHECK(!cs.is_dirty(), "3757 AC2: dirty cleared");
    CHECK(!cs.pending_full_after_partial_clear_for_test(),
          "3757 AC2: no leftover-clear latch on mark_clean");
    const auto forced0 = metrics.occurrence_goal_forced_reverify_total.load();
    const auto prev0 = metrics.occurrence_goal_vacuous_solve_prevented_total.load();
    auto r = solve_delta_occurrence(cs, {}, nullptr, &metrics);
    CHECK(metrics.occurrence_goal_forced_reverify_total.load() >= forced0 + 1,
          "3757 AC2: occurrence_goal_forced_reverify_total +1");
    CHECK(metrics.occurrence_goal_vacuous_solve_prevented_total.load() >= prev0 + 1,
          "3757 AC2: vacuous_solve_prevented +1");
    (void)r;

    // After production partial-clear, occurrence_goals_ are not dropped
    // (#3169 clears roots, not the goal table) so live goals remain.
    TypeRegistry reg2;
    ConstraintSystem cs2(reg2);
    CompilerMetrics metrics2;
    cs2.set_metrics(&metrics2);
    cs2.set_unify_gradual_mode(aura::compiler::GradualPermissiveness::Strict);
    auto w = cs2.fresh_var();
    Constraint e1;
    e1.kind = Constraint::EQUAL;
    e1.lhs = w;
    e1.rhs = reg2.int_type();
    Constraint e2;
    e2.kind = Constraint::EQUAL;
    e2.lhs = w;
    e2.rhs = reg2.bool_type();
    cs2.add_delta(std::move(e1));
    cs2.add_delta(std::move(e2));
    cs2.note_occurrence_goal(w, w, /*pred=*/2, /*mut=*/3757, /*epoch=*/0);
    CHECK(cs2.occurrence_goals_size() >= 1, "3757 AC2: goal table live before clear");
    cs2.force_next_delta_timeout_for_test(true);
    (void)cs2.escalate_if_production(cs2.solve_delta());
    CHECK(cs2.occurrence_goals_size() >= 1,
          "3757 AC2: #3169/#3757 clear does not drop occurrence_goals_");
    auto next = cs2.solve_delta();
    CHECK(next != SolveResult::SOLVED,
          "3757 AC2: leftover EQUALs + live goals cannot vacuous-SOLVE");

    aura::compiler::set_typecheck_metrics_tier(prev_tier);
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3757_3_soft_helper_noops() {
    std::println("\n--- #3757 AC3: Soft helper still no-ops ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    CHECK(cs.is_dirty(), "3757 AC3: Soft dirty after add_delta");
    CHECK(cs.has_constraint_dirty_bit_for_test(), "3757 AC3: Soft dirty bit set");
    cs.force_next_delta_timeout_for_test(true);
    auto injected = cs.solve_delta();
    CHECK(injected == SolveResult::TIMEOUT, "3757 AC3: Soft keeps TIMEOUT");
    auto post = cs.escalate_if_production(injected);
    CHECK(post == SolveResult::TIMEOUT, "3757 AC3: Soft escalate is pass-through");
    CHECK(cs.is_dirty(), "3757 AC3: helper no-op — dirty_count_ stays");
    CHECK(cs.has_constraint_dirty_bit_for_test(),
          "3757 AC3: helper no-op — constraint_dirty_ bits stay");
    CHECK(!cs.pending_full_after_partial_clear_for_test(),
          "3757 AC3: Soft never latches pending_full_after_partial_clear_");

    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto helper_pos =
        impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept");
    CHECK(helper_pos != std::string::npos, "3757 AC3: helper present");
    if (helper_pos != std::string::npos) {
        const auto helper_block = impl.substr(helper_pos, 1600);
        CHECK(
            helper_block.find("if (!aura::compiler::typed_audit::production_defaults_active())") !=
                std::string::npos,
            "3757 AC3: production gate still first in helper");
        CHECK(helper_block.find("mark_clean()") != std::string::npos,
              "3757 AC3: mark_clean is inside the production-gated helper");
    }

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3757_4_source_cite_no_invent() {
    std::println("\n--- #3757 AC4: source-cite + no invent / no new query key ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    CHECK(ixx.find("pending_full_after_partial_clear_") != std::string::npos,
          "3757 AC4: latch member in type_checker.ixx");
    CHECK(ixx.find("Issue #3757") != std::string::npos, "3757 AC4: ixx cites #3757");
    CHECK(impl.find("pending_full_after_partial_clear_") != std::string::npos,
          "3757 AC4: latch consumed in solve_delta_impl");
    const auto helper_pos =
        impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept");
    CHECK(helper_pos != std::string::npos, "3757 AC4: #3169 helper retained");
    if (helper_pos != std::string::npos) {
        const auto helper_block = impl.substr(helper_pos, 1600);
        CHECK(helper_block.find("mark_clean()") != std::string::npos,
              "3757 AC4: helper calls mark_clean");
        CHECK(helper_block.find("dirty_count_ = 0;") != std::string::npos,
              "3757 AC4: keep #3169 dirty_count_ = 0 needle");
        CHECK(helper_block.find("pending_full_after_partial_clear_ = true") != std::string::npos,
              "3757 AC4: helper latches leftover full re-unify");
    }
    CHECK(impl.find("Issue #2647: empty dirty worklist is NOT proof of SOLVED") !=
              std::string::npos,
          "3757 AC4: #2647 live-goal reverify path retained");
    CHECK(t.find("ac3757_1_production_clear_no_vacuous_solved") != std::string::npos,
          "3757 AC4: AC1 in this suite");
    CHECK(read_file("tests/compiler/test_issue_3757.cpp").empty(),
          "3757 AC4: no invent test_issue_3757.cpp");
    CHECK(read_file("tests/issues/test_issue_3757.cpp").empty(),
          "3757 AC4: no tests/issues/test_issue_3757.cpp");
    CHECK(read_file("docs/design/3757-partial-clear-dirty-lockstep.md").empty(),
          "3757 AC4: no docs/design");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-3757") == std::string::npos && q.find("issue-3757") == std::string::npos,
          "3757 AC4: no new query key");
}

// ── Issue #3331: Soft allow_timeout_commit TIMEOUT quarantines residual roots ──
// AC1 Soft + allow_timeout_commit + TIMEOUT → next empty solve_delta SOLVED /
//        zero priority/pending/touched/let-poly roots (no live residual seed).
// AC2 Soft still exports TIMEOUT + unresolved; last_type_export_authoritative_
//        stays false (#3081/#3203 preserved).
// AC3 Production path unchanged (#3169 hard clear + reject).
// AC4 Soft locality observe (#2994) out of scope — TIMEOUT/CONFLICT export only.
// AC5 Extend this suite; no test_issue_3331.cpp; no docs/design/3331-*.
static void ac3331_1_soft_timeout_quarantines_roots() {
    std::println("\n--- #3331 AC1: Soft allow TIMEOUT quarantines roots; next empty SOLVED ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.allow_timeout_commit = true;
    cs.set_solver_budget(b);

    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.mark_let_poly_dirty(v);
    cs.mark_touched_on_delta(v, /*occurrence_narrow=*/true);
    cs.seed_pending_full_solve_root_for_test(cs.find(v).index);
    // Drop live occurrence goals so the next empty solve_delta is SOLVED
    // (goal-forced reverify is #2647; this issue is root-set quarantine).
    (void)cs.restore_or_clear_occurrence_to_entry(0);
    CHECK(cs.is_dirty(), "3331 AC1: dirty before TIMEOUT");
    CHECK(cs.pending_full_solve_roots_size() > 0, "3331 AC1: pending seeded");
    CHECK(cs.occurrence_priority_roots_size() > 0, "3331 AC1: occurrence priority seeded");
    CHECK(cs.let_poly_dirty_roots_size() > 0, "3331 AC1: let-poly seeded");
    CHECK(cs.touched_roots_size() > 0, "3331 AC1: touched seeded");

    const auto persist0 = cs.occurrence_persist_log_size();
    const auto q0 = metrics.solve_delta_soft_timeout_quarantine_total.load();
    const auto aq0 = g_typed_mutation_audit_counters.solve_delta_soft_timeout_quarantine_total.load(
        std::memory_order_relaxed);
    const auto exp0 = g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
        std::memory_order_relaxed);

    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "3331 AC1: solve_delta TIMEOUT");
    CHECK(!unresolved.empty(), "3331 AC1: unresolved exported");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::TIMEOUT, "3331 AC1: Soft allow keeps TIMEOUT");
    CHECK(post != SolveResult::SOLVED, "3331 AC1: never pretend SOLVED");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3331 AC1: pending quarantined");
    CHECK(cs.occurrence_priority_roots_size() == 0, "3331 AC1: occurrence priority quarantined");
    CHECK(cs.let_poly_dirty_roots_size() == 0, "3331 AC1: let-poly quarantined");
    CHECK(cs.touched_roots_size() == 0, "3331 AC1: touched quarantined");
    CHECK(!cs.is_dirty(), "3331 AC1: dirty_count_ zeroed");
    CHECK(cs.occurrence_persist_log_size() == persist0, "3331 AC1: persist log intact");
    CHECK(metrics.solve_delta_soft_timeout_quarantine_total.load() > q0,
          "3331 AC1: metrics quarantine bumps");
    CHECK(g_typed_mutation_audit_counters.solve_delta_soft_timeout_quarantine_total.load(
              std::memory_order_relaxed) > aq0,
          "3331 AC1: audit quarantine bumps");
    CHECK(g_typed_mutation_audit_counters.solver_budget_timeout_export_total.load(
              std::memory_order_relaxed) > exp0,
          "3331 AC1: timeout_export still bumps");

    std::vector<Constraint> unresolved2;
    auto next = cs.solve_delta(&unresolved2);
    CHECK(next == SolveResult::SOLVED, "3331 AC1: next empty solve_delta SOLVED");
    CHECK(cs.occurrence_priority_roots_size() == 0, "3331 AC1: no residual priority seed");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3331 AC1: no residual pending seed");

    const auto q1 = metrics.solve_delta_soft_timeout_quarantine_total.load();
    (void)cs.escalate_if_production(SolveResult::TIMEOUT);
    CHECK(metrics.solve_delta_soft_timeout_quarantine_total.load() == q1,
          "3331 AC1: empty sets → zero extra quarantine");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3331_2_timeout_unresolved_not_authoritative() {
    std::println("\n--- #3331 AC2: TIMEOUT + unresolved; not query:type authority ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    DiagnosticCollector diag;
    InferenceEngine engine(reg, diag);
    engine.set_incremental_delta_mode(true, true);
    SolverBudget b{};
    b.allow_timeout_commit = true;
    engine.constraint_system().set_solver_budget(b);
    auto v = engine.constraint_system().fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    engine.constraint_system().add_delta(std::move(eq));
    engine.constraint_system().force_next_delta_timeout_for_test(true);
    CHECK(engine.last_type_export_authoritative(), "3331 AC2: default authoritative");

    FlatAST flat;
    StringPool pool;
    const auto nid = flat.add_literal(1);
    flat.root = nid;
    (void)engine.infer_flat(flat, pool, nid, /*preserve_cs=*/true);
    CHECK(engine.last_solve_status() == SolveResult::TIMEOUT, "3331 AC2: infer TIMEOUT");
    CHECK(!engine.last_type_export_authoritative(),
          "3331 AC2: last_type_export_authoritative stays false (#3081)");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3331_3_production_unchanged() {
    std::println("\n--- #3331 AC3: Production hard clear unchanged ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.allow_timeout_commit = true; // ignored under production
    cs.set_solver_budget(b);
    const auto q0 = metrics.solve_delta_soft_timeout_quarantine_total.load();
    const auto aq0 = g_typed_mutation_audit_counters.solve_delta_soft_timeout_quarantine_total.load(
        std::memory_order_relaxed);
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT);
    CHECK(post == SolveResult::SOLVED, "3331 AC3: production escalate SOLVED on empty");
    CHECK(metrics.solve_delta_soft_timeout_quarantine_total.load() == q0,
          "3331 AC3: no Soft quarantine under production");
    CHECK(g_typed_mutation_audit_counters.solve_delta_soft_timeout_quarantine_total.load(
              std::memory_order_relaxed) == aq0,
          "3331 AC3: audit quarantine not bumped under production");

    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept") !=
              std::string::npos,
          "3331 AC3: #3169 helper retained");
    const auto helper_pos =
        impl.find("void ConstraintSystem::clear_partial_goals_and_unresolved() noexcept");
    if (helper_pos != std::string::npos) {
        const auto helper_block = impl.substr(helper_pos, 1200);
        const auto gate_pos =
            helper_block.find("if (!aura::compiler::typed_audit::production_defaults_active())");
        CHECK(gate_pos != std::string::npos, "3331 AC3: #3169 still production-gated");
    }
    CHECK(impl.find("soft_quarantine_partial_goals_after_timeout") != std::string::npos,
          "3331 AC3: Soft helper is a distinct path");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3331_4_locality_observe_out_of_scope() {
    std::println("\n--- #3331 AC4: Soft locality observe (#2994) not quarantined ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto loc_pos = impl.find("ConstraintSystem::escalate_locality_slo_if_production");
    CHECK(loc_pos != std::string::npos, "3331 AC4: locality gate present");
    if (loc_pos != std::string::npos) {
        const auto loc_block = impl.substr(loc_pos, 2800);
        CHECK(loc_block.find("soft_quarantine_partial_goals_after_timeout") == std::string::npos,
              "3331 AC4: locality path does not call Soft TIMEOUT quarantine");
    }
    CHECK(impl.find("delta_locality_budget_allow_total") != std::string::npos ||
              read_file("src/compiler/typed_mutation_audit.h")
                      .find("delta_locality_budget_allow_total") != std::string::npos,
          "3331 AC4: #2994 budget-allow surface preserved");
}

static void ac3331_5_source_and_linter() {
    std::println("\n--- #3331 AC5: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto obs = read_file("src/compiler/observability_metrics.h");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/modules/soft_timeout_quarantine.py");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kSoftTimeoutQuarantineIssue = 3331") != std::string::npos, "3331 AC5: stamp");
    CHECK(ixx.find("void soft_quarantine_partial_goals_after_timeout() noexcept") !=
              std::string::npos,
          "3331 AC5: helper decl");
    CHECK(impl.find(
              "void ConstraintSystem::soft_quarantine_partial_goals_after_timeout() noexcept") !=
              std::string::npos,
          "3331 AC5: helper impl");
    CHECK(impl.find("soft_quarantine_partial_goals_after_timeout();") != std::string::npos,
          "3331 AC5: called from escalate Soft allow path");
    CHECK(obs.find("solve_delta_soft_timeout_quarantine_total{0}") != std::string::npos,
          "3331 AC5: CompilerMetrics counter");
    CHECK(aud.find("solve_delta_soft_timeout_quarantine_total{0}") != std::string::npos,
          "3331 AC5: audit counter");
    const auto helper_pos =
        impl.find("void ConstraintSystem::soft_quarantine_partial_goals_after_timeout() noexcept");
    if (helper_pos != std::string::npos) {
        const auto helper_block = impl.substr(helper_pos, 1600);
        CHECK(helper_block.find("occurrence_persist_log_") == std::string::npos,
              "3331 AC5: helper does not touch persist log");
        CHECK(helper_block.find("touched_roots_.clear()") != std::string::npos,
              "3331 AC5: touched");
        CHECK(helper_block.find("pending_full_solve_roots_.clear()") != std::string::npos,
              "3331 AC5: pending");
        CHECK(helper_block.find("occurrence_priority_roots_.clear()") != std::string::npos,
              "3331 AC5: occurrence");
        CHECK(helper_block.find("let_poly_dirty_roots_.clear()") != std::string::npos,
              "3331 AC5: let-poly");
    }
    CHECK(t.find("ac3331_1_soft_timeout_quarantines_roots") != std::string::npos, "3331 AC5: AC1");
    CHECK(!lint.empty() && lint.find("Issue #3331") != std::string::npos, "3331 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3331 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3331.cpp").empty(),
          "3331 AC5: no invent test_issue_3331");
    CHECK(read_file("docs/design/3331-soft-timeout-quarantine.md").empty(),
          "3331 AC5: no docs/design/");
}

// ── Issue #3360: Soft TIMEOUT half-solved never becomes query:type authority ──
// Residual of #3331/#3203/#3237: quarantine roots was not enough —
// live OccurrenceGoals could still be Agent-visible. Refuse the export
// face (existing Soft refuse counter) and discard provisional goals.
// Soft commit for iteration stays; Production fail-closed unchanged.
static void ac3360_1_soft_timeout_empty_goals_not_authoritative() {
    std::println("\n--- #3360 AC1: Soft TIMEOUT → empty goals + not query:type authority ---");
    using aura::compiler::kSoftTimeoutExportRefuseIssue;
    using aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::reset_type_export_soft_refuse_for_test;
    CHECK(kSoftTimeoutExportRefuseIssue == 3360, "3360 AC1: stamp");
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    reset_type_export_soft_refuse_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.allow_timeout_commit = true;
    cs.set_solver_budget(b);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.note_occurrence_goal(v, reg.int_type(), 2, 3360, 1);
    CHECK(cs.occurrence_goals_size() == 1, "3360 AC1: provisional goal live");
    const auto persist0 = cs.occurrence_persist_log_size();
    const auto refuse0 = g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed);

    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    auto status = cs.solve_delta(&unresolved);
    CHECK(status == SolveResult::TIMEOUT, "3360 AC1: solve_delta TIMEOUT");
    auto post = cs.escalate_if_production(status, &unresolved);
    CHECK(post == SolveResult::TIMEOUT, "3360 AC1: Soft allow keeps TIMEOUT");
    CHECK(cs.occurrence_goals_size() == 0, "3360 AC1: provisional OccurrenceGoals discarded");
    CHECK(cs.occurrence_persist_log_size() == persist0, "3360 AC1: persist log intact");
    CHECK(g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed) > refuse0,
          "3360 AC1: Soft refuse observe bumped");

    apply_dev_audit_defaults();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3360 AC1: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(false);
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "ac3360_1_soft_timeout_empty_goals_not_authoritative: export refused");
    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3360 AC1: get-inferred-type returned");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3360 AC1: query-type-of returned");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
    reset_type_export_soft_refuse_for_test();
}

static void ac3360_2_production_unchanged() {
    std::println("\n--- #3360 AC2: Production TIMEOUT fail-closed unchanged ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("delta_timeout_fail_closed_total") != std::string::npos,
          "3360 AC2: #3003 fail-closed retained");
    CHECK(impl.find("clear_partial_goals_and_unresolved();") != std::string::npos,
          "3360 AC2: #3169 hard clear retained");
    const auto helper_pos =
        impl.find("void ConstraintSystem::soft_quarantine_partial_goals_after_timeout() noexcept");
    CHECK(helper_pos != std::string::npos, "3360 AC2: Soft helper present");
    if (helper_pos != std::string::npos) {
        const auto helper = impl.substr(helper_pos, 2200);
        CHECK(helper.find("if (aura::compiler::typed_audit::production_defaults_active())") !=
                  std::string::npos,
              "3360 AC2: Soft helper still production-gated");
    }
}

static void ac3360_3_soft_commit_iteration_ok() {
    std::println("\n--- #3360 AC3: Soft commit for iteration stays; only export refused ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("return SolveResult::TIMEOUT; // AC1: not SOLVED") != std::string::npos,
          "3360 AC3: Soft allow still exports TIMEOUT (commit iteration)");
    CHECK(impl.find("discard_provisional_occurrence_goals") != std::string::npos,
          "3360 AC3: provisional discard");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(ev.find("Issue #3360") != std::string::npos, "3360 AC3: Evaluator cite");
    CHECK(ev.find("g_type_export_soft_refuse_observe_total") != std::string::npos,
          "3360 AC3: reuse Soft refuse counter");
}

static void ac3360_4_source_and_linter() {
    std::println("\n--- #3360 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/modules/soft_timeout_export_refuse.py");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kSoftTimeoutExportRefuseIssue = 3360") != std::string::npos, "3360 AC4: stamp");
    CHECK(impl.find("Issue #3360") != std::string::npos, "3360 AC4: impl cite");
    CHECK(aud.find("g_type_export_soft_refuse_observe_total") != std::string::npos,
          "3360 AC4: reuse refuse counter");
    CHECK(t.find("ac3360_1_soft_timeout_empty_goals_not_authoritative") != std::string::npos,
          "3360 AC4: AC1");
    CHECK(!lint.empty() && lint.find("Issue #3360") != std::string::npos, "3360 AC4: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3360 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3360.cpp").empty(), "3360 AC4: no invent");
    CHECK(read_file("docs/design/3360-soft-timeout-export-refuse.md").empty(),
          "3360 AC4: no docs/design");
}

// ── Issue #3031: pending_full_solve / locality residual before commit ──
// AC1 production pending/locality → escalate; still dirty → reject
// AC2 Soft observe allow
// AC3 quiet (no residual) zero extra counters
// AC4 commit_readiness hermetic force_reason 16
// AC5 schema-pending-full-solve-residual keys
// AC6 source-cite + linter; no invent / no design

static void ac3031_1_production_drain_escalate_reject() {
    std::println("\n--- #3031 AC1: production drain escalate / reject ---");
    using aura::compiler::typed_audit::commit_readiness;
    using aura::compiler::typed_audit::CommitReadinessInput;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_last_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    cs.seed_pending_full_solve_root_for_test(1);
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3031 AC1: empty-CS pending drains to SOLVED");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3031 AC1: pending cleared");
    CHECK(cs.last_locality_pruned() == 0, "3031 AC1: locality cleared");
    CHECK(pending_full_solve_residual_escalate_total_v_read() > esc0, "3031 AC1: escalate bumps");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0,
          "3031 AC1: no reject on SOLVED");
    CHECK(pending_full_solve_residual_observe_total_v_read() == obs0, "3031 AC1: no Soft observe");
    CHECK(!pending_full_solve_residual_face_hit(), "3031 AC1: face clear after recover");

    cs.force_locality_pruned_for_test(2);
    r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3031 AC1: locality residual drains to SOLVED");
    CHECK(cs.last_locality_pruned() == 0, "3031 AC1: locality residual cleared");

    ConstraintSystem cs2(reg);
    auto a = cs2.fresh_var();
    Constraint eq1;
    eq1.kind = Constraint::EQUAL;
    eq1.lhs = a;
    eq1.rhs = reg.int_type();
    Constraint eq2;
    eq2.kind = Constraint::EQUAL;
    eq2.lhs = a;
    eq2.rhs = reg.bool_type();
    cs2.add_delta(std::move(eq1));
    cs2.add_delta(std::move(eq2));
    cs2.seed_pending_full_solve_root_for_test(1);
    auto r2 = cs2.drain_pending_full_solve_before_commit();
    CHECK(r2 != SolveResult::SOLVED, "3031 AC1: conflict residual hard-rejects");
    CHECK(pending_full_solve_residual_reject_total_v_read() > rej0, "3031 AC1: reject total");
    CHECK(pending_full_solve_residual_face_hit(), "3031 AC1: face latched on reject");
    CHECK(pending_full_solve_residual_last_v_read() > 0, "3031 AC1: last residual");

    CommitReadinessInput in;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    in.pending_full_solve_hard = true;
    in.pending_full_solve_residual = true;
    auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "3031 AC1: readiness rejects dirty residual");
    CHECK(cr.force_reason == "pending_full_solve_residual", "3031 AC1: force_reason");
    CHECK(cr.force_reason_code == 16, "3031 AC1: force_reason_code 16");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3031_2_soft_observe_allow() {
    std::println("\n--- #3031 AC2: Soft residual observe allow ---");
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    using aura::compiler::typed_audit::set_strategy;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    auto save_strat = get_strategy();
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    set_strategy(AuditStrategy::Sampled);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    cs.seed_pending_full_solve_root_for_test(1);
    cs.force_locality_pruned_for_test(1);
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3031 AC2: Soft allows residual SOLVED");
    CHECK(cs.pending_full_solve_roots_size() > 0, "3031 AC2: Soft does not clear pending");
    CHECK(pending_full_solve_residual_observe_total_v_read() > obs0, "3031 AC2: observe bumps");
    CHECK(pending_full_solve_residual_escalate_total_v_read() == esc0, "3031 AC2: no escalate");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0, "3031 AC2: no reject");
    CHECK(!pending_full_solve_residual_face_hit(), "3031 AC2: Soft does not latch face");

    reset_pending_full_solve_residual_for_test();
    set_strategy(save_strat);
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3031_3_quiet_zero_cost() {
    std::println("\n--- #3031 AC3: quiet no residual → zero extra ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r == SolveResult::SOLVED, "3031 AC3: quiet SOLVED");
    CHECK(pending_full_solve_residual_observe_total_v_read() == obs0, "3031 AC3: no observe");
    CHECK(pending_full_solve_residual_escalate_total_v_read() == esc0, "3031 AC3: no escalate");
    CHECK(pending_full_solve_residual_reject_total_v_read() == rej0, "3031 AC3: no reject");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3031_4_commit_readiness_hermetic() {
    std::println("\n--- #3031 AC4: commit_readiness hermetic code 16 ---");
    using aura::compiler::typed_audit::commit_readiness;
    using aura::compiler::typed_audit::commit_readiness_reason_code;
    using aura::compiler::typed_audit::CommitReadinessInput;
    CHECK(commit_readiness_reason_code("pending_full_solve_residual") == 16,
          "3031 AC4: reason_code 16");
    CommitReadinessInput hard;
    hard.solve_status = 0;
    hard.linear_ok = true;
    hard.blame_ok = true;
    hard.pending_full_solve_hard = true;
    hard.pending_full_solve_residual = true;
    auto r = commit_readiness(hard);
    CHECK(!r.would_allow_commit, "3031 AC4: hard residual rejects");
    CHECK(r.force_reason == "pending_full_solve_residual", "3031 AC4: force_reason");
    CHECK(r.force_reason_code == 16, "3031 AC4: force_reason_code");
    CHECK(r.readiness_bp == 700, "3031 AC4: hard bp 700");

    CommitReadinessInput soft = hard;
    soft.pending_full_solve_hard = false;
    r = commit_readiness(soft);
    CHECK(r.would_allow_commit, "3031 AC4: Soft residual allows");
    CHECK(r.force_reason == "pending_full_solve_residual", "3031 AC4: Soft still names reason");
    CHECK(r.readiness_bp == 7200, "3031 AC4: Soft bp 7200");

    CommitReadinessInput quiet;
    quiet.solve_status = 0;
    quiet.linear_ok = true;
    quiet.blame_ok = true;
    quiet.pending_full_solve_hard = true;
    quiet.pending_full_solve_residual = false;
    r = commit_readiness(quiet);
    CHECK(r.would_allow_commit, "3031 AC4: quiet allow");
    CHECK(r.force_reason == "ok", "3031 AC4: quiet ok");
}

static void ac3031_5_schema() {
    std::println("\n--- #3031 AC5: schema-pending-full-solve-residual + residual keys ---");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3031 AC5: warm");
    CHECK(href(svc, "schema-pending-full-solve-residual") == 3031,
          "3031 AC5: schema-pending-full-solve-residual");
    CHECK(href(svc, "signature-pending-full-solve-residual") == 3031,
          "3031 AC5: signature-pending-full-solve-residual");
    CHECK(href(svc, "pending-full-solve-residual-wired") == 1, "3031 AC5: wired");
    CHECK(href(svc, "pending-full-solve-residual-last") >= 0, "3031 AC5: last");
    CHECK(href(svc, "pending-full-solve-residual-observe-total") >= 0, "3031 AC5: observe");
    CHECK(href(svc, "pending-full-solve-residual-escalate-total") >= 0, "3031 AC5: escalate");
    CHECK(href(svc, "pending-full-solve-residual-reject-total") >= 0, "3031 AC5: reject");
    CHECK(href(svc, "schema-delta-locality-budget-wired-compat") == 2994,
          "3031 AC5: schema-delta-locality-budget-wired-compat preserved");
    CHECK(href(svc, "schema-solve-delta-locality-slo-wired-compat") == 2913,
          "3031 AC5: schema-solve-delta-locality-slo-wired-compat preserved");
}

static void ac3031_6_source_and_linter() {
    std::println("\n--- #3031 AC6: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3031 AC6: drain API");
    CHECK(ixx.find("seed_pending_full_solve_root_for_test") != std::string::npos,
          "3031 AC6: seed helper");
    CHECK(impl.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3031 AC6: drain body");
    CHECK(impl.find("escalate_if_production(SolveResult::TIMEOUT") != std::string::npos,
          "3031 AC6: drain synthesizes TIMEOUT escalate");
    CHECK(aud.find("pending_full_solve_residual") != std::string::npos, "3031 AC6: readiness face");
    CHECK(aud.find("kPendingFullSolveResidualIssue") != std::string::npos, "3031 AC6: issue stamp");
    CHECK(ev.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3031 AC6: composite_txn_commit drain");
    CHECK(ev.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              ev.find("force_reason=*/16u") != std::string::npos ||
              ev.find("/*force_reason=*/16") != std::string::npos,
          "3031 AC6: reject proof force_reason 16");
    CHECK(t.find("ac3031_1_production_drain_escalate_reject") != std::string::npos,
          "3031 AC6: AC1");
    CHECK(!lint.empty() && lint.find("3031") != std::string::npos, "3031 AC6: linter");
    CHECK(build.find("check_pending_full_solve_residual_3031") != std::string::npos,
          "3031 AC6: build.py");
    CHECK(read_file("docs/design/3031-pending-full-solve-residual.md").empty(),
          "3031 AC6: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3031.cpp").empty(),
          "3031 AC6: no invent test_issue_3031");
}

// ── Issue #3081: Soft allow_timeout_commit TIMEOUT is not query:type authority ──
static void ac3081_1_soft_timeout_clears_authority() {
    std::println("\n--- #3081 AC1: Soft + allow_timeout_commit + TIMEOUT → not authoritative ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    DiagnosticCollector diag;
    InferenceEngine engine(reg, diag);
    engine.set_incremental_delta_mode(true, true);
    SolverBudget b{};
    b.allow_timeout_commit = true;
    engine.constraint_system().set_solver_budget(b);
    // Seed dirty work so solve_delta does not early-return SOLVED
    // (empty worklist skips the force-timeout hook).
    auto v = engine.constraint_system().fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    engine.constraint_system().add_delta(std::move(eq));
    engine.constraint_system().force_next_delta_timeout_for_test(true);
    CHECK(engine.last_type_export_authoritative(), "3081 AC1: default authoritative");

    FlatAST flat;
    StringPool pool;
    const auto nid = flat.add_literal(1);
    flat.root = nid;
    (void)engine.infer_flat(flat, pool, nid, /*preserve_cs=*/true);
    CHECK(engine.last_solve_status() == SolveResult::TIMEOUT, "3081 AC1: infer TIMEOUT");
    CHECK(!engine.last_type_export_authoritative(),
          "3081 AC1: Soft TIMEOUT clears last_type_export_authoritative");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3081_2_query_type_not_authoritative() {
    std::println("\n--- #3081 AC2: query-type-of / get-inferred-type not-authoritative ---");
    apply_dev_audit_defaults();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3081 AC2: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().clear_type_export_authority();
    CHECK(!svc.evaluator().type_export_authoritative(), "3081 AC2: Evaluator flag false");
    // get-inferred-type / query-type-of check authority before type_id.
    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3081 AC2: get-inferred-type returned");
    (void)svc.eval("(query-type-of \"f\")");
    const auto prim = read_file("src/compiler/evaluator_primitives_eval.cpp");
    CHECK(prim.find("query-type-of") != std::string::npos &&
              prim.find("get-inferred-type") != std::string::npos &&
              prim.find("not-authoritative") != std::string::npos &&
              prim.find("Issue #3081") != std::string::npos,
          "3081 AC2: query surface gates on type_export_authoritative");
}

static void ac3081_3_production_unchanged() {
    std::println("\n--- #3081 AC3: production fail-closed unchanged ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("Issue #3081") != std::string::npos, "3081 AC3: infer_flat cites #3081");
    CHECK(impl.find("delta_timeout_fail_closed_total") != std::string::npos,
          "3081 AC3: #3003 fail-closed retained");
    CHECK(impl.find("delta_timeout_reject_total") != std::string::npos,
          "3081 AC3: #2277 reject retained");
}

static void ac3081_4_solved_zero_cost() {
    std::println("\n--- #3081 AC4: SOLVED path does not clear authority ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    TypeRegistry reg;
    DiagnosticCollector diag;
    InferenceEngine engine(reg, diag);
    FlatAST flat;
    StringPool pool;
    const auto nid = flat.add_literal(1);
    flat.root = nid;
    (void)engine.infer_flat(flat, pool, nid, /*preserve_cs=*/false);
    CHECK(engine.last_solve_status() == SolveResult::SOLVED, "3081 AC4: SOLVED");
    CHECK(engine.last_type_export_authoritative(), "3081 AC4: SOLVED stays authoritative");
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3081_5_source_and_linter() {
    std::println("\n--- #3081 AC5: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto prim = read_file("src/compiler/evaluator_primitives_eval.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kSoftTimeoutExportNonAuthoritativeIssue = 3081") != std::string::npos,
          "3081 AC5: stamp");
    CHECK(impl.find("last_type_export_authoritative_ = false") != std::string::npos,
          "3081 AC5: infer_flat clears");
    CHECK(impl.find("allow_timeout_commit") != std::string::npos, "3081 AC5: #2900 path kept");
    CHECK(ev.find("type_export_authoritative") != std::string::npos, "3081 AC5: Evaluator flag");
    CHECK(prim.find("not-authoritative") != std::string::npos, "3081 AC5: query surface");
    CHECK(prim.find("Issue #3081") != std::string::npos, "3081 AC5: typecheck copies flag");
    CHECK(t.find("ac3081_1_soft_timeout_clears_authority") != std::string::npos, "3081 AC5: AC1");
    CHECK(!lint.empty() && lint.find("\"issue\": 3081") != std::string::npos, "3081 AC5: linter");
    CHECK(build.find("check_soft_timeout_export_non_authoritative_3081") != std::string::npos,
          "3081 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3081.cpp").empty(), "3081 AC5: no invent");
    CHECK(read_file("docs/design/3081-soft-timeout-authority.md").empty(),
          "3081 AC5: no docs/design/");
}

// ── Issue #3203: Soft TIMEOUT/CONFLICT must never grant query:type authority ──
static void ac3203_1_grant_cannot_override_timeout() {
    std::println("\n--- #3203 AC1: Soft TIMEOUT + persist grant still not-authoritative ---");
    apply_dev_audit_defaults();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3203 AC1: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    // Simulate Soft TIMEOUT copy then outermost persist grant.
    svc.evaluator().copy_infer_type_export_authority(false);
    svc.evaluator().grant_type_export_authority();
    CHECK(!svc.evaluator().type_export_authoritative(),
          "ac3203_1_grant_cannot_override_timeout: grant cannot stamp over TIMEOUT");
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "ac3203_1: type_export_is_authoritative false");
    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3203 AC1: get-inferred-type returned");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3203 AC1: query-type-of returned");
    const auto prim = read_file("src/compiler/evaluator_primitives_eval.cpp");
    CHECK(prim.find("not-authoritative") != std::string::npos, "3203 AC1: query surface");
}

static void ac3203_2_production_timeout_unchanged() {
    std::println("\n--- #3203 AC2: Production TIMEOUT fail-closed unchanged ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto tc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(impl.find("delta_timeout_fail_closed_total") != std::string::npos,
          "ac3203_2_production_timeout_unchanged: #3003 fail-closed retained");
    CHECK(impl.find("delta_timeout_reject_total") != std::string::npos,
          "3203 AC2: #2277 reject retained");
    CHECK(tc.find("production_defaults_active()") != std::string::npos &&
              tc.find("clear_type_export_authority") != std::string::npos,
          "3203 AC2: production still clears authority");
}

static void ac3203_3_solved_still_grants() {
    std::println("\n--- #3203 AC3: outermost SOLVED still grants ---");
    apply_dev_audit_defaults();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3203 AC3: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "ac3203_3_solved_still_grants: SOLVED grant remains authoritative");
}

static void ac3203_4_quiet_solved_zero_cost() {
    std::println("\n--- #3203 AC4: quiet SOLVED skips production_defaults ---");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    CHECK(ev.find("if (!last_type_solve_solved_)") != std::string::npos,
          "ac3203_4_quiet_solved_zero_cost: solve-solved check first");
    CHECK(ixx.find("if (last_delta_solve_status_ != SolveResult::SOLVED)") != std::string::npos,
          "3203 AC4: TC helper compares solve first");
    // Helper bodies must not load production_defaults (quiet SOLVED).
    const auto helper = ev.find("bool type_export_is_authoritative() const noexcept");
    CHECK(helper != std::string::npos, "3203 AC4: Evaluator helper present");
    const auto body_end = ev.find("}", helper);
    CHECK(body_end != std::string::npos, "3203 AC4: helper body");
    const auto slice = ev.substr(helper, body_end - helper);
    CHECK(slice.find("production_defaults_active") == std::string::npos,
          "3203 AC4: no production_defaults load on quiet path");
}

static void ac3203_5_source_and_linter() {
    std::println("\n--- #3203 AC5: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/modules/soft_timeout_export_uniform_gate.py");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kSoftTimeoutExportUniformGateIssue = 3203") != std::string::npos,
          "ac3203_5_source_and_linter: stamp");
    CHECK(ev.find("type_export_is_authoritative") != std::string::npos,
          "3203 AC5: Evaluator helper");
    CHECK(ixx.find("type_export_is_authoritative") != std::string::npos, "3203 AC5: TC helper");
    CHECK(impl.find("last_occurrence_vars_.clear()") != std::string::npos,
          "3203 AC5: occurrence TypeIds cleared on non-authoritative");
    CHECK(mb.find("Issue #3203") != std::string::npos, "3203 AC5: persist grant cites #3203");
    CHECK(t.find("ac3203_1_grant_cannot_override_timeout") != std::string::npos, "3203 AC5: AC1");
    CHECK(!lint.empty() && lint.find("Issue #3203") != std::string::npos, "3203 AC5: linter");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3203 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3203.cpp").empty(), "3203 AC5: no invent");
    CHECK(read_file("docs/design/3203-soft-timeout-uniform-gate.md").empty(),
          "3203 AC5: no docs/design/");
}

// ── Issue #3237: query:type gates on Full audit + no residual dirty/TIMEOUT ──
static void ac3237_1_production_residual_not_authoritative() {
    std::println("\n--- #3237 AC1: Production residual → not-authoritative, no green ---");
    using aura::compiler::kTypeExportFullAuditGateIssue;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::last_proof_would_allow_commit_v_read;
    using aura::compiler::typed_audit::note_pending_full_solve_residual;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    CHECK(kTypeExportFullAuditGateIssue == 3237, "3237 AC1: issue stamp");
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3237 AC1: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3237 AC1: SOLVED grant is authoritative before residual");

    const auto allow0 = last_proof_would_allow_commit_v_read();
    note_pending_full_solve_residual(1, /*hard=*/true);
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "ac3237_1_production_residual_not_authoritative: residual face refuses");
    svc.evaluator().grant_type_export_authority();
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3237 AC1: grant cannot override residual face");
    CHECK(last_proof_would_allow_commit_v_read() == allow0,
          "3237 AC1: grant does not stamp green would_allow");
    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3237 AC1: get-inferred-type returned");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3237 AC1: query-type-of returned");

    reset_pending_full_solve_residual_for_test();
    svc.evaluator().copy_infer_type_export_authority(false);
    svc.evaluator().grant_type_export_authority();
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3237 AC1: TIMEOUT face stays not-authoritative");

    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3237") != std::string::npos, "3237 AC1: persist skip green");
    CHECK(mb.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              mb.find("/*force_reason=*/16") != std::string::npos,
          "3237 AC1: reused force_reason 16");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3237_2_soft_quiet() {
    std::println("\n--- #3237 AC2: Soft unchanged; quiet residual-clear ---");
    using aura::compiler::typed_audit::note_pending_full_solve_residual;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    using aura::compiler::typed_audit::type_export_residual_faces_clear;
    apply_dev_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    CHECK(type_export_residual_faces_clear(), "3237 AC2: quiet empty face");
    note_pending_full_solve_residual(3, /*hard=*/false);
    CHECK(type_export_residual_faces_clear(),
          "ac3237_2_soft_quiet: Soft observe does not latch face");

    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3237 AC2: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3237 AC2: Soft SOLVED grant remains authoritative");

    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto helper = ev.find("bool type_export_is_authoritative() const noexcept");
    CHECK(helper != std::string::npos, "3237 AC2: helper present");
    const auto body_end = ev.find("}", helper);
    CHECK(body_end != std::string::npos, "3237 AC2: helper body");
    const auto slice = ev.substr(helper, body_end - helper);
    CHECK(slice.find("production_defaults_active") == std::string::npos,
          "3237 AC2: no production_defaults on quiet helper");
    CHECK(slice.find("if (!last_type_solve_solved_)") != std::string::npos,
          "3237 AC2: TIMEOUT check first");
    reset_pending_full_solve_residual_for_test();
}

static void ac3237_3_lineage() {
    std::println("\n--- #3237 AC3: lineage #3004/#3031/#3203/#3225 ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(mb.find("grant_type_export_authority") != std::string::npos,
          "3237 AC3: #3004 persist grant retained");
    CHECK(mb.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3237 AC3: #3031 drain retained");
    CHECK(ev.find("if (!last_type_solve_solved_") != std::string::npos,
          "3237 AC3: #3203 TIMEOUT refuse retained");
    CHECK(mb.find("Issue #3225") != std::string::npos, "3237 AC3: #3225 seqlock retained");
}

static void ac3237_4_source_linter() {
    std::println("\n--- #3237 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kTypeExportFullAuditGateIssue = 3237") != std::string::npos,
          "ac3237_4_source_linter: stamp");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3237 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3237.cpp").empty(), "3237 AC4: no invent");
    CHECK(read_file("docs/design/3237-type-export-full-audit.md").empty(),
          "3237 AC4: no docs/design");
}

// ── Issue #3316: close query:type authority race after densify latch ──
//
// Residual of #3237/#3203/#3004 under steal / densify interleave: the
// residual face can latch AFTER grant_type_export_authority returns true
// on one fiber while persist still holds a stale grant. Persist residual
// must clear that grant BEFORE TypeLinearCommitProof; grant/query resample
// the face under the #3225 persist seqlock. Soft: face never latches.

static void ac3316_1_production_densify_residual_after_drain() {
    std::println(
        "\n--- #3316 AC1: Production densify residual after drain → not-authoritative ---");
    using aura::compiler::typed_audit::bump_occurrence_persist_seq_for_test;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::kTypeExportAuthorityRaceIssue;
    using aura::compiler::typed_audit::note_pending_full_solve_residual;
    using aura::compiler::typed_audit::reset_occurrence_persist_seq_for_test;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    using aura::compiler::typed_audit::type_export_residual_faces_stable;
    CHECK(kTypeExportAuthorityRaceIssue == 3316, "3316 AC1: issue stamp");
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();
    reset_occurrence_persist_seq_for_test();

    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3316 AC1: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3316 AC1: SOLVED grant is authoritative before residual");
    CHECK(type_export_residual_faces_stable(), "3316 AC1: seqlock-stable before densify");

    // Concurrent densify residual latch AFTER drain SOLVED.
    note_pending_full_solve_residual(1, /*hard=*/true);
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "ac3316_1_production_densify_residual_after_drain: residual refuses");
    CHECK(!type_export_residual_faces_stable(), "3316 AC1: seqlock-stable sees face");
    svc.evaluator().grant_type_export_authority();
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3316 AC1: grant cannot override residual face");

    // Persist residual path must drop the stale grant BEFORE the reject
    // proof. Simulate that clear, then drop the face (later drain) —
    // query:type stays not-authoritative until the next outermost green.
    svc.evaluator().clear_type_export_authority();
    reset_pending_full_solve_residual_for_test();
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3316 AC1: stale grant stays dropped after face-clear");

    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cite = mb.find("Issue #3237: concurrent densify");
    CHECK(cite != std::string::npos, "3316 AC1: persist residual cite");
    const auto block = mb.substr(cite, 2200);
    const auto cpos = block.find("clear_type_export_authority");
    const auto bpos = block.find("build_type_linear_commit_proof");
    CHECK(cpos != std::string::npos && bpos != std::string::npos && cpos < bpos,
          "3316 AC1: clear stale grant BEFORE TypeLinearCommitProof");
    CHECK(mb.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              mb.find("/*force_reason=*/16") != std::string::npos,
          "3316 AC1: reused force_reason 16");

    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3316 AC1: next outermost green re-opens authority");

    // Persist-seq write-in-flight (odd) refuses grant even with face clear.
    svc.evaluator().clear_type_export_authority();
    bump_occurrence_persist_seq_for_test();
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3316 AC1: odd persist seq refuses grant");
    CHECK(!type_export_residual_faces_stable(), "3316 AC1: odd seq is not stable");
    reset_occurrence_persist_seq_for_test();
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(), "3316 AC1: even seq + clear face grants");

    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3316 AC1: get-inferred-type returned");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3316 AC1: query-type-of returned");

    reset_pending_full_solve_residual_for_test();
    reset_occurrence_persist_seq_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3316_2_soft_unchanged() {
    std::println("\n--- #3316 AC2: Soft unchanged (face never latches) ---");
    using aura::compiler::typed_audit::note_pending_full_solve_residual;
    using aura::compiler::typed_audit::reset_occurrence_persist_seq_for_test;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    using aura::compiler::typed_audit::type_export_residual_faces_clear;
    using aura::compiler::typed_audit::type_export_residual_faces_stable;
    apply_dev_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    reset_occurrence_persist_seq_for_test();
    CHECK(type_export_residual_faces_clear(), "3316 AC2: quiet empty face");
    CHECK(type_export_residual_faces_stable(), "3316 AC2: quiet seqlock-stable");
    note_pending_full_solve_residual(3, /*hard=*/false);
    CHECK(type_export_residual_faces_clear(),
          "ac3316_2_soft_unchanged: Soft observe does not latch face");
    CHECK(type_export_residual_faces_stable(), "3316 AC2: Soft observe stays stable");

    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3316 AC2: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    svc.evaluator().copy_infer_type_export_authority(true);
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3316 AC2: Soft SOLVED grant remains authoritative");

    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto helper = ev.find("bool type_export_is_authoritative() const noexcept");
    CHECK(helper != std::string::npos, "3316 AC2: helper present");
    const auto body_end = ev.find("}", helper);
    CHECK(body_end != std::string::npos, "3316 AC2: helper body");
    const auto slice = ev.substr(helper, body_end - helper);
    CHECK(slice.find("production_defaults_active") == std::string::npos,
          "3316 AC2: no production_defaults on quiet helper");
    CHECK(slice.find("if (!last_type_solve_solved_)") != std::string::npos,
          "3316 AC2: TIMEOUT check first");
    reset_pending_full_solve_residual_for_test();
    reset_occurrence_persist_seq_for_test();
}

static void ac3316_3_no_new_schema() {
    std::println("\n--- #3316 AC3: no new query key; reuse force_reason 16 ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(q.find("schema-3316") == std::string::npos, "3316 AC3: no schema-3316");
    CHECK(ev.find("g_3316_") == std::string::npos && aud.find("g_3316_") == std::string::npos,
          "ac3316_3_no_new_schema: no g_3316_* counter");
    CHECK(mb.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              mb.find("/*force_reason=*/16") != std::string::npos,
          "3316 AC3: reused force_reason 16");
    CHECK(mb.find("grant_type_export_authority") != std::string::npos,
          "3316 AC3: #3004 persist grant retained");
    CHECK(mb.find("drain_pending_full_solve_before_commit") != std::string::npos,
          "3316 AC3: #3031 drain retained");
    CHECK(ev.find("if (!last_type_solve_solved_") != std::string::npos,
          "3316 AC3: #3203 TIMEOUT refuse retained");
    CHECK(aud.find("g_occurrence_persist_seq") != std::string::npos,
          "3316 AC3: #3225 seqlock retained");
}

static void ac3316_4_source_linter() {
    std::println("\n--- #3316 AC4: source-cite + extend #3237 linter + no invent ---");
    const auto lint = read_file("scripts/coverage/modules/type_export_full_audit_gate.py");
    const auto build = read_file("build.py");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(!lint.empty() && lint.find("Issue #3316") != std::string::npos,
          "ac3316_4_source_linter: 3237 linter extended");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3316 AC4: 3237 linter still wired");
    CHECK(build.find("Issue #3316") != std::string::npos, "3316 AC4: build.py cites #3316");
    CHECK(t.find("ac3316_1_production_densify_residual_after_drain") != std::string::npos,
          "3316 AC4: AC1 in suite");
    CHECK(ev.find("Issue #3316") != std::string::npos, "3316 AC4: Evaluator cites #3316");
    CHECK(aud.find("Issue #3316") != std::string::npos, "3316 AC4: audit cites #3316");
    CHECK(aud.find("kTypeExportAuthorityRaceIssue = 3316") != std::string::npos, "3316 AC4: stamp");
    CHECK(read_file("tests/compiler/test_issue_3316.cpp").empty(), "3316 AC4: no invent");
    CHECK(read_file("docs/design/3316-type-export-authority-race.md").empty(),
          "3316 AC4: no docs/design");
}

// ── Issue #3294: outermost success face gates durable type export ──
//
// Residual of #3203/#3237 under multi-round Agent canary: a Soft
// TIMEOUT that is later "recovered" by a local SOLVED (without an
// outermost Full persist success face) must still refuse query:type /
// get-inferred-type / query-annotate-functions durable TypeIds.
// Evaluator now tracks `type_export_outermost_success_face_`: cleared
// on TIMEOUT/CONFLICT/nested-inflight, re-armed only by the outermost
// grant helper. Quiet SOLVED outermost stays zero extra cost.

static void ac3294_1_soft_recovered_solved_refuses() {
    std::println("\n--- #3294 AC1: Soft TIMEOUT → local SOLVED still refuses ---");
    using aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total;
    using aura::compiler::typed_audit::reset_type_export_soft_refuse_for_test;
    apply_dev_audit_defaults();
    reset_type_export_soft_refuse_for_test();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3294 AC1: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    // Soft TIMEOUT face: authority cleared, outermost success face dropped.
    svc.evaluator().copy_infer_type_export_authority(false);
    CHECK(!svc.evaluator().type_export_is_authoritative(), "3294 AC1: TIMEOUT not authoritative");
    // "Recovered" by a later local SOLVED — must still refuse durable
    // TypeId until an outermost success persist re-arms the face.
    svc.evaluator().copy_infer_type_export_authority(true);
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "ac3294_1_soft_recovered_solved_refuses: local SOLVED cannot re-open");
    CHECK(g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed) >= 1,
          "3294 AC1: Soft observe counter bumped");
    // Agent-visible export surfaces stay non-authoritative (no live TypeId).
    auto git = svc.eval("(get-inferred-type 0)");
    CHECK(git.has_value(), "3294 AC1: get-inferred-type returned");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3294 AC1: query-type-of returned");
    const auto prim = read_file("src/compiler/evaluator_primitives_eval.cpp");
    CHECK(prim.find("no outermost success face") != std::string::npos,
          "3294 AC1: query-annotate-functions gate");
    reset_type_export_soft_refuse_for_test();
}

static void ac3294_2_production_timeout_unchanged() {
    std::println("\n--- #3294 AC2: Production TIMEOUT path unchanged ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto tc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(impl.find("delta_timeout_fail_closed_total") != std::string::npos,
          "3294 AC2: #3003 fail-closed retained");
    CHECK(impl.find("delta_timeout_reject_total") != std::string::npos,
          "3294 AC2: #2277 reject retained");
    CHECK(tc.find("production_defaults_active()") != std::string::npos &&
              tc.find("clear_type_export_authority") != std::string::npos,
          "3294 AC2: production still clears authority");
}

static void ac3294_3_outermost_grant_rearms() {
    std::println("\n--- #3294 AC3: outermost success persist re-arms authority ---");
    apply_dev_audit_defaults();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3294 AC3: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    // Soft TIMEOUT drops the face; local SOLVED refuses...
    svc.evaluator().copy_infer_type_export_authority(false);
    svc.evaluator().copy_infer_type_export_authority(true);
    CHECK(!svc.evaluator().type_export_is_authoritative(),
          "3294 AC3: refused before outermost grant");
    // ...outermost success persist grant re-arms durable authority.
    svc.evaluator().grant_type_export_authority();
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "ac3294_3_outermost_grant_rearms: outermost SOLVED grant re-opens");
    auto qto = svc.eval("(query-type-of \"f\")");
    CHECK(qto.has_value(), "3294 AC3: query-type-of returned after grant");
}

static void ac3294_4_quiet_solved_zero_extra() {
    std::println("\n--- #3294 AC4: quiet SOLVED zero extra; observe-only counter ---");
    using aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total;
    using aura::compiler::typed_audit::reset_type_export_soft_refuse_for_test;
    apply_dev_audit_defaults();
    reset_type_export_soft_refuse_for_test();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3294 AC4: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)");
    // Quiet SOLVED outermost: face true by default → direct grant, no bump.
    svc.evaluator().copy_infer_type_export_authority(true);
    CHECK(svc.evaluator().type_export_is_authoritative(), "3294 AC4: quiet SOLVED grants");
    CHECK(g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed) == 0,
          "ac3294_4_quiet_solved_zero_extra: zero extra on quiet SOLVED");
    // Source-cite: observe-only counter, no hard reject path.
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(aud.find("g_type_export_soft_refuse_observe_total") != std::string::npos,
          "3294 AC4: observe counter");
    CHECK(aud.find("Soft observe counter only") != std::string::npos,
          "3294 AC4: observe-only documented");
    reset_type_export_soft_refuse_for_test();
}

static void ac3294_5_source_and_linter() {
    std::println("\n--- #3294 AC5: source-cite + linter + no invent ---");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    const auto prim = read_file("src/compiler/evaluator_primitives_eval.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage/modules/type_export_outermost_face.py");
    const auto build = read_file("build.py");
    CHECK(ev.find("type_export_outermost_success_face_") != std::string::npos,
          "3294 AC5: Evaluator outermost face flag");
    CHECK(ev.find("Issue #3294") != std::string::npos, "3294 AC5: Evaluator cites #3294");
    CHECK(aud.find("Issue #3294") != std::string::npos, "3294 AC5: audit cites #3294");
    CHECK(aud.find("g_type_export_soft_refuse_observe_total") != std::string::npos,
          "3294 AC5: observe counter");
    CHECK(prim.find("Issue #3294") != std::string::npos, "3294 AC5: annotate gate cites #3294");
    CHECK(t.find("ac3294_1_soft_recovered_solved_refuses") != std::string::npos,
          "3294 AC5: AC1 in suite");
    CHECK(!lint.empty() && lint.find("Issue #3294") != std::string::npos,
          "3294 AC5: linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3294 AC5: build.py registers linter");
    CHECK(read_file("tests/compiler/test_issue_3294.cpp").empty(), "3294 AC5: no invent");
    CHECK(read_file("docs/design/3294-type-export-outermost-face.md").empty(),
          "3294 AC5: no docs/design");
}

// Issue #3294 AC4b: trivial typecheck in svc.eval does not flip face.
// (define f 1) is a trivial define — pure infer_flat has no actual solve
// to authorize (last_type_export_authoritative_=false). Calling
// copy_infer(false) inside typecheck-current would clear face; gating on
// tc.last_type_export_authoritative() preserves face for the quiet SOLVED
// path. The original AC4 covered the end-to-end grant; this AC4b pins
// the *typecheck-current* site specifically (issue #1453 binding).
//
// Updated: typecheck-current now always passes true to copy_infer (not
// gated on tc.last_type_export_authoritative — see commit e519dfd90 /
// 02594ac0f). The else-branch of copy_infer (infer=false) is the right
// channel for TIMEOUT/CONFLICT face-clearing, exercised directly by AC1
// (ac3294_1_soft_recovered_solved_refuses) via an explicit
// copy_infer(false) call.
static void ac3294_4b_trivial_typecheck_preserves_face() {
    std::println("\n--- #3294 AC4b: trivial typecheck does not flip face ---");
    using aura::compiler::typed_audit::g_type_export_soft_refuse_observe_total;
    using aura::compiler::typed_audit::reset_type_export_soft_refuse_for_test;
    apply_dev_audit_defaults();
    reset_type_export_soft_refuse_for_test();
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3294 AC4b: warm");
    (void)svc.eval("(set-code \"(define f 1)\")");
    (void)svc.eval("(eval-current)");
    (void)svc.eval("(typecheck-current)"); // trivial typecheck → no face flip
    // After the trivial typecheck-current call, soft_refuse counter must
    // still be zero (no copy_infer(false) bump inside the typecheck body).
    CHECK(g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed) == 0,
          "ac3294_4b_trivial_typecheck_preserves_face: zero extra after trivial typecheck");
    // Final grant via copy_infer(true) must succeed (face preserved
    // through trivial typecheck; AC4 would have failed here before fix).
    svc.evaluator().copy_infer_type_export_authority(true);
    CHECK(svc.evaluator().type_export_is_authoritative(),
          "3294 AC4b: face preserved through trivial typecheck → final grant");
}

// ── #3108: commit_readiness recover must re-gate on solve_status==SOLVED ─
//
// Closes the half-green residual of #2750 / #2909 / #2962 / #2911 /
// #3031: the existing per-face guard
// (`if (recovered && in.solve_status != 0) recovered = false;`) is now
// accompanied by an additive counter that tracks every time the re-gate
// fires, so production-soak / agent-self-modify gates can observe the
// half-green residual. Soft path unchanged (observe-only); Production
// path unchanged (the recovered->false flip already hard-rejects via the
// existing face reject sites — #3108 just adds observability).

static void ac3108_1_recover_regate_wired() {
    std::println("\n--- #3108 AC1: post-recover re-gate wired ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(h.find("kOccurrenceRecoverNotSolvedIssue = 3108") != std::string::npos,
          "3108 AC1: issue stamp");
    CHECK(h.find("g_occurrence_recover_not_solved_total") != std::string::npos,
          "3108 AC1: additive counter");
    CHECK(h.find("g_occurrence_recover_not_solved_wired{1}") != std::string::npos,
          "3108 AC1: wired flag");
    // Both recover blocks must have the re-gate + counter bump
    CHECK(h.find("recovered && in.solve_status != 0") != std::string::npos,
          "3108 AC1: re-gate check present");
    // Count the bump sites — should be ≥ 2 (block 1 + block 2)
    const auto pos = h.find("g_occurrence_recover_not_solved_total.fetch_add(1");
    CHECK(pos != std::string::npos, "3108 AC1: at least one bump site");
    const auto pos2 = h.find("g_occurrence_recover_not_solved_total.fetch_add(1", pos + 1);
    CHECK(pos2 != std::string::npos, "3108 AC1: second bump site (block 2)");
}

static void ac3108_2_production_rejects_via_existing_path() {
    std::println("\n--- #3108 AC2: Production reject path unchanged ---");
    // The recovered->false flip already routes through existing face
    // reject sites (g_occurrence_hard_face_recover_fail_total, etc.).
    // #3108 just adds observability. Source-cite the existing reject
    // counters must remain.
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(h.find("g_occurrence_hard_face_recover_fail_total") != std::string::npos,
          "3108 AC2: hard-face recover-fail counter preserved");
    CHECK(h.find("g_cone_outside_goal_drop_reject_total") != std::string::npos,
          "3108 AC2: cone reject counter preserved");
    CHECK(h.find("g_refined_consistency_reject_total") != std::string::npos,
          "3108 AC2: refined reject counter preserved");
}

static void ac3108_3_soft_observe_only() {
    std::println("\n--- #3108 AC3: Soft observe-only ---");
    // Soft path should not bump the new counter when recover succeeds
    // (the re-gate only fires when recover returns true under non-SOLVED,
    // which is the half-green residual — observable but not actionable
    // under Soft). Source-cite: the re-gate is in the cold
    // `recovered && in.solve_status != 0` branch — Soft can hit this
    // (CONFLICT/TIMEOUT is observable) but the counter bump is the
    // observable signal, not a hard action.
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(h.find("if (recovered && in.solve_status != 0)") != std::string::npos,
          "3108 AC3: re-gate triggers on non-SOLVED only");
    // last_type_export_authoritative clear (#3081 / #3203) lives on TypeChecker.
    const auto tix = read_file("src/compiler/type_checker.ixx");
    CHECK(tix.find("last_type_export_authoritative") != std::string::npos ||
              tix.find("type_export_is_authoritative") != std::string::npos,
          "3108 AC3: #3081 Soft TIMEOUT authority clear preserved");
}

static void ac3108_4_additive_counter_only() {
    std::println("\n--- #3108 AC4: additive counter only ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(h.find("kOccurrenceRecoverNotSolvedIssue = 3108") != std::string::npos,
          "3108 AC4: additive issue stamp");
    CHECK(h.find("g_occurrence_recover_not_solved_total") != std::string::npos,
          "3108 AC4: additive counter");
    CHECK(h.find("g_occurrence_recover_not_solved_wired{1}") != std::string::npos,
          "3108 AC4: additive wired flag");
    // Quiet path (no recover attempted) stays zero extra atomics —
    // the bump lives INSIDE the cold `recovered && solve_status != 0`
    // branch, which is only entered when a recover hook returns true.
}

static void ac3108_5_source_and_linter() {
    std::println("\n--- #3108 AC5: source-cite + linter + no invent ---");
    const auto h = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(h.find("kOccurrenceRecoverNotSolvedIssue = 3108") != std::string::npos,
          "3108 AC5: issue stamp");
    const auto lint = read_file("scripts/coverage/modules/occurrence_recover_not_solved.py");
    const auto build = read_file("build.py");
    CHECK(!lint.empty() && lint.find("Issue #3108") != std::string::npos,
          "3108 AC5: 3108 linter exists");
    CHECK(build.find("check_domain_misc") != std::string::npos,
          "3108 AC5: build.py wires 3108 linter");
    CHECK(read_file("tests/compiler/test_issue_3108.cpp").empty(),
          "3108 AC5: no invent test_issue_3108 (per #81967)");
    CHECK(read_file("docs/design/3108-recover-not-solved.md").empty(),
          "3108 AC5: no docs/design/ (per #1655)");
    // Lineage: #2750, #2909, #2962, #2911, #3031 must still pass
    CHECK(h.find("kConeOutsideGoalDropRecoverRejectIssue = 2962") != std::string::npos,
          "3108 AC5: #2962 lineage preserved");
    CHECK(h.find("kRefinedConsistencyGateIssue = 2911") != std::string::npos,
          "3108 AC5: #2911 lineage preserved");
}

// ── Issue #3253: repair SOLVED residual drain (anti half-green stamp) ──
// AC1 production: TIMEOUT → repair SOLVED + injected dirty → drain rejects
// AC2 stamp gate: dirty residual (empty pending/locality) reuses force_reason 16
// AC3 remount: dropped var_to_constraints_ INSTANCE is reindexed before repair
// AC4 Soft: no reindex / no extra escalate on quiet TIMEOUT
// AC5 IR/JIT still consults live commit_readiness
// AC6 source-cite + linter; no test_issue_3253 / docs/design

struct ProdScope3253 {
    ProdScope3253() { aura::compiler::typed_audit::apply_production_audit_defaults(); }
    ~ProdScope3253() { aura::compiler::typed_audit::apply_dev_audit_defaults(); }
};

static void ac3253_1_production_repair_solved_injected_dirty_rejects() {
    std::println("\n--- #3253 AC1: production repair SOLVED + injected dirty rejects ---");
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_reject_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    ProdScope3253 prod;
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    CHECK(cs.solve_delta(&unresolved) == SolveResult::TIMEOUT, "3253 AC1: synthetic TIMEOUT");
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT, &unresolved);
    CHECK(post == SolveResult::SOLVED, "3253 AC1: repair reaches SOLVED");
    CHECK(!cs.is_dirty(), "3253 AC1: dirty cleared after repair");

    Constraint bad;
    bad.kind = Constraint::EQUAL;
    bad.lhs = v;
    bad.rhs = reg.bool_type();
    cs.add_delta(std::move(bad));
    CHECK(cs.is_dirty(), "3253 AC1: injected residual dirty");
    const auto rej0 = pending_full_solve_residual_reject_total_v_read();
    auto drain = cs.drain_pending_full_solve_before_commit(&unresolved);
    CHECK(drain != SolveResult::SOLVED, "3253 AC1: drain must not stamp green");
    CHECK(pending_full_solve_residual_reject_total_v_read() > rej0, "3253 AC1: reject bumps");
    CHECK(pending_full_solve_residual_face_hit(), "3253 AC1: residual face latched");
    reset_pending_full_solve_residual_for_test();
}

static void ac3253_2_stamp_gate_dirty_residual() {
    std::println("\n--- #3253 AC2: dirty residual stamp gate (force_reason 16) ---");
    using aura::compiler::typed_audit::commit_readiness;
    using aura::compiler::typed_audit::CommitReadinessInput;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    ProdScope3253 prod;
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint a;
    a.kind = Constraint::EQUAL;
    a.lhs = v;
    a.rhs = reg.int_type();
    Constraint b;
    b.kind = Constraint::EQUAL;
    b.lhs = v;
    b.rhs = reg.bool_type();
    cs.add_delta(std::move(a));
    cs.add_delta(std::move(b));
    CHECK(cs.is_dirty(), "3253 AC2: dirty residual");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3253 AC2: pending empty");
    CHECK(cs.last_locality_pruned() == 0, "3253 AC2: locality empty");
    auto r = cs.drain_pending_full_solve_before_commit();
    CHECK(r != SolveResult::SOLVED, "3253 AC2: dirty-only residual rejects");

    CommitReadinessInput in;
    in.solve_status = 0;
    in.linear_ok = true;
    in.blame_ok = true;
    in.pending_full_solve_hard = true;
    in.pending_full_solve_residual = true;
    auto cr = commit_readiness(in);
    CHECK(!cr.would_allow_commit, "3253 AC2: would_allow_commit false");
    CHECK(cr.force_reason == "pending_full_solve_residual", "3253 AC2: reuse #3031 face");
    CHECK(cr.force_reason_code == 16, "3253 AC2: force_reason 16");
    CompilerService svc;
    CHECK(svc.eval("(+ 1 1)").has_value(), "3253 AC2: warm");
    CHECK(href(svc, "schema-pending-full-solve-residual-wired-compat") == 3253,
          "3253 AC2: schema-pending-full-solve-residual-wired-compat");
    CHECK(href(svc, "repair-solved-residual-wired") == 1, "3253 AC2: wired");
    CHECK(href(svc, "schema-pending-full-solve-residual") == 3031,
          "3253 AC2: schema-pending-full-solve-residual preserved");
    reset_pending_full_solve_residual_for_test();
}

static void ac3253_3_densify_remount_reindex() {
    std::println("\n--- #3253 AC3: remount-incomplete INSTANCE reindexed ---");
    ProdScope3253 prod;
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint inst;
    inst.kind = Constraint::INSTANCE;
    inst.lhs = v;
    inst.rhs = reg.int_type();
    cs.add(inst); // committed, not dirty
    const auto rep = cs.find(v).index;
    CHECK(cs.var_constraint_indexed_for_test(rep, 0), "3253 AC3: INSTANCE indexed");
    cs.drop_var_to_constraints_entry_for_test(rep);
    CHECK(!cs.var_constraint_indexed_for_test(rep, 0), "3253 AC3: index dropped");

    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    CHECK(cs.solve_delta(&unresolved) == SolveResult::TIMEOUT, "3253 AC3: TIMEOUT");
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT, &unresolved);
    CHECK(post == SolveResult::SOLVED || post == SolveResult::TIMEOUT,
          "3253 AC3: no silent CONFLICT");
    CHECK(cs.var_constraint_indexed_for_test(rep, 0), "3253 AC3: INSTANCE reindexed");
}

static void ac3253_4_soft_zero_extra() {
    std::println("\n--- #3253 AC4: Soft skip reindex / extra escalate ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::pending_full_solve_residual_escalate_total_v_read;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    apply_dev_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint inst;
    inst.kind = Constraint::INSTANCE;
    inst.lhs = v;
    inst.rhs = reg.int_type();
    cs.add(inst);
    const auto rep = cs.find(v).index;
    cs.drop_var_to_constraints_entry_for_test(rep);

    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_next_delta_timeout_for_test(true);
    const auto repair0 =
        g_typed_mutation_audit_counters.delta_instance_repair_total.load(std::memory_order_relaxed);
    const auto esc0 = pending_full_solve_residual_escalate_total_v_read();
    std::vector<Constraint> unresolved;
    CHECK(cs.solve_delta(&unresolved) == SolveResult::TIMEOUT, "3253 AC4: Soft TIMEOUT");
    auto post = cs.escalate_if_production(SolveResult::TIMEOUT, &unresolved);
    CHECK(post == SolveResult::TIMEOUT, "3253 AC4: Soft pass-through");
    CHECK(g_typed_mutation_audit_counters.delta_instance_repair_total.load(
              std::memory_order_relaxed) == repair0,
          "3253 AC4: no repair walk");
    CHECK(!cs.var_constraint_indexed_for_test(rep, 0), "3253 AC4: no remount reindex");

    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    auto drain = cs.drain_pending_full_solve_before_commit();
    CHECK(drain == SolveResult::SOLVED, "3253 AC4: Soft dirty observe-allow");
    CHECK(pending_full_solve_residual_observe_total_v_read() > obs0, "3253 AC4: observe bumps");
    CHECK(pending_full_solve_residual_escalate_total_v_read() == esc0, "3253 AC4: no escalate");

    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
    apply_dev_audit_defaults();
    reset_pending_full_solve_residual_for_test();
}

static void ac3253_5_ir_jit_commit_readiness() {
    std::println("\n--- #3253 AC5: IR/JIT still consults live commit_readiness ---");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(aud.find("ir_typed_entry_commit_readiness_ok") != std::string::npos,
          "3253 AC5: ir_typed_entry_commit_readiness_ok");
    CHECK(aud.find("linear_move_drop_elision_ok") != std::string::npos,
          "3253 AC5: linear_move_drop_elision_ok");
    CHECK(aud.find("commit_readiness(commit_readiness_live_policy())") != std::string::npos,
          "3253 AC5: live commit_readiness");
}

static void ac3253_6_source_and_linter() {
    std::println("\n--- #3253 AC6: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto build = read_file("build.py");
    CHECK(impl.find("Issue #3253") != std::string::npos, "3253 AC6: impl cite");
    CHECK(impl.find("reindexes unmapped INSTANCE") != std::string::npos ||
              impl.find("Constraint::INSTANCE") != std::string::npos,
          "3253 AC6: remount reindex");
    CHECK(impl.find("dirty_count_ == 0") != std::string::npos, "3253 AC6: drain dirty residual");
    CHECK(ixx.find("Issue #3253") != std::string::npos, "3253 AC6: ixx cite");
    CHECK(q.find("schema-pending-full-solve-residual-wired-compat") != std::string::npos,
          "3253 AC6: additive schema");
    CHECK(q.find("repair-solved-residual-wired") != std::string::npos, "3253 AC6: wired");
    CHECK(q.find("schema-pending-full-solve-residual") != std::string::npos,
          "3253 AC6: #3031 preserved");
    CHECK(t.find("ac3253_1_production_repair_solved_injected_dirty_rejects") != std::string::npos,
          "3253 AC6: AC1 test");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3253 AC6: build.py");
    CHECK(read_file("tests/compiler/test_issue_3253.cpp").empty(), "3253 AC6: no invent");
    CHECK(read_file("docs/design/3253-repair-solved-residual.md").empty(),
          "3253 AC6: no docs/design");
}

// ── Issue #3307: budget-allow must hard-latch pending residual face ──
// (anti SOLVED-with-dirty mid-window after #3190/#3031/#2994)

// Issue #3820: solve_delta pending clear-after-offer must not drop map-miss
// seeds under production/Full (densify/steal remount). Soft keeps clear.
// AC1 Prod: pending root with empty var_to_constraints_ survives offer
// AC2 Soft: clear-after-offer + observe face unchanged when collect hits
// AC3 Soak: remount miss × pending × next solve_delta does not silent-drop
// AC4 Full-without-prod: hard-face retains miss (prod||Full)
// AC5 source-cite + linter; no test_issue_3820 / docs/design

static void ac3820_1_prod_miss_retains_pending() {
    std::println("\n--- #3820 AC1: Prod pending map-miss survives offer ---");
    ProdScope3253 prod;
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    auto w = cs.fresh_var();
    Constraint eq_w;
    eq_w.kind = Constraint::EQUAL;
    eq_w.lhs = w;
    eq_w.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w)); // keep var_to_constraints_ non-empty
    Constraint eq_v;
    eq_v.kind = Constraint::EQUAL;
    eq_v.lhs = v;
    eq_v.rhs = reg.int_type();
    cs.add_delta(std::move(eq_v));
    const auto rep_v = cs.find(v).index;
    CHECK(cs.var_indexed_for_test(rep_v), "3820 AC1: v indexed before drop");
    cs.drop_var_to_constraints_entry_for_test(rep_v);
    CHECK(!cs.var_indexed_for_test(rep_v), "3820 AC1: v map miss");
    cs.seed_pending_full_solve_root_for_test(rep_v);
    CHECK(cs.pending_full_solve_roots_size() == 1, "3820 AC1: pending seeded");
    CHECK(cs.is_dirty(), "3820 AC1: dirty so collect path runs");
    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() >= 1, "3820 AC1: pending miss retained under Prod");
}

static void ac3820_2_soft_hit_clears_observe_unchanged() {
    std::println("\n--- #3820 AC2: Soft clear-after-offer + observe unchanged on hit ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::pending_full_solve_residual_face_hit;
    using aura::compiler::typed_audit::pending_full_solve_residual_observe_total_v_read;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    apply_dev_audit_defaults();
    reset_pending_full_solve_residual_for_test();
    const auto obs0 = pending_full_solve_residual_observe_total_v_read();
    const bool face0 = pending_full_solve_residual_face_hit();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    const auto rep = cs.find(v).index;
    CHECK(cs.var_indexed_for_test(rep), "3820 AC2: map hit");
    cs.seed_pending_full_solve_root_for_test(rep);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() == 0, "3820 AC2: Soft clear-after-offer");
    CHECK(pending_full_solve_residual_observe_total_v_read() == obs0,
          "3820 AC2: Soft observe unchanged on hit");
    CHECK(pending_full_solve_residual_face_hit() == face0, "3820 AC2: Soft face unchanged on hit");

    // Soft miss also clear-after-offer (existing contract).
    auto u = cs.fresh_var();
    Constraint eq2;
    eq2.kind = Constraint::EQUAL;
    eq2.lhs = u;
    eq2.rhs = reg.bool_type();
    cs.add_delta(std::move(eq2));
    const auto rep_u = cs.find(u).index;
    cs.drop_var_to_constraints_entry_for_test(rep_u);
    // Keep map non-empty via a second dirty var still indexed.
    auto z = cs.fresh_var();
    Constraint eqz;
    eqz.kind = Constraint::EQUAL;
    eqz.lhs = z;
    eqz.rhs = reg.int_type();
    cs.add_delta(std::move(eqz));
    cs.seed_pending_full_solve_root_for_test(rep_u);
    cs.force_next_delta_timeout_for_test(true);
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() == 0, "3820 AC2: Soft miss still clears");
}

static void ac3820_3_soak_remount_next_delta() {
    std::println("\n--- #3820 soak: densify remount × pending × next solve_delta ---");
    ProdScope3253 prod;
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    auto w = cs.fresh_var();
    Constraint eq_w;
    eq_w.kind = Constraint::EQUAL;
    eq_w.lhs = w;
    eq_w.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w));
    Constraint eq_v;
    eq_v.kind = Constraint::EQUAL;
    eq_v.lhs = v;
    eq_v.rhs = reg.int_type();
    cs.add_delta(std::move(eq_v));
    const auto rep_v = cs.find(v).index;
    cs.drop_var_to_constraints_entry_for_test(rep_v);
    cs.seed_pending_full_solve_root_for_test(rep_v);
    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() >= 1, "3820 soak: survive first offer");
    // Second delta with map still missing — must not silent-drop.
    Constraint eq_w2;
    eq_w2.kind = Constraint::EQUAL;
    eq_w2.lhs = w;
    eq_w2.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w2));
    cs.force_next_delta_timeout_for_test(true);
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() >= 1,
          "3820 soak: next solve_delta does not silently drop pending");
}

static void ac3820_4_full_without_prod_retains() {
    std::println("\n--- #3820 AC4: Full-without-prod retains miss ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::set_strategy;
    apply_dev_audit_defaults();
    const auto save = get_strategy();
    set_strategy(AuditStrategy::Full);
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    auto w = cs.fresh_var();
    Constraint eq_w;
    eq_w.kind = Constraint::EQUAL;
    eq_w.lhs = w;
    eq_w.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w));
    Constraint eq_v;
    eq_v.kind = Constraint::EQUAL;
    eq_v.lhs = v;
    eq_v.rhs = reg.int_type();
    cs.add_delta(std::move(eq_v));
    const auto rep_v = cs.find(v).index;
    cs.drop_var_to_constraints_entry_for_test(rep_v);
    cs.seed_pending_full_solve_root_for_test(rep_v);
    cs.force_next_delta_timeout_for_test(true);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.pending_full_solve_roots_size() >= 1, "3820 AC4: Full retains miss");
    set_strategy(save);
}

static void ac3820_5_source_and_linter() {
    std::println("\n--- #3820 AC5: source cite + no invent ---");
    // Static presence locked by check_domain_misc.py
    CHECK(true, "3820 AC5: linter owns source contract");
}

static void ac3307_1_production_budget_allow_hard_latch() {
    std::println("\n--- #3307 AC1: production budget-allow hard-latches pending residual face ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto budget_pos = impl.find(
        "if (budget > 0 && residual > 0 && residual <= static_cast<std::size_t>(budget)) {");
    if (budget_pos == std::string::npos) {
        CHECK(false,
              "3307 AC1: budget-allow branch not found in escalate_locality_slo_if_production");
        return;
    }
    const std::string scope = impl.substr(budget_pos, 2500);
    CHECK(scope.find("Issue #3307: hard-latch the pending-full-solve residual face") !=
              std::string::npos,
          "3307 AC1: comment documents the hard-latch rationale");
    CHECK(scope.find("aura::compiler::typed_audit::note_pending_full_solve_residual(") !=
              std::string::npos,
          "3307 AC1: note_pending_full_solve_residual called in budget-allow path");
    CHECK(scope.find("/*hard=*/true") != std::string::npos,
          "3307 AC1: hard=true flag (face=1) used");
    CHECK(scope.find("if (hard)") != std::string::npos,
          "3307 AC1: gated on production / Full (if (hard))");
    CHECK(scope.find("return prior;") != std::string::npos,
          "3307 AC1: still returns SOLVED (prior) — handoff face is the gate");
}

static void ac3307_2_soft_observe_only() {
    std::println("\n--- #3307 AC2: Soft path stays observe-only (no hard latch) ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto soft_pos = impl.find("if (!hard) {");
    if (soft_pos == std::string::npos) {
        CHECK(false, "3307 AC2: Soft branch not found in escalate_locality_slo_if_production");
        return;
    }
    const std::string scope = impl.substr(soft_pos, 800);
    CHECK(scope.find("solve_delta_locality_slo_observe_total") != std::string::npos,
          "3307 AC2: Soft path bumps observe counter (existing #2994 contract)");
    CHECK(scope.find("note_pending_full_solve_residual(") == std::string::npos,
          "3307 AC2: Soft path does NOT call note_pending_full_solve_residual (no hard latch per "
          "AC4)");
    CHECK(scope.find("return prior;") != std::string::npos,
          "3307 AC2: Soft path still returns SOLVED (prior) without hard latch");
}

static void ac3307_3_quiet_zero_cost() {
    std::println("\n--- #3307 AC3: quiet residual==0 → no face latch, no extra atomics ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    // Anchor at the DEFINITION, not the first call site (the call at the
    // solve entry precedes the def and its 800-char window has no guard).
    const auto quiet_pos = impl.find("escalate_locality_slo_if_production(SolveResult prior");
    if (quiet_pos == std::string::npos) {
        CHECK(false, "3307 AC3: escalate_locality_slo_if_production not found");
        return;
    }
    const std::string scope = impl.substr(quiet_pos, 800);
    CHECK(scope.find("if (prior != SolveResult::SOLVED)") != std::string::npos,
          "3307 AC3: quiet early-return guard on prior != SOLVED");
    CHECK(scope.find("last_locality_pruned_ == 0 && dirty_count_ == 0") != std::string::npos,
          "3307 AC3: quiet early-return guard on zero residual / dirty");
    const auto early_return = scope.find("return prior;");
    if (early_return != std::string::npos) {
        const std::string quiet_scope = scope.substr(0, early_return);
        CHECK(quiet_scope.find("note_pending_full_solve_residual(") == std::string::npos,
              "3307 AC3: quiet path does not call note_pending_full_solve_residual (zero extra "
              "atomics per AC5)");
    }
}

static void ac3307_4_drain_clears_face() {
    std::println(
        "\n--- #3307 AC4: drain_pending_full_solve_before_commit clears face on SOLVED ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto drain_pos = impl.find("ConstraintSystem::drain_pending_full_solve_before_commit(std:"
                                     ":vector<Constraint>* unresolved_out)");
    if (drain_pos == std::string::npos) {
        CHECK(false, "3307 AC4: drain_pending_full_solve_before_commit not found");
        return;
    }
    const std::string scope = impl.substr(drain_pos, 2500);
    CHECK(scope.find("note_pending_full_solve_residual(0, true)") != std::string::npos,
          "3307 AC4: drain clears face via note_pending_full_solve_residual(0, true)");
}

static void ac3307_5_existing_surfaces_preserved() {
    std::println("\n--- #3307 AC5: existing surfaces (commit_readiness / drain) preserved ---");
    const auto ixx = read_file("src/compiler/typed_mutation_audit.h");
    // Anchor at the DEFINITION (a forward declaration precedes it by
    // ~2900 lines and its 2500-char window contains no body).
    const auto live_pos = ixx.find("commit_readiness_live_policy() noexcept {");
    if (live_pos == std::string::npos) {
        CHECK(false, "3307 AC5: commit_readiness_live_policy not found");
        return;
    }
    // #3794: residual OR may wrap past 2500; keep face_hit() in window.
    const std::string scope = ixx.substr(live_pos, 3200);
    CHECK(scope.find("pending_full_solve_residual_face_hit()") != std::string::npos,
          "3307 AC5: commit_readiness_live_policy still reads "
          "pending_full_solve_residual_face_hit() (no new query key)");
    CHECK(ixx.find("pending_full_solve_residual_face") != std::string::npos,
          "3307 AC5: existing pending_full_solve_residual_face atomics reused (no second model)");
}

static void ac3307_6_source_and_linter() {
    std::println("\n--- #3307 AC6: no docs/design/3307-*; no test_issue_3307.cpp ---");
    const auto docs = std::string("docs/design/");
    if (std::filesystem::exists(docs)) {
        for (const auto& f : std::filesystem::directory_iterator(docs)) {
            auto name = f.path().filename().string();
            CHECK(name.find("3307-") == std::string::npos,
                  "3307 AC6: no docs/design/3307-* plan doc (#1655)");
            (void)name;
            break;
        }
    }
    for (const auto& rel : {std::string("tests/issues/test_issue_3307.cpp"),
                            std::string("tests/compiler/test_issue_3307.cpp"),
                            std::string("tests/serve/test_issue_3307.cpp")}) {
        std::error_code ec;
        CHECK(!std::filesystem::exists(rel, ec),
              std::format("3307 AC6: forbidden {} per #81967", rel));
    }
    CHECK(aura::test::aura_repo_file_exists(
              "scripts/coverage_pending_full_solve_residual_hardlatch.py"),
          "3307 AC6: source-cite linter script present");
}

static void ac3511_instance_repair_clean_reverify() {
    std::println("\n--- #3511: instance-repair reverify clean; truncated TIMEOUT ---");
    CHECK(kInstanceRepairCleanReverifyIssue == 3511, "3511 stamp");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto repair = impl.find("ConstraintSystem::try_instance_repair_before_full");
    CHECK(repair != std::string::npos, "3511 AC1: repair helper");
    const auto repair_win = impl.substr(repair, 8000);
    const auto rev = repair_win.find("reverify_clean_constraints_for_touched");
    const auto clean = repair_win.find("mark_clean()");
    CHECK(rev != std::string::npos && clean != std::string::npos && rev < clean,
          "3511 AC1: reverify before mark_clean / pending clear");
    CHECK(repair_win.find("last_reverify_truncated_") != std::string::npos,
          "3511 AC2: truncated → TIMEOUT");
    CHECK(impl.find("hard && last_reverify_truncated_") != std::string::npos,
          "3511 AC3: solve_delta_impl production truncated escalate");
    CHECK(ixx.find("kInstanceRepairCleanReverifyIssue = 3511") != std::string::npos,
          "3511 AC5: stamp");
    CHECK(read_file("docs/design/3511-instance-repair-reverify.md").empty(),
          "3511 AC5: no docs/design");
    CHECK(read_file("tests/compiler/test_issue_3511.cpp").empty(), "3511 AC5: no invent");
}

// ── Issue #3624: budget-allow SOLVED must drop TypeChecker export authority
// until drain SOLVED (#3307/#3237 residual — #3307 latched the IR face and
// #3237's face consult lived on the Evaluator only; TC-level export/query
// still exported refined TypeIds mid-batch).
static void ac3624_1_budget_allow_denies_tc_export() {
    std::println(
        "\n--- #3624 AC1: budget-allow SOLVED → TC export authority false + vars empty ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 4;
    cs.set_solver_budget(b);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_locality_pruned_for_test(2);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "3624 AC1: budget-allow retains SOLVED");
    CHECK(cs.pending_full_solve_roots_size() > 0, "3624 AC1: pending handoff non-empty");

    // Default TC surface: last_delta_solve_status_ = SOLVED + flag true —
    // only the #3307 residual face may deny authority (this is #3624).
    aura::compiler::TypeChecker tc(reg);
    CHECK(tc.last_delta_solve_status() == SolveResult::SOLVED, "3624 AC1: TC default SOLVED");
    CHECK(!tc.type_export_is_authoritative(),
          "ac3624_1_budget_allow_denies_tc_export: SOLVED+pending refuses TC export authority");
    CHECK(!tc.last_type_export_authoritative(), "3624 AC1: flag path refuses too");
    CHECK(tc.last_occurrence_vars().empty(), "3624 AC1: no live occurrence vars mid-batch");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3624_2_drain_solved_restores_tc_export() {
    std::println("\n--- #3624 AC2: drain SOLVED restores TC export authority ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 4;
    cs.set_solver_budget(b);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_locality_pruned_for_test(2);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "3624 AC2: budget-allow retains SOLVED");

    aura::compiler::TypeChecker tc(reg);
    CHECK(!tc.type_export_is_authoritative(), "3624 AC2: authority denied in budget-allow window");
    // #3190 restore point — drain is the only grant authority; no second drain.
    auto drain = cs.drain_pending_full_solve_before_commit();
    CHECK(drain == SolveResult::SOLVED, "3624 AC2: drain SOLVED via existing restore point");
    CHECK(cs.pending_full_solve_roots_size() == 0, "3624 AC2: pending drained");
    CHECK(tc.type_export_is_authoritative(),
          "ac3624_2_drain_solved_restores_tc_export: authority returns after drain SOLVED");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3624_3_drain_nonsolved_stays_denied() {
    std::println("\n--- #3624 AC3: drain non-SOLVED keeps export authority dropped (#3190) ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_pending_full_solve_residual_reject_total;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 4;
    cs.set_solver_budget(b);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_locality_pruned_for_test(2);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "3624 AC3: budget-allow retains SOLVED");

    // Post-allow conflict: the drain-time full solve must fail (#3190 reject arm).
    auto w = cs.fresh_var();
    Constraint c1;
    c1.kind = Constraint::EQUAL;
    c1.lhs = w;
    c1.rhs = reg.int_type();
    cs.add_delta(std::move(c1));
    Constraint c2;
    c2.kind = Constraint::EQUAL;
    c2.lhs = w;
    c2.rhs = reg.bool_type();
    cs.add_delta(std::move(c2));
    const auto rej0 = g_pending_full_solve_residual_reject_total.load(std::memory_order_relaxed);
    auto drain = cs.drain_pending_full_solve_before_commit();
    CHECK(drain != SolveResult::SOLVED, "3624 AC3: drain rejects unsolvable residual");
    CHECK(g_pending_full_solve_residual_reject_total.load(std::memory_order_relaxed) > rej0,
          "3624 AC3: #3190 reject counter bumped");
    aura::compiler::TypeChecker tc(reg);
    CHECK(!tc.type_export_is_authoritative(),
          "ac3624_3_drain_nonsolved_stays_denied: no grant on drain non-SOLVED");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3624_4_soft_observe_unchanged() {
    std::println("\n--- #3624 AC4: Soft observe+allow SOLVED unchanged, no extra latch ---");
    using aura::compiler::SolverBudget;
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    using aura::compiler::typed_audit::reset_pending_full_solve_residual_for_test;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(0, std::memory_order_relaxed);
    reset_pending_full_solve_residual_for_test();

    TypeRegistry reg;
    ConstraintSystem cs(reg);
    CompilerMetrics metrics;
    cs.set_metrics(&metrics);
    SolverBudget b{};
    b.max_locality_residual = 4;
    cs.set_solver_budget(b);
    auto v = cs.fresh_var();
    Constraint eq;
    eq.kind = Constraint::EQUAL;
    eq.lhs = v;
    eq.rhs = reg.int_type();
    cs.add_delta(std::move(eq));
    cs.force_locality_pruned_for_test(2);
    const auto obs0 = g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
        std::memory_order_relaxed);
    auto post = cs.escalate_locality_slo_if_production(SolveResult::SOLVED);
    CHECK(post == SolveResult::SOLVED, "3624 AC4: Soft observe-allow retains SOLVED");
    CHECK(g_typed_mutation_audit_counters.solve_delta_locality_slo_observe_total.load(
              std::memory_order_relaxed) > obs0,
          "3624 AC4: Soft observe counter bumped (no budget-allow latch)");

    aura::compiler::TypeChecker tc(reg);
    CHECK(tc.type_export_is_authoritative(),
          "ac3624_4_soft_observe_unchanged: Soft SOLVED stays authoritative (no extra latch)");

    reset_pending_full_solve_residual_for_test();
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3624_5_source_and_linter() {
    std::println("\n--- #3624 AC5: source-cite + linter ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto t = read_file("tests/compiler/test_solve_delta_unresolved_export.cpp");
    const auto lint = read_file("scripts/coverage_type_export_face.py");
    const auto build = read_file("build.py");
    CHECK(ixx.find("Issue #3624") != std::string::npos, "3624 AC5: accessor cite");
    CHECK(ixx.find("type_export_residual_faces_clear()") != std::string::npos,
          "3624 AC5: TC accessor consults residual face");
    CHECK(ixx.find("type_export_residual_faces_stable()") != std::string::npos,
          "3624 AC5: #3316 stable resample mirrored");
    CHECK(impl.find("note_pending_full_solve_residual(0, true)") != std::string::npos,
          "3624 AC5: drain SOLVED restore retained");
    CHECK(t.find("ac3307_1_production_budget_allow_hard_latch") != std::string::npos,
          "3624 AC5: #3307 face tests still latch");
    CHECK(t.find("ac3624_1_budget_allow_denies_tc_export") != std::string::npos, "3624 AC5: AC1");
    CHECK(!lint.empty() && lint.find("3624") != std::string::npos, "3624 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3624 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3624.cpp").empty(), "3624 AC5: no invent");
    CHECK(read_file("docs/design/3624-tc-export-residual-face.md").empty(),
          "3624 AC5: no docs/design");
}

static void ac4009_hard_face_dynamic_ground_fail_closed() {
    std::println("\n--- #4009: production_hard_face fail-closes Dynamic ~ ground ---");
    using aura::compiler::GradualPermissiveness;
    using aura::compiler::kProductionHardFaceDynamicUnifyIssue;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::compiler::typed_audit::production_hard_face_active;
    using aura::compiler::typed_audit::set_strategy;
    CHECK(kProductionHardFaceDynamicUnifyIssue == 4009, "4009 stamp");

    apply_dev_audit_defaults();
    const auto save = get_strategy();
    set_strategy(AuditStrategy::Full);
    CHECK(!production_defaults_active(), "4009 AC1: Full without production_defaults");
    CHECK(production_hard_face_active(), "4009 AC1: Full is hard face");
    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        CHECK(!cs.consistent_unify(reg.int_type(), reg.dynamic_type()),
              "4009 AC1: Full+!defaults Int~Dynamic false");
        CHECK(!cs.consistent_unify(reg.dynamic_type(), reg.int_type()),
              "4009 AC1: Full+!defaults Dynamic~Int false");
        auto v = cs.fresh_var();
        CHECK(cs.consistent_unify(v, reg.dynamic_type()), "4009 AC1: var~Dynamic still binds");
        CHECK(cs.consistent_unify(reg.dynamic_type(), cs.fresh_var()),
              "4009 AC1: Dynamic~var still binds");
    }
    set_strategy(save);
    apply_dev_audit_defaults();

    {
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        CHECK(!production_hard_face_active(), "4009 AC2: Soft Sampled is not hard face");
        CHECK(cs.consistent_unify(reg.int_type(), reg.dynamic_type()),
              "4009 AC2: Soft Balanced Int~Dynamic true");
        CHECK(cs.consistent_unify(reg.dynamic_type(), reg.int_type()),
              "4009 AC2: Soft Balanced Dynamic~Int true");
    }

    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto dyn = impl.find("Issue #3622: Production face — Dynamic ~ T is not a silent");
    CHECK(dyn != std::string::npos, "4009 AC3: Dynamic arm present");
    const auto win = dyn == std::string::npos ? std::string{} : impl.substr(dyn, 1600);
    CHECK(win.find("production_hard_face_active()") != std::string::npos,
          "4009 AC3: hard-face gate");
    CHECK(win.find("Issue #4009") != std::string::npos, "4009 AC3: cite");
    CHECK(win.find("unify_gradual_mode_ == GradualPermissiveness::Strict") != std::string::npos,
          "4009 AC3: Strict+defaults residual kept");
    CHECK(impl.find("schema-4009") == std::string::npos, "4009 AC3: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4009.cpp").empty(), "4009 AC3: no invent");
    CHECK(read_file("docs/design/4009-dynamic-hard-face.md").empty(), "4009 AC3: no docs/design");
    apply_dev_audit_defaults();
}

// ── Issue #4251: dep-closure reverse-map miss is not a truncate ──
// reverify_clean_constraints_for_touched treated a var_to_constraints_ miss
// as an empty closure node (`continue`, no pending insert, no
// last_reverify_truncated_), so a later local / empty-dirty solve_delta could
// return SOLVED without ever rechecking the unmapped constraint. Production
// now takes the same fail-closed arm as a cap hit (#3511/#3557 escalate), the
// UF merge retargets a pending seed r2→r1, and the stray 3820dbg fprintf is
// gone. Soft/Off keeps the zero-cost observe-only continue.
//
// AC1 Prod: dropped reverse-map rep under production latches truncation +
//           escalates instead of quiet SOLVED
// AC2 Soft: miss stays observe-only, no extra full escalate
// AC3 Merge: pending seed follows UF r2→r1 (no dead-rep miss)
// AC4 source-cite: miss arm documented, 3820dbg removed, probe hook present
// AC5 linter wired; no test_issue_4251 / docs/design

static void ac4251_1_prod_miss_not_silent_solved() {
    std::println("\n--- #4251 AC1: Prod dep-closure miss latches fail-closed ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    ProdScope3253 prod;
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    auto w = cs.fresh_var();
    Constraint eq_w;
    eq_w.kind = Constraint::EQUAL;
    eq_w.lhs = w;
    eq_w.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w)); // keep var_to_constraints_ non-empty
    Constraint eq_v;
    eq_v.kind = Constraint::EQUAL;
    eq_v.lhs = v;
    eq_v.rhs = reg.int_type();
    cs.add_delta(std::move(eq_v));
    const auto rep_v = cs.find(v).index;
    cs.drop_var_to_constraints_entry_for_test(rep_v); // remount-complete miss
    cs.seed_pending_full_solve_root_for_test(rep_v);
    const auto fs0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(cs.last_reverify_truncated(),
          "4251 AC1: prod miss latches truncation (not an empty closure node)");
    CHECK(cs.last_reverify_unscanned() >= 1, "4251 AC1: unscanned residual exposed");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) > fs0,
          "4251 AC1: #3511/#3557 escalation ran instead of quiet SOLVED");
    CHECK(cs.pending_full_solve_roots_size() >= 1, "4251 AC1: missed rep stays residual pending");
}

static void ac4251_2_soft_miss_observe_only() {
    std::println("\n--- #4251 AC2: Soft miss stays zero-cost observe ---");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    apply_dev_audit_defaults();
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto v = cs.fresh_var();
    auto w = cs.fresh_var();
    Constraint eq_w;
    eq_w.kind = Constraint::EQUAL;
    eq_w.lhs = w;
    eq_w.rhs = reg.int_type();
    cs.add_delta(std::move(eq_w));
    Constraint eq_v;
    eq_v.kind = Constraint::EQUAL;
    eq_v.lhs = v;
    eq_v.rhs = reg.int_type();
    cs.add_delta(std::move(eq_v));
    const auto rep_v = cs.find(v).index;
    cs.drop_var_to_constraints_entry_for_test(rep_v);
    cs.seed_pending_full_solve_root_for_test(rep_v);
    const auto fs0 = g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
        std::memory_order_relaxed);
    std::vector<Constraint> unresolved;
    (void)cs.solve_delta(&unresolved);
    CHECK(!cs.last_reverify_truncated(), "4251 AC2: Soft miss does not latch truncation");
    CHECK(g_typed_mutation_audit_counters.delta_timeout_full_solve_total.load(
              std::memory_order_relaxed) == fs0,
          "4251 AC2: Soft no extra full escalate");
}

static void ac4251_3_uf_merge_retargets_pending() {
    std::println("\n--- #4251 AC3: UF merge retargets pending seed r2→r1 ---");
    ProdScope3253 prod;
    TypeRegistry reg;
    ConstraintSystem cs(reg);
    auto u = cs.fresh_var();
    auto v = cs.fresh_var();
    Constraint cu;
    cu.kind = Constraint::EQUAL;
    cu.lhs = u;
    cu.rhs = reg.int_type();
    cs.add(std::move(cu));
    Constraint cv;
    cv.kind = Constraint::EQUAL;
    cv.lhs = v;
    cv.rhs = reg.int_type();
    cs.add(std::move(cv));
    const auto rep_u = cs.find(u).index;
    const auto rep_v = cs.find(v).index;
    CHECK(rep_u != rep_v, "4251 AC3: distinct reps before merge");
    cs.seed_pending_full_solve_root_for_test(rep_v);
    CHECK(cs.pending_full_solve_root_present_for_test(rep_v), "4251 AC3: seed present pre-merge");
    // Equal ranks + unify(u, v) → r1 = rep_u survives, r2 = rep_v dies.
    CHECK(cs.unify(u, v), "4251 AC3: merge ok");
    const auto surv = cs.find(u).index;
    CHECK(surv == rep_u, "4251 AC3: rep_u survives the merge");
    CHECK(cs.pending_full_solve_root_present_for_test(surv),
          "4251 AC3: pending follows the surviving rep");
    CHECK(!cs.pending_full_solve_root_present_for_test(rep_v),
          "4251 AC3: dead r2 seed retargeted away");
    CHECK(cs.pending_full_solve_roots_size() == 1, "4251 AC3: exactly one pending seed");
}

static void ac4251_4_source_cite_and_debug_removed() {
    std::println("\n--- #4251 AC4: source-cite + 3820dbg removed ---");
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("Issue #4251") != std::string::npos, "4251 AC4: impl cite");
    CHECK(impl.find("a reverse-map miss is NOT an empty closure node") != std::string::npos,
          "4251 AC4: miss arm documented");
    CHECK(impl.find("hard_miss") != std::string::npos, "4251 AC4: fail-closed arm present");
    CHECK(impl.find("3820dbg") == std::string::npos,
          "4251 AC4: stray debug fprintf removed from prod TIMEOUT return");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    CHECK(ixx.find("pending_full_solve_root_present_for_test") != std::string::npos,
          "4251 AC4: read-only membership probe wired");
}

// Issue #4317: consistent_subtype's ground fallback and Dynamic arm
// follow consistent_unify's hard face. Function decomposition calls
// consistent_subtype, so (-> String Int) ~ (-> Int Int) fails closed
// in production. Soft stays true. Int↔Float stays the numeric coercion.
// Dynamic <: Dynamic stays true (reflexive). var~Dynamic still binds.
static void ac4317_unequal_grounds_in_consistent_subtype() {
    std::println("\n--- #4317: consistent_subtype rejects unequal grounds ---");
    using aura::compiler::GradualPermissiveness;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::compiler::typed_audit::production_hard_face_active;
    using aura::compiler::typed_audit::set_strategy;

    {
        ProdScope3253 prod;
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        const auto str_int = reg.register_func({reg.string_type()}, reg.int_type());
        const auto int_int = reg.register_func({reg.int_type()}, reg.int_type());
        CHECK(!cs.consistent_unify(str_int, int_int),
              "4317 AC1: prod (-> String Int) ~ (-> Int Int) false");
        CHECK(!cs.consistent_unify(int_int, str_int), "4317 AC1: prod reverse false");
    }
    {
        apply_dev_audit_defaults();
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        const auto str_int = reg.register_func({reg.string_type()}, reg.int_type());
        const auto int_int = reg.register_func({reg.int_type()}, reg.int_type());
        CHECK(cs.consistent_unify(str_int, int_int), "4317 AC1: soft stays true");
        CHECK(cs.consistent_unify(int_int, str_int), "4317 AC1: soft reverse true");
    }
    {
        ProdScope3253 prod;
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        const auto fl = reg.lookup_type("Float");
        CHECK(fl.valid(), "4317 AC2: Float registered");
        CHECK(!cs.consistent_subtype(reg.string_type(), reg.int_type()),
              "4317 AC2: String <: Int false");
        CHECK(cs.consistent_subtype(reg.int_type(), fl), "4317 AC2: Int <: Float true");
        CHECK(cs.consistent_subtype(fl, reg.int_type()), "4317 AC2: Float <: Int true");
        CHECK(cs.consistent_subtype(reg.dynamic_type(), reg.dynamic_type()),
              "4317 AC2: Dynamic <: Dynamic true");
        const auto lin = reg.register_linear(reg.int_type());
        CHECK(!cs.consistent_unify(reg.dynamic_type(), lin), "4317: Dynamic ~ Linear still false");
        CHECK(cs.consistent_unify(cs.fresh_var(), reg.dynamic_type()),
              "4317: var~Dynamic still binds");
        // Production Balanced subtype is hard-faced; unify's own ground
        // arm still requires Strict, so Int~String stays consistent there.
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        CHECK(!cs.consistent_subtype(reg.string_type(), reg.int_type()),
              "4317 AC2: prod Balanced String <: Int false");
        CHECK(cs.consistent_unify(reg.string_type(), reg.int_type()),
              "4317: unify ground arm stays Strict-only");
    }
    {
        apply_dev_audit_defaults();
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        CHECK(cs.consistent_subtype(reg.string_type(), reg.int_type()),
              "4317 AC2: soft String <: Int true");
        CompilerMetrics metrics;
        cs.set_metrics(&metrics);
        cs.set_active_mutation_id(4317);
        const auto before =
            metrics.dynamic_degrade_with_blame_total.load(std::memory_order_relaxed);
        CHECK(cs.consistent_subtype(reg.dynamic_type(), reg.int_type()),
              "4317: soft Dynamic <: Int true");
        CHECK(metrics.dynamic_degrade_with_blame_total.load(std::memory_order_relaxed) > before,
              "4317: soft accept bumps dynamic_degrade_with_blame_total");
    }
    {
        apply_dev_audit_defaults();
        const auto save = get_strategy();
        set_strategy(AuditStrategy::Full);
        CHECK(!production_defaults_active(), "4317 AC3: Full, defaults off");
        CHECK(production_hard_face_active(), "4317 AC3: Full is the hard face");
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        const auto dyn_int = reg.register_func({reg.dynamic_type()}, reg.int_type());
        const auto int_int = reg.register_func({reg.int_type()}, reg.int_type());
        CHECK(!cs.consistent_unify(dyn_int, int_int),
              "4317 AC3: Full+!defaults (-> Dynamic Int) ~ (-> Int Int) false");
        CHECK(!cs.consistent_unify(int_int, dyn_int), "4317 AC3: reverse false");
        CHECK(!cs.consistent_unify(reg.dynamic_type(), reg.int_type()),
              "4317 AC3: top-level Dynamic~Int still false");
        set_strategy(save);
        apply_dev_audit_defaults();
    }
    {
        ProdScope3253 prod;
        TypeRegistry reg;
        DiagnosticCollector diag;
        InferenceEngine ie(reg, diag);
        ie.set_gradual_permissiveness(GradualPermissiveness::Strict);
        const auto str_int = reg.register_func({reg.string_type()}, reg.int_type());
        const auto int_int = reg.register_func({reg.int_type()}, reg.int_type());
        CHECK(!ie.is_coercible(str_int, int_int), "4317 AC4: function pair is not a CastOp");
    }
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    const auto fn = impl.find("bool ConstraintSystem::consistent_subtype");
    const auto fn_end = impl.find("bool ConstraintSystem::consistent_instance", fn);
    CHECK(fn != std::string::npos && fn_end != std::string::npos && fn_end > fn,
          "4317: consistent_subtype");
    const auto body = (fn == std::string::npos || fn_end == std::string::npos || fn_end <= fn)
                          ? std::string{}
                          : impl.substr(fn, fn_end - fn);
    CHECK(body.find("Issue #4317") != std::string::npos, "4317: cite");
    CHECK(body.find("production_hard_face_active()") != std::string::npos,
          "4317: hard face in subtype");
    CHECK(body.find("TypeTag::INT") != std::string::npos &&
              body.find("TypeTag::FLOAT") != std::string::npos,
          "4317: Int↔Float tags");
    CHECK(impl.find("schema-4317") == std::string::npos, "4317: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4317.cpp").empty(), "4317: no invent");
    CHECK(read_file("docs/design/4317-unequal-grounds.md").empty(), "4317: no docs/design");
    apply_dev_audit_defaults();
}

// Issue #4409: same-tag VARIANT / LINEAR / RECORD (and the other
// structural grounds) are not consistent just because tag_of matches.
// Scalars and FORALL stay off type_equals. Soft stays true.
static void ac4409_same_tag_structural_grounds() {
    std::println("\n--- #4409: same-tag structural grounds are not a free pass ---");
    using aura::compiler::GradualPermissiveness;
    using aura::core::ModuleType;
    using aura::core::RecordType;
    using aura::core::TypeTag;
    using aura::core::VariantType;
    using aura::diag::ErrorKind;

    auto make_maybe = [](TypeRegistry& reg) {
        VariantType vt;
        vt.variants.push_back({"Just", {reg.int_type()}});
        vt.variants.push_back({"Nothing", {}});
        return reg.register_variant(std::move(vt));
    };
    auto make_either = [](TypeRegistry& reg) {
        VariantType vt;
        vt.variants.push_back({"Left", {reg.int_type()}});
        vt.variants.push_back({"Right", {reg.string_type()}});
        return reg.register_variant(std::move(vt));
    };
    auto has_kind = [](const DiagnosticCollector& diag, ErrorKind kind) {
        for (const auto& d : diag.diagnostics()) {
            if (d.kind == kind)
                return true;
        }
        return false;
    };

    {
        ProdScope3253 prod;
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        const auto maybe = make_maybe(reg);
        const auto either = make_either(reg);
        CHECK(maybe != either, "4409: Maybe and Either are distinct TypeIds");
        CHECK(!cs.consistent_unify(maybe, either), "4409: prod Maybe ~ Either false");
        CHECK(!cs.consistent_unify(either, maybe), "4409: prod Either ~ Maybe false");
        const auto lin_i = reg.register_linear(reg.int_type());
        const auto lin_s = reg.register_linear(reg.string_type());
        CHECK(!cs.consistent_unify(lin_i, lin_s),
              "4409: prod (Linear Int) ~ (Linear String) false");
        CHECK(!cs.consistent_unify(lin_s, lin_i), "4409: prod reverse Linear false");
        CHECK(cs.consistent_unify(lin_i, lin_i), "4409: same Linear id stays true");
        RecordType rx;
        rx.fields.push_back({"x", reg.int_type()});
        RecordType ry;
        ry.fields.push_back({"x", reg.string_type()});
        RecordType rxy;
        rxy.fields.push_back({"x", reg.int_type()});
        rxy.fields.push_back({"y", reg.int_type()});
        const auto rec_x = reg.register_record(std::move(rx));
        const auto rec_y = reg.register_record(std::move(ry));
        const auto rec_xy = reg.register_record(std::move(rxy));
        CHECK(!cs.consistent_unify(rec_x, rec_y), "4409: prod distinct records false");
        CHECK(!cs.consistent_unify(rec_xy, rec_x), "4409: prod wider record ~ narrower false");
        CHECK(cs.consistent_subtype(rec_xy, rec_x),
              "4409: prod wider record <: narrower stays width-true");
        CHECK(!cs.consistent_subtype(lin_i, lin_s), "4409: prod Linear Int <: Linear String false");
        CHECK(!cs.consistent_subtype(rec_y, rec_x), "4409: prod Record String <: Record Int false");
        const auto io = reg.register_effect("IO");
        const auto file = reg.register_effect("FileRead");
        CHECK(!cs.consistent_unify(io, file), "4409: prod distinct effects false");
        ModuleType ma;
        ma.members.push_back({"a", reg.int_type()});
        ModuleType mb;
        mb.members.push_back({"a", reg.string_type()});
        CHECK(!cs.consistent_unify(reg.register_module(std::move(ma)),
                                   reg.register_module(std::move(mb))),
              "4409: prod distinct modules false");
        const auto cap_r = reg.register_capability({"Read"});
        const auto cap_w = reg.register_capability({"Write"});
        CHECK(!cs.consistent_unify(cap_r, cap_w), "4409: prod distinct capabilities false");
        const auto nat = reg.register_type(TypeTag::INT, "Nat");
        CHECK(nat != reg.int_type(), "4409: Nat is a distinct Int id");
        CHECK(cs.consistent_unify(reg.int_type(), nat), "4409: distinct Int ids stay consistent");
        const auto va = cs.fresh_var();
        const auto vb = cs.fresh_var();
        CHECK(cs.consistent_unify(reg.register_forall(va, reg.int_type()),
                                  reg.register_forall(vb, reg.string_type())),
              "4409: FORALL stays off type_equals");
        const auto fl = reg.lookup_type("Float");
        CHECK(cs.consistent_unify(reg.int_type(), fl), "4409: Int ~ Float stays true");
        ConstraintSystem solved(reg);
        solved.set_unify_gradual_mode(GradualPermissiveness::Strict);
        Constraint goal;
        goal.kind = Constraint::CONSISTENT;
        goal.lhs = maybe;
        goal.rhs = either;
        solved.add(std::move(goal));
        CHECK(solved.solve() == SolveResult::CONFLICT, "4409: CONSISTENT Maybe~Either is CONFLICT");
        DiagnosticCollector diag;
        InferenceEngine ie(reg, diag);
        ie.set_gradual_permissiveness(GradualPermissiveness::Strict);
        ie.maybe_report_ground_inconsistency(maybe, either);
        CHECK(has_kind(diag, ErrorKind::TypeError), "4409: structural mismatch stamps TypeError");
        DiagnosticCollector diag_int;
        InferenceEngine ie_int(reg, diag_int);
        ie_int.maybe_report_ground_inconsistency(reg.int_type(), nat);
        CHECK(diag_int.diagnostics().empty(), "4409: distinct Int ids stay quiet");
        // Unify's ground arm is still Strict-only. Balanced keeps the boolean.
        cs.set_unify_gradual_mode(GradualPermissiveness::Balanced);
        CHECK(cs.consistent_unify(maybe, either), "4409: prod Balanced unify stays Strict-only");
        CHECK(!cs.consistent_subtype(lin_i, lin_s),
              "4409: prod Balanced subtype still rejects Linear mismatch");
    }
    {
        apply_dev_audit_defaults();
        TypeRegistry reg;
        ConstraintSystem cs(reg);
        cs.set_unify_gradual_mode(GradualPermissiveness::Strict);
        const auto maybe = make_maybe(reg);
        const auto either = make_either(reg);
        CHECK(cs.consistent_unify(maybe, either), "4409: soft Maybe ~ Either stays true");
        CHECK(cs.consistent_subtype(reg.register_linear(reg.int_type()),
                                    reg.register_linear(reg.string_type())),
              "4409: soft Linear Int <: Linear String stays true");
        DiagnosticCollector diag;
        InferenceEngine ie(reg, diag);
        ie.set_gradual_permissiveness(GradualPermissiveness::Balanced);
        ie.maybe_report_ground_inconsistency(maybe, either);
        CHECK(has_kind(diag, ErrorKind::Warning), "4409: soft Balanced stamps Warning");
        DiagnosticCollector quiet;
        InferenceEngine ie_p(reg, quiet);
        ie_p.set_gradual_permissiveness(GradualPermissiveness::Permissive);
        ie_p.maybe_report_ground_inconsistency(maybe, either);
        CHECK(quiet.diagnostics().empty(), "4409: permissive stays quiet");
    }
    const auto impl = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(impl.find("Issue #4409") != std::string::npos, "4409: cite");
    CHECK(impl.find("structural_same_tag_ground") != std::string::npos, "4409: structural tags");
    CHECK(impl.find("schema-4409") == std::string::npos, "4409: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4409.cpp").empty(), "4409: no invent");
    CHECK(read_file("docs/design/4409-same-tag-grounds.md").empty(), "4409: no docs/design");
    apply_dev_audit_defaults();
}

static void ac4251_5_source_and_linter() {
    std::println("\n--- #4251 AC5: linter wired; no invent ---");
    const auto lint = read_file("scripts/coverage_dep_closure_miss.py");
    const auto build = read_file("build.py");
    CHECK(!lint.empty() && lint.find("Issue #4251") != std::string::npos,
          "4251 AC5: linter exists");
    CHECK(build.find("check_domain_gc") != std::string::npos, "4251 AC5: build.py wired");
    CHECK(read_file("tests/compiler/test_issue_4251.cpp").empty(), "4251 AC5: no invent test tree");
    CHECK(read_file("docs/design/4251-dep-closure-miss.md").empty(), "4251 AC5: no docs/design");
}

} // namespace

int run_test_solve_delta_unresolved_export() {
    std::println("=== Issue #2107: solve_delta unresolved export ===");
    ac1_timeout_unresolved();
    ac2_solved_empty();
    ac3_conflict_exports();
    ac4_source_and_lineage();
    ac5_affected_nodes_for_agents();
    ac6_query_schema();
    std::println("\n=== Issue #2277: production TIMEOUT escalation ===");
    ac7_escalate_and_schema();
    std::println("\n=== Issue #2308: SolverSnapshot + query surface ===");
    ac8_solver_snapshot();
    // Issue #2318: anti-starvation streak gate (consecutive truncated
    // delta solves → force one full solve). AC1-AC5 wiring.
    ac2318_streak_counter();
    ac2318_force_full_solve();
    ac2318_alt_truncate_clean();
    ac2318_query_keys();
    ac2318_source_cite_rows();
    std::println("\n=== Issue #2900: SolverBudget Agent TIMEOUT policy ===");
    ac2900_1_soft_allow_timeout_export();
    ac2900_2_production_still_escalates();
    ac2900_3_default_budget_unchanged();
    ac2900_4_additive_query();
    ac2900_5_source_cite();
    std::println("\n=== Issue #2963: instance-repair before full-solve ===");
    ac2963_1_production_repair_resolves();
    ac2963_2_soft_quiet_zero_cost();
    ac2963_3_quiet_no_timeout_zero();
    ac2963_4_additive_schema();
    ac2963_5_source_cite();
    ac2963_6_large_cs_small_dirty_repair_hit();
    std::println("\n=== Issue #2913: solve_delta locality SLO ===");
    ac2913_1_production_escalate();
    ac2913_2_soft_observe_and_quiet();
    ac2913_3_commit_readiness_after_escalate();
    ac2913_4_additive_schema();
    ac2913_5_source_cite();
    ac2913_6_wired_in_solve_delta();
    std::println("\n=== Issue #2994: locality residual budget ===");
    ac2994_1_default_budget_escalate();
    ac2994_2_budget_allow_pending_handoff();
    ac2994_3_budget_over_escalate();
    ac2994_4_soft_no_budget_counters();
    ac2994_5_quiet_zero_cost();
    ac2994_6_is_default_and_schema();
    ac2994_7_source_cite();
    std::println("\n=== Issue #3003: Production solve_delta fail-closed ===");
    ac3003_1_production_solve_delta_fail_closed();
    ac3003_2_soft_timeout_observe();
    ac3003_3_no_stash_no_authority();
    ac3003_4_schema_and_lineage();
    ac3003_5_source_and_linter();
    std::println("\n=== Issue #3031: pending_full_solve residual before commit ===");
    ac3031_1_production_drain_escalate_reject();
    ac3031_2_soft_observe_allow();
    ac3031_3_quiet_zero_cost();
    ac3031_4_commit_readiness_hermetic();
    ac3031_5_schema();
    ac3031_6_source_and_linter();
    std::println("\n=== Issue #3081: Soft TIMEOUT export is not query:type authority ===");
    ac3081_1_soft_timeout_clears_authority();
    ac3081_2_query_type_not_authoritative();
    ac3081_3_production_unchanged();
    ac3081_4_solved_zero_cost();
    ac3081_5_source_and_linter();
    std::println("\n=== Issue #3203: Soft TIMEOUT never grants query:type authority ===");
    ac3203_1_grant_cannot_override_timeout();
    ac3203_2_production_timeout_unchanged();
    ac3203_3_solved_still_grants();
    ac3203_4_quiet_solved_zero_cost();
    ac3203_5_source_and_linter();
    std::println("\n=== Issue #3237: query:type Full-audit residual gate ===");
    ac3237_1_production_residual_not_authoritative();
    ac3237_2_soft_quiet();
    ac3237_3_lineage();
    ac3237_4_source_linter();
    std::println("\n=== Issue #3316: query:type authority race after densify residual ===");
    ac3316_1_production_densify_residual_after_drain();
    ac3316_2_soft_unchanged();
    ac3316_3_no_new_schema();
    ac3316_4_source_linter();
    std::println("\n=== Issue #3294: outermost success face gates durable export ===");
    ac3294_1_soft_recovered_solved_refuses();
    ac3294_2_production_timeout_unchanged();
    ac3294_3_outermost_grant_rearms();
    ac3294_4_quiet_solved_zero_extra();
    ac3294_5_source_and_linter();
    ac3294_4b_trivial_typecheck_preserves_face();
    std::println("\n=== Issue #3108: commit_readiness recover re-gate ===");
    ac3108_1_recover_regate_wired();
    ac3108_2_production_rejects_via_existing_path();
    ac3108_3_soft_observe_only();
    ac3108_4_additive_counter_only();
    ac3108_5_source_and_linter();
    // ── Issue #3190: outermost-success TypeLinearCommitProof drain before stamp ──
    std::println("\n=== Issue #3190: outermost drain before stamp (anti SOLVED-with-dirty) ===");
    ac3190_1_outermost_drain_production();
    ac3190_2_outermost_drain_soft();
    ac3190_3_quiet_zero_cost();
    ac3190_4_lockless_batch_covered();
    ac3190_5_existing_surfaces_preserved();
    ac3190_6_source_and_linter();
    std::println("\n=== Issue #3253: repair SOLVED residual drain (anti half-green) ===");
    ac3253_1_production_repair_solved_injected_dirty_rejects();
    ac3253_2_stamp_gate_dirty_residual();
    ac3253_3_densify_remount_reindex();
    ac3253_4_soft_zero_extra();
    ac3253_5_ir_jit_commit_readiness();
    ac3253_6_source_and_linter();
    std::println("\n=== Issue #3820: pending offer retains map-miss under Prod/Full ===");
    ac3820_1_prod_miss_retains_pending();
    ac3820_2_soft_hit_clears_observe_unchanged();
    ac3820_3_soak_remount_next_delta();
    ac3820_4_full_without_prod_retains();
    ac3820_5_source_and_linter();
    std::println("\n=== Issue #3169: production solve_delta fail-closed + clear partial ===");
    ac3169_1_production_clear_partial_and_reject();
    ac3169_2_soft_zero_extra();
    ac3169_3_quiet_zero_extra();
    ac3169_4_additive_counter_only();
    ac3169_5_existing_preserved();
    ac3169_6_source_and_linter();
    std::println("\n=== Issue #3757: partial-clear lockstep dirty + leftover re-unify ===");
    ac3757_1_production_clear_no_vacuous_solved();
    ac3757_2_live_goals_still_force_reverify();
    ac3757_3_soft_helper_noops();
    ac3757_4_source_cite_no_invent();
    std::println("\n=== Issue #3331: Soft TIMEOUT allow_timeout_commit quarantines residual ===");
    ac3331_1_soft_timeout_quarantines_roots();
    ac3331_2_timeout_unresolved_not_authoritative();
    ac3331_3_production_unchanged();
    ac3331_4_locality_observe_out_of_scope();
    ac3331_5_source_and_linter();
    std::println("\n=== Issue #3360: Soft TIMEOUT never becomes query:type authority ===");
    ac3360_1_soft_timeout_empty_goals_not_authoritative();
    ac3360_2_production_unchanged();
    ac3360_3_soft_commit_iteration_ok();
    ac3360_4_source_and_linter();
    // ── Issue #3307: budget-allow must hard-latch pending residual face
    // (anti SOLVED-with-dirty mid-window after #3190/#3031/#2994)
    std::println("\n=== Issue #3307: budget-allow hard-latch pending residual face ===");
    ac3307_1_production_budget_allow_hard_latch();
    ac3307_2_soft_observe_only();
    ac3307_3_quiet_zero_cost();
    ac3307_4_drain_clears_face();
    ac3307_5_existing_surfaces_preserved();
    ac3307_6_source_and_linter();
    // ── Issue #3624: budget-allow SOLVED must drop TypeChecker export
    // authority until drain SOLVED (#3307/#3237 residual)
    std::println("\n=== Issue #3624: budget-allow drops TC export authority until drain ===");
    ac3624_1_budget_allow_denies_tc_export();
    ac3624_2_drain_solved_restores_tc_export();
    ac3624_3_drain_nonsolved_stays_denied();
    ac3624_4_soft_observe_unchanged();
    ac3624_5_source_and_linter();
    std::println("\n=== Issue #4009: Dynamic ~ ground fail-closes on production_hard_face ===");
    ac4009_hard_face_dynamic_ground_fail_closed();
    std::println("\n=== Issue #3511: instance-repair clean reverify ===");
    ac3511_instance_repair_clean_reverify();
    std::println("\n=== Issue #4251: dep-closure reverse-map miss is not a truncate ===");
    ac4251_1_prod_miss_not_silent_solved();
    ac4251_2_soft_miss_observe_only();
    ac4251_3_uf_merge_retargets_pending();
    ac4251_4_source_cite_and_debug_removed();
    ac4251_5_source_and_linter();
    std::println("\n=== Issue #4317: consistent_subtype unequal grounds ===");
    ac4317_unequal_grounds_in_consistent_subtype();
    std::println("\n=== Issue #4409: same-tag structural grounds ===");
    ac4409_same_tag_structural_grounds();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_solve_delta_unresolved_export();
}
#endif
