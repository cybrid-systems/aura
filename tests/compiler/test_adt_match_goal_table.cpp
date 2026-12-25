// @category: unit
// @reason: Issue #2564 — ADT match exhaustiveness goal table + delta
//          reverify roots for Soft delta fidelity. Issue #3005 extends
//          the same suite: dirty-cone seed + Production no Dynamic slide.
//          Issue #3045: under-mark cone-force on variant add / arm delete.
//
//   AC1: note goals + invalidate by ADT → reverify roots; Soft recheck path
//   AC2: no ADT/match mutation → zero invalidate / reverify-root counters
//   AC3: table size capped (AURA_ADT_GOAL_TABLE_CAP / default 256)
//   AC4: additive schema-adt-goal-table-wired-compat + source-cite
//   AC5: #2223/#2264 hard-gate + match_sites_present remain authoritative

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h" // Issue #3317: production_defaults toggle

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.dirty_propagation;
import aura.compiler.value;
import aura.core;
import aura.core.ast;
import aura.core.type;
import aura.diag;
import aura.parser.parser;

namespace {

using aura::compiler::AdtMatchGoal;
using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::ConstraintSystem;
using aura::compiler::kAdtExhaustCommitRecheckIssue;
using aura::compiler::kAdtExhaustCompleteSeedIssue;
using aura::compiler::kAdtExhaustOutermostRecheckIssue;
using aura::compiler::kAdtExhaustReplaceTypeConeIssue;
using aura::compiler::recheck_all_live_adt_exhaust_before_proof;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::TypeRegistry;
using aura::test::g_failed;
using aura::test::g_passed;

struct UnitCs {
    TypeRegistry reg;
    ConstraintSystem cs;
    CompilerMetrics m;
    UnitCs()
        : cs(reg) {
        cs.set_metrics(&m);
    }
};

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// ── AC1: note + invalidate → reverify roots ──
static void ac1_note_invalidate_reverify() {
    std::println("\n--- #2564 AC1: note goals + invalidate → reverify roots ---");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.note_adt_match_goal(/*match_node=*/10, /*adt_type_id=*/42, /*hash=*/0xabc);
    u.cs.note_adt_match_goal(/*match_node=*/11, /*adt_type_id=*/42, /*hash=*/0xdef);
    u.cs.note_adt_match_goal(/*match_node=*/12, /*adt_type_id=*/99, /*hash=*/1);
    CHECK(u.cs.adt_match_goals_size() == 3, "AC1: three goals noted");
    CHECK(u.m.adt_goal_note_total.load() == 3, "AC1: note_total == 3");

    // Upsert same match_node
    u.cs.note_adt_match_goal(10, 42, 0x111);
    CHECK(u.cs.adt_match_goals_size() == 3, "AC1: upsert does not grow table");
    CHECK(u.cs.adt_match_goals_for_test()[0].covered_variants_hash == 0x111 ||
              u.cs.adt_match_goals_for_test()[1].covered_variants_hash == 0x111 ||
              u.cs.adt_match_goals_for_test()[2].covered_variants_hash == 0x111,
          "AC1: upsert updates hash");

    const auto n = u.cs.invalidate_adt_goals_for(42);
    CHECK(n == 2, "AC1: invalidate drops 2 goals for adt 42");
    CHECK(u.cs.adt_match_goals_size() == 1, "AC1: one goal remains (adt 99)");
    CHECK(u.cs.adt_reverify_roots_size() == 2, "AC1: two reverify roots");

    auto roots = u.cs.drain_adt_reverify_roots();
    CHECK(roots.size() == 2, "AC1: drain returns 2 roots");
    CHECK(u.cs.adt_reverify_roots_size() == 0, "AC1: drain clears roots");

    // Source wiring
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("note_adt_match_goal") != std::string::npos, "AC1: note wired in impl");
    CHECK(tci.find("invalidate_adt_goals_for") != std::string::npos ||
              tci.find("g_adt_reverify_pending_tls") != std::string::npos,
          "AC1: invalidate / pending reverify path");
    CHECK(tci.find("drain_adt_reverify_roots") != std::string::npos, "AC1: drain in partial path");
    CHECK(tci.find("absorb_pending_adt_reverify_roots") != std::string::npos, "AC1: absorb TLS");
}

// ── AC2: empty → zero ──
static void ac2_zero_work() {
    std::println("\n--- #2564 AC2: no goals → zero invalidate ---");
    UnitCs u;
    CHECK(u.cs.adt_match_goals_size() == 0, "AC2: empty table");
    CHECK(u.cs.invalidate_adt_goals_for(1) == 0, "AC2: invalidate empty → 0");
    CHECK(u.cs.adt_reverify_roots_size() == 0, "AC2: no roots");
    CHECK(u.m.adt_goal_invalidate_total.load() == 0, "AC2: invalidate counter 0");
    CHECK(u.m.adt_reverify_root_total.load() == 0, "AC2: reverify counter 0");
    auto roots = u.cs.drain_adt_reverify_roots();
    CHECK(roots.empty(), "AC2: drain empty");
}

// ── AC3: cap ──
static void ac3_cap() {
    std::println("\n--- #2564 AC3: table size capped ---");
    const auto cap = ConstraintSystem::adt_goal_table_cap();
    CHECK(cap >= 1, "AC3: cap >= 1");
    CHECK(cap <= 1'000'000, "AC3: cap sane");

    UnitCs u;
    // Force small cap via env is process-static after first call — test drop path
    // by overflowing default if we fill past size... better test: fill many and
    // ensure size never exceeds cap.
    const auto n = std::min(cap + 5, cap + 5);
    for (std::size_t i = 1; i <= n; ++i)
        u.cs.note_adt_match_goal(static_cast<std::uint32_t>(i), 1, i);
    CHECK(u.cs.adt_match_goals_size() <= cap, "AC3: size <= cap");
    if (n > cap)
        CHECK(u.m.adt_goal_cap_drop_total.load() > 0, "AC3: cap drop when overflow");

    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("AURA_ADT_GOAL_TABLE_CAP") != std::string::npos, "AC3: env cap");
    CHECK(tci.find("adt_goal_cap_drop_total") != std::string::npos, "AC3: cap drop counter");
}

