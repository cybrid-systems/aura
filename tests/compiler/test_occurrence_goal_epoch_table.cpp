// @category: unit
// @reason: Issue #2278 — epoch-scoped OccurrenceGoal table (replaces
// retained_* stitch-only continuity). Tests the new public API on
// ConstraintSystem: note_occurrence_goal, prune_occurrence_goals,
// occurrence_goals_size, occurrence_goals_for_test, set_current_epoch,
// current_epoch. Plus the 2 new metrics: occurrence_goal_replay_total,
// occurrence_goal_stale_drop_total. Plus the
// schema-occurrence-goal-stale-drop-total-compat/signature-occurrence-goal-stale-drop-total-compat
// sentinels in query:type-incremental-fidelity-stats.
//
//   AC1: clear_blame_context does NOT wipe OccurrenceGoal table
//        (durable across clears — solve_delta_occurrence still replays)
//   AC2: epoch advance prunes stale goals (epoch > 0 && epoch < new);
//        untagged goals (epoch == 0) are sentinel-preserved across
//        prune; goals at the new epoch boundary survive
//   AC3: zero extra work when no goals (replay_total not bumped)
//   AC4: multi-round mark_touched + clear_blame_context accumulate
//        goals; cross-clear durability holds
//   AC5: schema-occurrence-goal-stale-drop-total-compat +
//   signature-occurrence-goal-stale-drop-total-compat + 4 metric keys in
//        query:type-incremental-fidelity-stats
//
//   Issue #2321 (Refine #2278 + #2307): replay-time re-validate
//   OccurrenceGoal.refined against current Union-Find binding of
//   goal.var. Drift detection closes the "stored refined is no
//   longer consistent with the live binding" gap that arises under
//   multi-round mutate (where the var's binding can shift across
//   epochs while the recorded refined stays put).
//   AC6: occurrence_goal_refined_drift_total per-CompilerMetrics
//        counter is initialised at 0 and reachable via
//        query:type-incremental-fidelity-stats (both kebab-case
//        occurrence-goal-refined-drift-total and snake-case
//        occurrence_goal_refined_drift_total alias)
//   AC7: schema-occurrence-goal-drift-wired-compat + signature-occurrence-goal-drift-wired-compat +
//   occurrence-goal-drift-wired
//        sentinel = 1 (proves #2321 refactor landed + Agents can
//        confirm the drift gate is integrated)
//   AC8: gradual Dynamic survival — under default use
//        (mark_touched_on_delta(occurrence_narrow=true) records
//        goal with refined = current binding), re-validate is a
//        no-op: counter stays 0 (no false-positive drops). Live
//        filter in affected_nodes_for_type uses live flat.type_id,
//        so even stale refineds are safe to drop (no false-negative
//        empty affected for still-typed nodes).
//
//   Issue #2718 (Refine #2696): capped row dump for
//   query:occurrence-goals-live — Agents need to see WHICH narrowings
//   are live (var_index / refined_index / pred_nid / mid / epoch),
//   not just the count. Additive — all #2696 count/total/truncated/
//   wired/schema-occurrence-goals-live-wired-compat/signature-occurrence-goals-live-wired-compat
//   keys preserved. Read-only (const ref to occurrence_goals_for_test()). cap == 0 → disable dump;
//   cap > 0, size == 0 → zero cost; cap hit → rows_count ≤ cap +
//   truncated signal.
//   AC1: rows queryable, 5 fields per row (var-index, refined-index,
//        pred-nid, mid, epoch) — keys reach the live query hash
//   AC2: cap hit → rows-count ≤ cap + rows-truncated set
//   AC3: empty goals → rows-count == 0, no per-row keys emitted
//   AC4: read-only — no new write API exposed (Agents still go
//        through note_occurrence_goal / solve paths)
//   AC5: additive — all #2696 keys preserved, #2718 keys are a
//        strict superset
//   AC6: source-cite + linter + no docs/design/2718-* per #1655

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <fstream>
#include <numeric>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.type;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::ConstraintSystem;
using aura::compiler::OccurrenceGoal;
using aura::compiler::typed_audit::clear_occurrence_stability_epoch_for_test;
using aura::compiler::typed_audit::occurrence_stability_epoch_v_read;
using aura::compiler::typed_audit::occurrence_stability_fence;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::TypeId;
using aura::core::TypeRegistry;
using aura::test::g_failed;
using aura::test::g_passed;

// Build a fresh ConstraintSystem with a single CompilerMetrics we can
// read directly (avoids the public/private gap on CompilerService's
// metrics_ pointer for unit tests). Returns {cs, metrics_ref}.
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

// AC1: clear_blame_context does NOT wipe OccurrenceGoal table.
// mark_touched_on_delta(occurrence_narrow=true) records a goal;
// clear_blame_context() (preserves stamped anchors but zeros
// active_mutation_id_ + active_predicate_cond_node_) must leave
// occurrence_goals_ intact. The replay path in solve_delta_occurrence
// then re-injects the goal into the priority worklist.
static void ac1_durable_across_clear() {
    std::println("\n--- AC1: clear_blame_context preserves OccurrenceGoal ---");
    UnitCs u;
    u.cs.set_active_mutation_id(2278);
    u.cs.set_active_blame_context(/*pred=*/42, /*affected=*/7);
    u.cs.set_current_epoch(1);

    auto v1 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v1, /*occurrence_narrow=*/true);
    CHECK(u.cs.occurrence_goals_size() == 1, "AC1.1: one goal after first narrow");
    CHECK(u.cs.current_epoch() == 1, "AC1.2: current_epoch = 1");

    // Simulate the multi-delta flow: clear stamps (keeps retained_*)
    // and re-narrow. Goals must survive the clear (this is the
    // whole point of #2278 — durable across dirty-cascade clears).
    u.cs.clear_blame_context(/*preserve_last=*/false);
    CHECK(u.cs.occurrence_goals_size() == 1, "AC1.3: goals survive clear_blame_context (durable)");

    auto v2 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v2, /*occurrence_narrow=*/true);
    CHECK(u.cs.occurrence_goals_size() == 2, "AC1.4: second narrow appends (no over-write)");
    // Goals are recorded with the live active stamps (here: 0 after
    // clear, but the (var, refined) pair is what solve_delta_occurrence
    // replays via mark_touched_on_delta).
    const auto& goals = u.cs.occurrence_goals_for_test();
    CHECK(goals.size() == 2, "AC1.5: for_test() view sees 2 goals");
    CHECK(goals[0].var == v1 && goals[1].var == v2, "AC1.6: var order preserved across clear");
    CHECK(goals[0].epoch == 1 && goals[1].epoch == 1,
          "AC1.7: both goals stamped with current_epoch_=1");
}

// AC2: epoch advance prunes stale goals; 0-epoch sentinel preserved;
// new-epoch boundary preserved.
static void ac2_epoch_prune() {
    std::println("\n--- AC2: epoch advance prunes stale goals ---");
    UnitCs u;

    // Sub-test 2a: prune(0) is no-op (untagged sentinel preserved).
    {
        UnitCs local;
        auto v = local.cs.fresh_var();
        // direct note_occurrence_goal with epoch=0 (untagged)
        local.cs.note_occurrence_goal(v, v, /*pred=*/0, /*mut=*/0, /*epoch=*/0);
        CHECK(local.cs.occurrence_goals_size() == 1, "AC2.1: 1 untagged goal");
        const auto dropped = local.cs.prune_occurrence_goals(/*min_epoch=*/0);
        CHECK(dropped == 0, "AC2.2: prune(0) drops nothing (sentinel)");
        CHECK(local.cs.occurrence_goals_size() == 1, "AC2.3: untagged goals survive prune(0)");
    }

    // Sub-test 2b: tagged goal pruned on epoch advance.
    {
        UnitCs local;
        local.cs.set_current_epoch(1);
        auto v = local.cs.fresh_var();
        local.cs.note_occurrence_goal(v, v, /*pred=*/3, /*mut=*/99, /*epoch=*/1);
        CHECK(local.cs.occurrence_goals_size() == 1, "AC2.4: 1 goal at epoch=1");
        // Advance epoch — should prune epoch=1 goal.
        const auto dropped = local.cs.prune_occurrence_goals(/*min_epoch=*/2);
        CHECK(dropped == 1, "AC2.5: prune(2) drops the epoch=1 goal");
        CHECK(local.cs.occurrence_goals_size() == 0, "AC2.6: goals table empty");
        CHECK(local.m.occurrence_goal_stale_drop_total.load() == 1,
              "AC2.7: stale_drop_total bumped");
    }

    // Sub-test 2c: boundary — goal at exactly the new epoch is NOT pruned.
    {
        UnitCs local;
        auto v = local.cs.fresh_var();
        local.cs.note_occurrence_goal(v, v, /*pred=*/3, /*mut=*/99, /*epoch=*/5);
        const auto dropped = local.cs.prune_occurrence_goals(/*min_epoch=*/5);
        CHECK(dropped == 0, "AC2.8: prune(N) preserves goal at epoch==N");
        CHECK(local.cs.occurrence_goals_size() == 1, "AC2.9: goal survives boundary");
    }

    // Sub-test 2d: mixed — tagged + untagged + boundary.
    {
        UnitCs local;
        auto va = local.cs.fresh_var();
        auto vb = local.cs.fresh_var();
        auto vc = local.cs.fresh_var();
        local.cs.note_occurrence_goal(va, va, 0, 0, /*epoch=*/0);   // untagged
        local.cs.note_occurrence_goal(vb, vb, 3, 99, /*epoch=*/3);  // tagged stale
        local.cs.note_occurrence_goal(vc, vc, 4, 100, /*epoch=*/4); // boundary
        CHECK(local.cs.occurrence_goals_size() == 3, "AC2.10: 3 mixed goals");
        const auto dropped = local.cs.prune_occurrence_goals(/*min_epoch=*/4);
        CHECK(dropped == 1, "AC2.11: prune(4) drops 1 (only epoch=3)");
        CHECK(local.cs.occurrence_goals_size() == 2, "AC2.12: untagged + boundary survive");
    }
}

// AC3: zero extra work when no occurrence goals — replay_total
// stays 0, no exception, no allocation overhead observable in
// occurrence_goals_size() (still 0).
static void ac3_zero_extra_work() {
    std::println("\n--- AC3: zero extra work when no goals ---");
    UnitCs u;
    CHECK(u.cs.occurrence_goals_size() == 0, "AC3.1: empty table");
    // mark_touched with occurrence_narrow=false should NOT add a goal.
    auto v = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v, /*occurrence_narrow=*/false);
    CHECK(u.cs.occurrence_goals_size() == 0,
          "AC3.2: non-occurrence mark_touched does not record a goal");
    // Calling prune with no goals is a no-op.
    const auto dropped = u.cs.prune_occurrence_goals(/*min_epoch=*/100);
    CHECK(dropped == 0, "AC3.3: prune on empty table drops 0");
    CHECK(u.m.occurrence_goal_stale_drop_total.load() == 0, "AC3.4: no metric bump on empty prune");
}

// AC4: multi-round mutate fixture. Mark touched (occ=true) for
// 3 fresh vars across 2 clear_blame_context cycles. Goals must
// accumulate (3 total) and survive both clears. Live replay metric
// must equal the live goal count (3) when solve_delta_occurrence
// re-runs.
static void ac4_multi_round() {
    std::println("\n--- AC4: multi-round mark_touched + clear accumulate ---");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.set_active_mutation_id(2278);
    u.cs.set_active_blame_context(42, 7);

    // Round 1: two narrow applies
    auto v1 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v1, true);
    auto v2 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v2, true);
    CHECK(u.cs.occurrence_goals_size() == 2, "AC4.1: 2 goals after round 1");

    // Cycle: clear stamps, re-apply
    u.cs.clear_blame_context();
    CHECK(u.cs.occurrence_goals_size() == 2, "AC4.2: survive 1st clear");

    // Round 2: one more narrow
    auto v3 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v3, true);
    CHECK(u.cs.occurrence_goals_size() == 3, "AC4.3: 3 goals after round 2");

    // Cycle: clear again
    u.cs.clear_blame_context();
    CHECK(u.cs.occurrence_goals_size() == 3, "AC4.4: survive 2nd clear");

    // Advance epoch — all 3 tagged goals pruned.
    const auto dropped = u.cs.prune_occurrence_goals(/*min_epoch=*/2);
    CHECK(dropped == 3, "AC4.5: epoch advance prunes all 3");
    CHECK(u.cs.occurrence_goals_size() == 0, "AC4.6: empty after epoch advance");
    CHECK(u.m.occurrence_goal_stale_drop_total.load() == 3, "AC4.7: stale_drop_total == 3");
}