// ── AC4: schema ──
static void ac4_schema() {
    std::println("\n--- #2564 AC4: schema-adt-goal-table-wired-compat + source-cite ---");
    const auto tixx = read_file("src/compiler/type_checker.ixx");
    CHECK(tixx.find("AdtMatchGoal") != std::string::npos, "AC4: AdtMatchGoal struct");
    CHECK(tixx.find("note_adt_match_goal") != std::string::npos, "AC4: note API");
    CHECK(tixx.find("invalidate_adt_goals_for") != std::string::npos, "AC4: invalidate API");
    CHECK(tixx.find("#2564") != std::string::npos, "AC4: cites #2564");

    const auto om = read_file("src/compiler/observability_metrics.h");
    CHECK(om.find("adt_goal_invalidate_total") != std::string::npos, "AC4: metrics");
    CHECK(om.find("adt_reverify_root_total") != std::string::npos, "AC4: reverify metric");

    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-adt-goal-table-wired-compat") != std::string::npos,
          "AC4: schema-adt-goal-table-wired-compat");
    CHECK(q.find("adt-goal-table-size") != std::string::npos, "AC4: table-size key");
    CHECK(q.find("adt-goal-invalidate-total") != std::string::npos, "AC4: invalidate key");
    CHECK(q.find("adt-reverify-root-total") != std::string::npos, "AC4: reverify key");

    CompilerService cs;
    CHECK(href(cs, "schema-adt-goal-table-wired-compat") == 2564,
          "AC4: live schema-adt-goal-table-wired-compat");
    CHECK(href(cs, "adt-goal-table-wired") == 1, "AC4: wired");
    CHECK(href(cs, "adt-goal-invalidate-total") >= 0, "AC4: invalidate queryable");
    CHECK(href(cs, "adt-reverify-root-total") >= 0, "AC4: reverify queryable");
    CHECK(href(cs, "adt-goal-table-size") >= 0, "AC4: table size queryable");
}

// ── AC5: hard-gate retained ──
static void ac5_hard_gate_retained() {
    std::println("\n--- #2564 AC5: #2223/#2264 hard-gate retained ---");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(aud.find("adt_exhaustiveness_hard_gate_wired") != std::string::npos ||
              aud.find("adt_invariant_fail") != std::string::npos,
          "AC5: ADT invariant counters present");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("match_sites") != std::string::npos ||
              emb.find("match_sites_present") != std::string::npos,
          "AC5: match_sites force audit retained");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("check_match_exhaustiveness") != std::string::npos,
          "AC5: exhaustiveness check retained");
    CHECK(tci.find("invalidate_match_exhaust_for_adt_type") != std::string::npos,
          "AC5: existing invalidate retained");
    // Goal path does not remove hard-gate
    CHECK(read_file("tests/compiler/test_adt_hard_gate_exhaustiveness.cpp").size() > 0 ||
              read_file("tests/compiler/test_adt_exhaustiveness_audit.cpp").size() > 0,
          "AC5: existing ADT hard-gate tests still present");
}

// ── Issue #3005: dirty cone + Production no Dynamic slide ──
// AC1: variant invalidate + pattern seed → reverify roots + dirty-type seed
// AC2: Production unproven / via_dynamic → reject path (no Dynamic slide)
// AC3: Soft observe only
// AC4: Quiet empty → zero seed / zero roots
// AC5: schema-adt-exhaust-dirty-cone-wired-compat + #2564/#2288/#2219/#2939 lineage
// AC6: linter + no test_issue_3005 / no docs/design

static void ac3005_1_cone_seed() {
    std::println("\n--- #3005 AC1: invalidate + pattern seed → cone roots ---");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.note_adt_match_goal(10, 42, 0xabc);
    u.cs.note_adt_match_goal(11, 42, 0xdef);
    CHECK(u.cs.invalidate_adt_goals_for(42) == 2, "3005 AC1: invalidate 2");
    CHECK(u.cs.adt_reverify_roots_size() == 2, "3005 AC1: two reverify roots");
    const std::vector<std::uint32_t> extra{11, 99};
    const auto seeded = u.cs.seed_adt_reverify_from_match_nodes(extra);
    CHECK(seeded == 1, "3005 AC1: pattern seed inserts new match only");
    CHECK(u.cs.adt_reverify_roots_size() == 3, "3005 AC1: 11+10+99");
    u.cs.note_adt_exhaust_dirty_type(42);
    CHECK(u.cs.pending_full_solve_roots_size() >= 1 || !u.cs.touched_roots().empty(),
          "3005 AC1: dirty-type seeds solve_delta touched/pending");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("seed_adt_reverify_from_match_nodes") != std::string::npos,
          "3005 AC1: pattern seed wired");
    CHECK(tci.find("note_adt_exhaust_dirty_type") != std::string::npos,
          "3005 AC1: solve_delta dirty-type seed");
    CHECK(tci.find("adt_exhaust_cone_seed_total") != std::string::npos,
          "3005 AC1: cone-seed counter");
    CHECK(tci.find("kAdtExhaustDirtyConeIssue") != std::string::npos ||
              tci.find("#3005") != std::string::npos,
          "3005 AC1: cites #3005");
}

static void ac3005_2_production_no_dynamic() {
    std::println("\n--- #3005 AC2: Production no Dynamic slide ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    const auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(tci.find("via_dynamic") != std::string::npos, "3005 AC2: via_dynamic stamped");
    CHECK(tci.find("adt_exhaust_production_reject_total") != std::string::npos,
          "3005 AC2: production reject counter");
    CHECK(tci.find("adt_exhaust_dynamic_slide_prevented_total") != std::string::npos,
          "3005 AC2: Dynamic-slide prevented");
    CHECK(tci.find("last_type_export_authoritative_ = false") != std::string::npos,
          "3005 AC2: Production fail-closed authority");
    CHECK(ev.find("via_dynamic") != std::string::npos, "3005 AC2: hard-gate / audit via_dynamic");
    CHECK(ev.find("exhaustiveness unproven (Dynamic subject)") != std::string::npos,
          "3005 AC2: hard-gate Dynamic message");
    CHECK(read_file("src/compiler/type_checker.ixx").find("via_dynamic") != std::string::npos,
          "3005 AC2: result field");
}

static void ac3005_3_soft_observe() {
    std::println("\n--- #3005 AC3: Soft observe only ---");
    UnitCs u;
    u.cs.note_adt_match_goal(7, 1, 1);
    (void)u.cs.invalidate_adt_goals_for(1);
    CHECK(u.cs.adt_reverify_roots_size() == 1, "3005 AC3: Soft still seeds roots");
    CHECK(u.m.adt_exhaust_production_reject_total.load() == 0,
          "3005 AC3: no production reject on unit CS");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("adt_exhaust_soft_observe_total") != std::string::npos,
          "3005 AC3: Soft observe counter");
    CHECK(tci.find("production_defaults_active()") != std::string::npos,
          "3005 AC3: Production vs Soft branch");
}