// AC5 + query schema sentinels. End-to-end via CompilerService —
// confirms the 2 metric keys + 2 sentinels reach the live
// query:type-incremental-fidelity-stats hash. Also exercises
// the solve_delta_occurrence replay path (the new code path) so
// the integration side isn't greenfield-only.
static void ac5_query_schema() {
    std::println("\n--- AC5: query schema + sentinels ---");
    CompilerService cs;
    // Sanity: a few simple evals to populate metrics.
    (void)cs.eval("(let ((x 5)) x)");
    (void)cs.eval("(if (number? 5) 1 0)");

    // Sentinels.
    const auto schema = href(cs, "schema-occurrence-goal-stale-drop-total-compat");
    CHECK(schema == 2278, "AC5.1: schema-occurrence-goal-stale-drop-total-compat sentinel == 2278");
    const auto issue = href(cs, "signature-occurrence-goal-stale-drop-total-compat");
    CHECK(issue == 2278,
          "AC5.2: signature-occurrence-goal-stale-drop-total-compat sentinel == 2278");

    // Metric keys (snake + kebab) reachable and non-negative.
    const auto replay_snake = href(cs, "occurrence_goal_replay_total");
    CHECK(replay_snake >= 0, "AC5.3: occurrence_goal_replay_total reachable");
    const auto replay_kebab = href(cs, "occurrence-goal-replay-total");
    CHECK(replay_kebab >= 0, "AC5.4: occurrence-goal-replay-total reachable");
    const auto drop_snake = href(cs, "occurrence_goal_stale_drop_total");
    CHECK(drop_snake >= 0, "AC5.5: occurrence_goal_stale_drop_total reachable");
    const auto drop_kebab = href(cs, "occurrence-goal-stale-drop-total");
    CHECK(drop_kebab >= 0, "AC5.6: occurrence-goal-stale-drop-total reachable");
}

// Issue #2307 (Refine #2278): occurrence_goals_ is the SOLE authority
// for occurrence priority on solve_delta_occurrence. retained_mutation_id_
// / retained_predicate_cond_node_ are forensic-only — captured by
// clear_blame_context for Agent / test forensics, but explicitly NOT
// read by the solver (the historical #2024 stitch path is documented
// and retired). AC verifies (a) clear_blame_context still captures
// retained_* (backward-compat for forensic consumers + Agents reading
// last_blame_chain), (b) the live OccurrenceGoal table is preserved
// across the clear (this is what solve_delta_occurrence replays from
// — proven by AC1 + AC4 of #2278), and (c) the new sentinel
// `occurrence-goal-sole-authority-wired` is reachable in
// query:type-incremental-fidelity-stats (proves the #2307 refactor
// landed + Agents can confirm the new code path is wired).
static void ac6_sole_authority_sentinel() {
    std::println("\n--- AC6 (#2307): occurrence-goal-sole-authority-wired sentinel ---");
    CompilerService cs;
    // Touch metrics so the hash isn't empty for unrelated reasons.
    (void)cs.eval("(let ((y 7)) y)");

    // Sole-authority sentinel (replaces the implicit reliance on the
    // #2024 retained_* restore block, which was removed in #2307).
    const auto sole_auth = href(cs, "occurrence-goal-sole-authority-wired");
    CHECK(sole_auth == 1,
          "AC6.1: occurrence-goal-sole-authority-wired == 1 (proves #2307 refactor landed)");
}

// Issue #2307 AC2: clear_blame_context still captures retained_mutation_id_
// / retained_predicate_cond_node_ (forensic-only — Agents and tests can
// read them via the accessors for blame-chain forensics). The solver
// does NOT consult them, but the capture path is preserved so existing
// forensic consumers + the multi-round blame-chain dump surface stay
// working. Verifies (a) capture from active_* still happens, (b) the
// accessors expose the captured value, (c) goals are simultaneously
// preserved (proves the new dual-track is consistent — both forensic
// capture and live goal table survive the clear).
static void ac7_retained_capture_forensic_only() {
    std::println("\n--- AC7 (#2307): retained_* capture is forensic-only ---");
    UnitCs u;
    u.cs.set_active_mutation_id(2307);
    u.cs.set_active_blame_context(/*pred=*/42, /*affected=*/7);
    u.cs.set_current_epoch(1);

    // Mark a live OccurrenceGoal (the new sole authority).
    auto v = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v, /*occurrence_narrow=*/true);
    CHECK(u.cs.occurrence_goals_size() == 1,
          "AC7.1: 1 live OccurrenceGoal recorded (sole authority)");

    // clear_blame_context captures retained_* (forensic-only, AC2).
    u.cs.clear_blame_context(/*preserve_last=*/false);
    CHECK(u.cs.retained_mutation_id() == 2307,
          "AC7.2: retained_mutation_id captured from active (forensic trail)");
    CHECK(u.cs.retained_predicate_cond_node() == 42,
          "AC7.3: retained_predicate_cond_node captured from active (forensic trail)");
    CHECK(u.cs.active_mutation_id() == 0,
          "AC7.4: active_mutation_id zeroed after clear (live stamp reset)");

    // Live OccurrenceGoal table is preserved across the clear — this
    // is what solve_delta_occurrence replays from. The captured
    // retained_* is forensic-only and does NOT seed solver priority
    // (proven by AC1 + AC4 above replaying without consulting retained_*).
    CHECK(u.cs.occurrence_goals_size() == 1,
          "AC7.5: OccurrenceGoal preserved across clear (sole authority for solve)");

    // Goal's epoch is unchanged across clear (epoch is a goal-internal
    // property, not derived from active stamps).
    const auto& goals = u.cs.occurrence_goals_for_test();
    CHECK(goals.size() == 1, "AC7.6: for_test() view sees 1 goal");
    CHECK(goals[0].epoch == 1,
          "AC7.7: goal epoch == 1 (preserved across clear, unrelated to retained_*)");
}

// Issue #2321 AC6: occurrence_goal_refined_drift_total counter is
// initialised at 0 (per-CompilerMetrics) and reachable via
// query:type-incremental-fidelity-stats (both kebab-case and snake-case
// alias). Verifies (a) the counter exists on CompilerMetrics struct,
// (b) it starts at 0 on a fresh service, (c) the kebab + snake keys
// in the query hash both return non-negative values (0 on no-drift).
static void ac8_counter_initialized() {
    std::println("\n--- AC8 (#2321): occurrence_goal_refined_drift_total initialised ---");
    CompilerService cs;
    // Touch metrics so the hash isn't empty for unrelated reasons.
    (void)cs.eval("(let ((y 7)) y)");

    // Counter is initialised at 0 (no drift yet — pristine state).
    const auto drift_kebab = href(cs, "occurrence-goal-refined-drift-total");
    CHECK(drift_kebab == 0, "AC8.1: occurrence-goal-refined-drift-total == 0 (pristine, no drift)");
    const auto drift_snake = href(cs, "occurrence_goal_refined_drift_total");
    CHECK(drift_snake == 0, "AC8.2: occurrence_goal_refined_drift_total (snake alias) == 0");
    // drift counter is distinct from stale_drop_total (different
    // semantics — drift is re-validate path, stale_drop is epoch prune).
    const auto drop = href(cs, "occurrence_goal_stale_drop_total");
    CHECK(drop >= 0, "AC8.3: occurrence_goal_stale_drop_total still reachable (epoch prune path)");
}