static void ac3005_4_quiet_empty() {
    std::println("\n--- #3005 AC4: Quiet empty → zero ---");
    UnitCs u;
    const std::vector<std::uint32_t> empty;
    CHECK(u.cs.seed_adt_reverify_from_match_nodes(empty) == 0, "3005 AC4: empty seed 0");
    CHECK(u.cs.adt_reverify_roots_size() == 0, "3005 AC4: no roots");
    CHECK(u.cs.invalidate_adt_goals_for(99) == 0, "3005 AC4: invalidate empty 0");
    u.cs.note_adt_exhaust_dirty_type(0);
    CHECK(u.cs.pending_full_solve_roots_size() == 0, "3005 AC4: type 0 no pending");
    CHECK(u.m.adt_exhaust_cone_seed_total.load() == 0, "3005 AC4: cone seed quiet");
}

static void ac3005_5_schema_lineage() {
    std::println("\n--- #3005 AC5: schema-adt-exhaust-dirty-cone-wired-compat + lineage ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-adt-exhaust-dirty-cone-wired-compat") != std::string::npos,
          "3005 AC5: schema-adt-exhaust-dirty-cone-wired-compat");
    CHECK(q.find("adt-exhaust-cone-seed-total") != std::string::npos, "3005 AC5: cone-seed key");
    CHECK(q.find("adt-exhaust-production-reject-total") != std::string::npos,
          "3005 AC5: reject key");
    CHECK(q.find("adt-exhaust-dynamic-slide-prevented-total") != std::string::npos,
          "3005 AC5: slide key");
    CHECK(q.find("schema-adt-goal-table-wired-compat") != std::string::npos,
          "3005 AC5: lineage #2564");
    CHECK(read_file("src/compiler/type_checker.ixx").find("kAdtExhaustDirtyConeIssue = 3005") !=
              std::string::npos,
          "3005 AC5: issue stamp");
    CHECK(read_file("src/compiler/type_checker_impl.cpp").find("#2288") != std::string::npos,
          "3005 AC5: lineage #2288");
    CHECK(read_file("src/compiler/evaluator_typecheck.cpp").find("#2219") != std::string::npos,
          "3005 AC5: lineage #2219");
    CHECK(read_file("src/compiler/type_checker_impl.cpp").find("#2939") != std::string::npos ||
              read_file("src/compiler/type_checker.ixx").find("#2939") != std::string::npos,
          "3005 AC5: lineage #2939");
    CompilerService cs;
    CHECK(href(cs, "schema-adt-exhaust-dirty-cone-wired-compat") == 3005,
          "3005 AC5: live schema-adt-exhaust-dirty-cone-wired-compat");
    CHECK(href(cs, "signature-adt-exhaust-dirty-cone-wired-compat") == 3005,
          "3005 AC5: live signature-adt-exhaust-dirty-cone-wired-compat");
    CHECK(href(cs, "adt-exhaust-dirty-cone-wired") == 1, "3005 AC5: wired");
    CHECK(href(cs, "adt-exhaust-cone-seed-total") >= 0, "3005 AC5: cone-seed queryable");
    CHECK(href(cs, "schema-adt-goal-table-wired-compat") == 2564,
          "3005 AC5: schema-adt-goal-table-wired-compat preserved");
}

// ── Issue #3045: under-mark cone-force ──
// AC1: Production + variant add / arm delete → site forced into cone
// AC2: Soft under-mark → counter only
// AC3: Quiet (no ADT touch) zero extra
// AC4: schema-adt-exhaust-undermark-cone-wired-compat
// AC5: source cites dirty_propagation + evaluator_typecheck + mutate_type_gate

static void ac3045_1_undermark_force_cone() {
    std::println("\n--- #3045 AC1: under-mark force → cone ---");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.note_adt_match_goal(10, 42, 0xabc);
    const std::vector<std::uint32_t> arm_only{10};
    const auto n = u.cs.force_adt_exhaust_undermark_from_match_nodes(arm_only);
    CHECK(n == 1, "3045 AC1: force inserts match site");
    CHECK(u.cs.adt_reverify_roots_size() == 1, "3045 AC1: reverify root present");
    CHECK(u.m.adt_exhaust_undermark_force_total.load() == 1, "3045 AC1: force counter");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("force_adt_exhaust_undermark_into_cone") != std::string::npos,
          "3045 AC1: ancestor force wired");
    CHECK(tci.find("collect_adt_ancestors_from_dirty") != std::string::npos,
          "3045 AC1: ancestor walk");
    CHECK(tci.find("kAdtExhaustUndermarkConeIssue") != std::string::npos ||
              tci.find("#3045") != std::string::npos,
          "3045 AC1: cites #3045");
    const auto dp = read_file("src/compiler/dirty_propagation.ixx");
    CHECK(dp.find("force_adt_exhaust_sites_into_cone") != std::string::npos,
          "3045 AC1: dirty_propagation cone-force");
    CHECK(read_file("src/compiler/evaluator_typecheck.cpp").find("#3045") != std::string::npos,
          "3045 AC1: evaluator_typecheck");
    CHECK(read_file("src/compiler/mutate_type_gate.hh").find("#3045") != std::string::npos,
          "3045 AC1: mutate_type_gate Hard");
}

static void ac3045_2_soft_observe() {
    std::println("\n--- #3045 AC2: Soft under-mark observe only ---");
    UnitCs u;
    u.cs.note_adt_match_goal(7, 1, 1);
    const std::vector<std::uint32_t> arm{7};
    (void)u.cs.force_adt_exhaust_undermark_from_match_nodes(arm);
    CHECK(u.cs.adt_reverify_roots_size() == 1, "3045 AC2: Soft still seeds roots");
    CHECK(u.m.adt_exhaust_production_reject_total.load() == 0,
          "3045 AC2: no production reject on unit CS");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("adt_exhaust_soft_observe_total") != std::string::npos,
          "3045 AC2: Soft observe counter retained");
    CHECK(tci.find("production_defaults_active()") != std::string::npos,
          "3045 AC2: Production vs Soft branch retained");
}

static void ac3045_3_quiet() {
    std::println("\n--- #3045 AC3: Quiet no ADT → zero extra ---");
    UnitCs u;
    const std::vector<std::uint32_t> empty;
    CHECK(u.cs.force_adt_exhaust_undermark_from_match_nodes(empty) == 0, "3045 AC3: empty force 0");
    CHECK(u.cs.adt_reverify_roots_size() == 0, "3045 AC3: no roots");
    CHECK(u.m.adt_exhaust_undermark_force_total.load() == 0, "3045 AC3: force counter quiet");
    const std::vector<aura::compiler::dirty::NodeId> empty_sites;
    CHECK(aura::compiler::dirty::force_adt_exhaust_sites_into_cone(empty_sites) == 0,
          "3045 AC3: dirty_propagation empty 0");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("Quiet AC3") != std::string::npos ||
              tci.find("no ADT ancestor") != std::string::npos,
          "3045 AC3: Quiet path cited");
}

static void ac3045_4_schema() {
    std::println("\n--- #3045 AC4: schema-adt-exhaust-undermark-cone-wired-compat ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-adt-exhaust-undermark-cone-wired-compat") != std::string::npos,
          "3045 AC4: schema-adt-exhaust-undermark-cone-wired-compat");
    CHECK(q.find("adt-exhaust-undermark-force-total") != std::string::npos,
          "3045 AC4: undermark key");
    CHECK(q.find("schema-adt-exhaust-dirty-cone-wired-compat") != std::string::npos,
          "3045 AC4: lineage #3005");
    CHECK(read_file("src/compiler/type_checker.ixx").find("kAdtExhaustUndermarkConeIssue = 3045") !=
              std::string::npos,
          "3045 AC4: issue stamp");
    CHECK(read_file("src/compiler/observability_metrics.h")
                  .find("adt_exhaust_undermark_force_total") != std::string::npos,
          "3045 AC4: metrics field");
    CompilerService cs;
    CHECK(href(cs, "schema-adt-exhaust-undermark-cone-wired-compat") == 3045,
          "3045 AC4: live schema-adt-exhaust-undermark-cone-wired-compat");
    CHECK(href(cs, "signature-adt-exhaust-undermark-cone-wired-compat") == 3045,
          "3045 AC4: live signature-adt-exhaust-undermark-cone-wired-compat");
    CHECK(href(cs, "adt-exhaust-undermark-cone-wired") == 1, "3045 AC4: wired");
    CHECK(href(cs, "adt-exhaust-undermark-force-total") >= 0, "3045 AC4: force queryable");
    CHECK(href(cs, "schema-adt-exhaust-dirty-cone-wired-compat") == 3005,
          "3045 AC4: schema-adt-exhaust-dirty-cone-wired-compat preserved");
}

static void ac3045_5_source_cites() {
    std::println("\n--- #3045 AC5: source cites + no invent ---");
    const auto t = read_file("tests/compiler/test_adt_match_goal_table.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(t.find("ac3045_1_undermark_force_cone") != std::string::npos, "3045 AC5: AC1");
    CHECK(lint.find("\"issue\": 3045") != std::string::npos, "3045 AC5: linter present");
    CHECK(build.find("check_adt_exhaust_undermark_cone_3045") != std::string::npos,
          "3045 AC5: build.py gate");
    CHECK(build.find("cmd_adt_exhaust_undermark_cone_3045_coverage") != std::string::npos,
          "3045 AC5: build.py cmd");
    CHECK(read_file("tests/compiler/test_issue_3045.cpp").empty(),
          "3045 AC5: no test_issue_3045.cpp");
    CHECK(
        read_file("src/compiler/dirty_propagation.ixx").find("force_adt_exhaust_sites_into_cone") !=
            std::string::npos,
        "3045 AC5: dirty_propagation");
    CHECK(read_file("src/compiler/evaluator_typecheck.cpp").find("force_adt_exhaust_undermark") !=
              std::string::npos,
          "3045 AC5: evaluator_typecheck force");
    CHECK(read_file("src/compiler/mutate_type_gate.hh").find("under-mark cone-force") !=
              std::string::npos,
          "3045 AC5: mutate_type_gate");
}

// ── Issue #3083: complete seed after ADT / pattern mutate ──
// AC1: every match of a mutated ADT type is seeded (no silent under-seed)
// AC2: Production residual under-mark still TypeError + !authoritative
// AC3: Soft under-mark observe only
// AC4: empty types / no ADT → zero extra
// AC5: schema-adt-exhaust-complete-seed-wired-compat + #3045/#3005 lineage; extend this suite;
// linter

static void ac3083_1_complete_seed_incomplete_list() {
    std::println("\n--- #3083 AC1: incomplete seed completes sibling matches ---");
    CHECK(kAdtExhaustCompleteSeedIssue == 3083, "3083 AC1: issue stamp");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.note_adt_match_goal(10, 42, 0xabc);
    u.cs.note_adt_match_goal(20, 42, 0xdef);
    u.cs.note_adt_match_goal(30, 99, 1);
    // Call site lists only match 10 (under-seed).
    const std::vector<std::uint32_t> incomplete{10};
    CHECK(u.cs.force_adt_exhaust_undermark_from_match_nodes(incomplete) == 1,
          "3083 AC1: listed force inserts 10");
    CHECK(u.cs.adt_reverify_roots_size() == 1, "3083 AC1: under-seeded before complete");
    const std::vector<std::uint32_t> types{42};
    const auto extra = u.cs.seed_adt_matches_for_dirty_types(types);
    CHECK(extra == 1, "3083 AC1: sibling 20 completed");
    CHECK(u.cs.adt_reverify_roots_size() == 2, "3083 AC1: 10+20 of type 42");
    CHECK(u.cs.pending_full_solve_roots_size() >= 1, "3083 AC1: note_adt_exhaust_dirty_type");
    CHECK(u.m.adt_exhaust_complete_seed_total.load() == 1, "3083 AC1: complete-seed counter");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("seed_adt_matches_for_dirty_types") != std::string::npos,
          "3083 AC1: CS complete seed");
    CHECK(tci.find("collect_match_sites_for_adt_types") != std::string::npos,
          "3083 AC1: FlatAST complete collect");
    CHECK(tci.find("Issue #3083") != std::string::npos, "3083 AC1: force cites #3083");
    CHECK(tci.find("note_adt_exhaust_dirty_type") != std::string::npos,
          "3083 AC1: dirty-type seed retained");
}

static void ac3083_2_production_reject_retained() {
    std::println("\n--- #3083 AC2: Production residual under-mark still rejects ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    const auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(tci.find("last_type_export_authoritative_ = false") != std::string::npos,
          "3083 AC2: Production authority cleared");
    CHECK(tci.find("adt_exhaust_production_reject_total") != std::string::npos,
          "3083 AC2: Production reject counter");
    CHECK(tci.find("adt_exhaust_dynamic_slide_prevented_total") != std::string::npos,
          "3083 AC2: no Dynamic slide");
    CHECK(tci.find("ErrorKind::TypeError") != std::string::npos, "3083 AC2: TypeError");
    CHECK(ev.find("Issue #3083") != std::string::npos, "3083 AC2: Hard walk cites complete seed");
    CHECK(ev.find("mutate_type_gate") != std::string::npos, "3083 AC2: Hard gate retained");
}