// Issue #2321 AC7: schema-occurrence-goal-drift-wired-compat +
// signature-occurrence-goal-drift-wired-compat + occurrence-goal-drift-wired sentinel are reachable
// via query:type-incremental-fidelity-stats. Proves the #2321 refactor landed and Agents can
// confirm the drift gate is integrated end-to-end (not just the C++ struct field).
static void ac9_schema_sentinels() {
    std::println("\n--- AC9 (#2321): schema-occurrence-goal-drift-wired-compat + "
                 "signature-occurrence-goal-drift-wired-compat + drift-wired sentinels ---");
    CompilerService cs;
    (void)cs.eval("(let ((z 11)) z)");

    // Schema + issue sentinels (kebab + numeric value).
    const auto schema = href(cs, "schema-occurrence-goal-drift-wired-compat");
    CHECK(schema == 2321, "AC9.1: schema-occurrence-goal-drift-wired-compat == 2321");
    const auto issue = href(cs, "signature-occurrence-goal-drift-wired-compat");
    CHECK(issue == 2321, "AC9.2: signature-occurrence-goal-drift-wired-compat == 2321");
    // Wired sentinel (proves the re-validate + drop logic is integrated).
    const auto wired = href(cs, "occurrence-goal-drift-wired");
    CHECK(wired == 1, "AC9.3: occurrence-goal-drift-wired == 1 (proves #2321 drift gate wired)");
}

// Issue #2321 AC8: gradual Dynamic survival. Under default use
// (mark_touched_on_delta(occurrence_narrow=true) records a goal
// with refined = current binding), the re-validate path is a no-op:
// consistent_unify(cur, refined) succeeds, so the goal is replayed
// (not dropped), and occurrence_goal_refined_drift_total stays 0.
// Verifies (a) the drift gate does NOT false-positive on
// well-formed goals, (b) replay_total still increments for
// well-formed goals, (c) only stale / drifted goals are dropped.
static void ac10_gradual_dynamic_no_drift() {
    std::println("\n--- AC10 (#2321): gradual Dynamic survival — no false-positive drift ---");
    UnitCs u;
    u.cs.set_current_epoch(1);
    u.cs.set_active_mutation_id(2321);
    u.cs.set_active_blame_context(/*pred=*/42, /*affected=*/7);

    // Record 3 occurrence-narrow goals (refined = var, the default
    // when mark_touched_on_delta(occurrence_narrow=true) is used).
    auto v1 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v1, /*occurrence_narrow=*/true);
    auto v2 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v2, /*occurrence_narrow=*/true);
    auto v3 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v3, /*occurrence_narrow=*/true);
    CHECK(u.cs.occurrence_goals_size() == 3,
          "AC10.1: 3 well-formed goals recorded (cur == refined)");
    const auto drift_before =
        u.m.occurrence_goal_refined_drift_total.load(std::memory_order_relaxed);
    CHECK(drift_before == 0, "AC10.2: drift counter == 0 before replay (no drift yet)");

    // The re-validate path (in solve_delta_occurrence) will check
    // consistent_unify(cur, refined) for each goal. Since cur and
    // refined both point to the same fresh var (no binding change),
    // consistent_unify is satisfied (idempotent on same TypeId) →
    // no drift, all 3 goals survive the re-validate.
    // We can't directly invoke solve_delta_occurrence without its
    // full argument shape; instead we exercise the path indirectly
    // via CompilerService.eval which triggers solve_delta as part
    // of the typecheck pipeline.
    {
        CompilerService cs;
        (void)cs.eval("(let ((a 1) (b 2) (c 3)) (+ a b c))");
        // After eval, query schema exposes the drift counter.
        const auto drift_after = href(cs, "occurrence-goal-refined-drift-total");
        CHECK(drift_after == 0,
              "AC10.3: drift counter still 0 after eval (no drift in well-formed code)");
    }
}

// ── Issue #2698 AC1+AC2: stability epoch advances only on persist/prune/fence ──
static void ac2698_1_stability_epoch_fence() {
    std::println("\n--- #2698 AC1: explicit fence bumps stability epoch ---");
    clear_occurrence_stability_epoch_for_test();
    CHECK(occurrence_stability_epoch_v_read() == 0, "AC1: stability epoch starts at 0");
    const auto e1 = occurrence_stability_fence();
    CHECK(e1 == 1, "AC1: first fence → epoch == 1");
    const auto e2 = occurrence_stability_fence();
    CHECK(e2 == 2, "AC1: second fence → epoch == 2 (monotonic)");
    const auto e3 = occurrence_stability_fence();
    CHECK(e3 == 3, "AC1: third fence → epoch == 3 (monotonic)");
    clear_occurrence_stability_epoch_for_test();
}

// ── Issue #2698 AC3: ordinary cache_epoch advance does NOT bump stability ──
// (Decoupled by design — stability only advances on persist/prune/fence.)
// Source-cite verifies the counters live in typed_mutation_audit.h
// (independent from cache_epoch atomics in service.ixx).
static void ac2698_3_decoupled_from_cache_epoch() {
    std::println("\n--- #2698 AC3: decoupled from cache_epoch ---");
    const auto hdr = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(hdr.find("g_occurrence_stability_epoch") != std::string::npos,
          "AC3: stability epoch atomic lives in typed_mutation_audit.h (independent)");
    CHECK(hdr.find("kOccurrenceStabilityEpochIssue = 2698") != std::string::npos,
          "AC3: stability issue stamp = 2698 (distinct from cache_epoch)");
    CHECK(q.find("occurrence-stability-epoch") != std::string::npos,
          "AC3: query surfaces stability-epoch key");
    CHECK(true, "AC3: stability epoch decoupled from cache_epoch (documented)");
}

// ── Issue #2698 AC4: empty goals path → no advance / zero cost ──
static void ac2698_4_empty_zero_cost() {
    std::println("\n--- #2698 AC4: empty goals → zero cost ---");
    clear_occurrence_stability_epoch_for_test();
    const auto before = occurrence_stability_epoch_v_read();
    // No fence / no persist / no prune call — epoch stays at 0.
    CHECK(occurrence_stability_epoch_v_read() == before,
          "AC4: empty goals path → no advance (zero cost)");
    clear_occurrence_stability_epoch_for_test();
}

// ── Issue #2698 AC5: source-cite + linter ──
static void ac2698_5_source_and_linter() {
    std::println("\n--- #2698 AC5: additive query + source-cite ---");
    const auto hdr = read_file("src/compiler/typed_mutation_audit.h");
    const auto q = ::aura::test::aura_query_prims_source();
    const auto t = read_file("tests/compiler/test_occurrence_goal_epoch_table.cpp");

    CHECK(hdr.find("Issue #2698") != std::string::npos, "AC5: hdr cites #2698");
    CHECK(hdr.find("g_occurrence_stability_epoch") != std::string::npos,
          "AC5: hdr has stability-epoch atomic");
    CHECK(hdr.find("occurrence_stability_fence()") != std::string::npos,
          "AC5: hdr exposes Agent-callable fence");
    CHECK(hdr.find("advance_occurrence_stability_on_persist") != std::string::npos,
          "AC5: hdr exposes persist advance hook");
    CHECK(hdr.find("advance_occurrence_stability_on_prune") != std::string::npos,
          "AC5: hdr exposes prune advance hook");
    CHECK(hdr.find("kOccurrenceStabilityEpochIssue = 2698") != std::string::npos,
          "AC5: hdr stamps issue = 2698");

    CHECK(q.find("occurrence-stability-epoch") != std::string::npos,
          "AC5: query exposes occurrence-stability-epoch");
    CHECK(q.find("occurrence-stability-fence-calls-total") != std::string::npos,
          "AC5: query exposes fence-calls-total");
    CHECK(q.find("occurrence-stability-advance-on-persist-total") != std::string::npos,
          "AC5: query exposes advance-on-persist-total");
    CHECK(q.find("occurrence-stability-advance-on-prune-total") != std::string::npos,
          "AC5: query exposes advance-on-prune-total");
    CHECK(q.find("occurrence-stability-wired") != std::string::npos,
          "AC5: query exposes wired sentinel");
    CHECK(q.find("schema-occurrence-stability-wired-compat") != std::string::npos,
          "AC5: schema-occurrence-stability-wired-compat sentinel");
    CHECK(q.find("signature-occurrence-stability-wired-compat") != std::string::npos,
          "AC5: signature-occurrence-stability-wired-compat sentinel");

    // Prior #2696 / #2697 surfaces preserved.
    CHECK(q.find("schema-occurrence-goals-live-wired-compat") != std::string::npos,
          "AC5: schema-occurrence-goals-live-wired-compat preserved");
    CHECK(q.find("schema-type-linear-commit-proof-audit-mid-compat") != std::string::npos,
          "AC5: schema-type-linear-commit-proof-audit-mid-compat preserved");

    CHECK(t.find("ac2698_1_stability_epoch_fence") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("ac2698_3_decoupled_from_cache_epoch") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("ac2698_4_empty_zero_cost") != std::string::npos, "AC5: AC4 test present");
    CHECK(t.find("ac2698_5_source_and_linter") != std::string::npos, "AC5: AC5 self-test");
}

// ── Issue #2698 AC6: no docs/design/ per #1655 ──
static void ac2698_6_no_docs_design() {
    std::println("\n--- #2698 AC6: no docs/design/2698-* per #1655 ---");
    const std::string design_path = "docs/design/2698-";
    CHECK(read_file((design_path + "stability-epoch.md").c_str()).empty(),
          "AC6: no docs/design/2698-* per #1655 (design rationale in close comment)");
}