static void ac3083_3_soft_observe() {
    std::println("\n--- #3083 AC3: Soft under-mark observe only ---");
    UnitCs u;
    u.cs.note_adt_match_goal(7, 1, 1);
    u.cs.note_adt_match_goal(8, 1, 2);
    const std::vector<std::uint32_t> types{1};
    CHECK(u.cs.seed_adt_matches_for_dirty_types(types) == 2, "3083 AC3: Soft still completes seed");
    CHECK(u.m.adt_exhaust_production_reject_total.load() == 0,
          "3083 AC3: no production reject on unit CS");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("adt_exhaust_soft_observe_total") != std::string::npos,
          "3083 AC3: Soft observe retained");
    CHECK(tci.find("production_defaults_active()") != std::string::npos,
          "3083 AC3: Production vs Soft branch retained");
}

static void ac3083_4_quiet_empty() {
    std::println("\n--- #3083 AC4: empty types / no ADT → zero extra ---");
    UnitCs u;
    const std::vector<std::uint32_t> empty;
    CHECK(u.cs.seed_adt_matches_for_dirty_types(empty) == 0, "3083 AC4: empty types 0");
    CHECK(u.cs.adt_reverify_roots_size() == 0, "3083 AC4: no roots");
    const std::vector<std::uint32_t> zero{0};
    CHECK(u.cs.seed_adt_matches_for_dirty_types(zero) == 0, "3083 AC4: type 0 ignored");
    CHECK(u.m.adt_exhaust_complete_seed_total.load() == 0, "3083 AC4: counter quiet");
    CHECK(u.cs.pending_full_solve_roots_size() == 0, "3083 AC4: no pending");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("Empty types") != std::string::npos ||
              tci.find("types.empty()") != std::string::npos,
          "3083 AC4: Quiet path cited");
}

static void ac3083_5_schema_and_linter() {
    std::println("\n--- #3083 AC5: schema + linter + no invent ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(q.find("schema-adt-exhaust-complete-seed-wired-compat") != std::string::npos,
          "3083 AC5: schema-adt-exhaust-complete-seed-wired-compat");
    CHECK(q.find("adt-exhaust-complete-seed-total") != std::string::npos,
          "3083 AC5: complete-seed key");
    CHECK(q.find("schema-adt-exhaust-undermark-cone-wired-compat") != std::string::npos,
          "3083 AC5: lineage #3045");
    CHECK(q.find("schema-adt-exhaust-dirty-cone-wired-compat") != std::string::npos,
          "3083 AC5: lineage #3005");
    CHECK(read_file("src/compiler/type_checker.ixx").find("kAdtExhaustCompleteSeedIssue = 3083") !=
              std::string::npos,
          "3083 AC5: issue stamp");
    CHECK(
        read_file("src/compiler/observability_metrics.h").find("adt_exhaust_complete_seed_total") !=
            std::string::npos,
        "3083 AC5: metrics field");
    CompilerService cs;
    CHECK(href(cs, "schema-adt-exhaust-complete-seed-wired-compat") == 3083,
          "3083 AC5: live schema-adt-exhaust-complete-seed-wired-compat");
    CHECK(href(cs, "signature-adt-exhaust-complete-seed-wired-compat") == 3083,
          "3083 AC5: live signature-adt-exhaust-complete-seed-wired-compat");
    CHECK(href(cs, "adt-exhaust-complete-seed-wired") == 1, "3083 AC5: wired");
    CHECK(href(cs, "adt-exhaust-complete-seed-total") >= 0, "3083 AC5: complete-seed queryable");
    CHECK(href(cs, "schema-adt-exhaust-undermark-cone-wired-compat") == 3045,
          "3083 AC5: schema-adt-exhaust-undermark-cone-wired-compat preserved");
    CHECK(href(cs, "schema-adt-exhaust-dirty-cone-wired-compat") == 3005,
          "3083 AC5: schema-adt-exhaust-dirty-cone-wired-compat preserved");
    const auto t = read_file("tests/compiler/test_adt_match_goal_table.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(t.find("ac3083_1_complete_seed_incomplete_list") != std::string::npos, "3083 AC5: AC1");
    CHECK(t.find("ac3083_2_production_reject_retained") != std::string::npos, "3083 AC5: AC2");
    CHECK(t.find("ac3083_3_soft_observe") != std::string::npos, "3083 AC5: AC3");
    CHECK(t.find("ac3083_4_quiet_empty") != std::string::npos, "3083 AC5: AC4");
    CHECK(!lint.empty() && lint.find("\"issue\": 3083") != std::string::npos, "3083 AC5: linter");
    CHECK(build.find("check_adt_exhaust_complete_seed_3083") != std::string::npos,
          "3083 AC5: build.py");
    CHECK(read_file("tests/compiler/test_issue_3083.cpp").empty(),
          "3083 AC5: no invent test_issue_3083");
    CHECK(read_file("docs/design/3083-adt-exhaust-complete-seed.md").empty(),
          "3083 AC5: no docs/design/");
}

// ── Issue #3236: match+arms cone + Production recheck before proof ──
static void ac3236_1_match_and_arms_into_cone() {
    std::println("\n--- #3236 AC1: match node + arms enter cone ---");
    CHECK(kAdtExhaustCommitRecheckIssue == 3236, "3236 AC1: issue stamp");
    const std::vector<aura::compiler::dirty::NodeId> match_and_arms{10, 11, 12};
    CHECK(aura::compiler::dirty::force_adt_exhaust_sites_into_cone(match_and_arms) == 3,
          "3236 AC1: match+2 arms forced");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("Issue #3236") != std::string::npos, "3236 AC1: impl cite");
    CHECK(tci.find("flat.children(nid)") != std::string::npos, "3236 AC1: arm children");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(etc.find("Issue #3236") != std::string::npos, "3236 AC1: commit recheck");
    CHECK(etc.find("force_reason=*/1") != std::string::npos ||
              etc.find("force_reason = 1") != std::string::npos ||
              etc.find("/*force_reason=*/1") != std::string::npos,
          "3236 AC1: reused solve force_reason");
}

static void ac3236_2_soft_quiet() {
    std::println("\n--- #3236 AC2: Soft observe; quiet empty ---");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    CHECK(etc.find("adt_exhaust_soft_observe_total") != std::string::npos,
          "3236 AC2: Soft observe");
    CHECK(etc.find("goals || cone") != std::string::npos, "3236 AC2: quiet skip when no ADT");
    const std::vector<aura::compiler::dirty::NodeId> empty;
    CHECK(aura::compiler::dirty::force_adt_exhaust_sites_into_cone(empty) == 0,
          "3236 AC2: empty sites 0 extra");
}

static void ac3236_3_lineage() {
    std::println("\n--- #3236 AC3: no regression #3045/#3083 ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("force_adt_exhaust_undermark_into_cone") != std::string::npos,
          "3236 AC3: #3045 force retained");
    CHECK(tci.find("seed_adt_matches_for_dirty_types") != std::string::npos,
          "3236 AC3: #3083 complete seed retained");
    CHECK(read_file("src/compiler/dirty_propagation.ixx")
                  .find("force_residual_castop_undermark_into_cone") != std::string::npos,
          "3236 AC3: #3228 residual CastOp retained");
}