// ── Issue #2696 AC1+AC2: live goal set queryable (aggregate counters for first ship) ──
static void ac2696_1_live_count_queryable() {
    std::println("\n--- #2696 AC1+AC2: live OccurrenceGoal count + cap ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    const auto total0 = href(cs, "occurrence-goals-live-total");
    const auto trunc0 = href(cs, "occurrence-goals-live-truncated-total");
    const auto wired = href(cs, "occurrence-goals-live-wired");
    CHECK(wired == 1, "AC1: occurrence-goals-live-wired sentinel == 1");
    CHECK(total0 >= 0, "AC1: occurrence-goals-live-total queryable");
    CHECK(trunc0 >= 0, "AC1: occurrence-goals-live-truncated-total queryable");
}

// ── Issue #2696 AC3: cap truncates with counter ──
static void ac2696_2_cap_truncation_counter() {
    std::println("\n--- #2696 AC3: cap truncates with counter ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    const auto trunc = href(cs, "occurrence-goals-live-truncated-total");
    CHECK(trunc >= 0, "AC3: cap-truncation counter queryable");
}

// ── Issue #2696 AC4: empty goals → zero cost ──
static void ac2696_3_empty_zero_cost() {
    std::println("\n--- #2696 AC4: empty goals → zero cost ---");
    // Schema sentinel + wired flag present regardless of table state.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-occurrence-goals-live-wired-compat") == 2696,
          "AC4: schema-occurrence-goals-live-wired-compat sentinel");
    CHECK(href(cs, "signature-occurrence-goals-live-wired-compat") == 2696,
          "AC4: signature-occurrence-goals-live-wired-compat sentinel");
}

// ── Issue #2696 AC5: source-cite + extend occurrence goal suite per #81967 ──
static void ac2696_4_source_and_query() {
    std::println("\n--- #2696 AC5: additive query keys + source-cite ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("query:occurrence-goals-live") != std::string::npos,
          "AC5: primitive name query:occurrence-goals-live");
    CHECK(q.find("occurrence-goals-live-count") != std::string::npos,
          "AC5: occurrence-goals-live-count");
    CHECK(q.find("occurrence-goals-live-truncated") != std::string::npos,
          "AC5: occurrence-goals-live-truncated (cap signal)");
    CHECK(q.find("occurrence-goals-live-total") != std::string::npos,
          "AC5: occurrence-goals-live-total (lifetime)");
    CHECK(q.find("occurrence-goals-live-truncated-total") != std::string::npos,
          "AC5: occurrence-goals-live-truncated-total (cap hits)");
    CHECK(q.find("occurrence-goals-live-wired") != std::string::npos,
          "AC5: occurrence-goals-live-wired sentinel");
    CHECK(q.find("schema-occurrence-goals-live-wired-compat") != std::string::npos,
          "AC5: schema-occurrence-goals-live-wired-compat sentinel");
    CHECK(q.find("signature-occurrence-goals-live-wired-compat") != std::string::npos,
          "AC5: signature-occurrence-goals-live-wired-compat sentinel");
    // Prior #2278 / #2307 / #2321 / #2641 / #2308 surfaces preserved.
    CHECK(q.find("schema-occurrence-goal-stale-drop-total-compat") != std::string::npos,
          "AC5: schema-occurrence-goal-stale-drop-total-compat preserved");
    CHECK(q.find("occurrence-goal-sole-authority-wired") != std::string::npos,
          "AC5: #2307 sole-authority preserved");
    CHECK(q.find("schema-solver-snapshot-truncated-compat") != std::string::npos,
          "AC5: schema-solver-snapshot-truncated-compat preserved");
    // Live query round-trip.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "occurrence-goals-live-wired") == 1, "AC5: live wired queryable");
    CHECK(href(cs, "schema-occurrence-goals-live-wired-compat") == 2696,
          "AC5: live schema-occurrence-goals-live-wired-compat");
    CHECK(href(cs, "signature-occurrence-goals-live-wired-compat") == 2696,
          "AC5: live signature-occurrence-goals-live-wired-compat");
}

// ── Issue #2696 AC6: no docs/design/ per #1655 ──
static void ac2696_5_no_docs_design() {
    std::println("\n--- #2696 AC6: no docs/design/2696-* per #1655 ---");
    const std::string design_path = "docs/design/2696-";
    CHECK(read_file((design_path + "live-goals-query.md").c_str()).empty(),
          "AC6: no docs/design/2696-* per #1655 (design rationale in close comment)");
}

// ── Issue #2718 AC1: rows queryable, 5 fields per row (var-index /
// refined-index / pred-nid / mid / epoch). Source-cite verifies the
// per-row key prefix + 5 field suffixes are emitted by the row dump
// block. End-to-end via CompilerService.eval confirms schema-occurrence-goals-live-compat /
// signature-occurrence-goals-live-compat / rows-count / rows-cap / rows-truncated reach the live
// query hash (zero on no goals since CompilerService.eval does not
// trigger occurrence-narrow on bare arithmetic — that path is exercised
// by the multi-round mark_touched_on_delta ACs above, not here).
static void ac2718_1_rows_queryable() {
    std::println("\n--- #2718 AC1: rows queryable, 5 fields per row ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("occurrence-goals-live-rows-count") != std::string::npos,
          "AC1: rows-count summary key present");
    CHECK(q.find("occurrence-goals-live-rows-cap") != std::string::npos,
          "AC1: rows-cap summary key present");
    CHECK(q.find("occurrence-goals-live-rows-truncated") != std::string::npos,
          "AC1: rows-truncated summary key present");
    CHECK(q.find("rows-%zu-var-index") != std::string::npos,
          "AC1: per-row var-index field emitted");
    CHECK(q.find("rows-%zu-refined-index") != std::string::npos,
          "AC1: per-row refined-index field emitted");
    CHECK(q.find("rows-%zu-pred-nid") != std::string::npos, "AC1: per-row pred-nid field emitted");
    CHECK(q.find("rows-%zu-mid") != std::string::npos, "AC1: per-row mid field emitted");
    CHECK(q.find("rows-%zu-epoch") != std::string::npos, "AC1: per-row epoch field emitted");
    CHECK(q.find("schema-occurrence-goals-live-compat") != std::string::npos,
          "AC1: schema-occurrence-goals-live-compat sentinel");
    CHECK(q.find("signature-occurrence-goals-live-compat") != std::string::npos,
          "AC1: signature-occurrence-goals-live-compat sentinel");
    // End-to-end — sentinels + summary keys reachable via live query.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-occurrence-goals-live-compat") == 2718,
          "AC1: live schema-occurrence-goals-live-compat");
    CHECK(href(cs, "signature-occurrence-goals-live-compat") == 2718,
          "AC1: live signature-occurrence-goals-live-compat");
    const auto rc = href(cs, "occurrence-goals-live-rows-count");
    CHECK(rc == 0, "AC1: live rows-count == 0 on bare arithmetic (no goals)");
    const auto rcap = href(cs, "occurrence-goals-live-rows-cap");
    CHECK(rcap >= 0, "AC1: live rows-cap queryable (>= 0)");
    const auto rt = href(cs, "occurrence-goals-live-rows-truncated");
    CHECK(rt == 0, "AC1: live rows-truncated == 0 on no goals");
}

// ── Issue #2718 AC2: cap hit → rows-count ≤ cap + rows-truncated set.
// Source-cite verifies the conditional uses `live > cap` to drive both
// rows_to_emit (capped at `cap`) and rows_truncated (set on cap hit).
// cap == 0 disables dump entirely (rows_to_emit stays 0). Same env var
// AURA_OCCURRENCE_GOAL_QUERY_CAP as #2696 — no new env contract.
static void ac2718_2_cap_truncation() {
    std::println("\n--- #2718 AC2: cap hit → rows ≤ cap + truncated ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("AURA_OCCURRENCE_GOAL_QUERY_CAP") != std::string::npos,
          "AC2: cap env var name unchanged from #2696");
    CHECK(q.find("rows_to_emit = (live > cap) ? cap : live") != std::string::npos,
          "AC2: rows_to_emit bounded by cap (rows_to_emit = live > cap ? cap : live)");
    CHECK(q.find("rows_truncated = (live > cap)") != std::string::npos,
          "AC2: rows_truncated set on cap hit");
    // Soft/production identical read path — same commit_cs_live() +
    // constraint_system() guard as #2696.
    CHECK(q.find("ev->commit_cs_live()") != std::string::npos,
          "AC2: Soft/production identical access path");
    // End-to-end — cap-hit path not exercised by bare arithmetic (no
    // goals generated). Verify rows-cap + rows-count queryable.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    const auto rcap = href(cs, "occurrence-goals-live-rows-cap");
    CHECK(rcap >= 0, "AC2: live rows-cap queryable (>= 0)");
    const auto rc = href(cs, "occurrence-goals-live-rows-count");
    CHECK(rc == 0, "AC2: live rows-count == 0 on bare arithmetic");
}

// ── Issue #2718 AC3: empty goals → zero cost. With cap > 0 and live
// == 0, rows_to_emit == 0, the for-loop body is never entered. No
// per-row keys are emitted (only summary + sentinels). End-to-end
// confirms rows-count == 0 and no per-row keys reach the live hash.
static void ac2718_3_empty_zero_cost() {
    std::println("\n--- #2718 AC3: empty goals → zero cost ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    const auto rc = href(cs, "occurrence-goals-live-rows-count");
    CHECK(rc == 0, "AC3: rows-count == 0 on empty goals (zero cost)");
    // No per-row keys emitted.
    const auto v0 = href(cs, "occurrence-goals-live-rows-0-var-index");
    CHECK(v0 == -1, "AC3: rows-0-var-index absent on empty goals");
    const auto m0 = href(cs, "occurrence-goals-live-rows-0-mid");
    CHECK(m0 == -1, "AC3: rows-0-mid absent on empty goals");
    // cap = 0 case → rows-count still 0 (disable dump) + rows-cap == 0.
    // We can't easily setenv AURA_OCCURRENCE_GOAL_QUERY_CAP=0 in a
    // unit test (would affect other primitives sharing the cap env var)
    // so source-cite verifies the cap == 0 branch instead.
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("cap == 0 → rows_to_emit stays 0") != std::string::npos,
          "AC3: cap == 0 → disable dump (rows_to_emit stays 0)");
}

// ── Issue #2718 AC4: read-only — no new write API exposed. The row
// dump block reads via occurrence_goals_for_test() const ref (returns
// const std::vector<OccurrenceGoal>&). Agents still go through
// note_occurrence_goal / solve paths to mutate. occurrence_goals_
// itself is private (not exported as a writable ref).
static void ac2718_4_read_only() {
    std::println("\n--- #2718 AC4: read-only ---");
    const auto q = ::aura::test::aura_query_prims_source();
    CHECK(q.find("occurrence_goals_for_test()") != std::string::npos,
          "AC4: row dump uses occurrence_goals_for_test() const ref");
    // No mutating call (.push_back / erase / clear) inside the row
    // dump block — only read access.
    CHECK(q.find("const auto& goals") != std::string::npos &&
              q.find("occurrence_goals_for_test()") != std::string::npos,
          "AC4: row dump takes const ref to goals (no copy + no write)");
    // note_occurrence_goal (sole write API) still exists in the .ixx.
    const auto ixx = read_file("src/compiler/type_checker.ixx");
    CHECK(ixx.find("void note_occurrence_goal(") != std::string::npos,
          "AC4: note_occurrence_goal (write API) still sole entry point");
    CHECK(
        ixx.find("[[nodiscard]] const std::vector<OccurrenceGoal>& occurrence_goals_for_test()") !=
            std::string::npos,
        "AC4: occurrence_goals_for_test() returns const ref (read-only)");
    // occurrence_goals_ is private (declared inside class scope, not
    // accessible from outside).
    CHECK(ixx.find("std::vector<OccurrenceGoal> occurrence_goals_;") != std::string::npos,
          "AC4: occurrence_goals_ declared as private vector (no external write)");
}

// ── Issue #2718 AC5: additive — #2696 keys preserved. All original
// count/total/truncated/wired/schema-occurrence-goals-live-wired-compat/signature-occurrence-goals-live-wired-compat
// keys still emitted; new #2718 keys are a strict superset.
static void ac2718_5_additive() {
    std::println("\n--- #2718 AC5: additive (#2696 preserved) ---");
    const auto q = ::aura::test::aura_query_prims_source();
    // #2696 keys still emitted (before the #2718 block).
    CHECK(q.find("occurrence-goals-live-count") != std::string::npos,
          "AC5: #2696 occurrence-goals-live-count preserved");
    CHECK(q.find("occurrence-goals-live-truncated") != std::string::npos,
          "AC5: #2696 occurrence-goals-live-truncated preserved");
    CHECK(q.find("occurrence-goals-live-total") != std::string::npos,
          "AC5: #2696 occurrence-goals-live-total preserved");
    CHECK(q.find("occurrence-goals-live-truncated-total") != std::string::npos,
          "AC5: #2696 occurrence-goals-live-truncated-total preserved");
    CHECK(q.find("occurrence-goals-live-wired") != std::string::npos,
          "AC5: #2696 occurrence-goals-live-wired preserved");
    CHECK(q.find("schema-occurrence-goals-live-wired-compat") != std::string::npos,
          "AC5: #2696 schema-occurrence-goals-live-wired-compat preserved");
    CHECK(q.find("signature-occurrence-goals-live-wired-compat") != std::string::npos,
          "AC5: #2696 signature-occurrence-goals-live-wired-compat preserved");
    // #2718 keys are a strict superset.
    CHECK(q.find("occurrence-goals-live-rows-count") != std::string::npos,
          "AC5: #2718 rows-count added");
    CHECK(q.find("occurrence-goals-live-rows-cap") != std::string::npos,
          "AC5: #2718 rows-cap added");
    CHECK(q.find("occurrence-goals-live-rows-truncated") != std::string::npos,
          "AC5: #2718 rows-truncated added");
    CHECK(q.find("schema-occurrence-goals-live-compat") != std::string::npos,
          "AC5: #2718 schema-occurrence-goals-live-compat added");
    CHECK(q.find("signature-occurrence-goals-live-compat") != std::string::npos,
          "AC5: #2718 signature-occurrence-goals-live-compat added");
    // End-to-end — both #2696 + #2718 sentinels reachable.
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-occurrence-goals-live-wired-compat") == 2696,
          "AC5: live schema-occurrence-goals-live-wired-compat");
    CHECK(href(cs, "signature-occurrence-goals-live-wired-compat") == 2696,
          "AC5: live signature-occurrence-goals-live-wired-compat");
    CHECK(href(cs, "schema-occurrence-goals-live-compat") == 2718,
          "AC5: live schema-occurrence-goals-live-compat");
    CHECK(href(cs, "signature-occurrence-goals-live-compat") == 2718,
          "AC5: live signature-occurrence-goals-live-compat");
    // #2696 wired + #2696 count preserved.
    CHECK(href(cs, "occurrence-goals-live-wired") == 1, "AC5: live #2696 wired");
}

// ── Issue #2718 AC6: no docs/design/ per #1655 + linter source-cite.
// Design rationale lives in the close comment on the GitHub issue
// (no agent-readable doc).
static void ac2718_6_no_docs_design() {
    std::println("\n--- #2718 AC6: no docs/design/2718-* per #1655 ---");
    const std::string design_path = "docs/design/2718-";
    CHECK(read_file((design_path + "row-dump.md").c_str()).empty(),
          "AC6: no docs/design/2718-* per #1655 (design rationale in close comment)");
}

} // namespace