static void ac3236_4_source_linter() {
    std::println("\n--- #3236 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto build = read_file("build.py");
    CHECK(ixx.find("kAdtExhaustCommitRecheckIssue = 3236") != std::string::npos, "3236 AC4: stamp");
    CHECK(build.find("check_adt_exhaust_commit_recheck_3236") != std::string::npos,
          "3236 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3236.cpp").empty(), "3236 AC4: no invent");
    CHECK(read_file("docs/design/3236-adt-exhaust-commit.md").empty(), "3236 AC4: no docs/design");
}

// ── Issue #3317: outermost success complete ADT exhaust recheck ──
static void ac3317_1_production_no_green_nonexhaustive() {
    std::println("\n--- #3317 AC1: Production non-exhaustive never reaches proof ---");
    CHECK(kAdtExhaustOutermostRecheckIssue == 3317, "3317 AC1: issue stamp");
    CHECK(recheck_all_live_adt_exhaust_before_proof(nullptr, nullptr, nullptr, nullptr, nullptr),
          "3317 AC1: quiet empty mutated-ADT set");
    using aura::compiler::typed_audit::g_typed_mutation_audit_counters;
    auto save =
        g_typed_mutation_audit_counters.production_defaults_active.load(std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_defaults_active.store(1, std::memory_order_relaxed);
    UnitCs u;
    u.cs.note_adt_match_goal(/*match_node=*/10, /*adt_type_id=*/42, /*hash=*/1);
    CHECK(!recheck_all_live_adt_exhaust_before_proof(nullptr, nullptr, nullptr, &u.cs, &u.m),
          "ac3317_1_production_no_green_nonexhaustive: goals + no AST fail-closed");
    CHECK(u.m.adt_exhaust_production_reject_total.load(std::memory_order_relaxed) >= 1,
          "3317 AC1: reused production reject counter");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("recheck_all_live_adt_exhaust_before_proof") != std::string::npos,
          "3317 AC1: persist calls helper");
    CHECK(mb.find("Issue #3317") != std::string::npos, "3317 AC1: persist cite");
    CHECK(mb.find("force_reason=*/::aura::scale::kBits16") != std::string::npos ||
              mb.find("/*force_reason=*/16") != std::string::npos,
          "3317 AC1: reused force_reason 16");
    CHECK(mb.find("clear_type_export_authority") != std::string::npos,
          "3317 AC1: drop grant before reject proof");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("force_adt_exhaust_undermark_into_cone") != std::string::npos,
          "3317 AC1: reuses force_adt_exhaust_*");
    CHECK(tci.find("check_match_exhaustiveness") != std::string::npos,
          "3317 AC1: reuses exhaust check");
    g_typed_mutation_audit_counters.production_defaults_active.store(save,
                                                                     std::memory_order_relaxed);
}

static void ac3317_2_soft_observe() {
    std::println("\n--- #3317 AC2: Soft observe-only; no hard reject ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    UnitCs u;
    CHECK(recheck_all_live_adt_exhaust_before_proof(nullptr, nullptr, nullptr, nullptr, nullptr),
          "3317 AC2: no-obligation true");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("Quiet: empty mutated-ADT set") != std::string::npos,
          "3317 AC2: quiet skip documented");
    u.cs.note_adt_match_goal(/*match_node=*/10, /*adt_type_id=*/42, /*hash=*/1);
    const auto obs0 = u.m.adt_exhaust_soft_observe_total.load(std::memory_order_relaxed);
    const auto rej0 = u.m.adt_exhaust_production_reject_total.load(std::memory_order_relaxed);
    CHECK(recheck_all_live_adt_exhaust_before_proof(nullptr, nullptr, nullptr, &u.cs, &u.m),
          "ac3317_2_soft_observe: Soft does not hard-reject");
    CHECK(u.m.adt_exhaust_soft_observe_total.load(std::memory_order_relaxed) >= obs0 + 1,
          "3317 AC2: Soft observe counter");
    CHECK(u.m.adt_exhaust_production_reject_total.load(std::memory_order_relaxed) == rej0,
          "3317 AC2: no production reject under Soft");
}

static void ac3317_3_reuse_apis() {
    std::println("\n--- #3317 AC3: reuse cone APIs + metrics; no new schema ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query.cpp") +
                   read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(tci.find("force_adt_exhaust_undermark_into_cone") != std::string::npos,
          "3317 AC3: #3045 force retained");
    CHECK(tci.find("seed_adt_matches_for_dirty_types") != std::string::npos,
          "3317 AC3: #3083 complete seed retained");
    CHECK(tci.find("adt_exhaust_production_reject_total") != std::string::npos,
          "3317 AC3: reuse production reject");
    CHECK(tci.find("adt_exhaust_soft_observe_total") != std::string::npos,
          "3317 AC3: reuse Soft observe");
    CHECK(mb.find("recheck_all_live_adt_exhaust_before_proof") != std::string::npos,
          "ac3317_3_reuse_apis: persist helper");
    CHECK(q.find("schema-3317") == std::string::npos, "3317 AC3: no schema-3317");
    CHECK(tci.find("g_3317_") == std::string::npos && mb.find("g_3317_") == std::string::npos,
          "3317 AC3: no g_3317_* counter");
}

static void ac3317_4_source_linter() {
    std::println("\n--- #3317 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(ixx.find("kAdtExhaustOutermostRecheckIssue = 3317") != std::string::npos,
          "ac3317_4_source_linter: stamp");
    CHECK(ixx.find("recheck_all_live_adt_exhaust_before_proof") != std::string::npos,
          "3317 AC4: helper exported");
    CHECK(!lint.empty() && lint.find("\"issue\": 3317") != std::string::npos, "3317 AC4: linter");
    CHECK(build.find("check_adt_exhaust_outermost_recheck_3317") != std::string::npos,
          "3317 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3317.cpp").empty(), "3317 AC4: no invent");
    CHECK(read_file("docs/design/3317-adt-exhaust-outermost-recheck.md").empty(),
          "3317 AC4: no docs/design");
}