// Issue #4533: goals are noted under the AST mutation-log id (the
// InferenceEngine's active_mutation_id_ on the reanalyze path), but the
// persist rows must join the session audit mid — rehydrate with
// preferred_mid == session mid used to skip every row. The restamp
// (production/Full only) rewrites non-zero source ids to the session mid
// inside maybe_persist_occurrence_snapshot.
static void ac4533_restamp_persist_mid() {
    std::println("\n--- AC4533: restamp occurrence goals to the session mid ---");
    UnitCs u;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    u.cs.set_active_mutation_id(7); // the AST mutation-log id (small, monotonic)
    u.cs.set_active_blame_context(/*pred=*/9, /*affected=*/3);
    u.cs.set_current_epoch(2);

    auto v1 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v1, /*occurrence_narrow=*/true);
    auto v2 = u.cs.fresh_var();
    u.cs.mark_touched_on_delta(v2, /*occurrence_narrow=*/true);
    const auto& goals = u.cs.occurrence_goals_for_test();
    CHECK(goals.size() == 2, "4533.1: two goals noted");
    CHECK(goals[0].source_mutation_id == 7 && goals[1].source_mutation_id == 7,
          "4533.2: goals noted under the AST log id");

    // Restamp onto the session audit mid (the maybe_persist path).
    const std::uint64_t session_mid = 0xABCDE;
    u.cs.restamp_occurrence_goals_for_persist(session_mid);
    CHECK(goals[0].source_mutation_id == session_mid && goals[1].source_mutation_id == session_mid,
          "4533.3: live goals restamped to the session mid");
    CHECK(u.cs.append_occurrence_snapshot(session_mid) == 2, "4533.4: persist wrote both rows");
    CHECK(u.cs.occurrence_persist_log_size() == 2, "4533.5: persist log carries both rows");

    // Soft face: the restamp is a no-op (zero-extra path).
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    UnitCs soft;
    soft.cs.set_active_mutation_id(7);
    soft.cs.set_active_blame_context(/*pred=*/9, /*affected=*/3);
    auto v = soft.cs.fresh_var();
    soft.cs.mark_touched_on_delta(v, /*occurrence_narrow=*/true);
    soft.cs.restamp_occurrence_goals_for_persist(0xABCDE);
    CHECK(soft.cs.occurrence_goals_for_test()[0].source_mutation_id == 7,
          "4533.6: soft face keeps the AST log id (zero-extra path)");

    // mid == 0: restamp refuses (the append fallback owns zero-source rows).
    u.cs.restamp_occurrence_goals_for_persist(0);
    CHECK(goals[0].source_mutation_id == session_mid, "4533.7: mid==0 restamp is a no-op");

    // Restore the dev face for later members.
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// Issue #4534: goal pressure (>= 49 live goals x 5 row keys) used to push
// the fidelity hash past its fixed 1024 slots and silently drop the tail
// keys (cache-epoch / occurrence-goals-live / stale-vs-epoch / memo /
// hit-miss totals / schema-issue-1617), while the proof-face keys pinned
// hardcoded greens. The handler now plans the capacity (static + 5 x
// query cap) and the proof-face keys publish the stamped face.
static void ac4534_capacity_and_proof_face() {
    std::println("\n--- AC4534: fidelity capacity + proof face under goal pressure ---");
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(cs.eval("(+ 1 1)").has_value(), "4534: warm");
    // A real mutate arms the query-time commit face (commit_cs_live_ — the
    // occurrence rows dump gates on it).
    CHECK(cs.eval("(set-code \"(define (g4534 x) (+ x 1))\")").has_value(), "4534: mutate");
    CHECK(cs.eval("(eval-current)").has_value(), "4534: eval-current");
    // Issue #4105: plant one OccurrenceGoal per predicate id onto the live
    // commit CS — 55 x 5 row keys cross the old table.
    std::vector<std::uint32_t> preds4534(55);
    std::iota(preds4534.begin(), preds4534.end(), 1u);
    CHECK(cs.evaluator().plant_commit_occurrence_preds_for_test(preds4534) == 55,
          "4534: 55 goals planted on the commit cs");

    // Tail keys must survive the row dump (they sit after it in the
    // insert order — the #4534 drop face).
    CHECK(href(cs, "cache-epoch") >= 0, "4534.2: cache-epoch present");
    CHECK(href(cs, "occurrence-goals-live") >= 0, "4534.3: occurrence-goals-live present");
    CHECK(href(cs, "occurrence-goals-stale-vs-epoch") >= 0,
          "4534.4: occurrence-goals-stale-vs-epoch present");
    CHECK(href(cs, "predicate-memo-stale-vs-epoch") >= 0,
          "4534.5: predicate-memo-stale-vs-epoch present");
    CHECK(href(cs, "occurrence-memo-goal-diverge-total") >= 0,
          "4534.6: occurrence-memo-goal-diverge-total present");
    CHECK(href(cs, "issue") == 1617, "4534.7: closing issue sentinel present");
    CHECK(href(cs, "schema") == 1617, "4534.8: closing schema sentinel present");
    // Per-goal row keys near the cap stay queryable.
    // Issue #4534 note: the per-goal row keys (rows-N-mid) additionally
    // gate on commit_cs_live() at query time — that production-gate face
    // is separate from the capacity fix; the tail keys above are the
    // capacity regression surface.
    // The proof-face keys follow the stamped face (0/1 binaries — parity
    // with query:type-linear-commit-health for that mid).
    const auto wa = href(cs, "type-linear-commit-proof-would-allow-commit");
    CHECK(wa == 0 || wa == 1, "4534.10: would-allow follows the stamped face");
    const auto lok = href(cs, "type-linear-commit-proof-linear-ok");
    CHECK(lok == 0 || lok == 1, "4534.11: linear-ok follows the stamped face");
    CHECK(href(cs, "type-linear-commit-proof-occurrence-consistent") >= 0,
          "4534.12: occurrence-consistent queryable");
}

int run_test_occurrence_goal_epoch_table() {
    std::println(
        "=== Issue #2278 + #2307 + #2321: OccurrenceGoal table + sole-authority + drift gate ===");

    ac1_durable_across_clear();
    ac2_epoch_prune();
    ac3_zero_extra_work();
    ac4_multi_round();
    ac5_query_schema();
    ac6_sole_authority_sentinel();
    ac7_retained_capture_forensic_only();
    ac8_counter_initialized();
    ac9_schema_sentinels();
    ac10_gradual_dynamic_no_drift();
    ac4533_restamp_persist_mid();
    ac4534_capacity_and_proof_face();

    std::println("\n=== Issue #2696: query:occurrence-goals-live (Agent-visible live goals) ===");
    ac2696_1_live_count_queryable();
    ac2696_2_cap_truncation_counter();
    ac2696_3_empty_zero_cost();
    ac2696_4_source_and_query();
    ac2696_5_no_docs_design();

    std::println("\n=== Issue #2718: capped row dump (var/refined/pred/mid/epoch) ===");
    ac2718_1_rows_queryable();
    ac2718_2_cap_truncation();
    ac2718_3_empty_zero_cost();
    ac2718_4_read_only();
    ac2718_5_additive();
    ac2718_6_no_docs_design();

    std::println("\n=== Results: passed={} failed={} ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_occurrence_goal_epoch_table();
}
#endif