// ── Issue #3358: ReplaceType parent cone + production adt force ──
static void ac3358_1_replace_type_parent_cone() {
    std::println("\n--- #3358 AC1: ReplaceType enclosing-parent cone expansion of 1 ---");
    CHECK(kAdtExhaustReplaceTypeConeIssue == 3358, "3358 AC1: issue stamp");
    CHECK(aura::compiler::dirty::expand_adt_enclosing_parent_into_cone(0) == 0,
          "3358 AC1: parent==0 → 0 extra");
    CHECK(aura::compiler::dirty::expand_adt_enclosing_parent_into_cone(7) == 1,
          "3358 AC1: parent forced");
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("force_enclosing_match_parent_into_cone") != std::string::npos,
          "3358 AC1: replace-type calls helper");
    CHECK(mut.find("Issue #3358") != std::string::npos, "3358 AC1: replace-type cite");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("force_enclosing_match_parent_into_cone") != std::string::npos,
          "3358 AC1: helper impl");
    CHECK(tci.find("expand_adt_enclosing_parent_into_cone") != std::string::npos,
          "3358 AC1: undermark parent expansion");
    const auto dp = read_file("src/compiler/dirty_propagation.ixx");
    CHECK(dp.find("expand_adt_enclosing_parent_into_cone") != std::string::npos,
          "3358 AC1: dirty_propagation helper");
}

static void ac3358_2_production_force_adt() {
    std::println("\n--- #3358 AC2: production/Full adt_ok=false uses authority table ---");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto eixx = read_file("src/compiler/evaluator.ixx");
    CHECK(etc.find("LinearForceAuthority::AdtNonExhaustive") != std::string::npos,
          "3358 AC2: classify AdtNonExhaustive");
    CHECK(eixx.find("AdtNonExhaustive = 6") != std::string::npos, "3358 AC2: enum value");
    CHECK(etc.find("production_defaults_active()") != std::string::npos &&
              etc.find("AdtNonExhaustive") != std::string::npos,
          "3358 AC2: production/Full gate");
    CHECK(etc.find("deny_kind = \"adt\"") != std::string::npos, "3358 AC2: deny kind adt");
}

static void ac3358_3_soft_observe() {
    std::println("\n--- #3358 AC3: Soft observe-only via adt_non_exhaustive_sites_total ---");
    const auto etc = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto aud = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(etc.find("adt_non_exhaustive_sites_total") != std::string::npos ||
              aud.find("adt_non_exhaustive_sites_total") != std::string::npos,
          "3358 AC3: reuse Soft counter");
    CHECK(etc.find("classify returns None") != std::string::npos ||
              etc.find("Soft still observes") != std::string::npos,
          "3358 AC3: Soft classify None documented");
}

static void ac3358_4_source_linter() {
    std::println("\n--- #3358 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/adt_exhaust_replace_type_cone.py");
    CHECK(ixx.find("kAdtExhaustReplaceTypeConeIssue = 3358") != std::string::npos,
          "ac3358_4_source_linter: stamp");
    CHECK(!lint.empty() && lint.find("Issue #3358") != std::string::npos, "3358 AC4: linter");
    CHECK(build.find("check_domain_serve") != std::string::npos, "3358 AC4: build.py");
    CHECK(read_file("tests/compiler/test_issue_3358.cpp").empty(), "3358 AC4: no invent");
    CHECK(read_file("docs/design/3358-adt-exhaust-replace-type.md").empty(),
          "3358 AC4: no docs/design");
}

static void ac3005_6_linter_no_design() {
    std::println("\n--- #3005 AC6: linter + no invent / no design ---");
    const auto t = read_file("tests/compiler/test_adt_match_goal_table.cpp");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    const auto build = read_file("build.py");
    CHECK(t.find("ac3005_1_cone_seed") != std::string::npos, "3005 AC6: AC1");
    CHECK(t.find("ac3005_2_production_no_dynamic") != std::string::npos, "3005 AC6: AC2");
    CHECK(t.find("ac3005_3_soft_observe") != std::string::npos, "3005 AC6: AC3");
    CHECK(t.find("ac3005_4_quiet_empty") != std::string::npos, "3005 AC6: AC4");
    CHECK(t.find("ac3005_5_schema_lineage") != std::string::npos, "3005 AC6: AC5");
    CHECK(lint.find("check_adt_exhaust_dirty_cone_3005") != std::string::npos ||
              lint.find("\"issue\": 3005") != std::string::npos,
          "3005 AC6: linter present");
    CHECK(build.find("check_adt_exhaust_dirty_cone_3005") != std::string::npos,
          "3005 AC6: build.py gate");
    CHECK(build.find("cmd_adt_exhaust_dirty_cone_3005_coverage") != std::string::npos,
          "3005 AC6: build.py cmd");
    CHECK(read_file("tests/compiler/test_issue_3005.cpp").empty(),
          "3005 AC6: no test_issue_3005.cpp");
}

// ── Issue #3769: initial check_flat_match / synthesize via_dynamic TypeError ──
static bool infer_match_dynamic_has_typeerror(const std::string& code, bool production) {
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    if (production)
        apply_production_audit_defaults();
    else
        apply_dev_audit_defaults();
    TypeRegistry reg;
    aura::diag::DiagnosticCollector diag;
    aura::compiler::TypeChecker tc(reg);
    if (production)
        tc.set_strict(true);
    aura::ast::ASTArena arena;
    auto alloc = arena.allocator();
    aura::ast::StringPool pool(alloc);
    aura::ast::FlatAST flat(alloc);
    auto pr = aura::parser::parse_to_flat(code, flat, pool);
    if (!pr.success || pr.root == aura::ast::NULL_NODE) {
        apply_dev_audit_defaults();
        return false;
    }
    flat.root = pr.root;
    (void)tc.infer_flat(flat, pool, pr.root, diag);
    bool err = false;
    for (const auto& d : diag.diagnostics()) {
        if (d.kind == aura::diag::ErrorKind::TypeError &&
            (d.message.find("Dynamic subject") != std::string::npos ||
             d.message.find("exhaustiveness unproven") != std::string::npos))
            err = true;
    }
    apply_dev_audit_defaults();
    return err;
}

static void ac3769_1_check_via_dynamic_typeerror() {
    std::println("\n--- #3769 AC1: Production Dynamic-subject match is TypeError on check ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("Issue #3769") != std::string::npos, "3769 AC1: impl cite");
    CHECK(tci.find("exh.via_dynamic || (!exh.exhaustive") != std::string::npos,
          "3769 AC1: unproven includes via_dynamic");
    CHECK(tci.find("check_flat_match") != std::string::npos, "3769 AC1: check_flat_match retained");
    const char* synth = "(lambda (t) (match t ((A) 1) ((B) 2)))";
    const char* chk = "(lambda (t) (check (match t ((A) 1) ((B) 2)) : Int))";
    CHECK(infer_match_dynamic_has_typeerror(synth, true),
          "3769 AC1: production synthesize match Dynamic subject TypeError");
    CHECK(infer_match_dynamic_has_typeerror(chk, true),
          "3769 AC1: production check_flat_match Dynamic subject TypeError");
    CHECK(!infer_match_dynamic_has_typeerror(synth, false),
          "3769 AC1: Soft synthesize is not TypeError");
}

static void ac3769_2_post_mutate_retained() {
    std::println("\n--- #3769 AC2: post-mutate via_dynamic reject retained ---");
    const auto ev = read_file("src/compiler/evaluator_typecheck.cpp");
    const auto dp = read_file("src/compiler/dirty_propagation.ixx");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(ev.find("via_dynamic") != std::string::npos, "3769 AC2: post-mutate via_dynamic");
    CHECK(ev.find("exhaustiveness unproven (Dynamic subject)") != std::string::npos,
          "3769 AC2: post-mutate Dynamic message");
    CHECK(dp.find("force_adt_exhaust_sites_into_cone") != std::string::npos,
          "3769 AC2: cone-force unchanged");
    CHECK(tci.find("adt_exhaust_dynamic_slide_prevented_total") != std::string::npos,
          "3769 AC2: slide-prevented counter retained");
}

static bool first_match_exh(const char* code, aura::compiler::MatchExhaustivenessResult* out,
                            aura::diag::DiagnosticCollector* diag_out) {
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    apply_dev_audit_defaults();
    TypeRegistry reg;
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
    if (diag_out)
        *diag_out = diag;
    for (aura::ast::NodeId id = 0; id < flat.size(); ++id) {
        if (!flat.has_match_info(id))
            continue;
        *out = aura::compiler::check_match_exhaustiveness(flat, pool, reg, id);
        return true;
    }
    return false;
}

static void ac4010_via_dynamic_not_exhaustive() {
    std::println("\n--- #4010: via_dynamic match is not exhaustive ---");
    using aura::compiler::kMatchExhaustViaDynamicNotClosedIssue;
    CHECK(kMatchExhaustViaDynamicNotClosedIssue == 4010, "4010 stamp");

    aura::compiler::MatchExhaustivenessResult r;
    aura::diag::DiagnosticCollector soft_diag;
    CHECK(first_match_exh("(lambda (t) (match t ((Some x) 1) ((None) 2)))", &r, &soft_diag),
          "4010 AC1: match site present");
    CHECK(r.via_dynamic, "4010 AC1: Dynamic subject stamps via_dynamic");
    CHECK(r.checked, "4010 AC1: checked");
    CHECK(!r.exhaustive, "4010 AC1: exhaustive==false (proof is not closed)");

    bool soft_warn = false;
    bool soft_typeerror = false;
    for (const auto& d : soft_diag.diagnostics()) {
        const bool dyn = d.message.find("Dynamic subject") != std::string::npos ||
                         d.message.find("exhaustiveness unproven") != std::string::npos;
        if (!dyn)
            continue;
        if (d.kind == aura::diag::ErrorKind::Warning)
            soft_warn = true;
        if (d.kind == aura::diag::ErrorKind::TypeError)
            soft_typeerror = true;
    }
    CHECK(soft_warn, "4010 AC3: Soft Warning, not silent");
    CHECK(!soft_typeerror, "4010 AC3: Soft is not TypeError");

    CHECK(infer_match_dynamic_has_typeerror("(lambda (t) (match t ((Some x) 1) ((None) 2)))", true),
          "4010 AC2: Production Dynamic-subject TypeError");

    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    const auto via = tci.find("Issue #3005: Dynamic (or ctor-less) subject + real ADT arms is not");
    CHECK(via != std::string::npos, "4010 AC4: via_dynamic arm present");
    const auto win = via == std::string::npos ? std::string{} : tci.substr(via, 900);
    CHECK(win.find("r.exhaustive = false") != std::string::npos,
          "4010 AC4: arm sets exhaustive=false");
    CHECK(win.find("Issue #4010") != std::string::npos, "4010 AC4: cite");
    CHECK(tci.find("schema-4010") == std::string::npos, "4010 AC4: no new query key");
    CHECK(read_file("tests/compiler/test_issue_4010.cpp").empty(), "4010 AC4: no invent");
    CHECK(read_file("docs/design/4010-via-dynamic-exhaustive.md").empty(),
          "4010 AC4: no docs/design");
}

static void ac3769_3_quiet_no_invent() {
    std::println("\n--- #3769 AC3: covered quiet; no invent ---");
    const auto tci = read_file("src/compiler/type_checker_impl.cpp");
    CHECK(tci.find("schema-3769") == std::string::npos, "3769 AC3: no schema-3769");
    CHECK(tci.find("g_3769_") == std::string::npos, "3769 AC3: no g_3769_");
    CHECK(read_file("tests/compiler/test_issue_3769.cpp").empty(), "3769 AC3: no test_issue_3769");
    CHECK(read_file("docs/design/3769-match-via-dynamic-check.md").empty(),
          "3769 AC3: no docs/design");
    CHECK(tci.find("check_match_exhaustiveness") != std::string::npos,
          "3769 AC3: one exhaust checker");
}

} // namespace

int run_test_adt_match_goal_table() {
    std::println("=== Issue #2564 / #3005 / #3045: ADT match goal table + dirty cone ===");
    ac1_note_invalidate_reverify();
    ac2_zero_work();
    ac3_cap();
    ac4_schema();
    ac5_hard_gate_retained();
    ac3005_1_cone_seed();
    ac3005_2_production_no_dynamic();
    ac3005_3_soft_observe();
    ac3005_4_quiet_empty();
    ac3005_5_schema_lineage();
    ac3005_6_linter_no_design();
    ac3045_1_undermark_force_cone();
    ac3045_2_soft_observe();
    ac3045_3_quiet();
    ac3045_4_schema();
    ac3045_5_source_cites();
    ac3083_1_complete_seed_incomplete_list();
    ac3083_2_production_reject_retained();
    ac3083_3_soft_observe();
    ac3083_4_quiet_empty();
    ac3083_5_schema_and_linter();
    ac3236_1_match_and_arms_into_cone();
    ac3236_2_soft_quiet();
    ac3236_3_lineage();
    ac3236_4_source_linter();
    ac3317_1_production_no_green_nonexhaustive();
    ac3317_2_soft_observe();
    ac3317_3_reuse_apis();
    ac3317_4_source_linter();
    ac3358_1_replace_type_parent_cone();
    ac3358_2_production_force_adt();
    ac3358_3_soft_observe();
    ac3358_4_source_linter();
    ac3769_1_check_via_dynamic_typeerror();
    ac3769_2_post_mutate_retained();
    ac3769_3_quiet_no_invent();
    ac4010_via_dynamic_not_exhaustive();
    std::println(
        "\n=== #2564/#3005/#3045/#3083/#3236/#3317/#3358/#3769/#4010: {} passed, {} failed ===",
        g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_adt_match_goal_table();
}
#endif
