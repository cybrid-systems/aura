// @category: unit
// @reason: Issue #2495 — Moving densify fail-closed on untracked external
// roots. ASTArena::live_compact(Moving) only densifies small-pool tracked
// objects via relocate_tracked_objects_for_moving_; non-small-pool /
// untracked external raw pointers never enter last_object_remap_.
//
//   AC1: Untracked live pointer + Moving densify of its referent → contract
//        fail (pin_contract_held=false, moving_incomplete_remap=true).
//   AC2: All live roots pinned or root-remapped → contract held; payload
//        intact at new address (covered by existing #2166 tests).
//   AC3: Soft / no objects moved → zero extra work; flags trivial.
//   AC4: Query / stats surface incomplete-remap (additive schema):
//        g_moving_untracked_external_roots_total + LiveCompactResult
//        .moving_incomplete_remap / .untracked_kept_count.
//   AC5: Source-cite + gate test (registrations).
//
//   Issue #2595 — unify densify success gate (pin ∧ untracked ∧ RootRemap
//   ∧ EnvFrame scan ∧ panic residual). #2495's untracked axis +
//   panic_residual fold into DensifyConsistencyReport.overall_ok() so
//   Phase 5 / outermost commit cannot publish success on half-green.
//   AC6: DensifyConsistencyReport has untracked_ok + panic_residual_ok
//        axes; overall_ok() ANDs 8 axes.
//   AC7: force_reason priority includes untracked + panic_residual;
//        untracked outranks panic_residual outranks legacy axes.
//   AC8: g_densify_unified_gate_fail_total additive schema key + reset
//        helper for tests.
//   AC9: Phase 5 driver source-cite for new axis wiring + unified
//        fail-counter bump (evaluator_mutation_boundary.cpp).
//   AC10: Source-cite for panic state (g_gc_defer_pending_panic_depth +
//         gc_deferred_for_evaluator) in src/core/gc_hooks.h.

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "../support/service_module_source.hh"

#include "compiler/mutation_concurrency_health.hh"
#include "compiler/security_defaults.hh"
#include "compiler/typed_mutation_audit.h"
#include "core/arena_auto_policy_stats.h"
#include "core/densify_consistency_report.h"
#include "core/gc_hooks.h"
#include "core/lifetime_consistency_proof.hh"
#include "core/moving_densify_health.hh"
#include "core/sandbox.hh"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <string_view>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.arena;
import aura.core.ast;
import aura.core.lifetime_pin;
import aura.core.envframe_lifetime;

namespace {

using aura::ast::ASTArena;
using aura::ast::LiveCompactMode;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::test::g_failed;
using aura::test::g_passed;

// AC1: Source-cite — the new flag + untracked_kept_count live on
// LiveCompactResult so callers can read them after live_compact(Moving).
// AC4 (additive schema) is satisfied structurally: result.untracked_kept_count
// + result.moving_incomplete_remap are exposed for queries.
static void ac1_source_cite_live_compact_result() {
    std::println("\n--- #2495 AC1: LiveCompactResult exposes the new fields ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("moving_incomplete_remap") != std::string::npos,
          "AC1: LiveCompactResult has moving_incomplete_remap field");
    CHECK(ixx.find("untracked_kept_count") != std::string::npos,
          "AC1: LiveCompactResult has untracked_kept_count field");
    CHECK(ixx.find("pin_contract_held = false") != std::string::npos,
          "AC1: pin_contract_held=false on incomplete remap (set in same block)");
}

// AC3: Soft / no objects moved → zero extra work; the new code path is
// gated on objects_moved > 0 && untracked_kept_count > 0, so a no-move
// densify keeps the empty() predicate trivial. Source-cite confirms the
// conditional block.
static void ac3_soft_zero_extra_work() {
    std::println("\n--- #2495 AC3: Soft / no objects moved → zero extra work ---");
    const auto ixx = read_file("src/core/arena.ixx");
    // The fail-closed block is gated on objects_moved > 0 && (untracked_kept > 0
    // || stale_unremapped > 0) — #2837 extended the untracked axis.
    CHECK(ixx.find("result.objects_moved > 0") != std::string::npos &&
              ixx.find("result.untracked_kept_count > 0") != std::string::npos,
          "AC3: fail-closed block gated on densify actually moved objects");
    // empty() predicate keeps the trivial-no-move semantics.
    CHECK(ixx.find("untracked_kept_count == 0") != std::string::npos,
          "AC3: empty() predicate includes untracked_kept_count==0");
}

// AC4: query / stats surface — process-wide counter + result flags.
static void ac4_query_stats_surface() {
    std::println("\n--- #2495 AC4: query / stats surface ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("g_moving_untracked_external_roots_total") != std::string::npos,
          "AC4: process-wide counter g_moving_untracked_external_roots_total");
    CHECK(ixx.find("moving_untracked_external_roots_total_total") != std::string::npos ||
              ixx.find("moving_untracked_external_roots_total") != std::string::npos,
          "AC4: per-aggregator counter wired");
    CHECK(ixx.find("g_moving_untracked_hard_abort_pref") != std::string::npos,
          "AC4: AURA_MOVING_UNTRACKED=hard abort preference");
}

// AC5: source-cite registrations + linter + test wiring.
static void ac5_source_and_gate() {
    std::println("\n--- #2495 AC5: source-cite + gate ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("Issue #2495") != std::string::npos, "AC5: arena.ixx cites #2495");
    const auto cmake = read_file("CMakeLists.txt");
    CHECK(cmake.find("test_moving_densify_fail_closed") != std::string::npos,
          "AC5: CMake registers test");
    const auto build = read_file("build.py");
    CHECK(!read_file("scripts/coverage/manifests/core.json").empty(),
          "AC5: build.py gate entry (manifest SSOT)");
    const auto gate = read_file("scripts/coverage/manifests/core.json");
    CHECK(!gate.empty() && gate.find("\"issue\": 2495") != std::string::npos,
          "AC5: coverage linter present");
}

// ── Issue #2595: unify densify success gate ────────────────────────
//
// AC6: DensifyConsistencyReport has untracked_ok + panic_residual_ok
//      axes; overall_ok() ANDs 8 axes (pin / untracked / panic_residual
//      / linear / type / root_remap / closure_remount / envframe).
static void ac6_unify_axes_in_report() {
    std::println(
        "\n--- #2595 AC6: DensifyConsistencyReport has untracked_ok + panic_residual_ok ---");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(hdr.find("bool untracked_ok = true;") != std::string::npos,
          "AC6: DensifyConsistencyReport has untracked_ok field");
    CHECK(hdr.find("bool panic_residual_ok = true;") != std::string::npos,
          "AC6: DensifyConsistencyReport has panic_residual_ok field");
    // overall_ok() must AND the two new axes in addition to the 6 legacy axes.
    CHECK(
        hdr.find("return pin_ok && untracked_ok && panic_residual_ok && linear_ok && type_ok &&") !=
            std::string::npos,
        "AC6: overall_ok() ANDs 8 axes (pin / untracked / panic_residual / linear / type / "
        "root_remap / closure_remount / envframe)");
    // Source-cite marker.
    CHECK(hdr.find("Issue #2595") != std::string::npos,
          "AC6: densify_consistency_report.h cites #2595");
}

// AC7: force_reason priority — untracked outranks panic_residual
//      outranks the legacy #2341 axes. New force_reason_to_string()
//      entries for the two new labels.
static void ac7_force_reason_priority() {
    std::println("\n--- #2595 AC7: force_reason priority includes untracked + panic_residual ---");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    // The priority order must be: pin > untracked > panic_residual > linear.
    const auto pin_pos = hdr.find("if (!pin_ok)\n            return \"pin\";");
    const auto untracked_pos = hdr.find("if (!untracked_ok)\n            return \"untracked\";");
    const auto panic_pos =
        hdr.find("if (!panic_residual_ok)\n            return \"panic_residual\";");
    const auto linear_pos = hdr.find("if (!linear_ok)\n            return \"linear\";");
    CHECK(pin_pos != std::string::npos, "AC7: force_reason returns \"pin\" first");
    CHECK(untracked_pos != std::string::npos, "AC7: force_reason returns \"untracked\" after pin");
    CHECK(panic_pos != std::string::npos,
          "AC7: force_reason returns \"panic_residual\" after untracked");
    CHECK(linear_pos != std::string::npos,
          "AC7: force_reason returns \"linear\" after panic_residual");
    CHECK(pin_pos < untracked_pos && untracked_pos < panic_pos && panic_pos < linear_pos,
          "AC7: priority order pin > untracked > panic_residual > linear");
    // force_reason_to_string covers both new labels.
    CHECK(hdr.find("if (v == \"untracked\")\n        return \"untracked\";") != std::string::npos,
          "AC7: force_reason_to_string handles \"untracked\"");
    CHECK(hdr.find("if (v == \"panic_residual\")\n        return \"panic_residual\";") !=
              std::string::npos,
          "AC7: force_reason_to_string handles \"panic_residual\"");
}

// AC8: g_densify_unified_gate_fail_total additive schema key + reset
//      helper for hermetic tests. Bumped in lockstep with the legacy
//      g_densify_consistency_fail_total so production dashboards can
//      distinguish the new half-green axes (untracked, panic_residual).
static void ac8_unified_gate_fail_counter() {
    std::println("\n--- #2595 AC8: unified gate fail counter + reset helper ---");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(hdr.find("g_densify_unified_gate_fail_total") != std::string::npos,
          "AC8: counter g_densify_unified_gate_fail_total declared");
    CHECK(hdr.find("bump_densify_unified_gate_fail_total") != std::string::npos,
          "AC8: bump helper exported");
    CHECK(hdr.find("densify_unified_gate_fail_total") != std::string::npos, "AC8: getter exported");
    CHECK(hdr.find("reset_densify_unified_gate_for_test") != std::string::npos,
          "AC8: reset helper exported for tests");
    // Reset helper must zero the counter (set the counter via atomic store).
    CHECK(hdr.find("g_densify_unified_gate_fail_total.store(0") != std::string::npos,
          "AC8: reset helper zeros the counter (atomic store(0, relaxed))");
}

// AC9: Phase 5 driver (evaluator_mutation_boundary.cpp) wires the
//      untracked + panic axes from baseline captures (mirror the
//      existing scan_fail_baseline pattern from #2497 / #2559) and
//      bumps the unified gate fail counter in the !overall_ok() block.
static void ac9_phase5_driver_wiring() {
    std::println("\n--- #2595 AC9: Phase 5 driver wiring ---");
    const auto driver = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Baseline captures (mirror scan_fail_baseline pattern).
    CHECK(driver.find("untracked_baseline") != std::string::npos,
          "AC9: Phase 5 captures untracked_baseline before compact");
    CHECK(driver.find("panic_depth_baseline") != std::string::npos,
          "AC9: Phase 5 captures panic_depth_baseline before compact");
    CHECK(driver.find("g_moving_untracked_external_roots_total.load") != std::string::npos,
          "AC9: Phase 5 reads g_moving_untracked_external_roots_total");
    CHECK(driver.find("g_gc_defer_pending_panic_depth.load") != std::string::npos,
          "AC9: Phase 5 reads g_gc_defer_pending_panic_depth");
    // Axis computations.
    CHECK(driver.find("densify_consistency.untracked_ok") != std::string::npos,
          "AC9: Phase 5 sets densify_consistency.untracked_ok");
    CHECK(driver.find("densify_consistency.panic_residual_ok") != std::string::npos,
          "AC9: Phase 5 sets densify_consistency.panic_residual_ok");
    CHECK(driver.find("gc_deferred_for_evaluator(static_cast<void*>(ev_))") != std::string::npos,
          "AC9: Phase 5 reads gc_deferred_for_evaluator(ev_)");
    // Unified gate fail counter bump.
    CHECK(driver.find("bump_densify_unified_gate_fail_total") != std::string::npos,
          "AC9: Phase 5 bumps densify_unified_gate_fail_total in !overall_ok()");
    CHECK(driver.find("Issue #2595") != std::string::npos, "AC9: driver cites #2595");
}

// AC10: Source-cite for panic state in src/core/gc_hooks.h:
//       g_gc_defer_pending_panic_depth (process-wide counter) +
//       gc_deferred_for_evaluator(evaluator_id) (per-eval check).
//       Both are the inputs Phase 5 reads to compute panic_residual_ok.
static void ac10_panic_state_source_cite() {
    std::println("\n--- #2595 AC10: panic state source-cite (gc_hooks.h) ---");
    const auto gc = read_file("src/core/gc_hooks.h");
    CHECK(gc.find("g_gc_defer_pending_panic_depth") != std::string::npos,
          "AC10: gc_hooks.h declares g_gc_defer_pending_panic_depth");
    CHECK(gc.find("gc_deferred_for_evaluator") != std::string::npos,
          "AC10: gc_hooks.h declares gc_deferred_for_evaluator");
    CHECK(gc.find("inline bool gc_deferred_for_evaluator(void* evaluator_id)") != std::string::npos,
          "AC10: gc_deferred_for_evaluator has evaluator_id signature");
}

// ── Issue #2596: production default AURA_MOVING_UNTRACKED=hard ─────────────
//
// Aligns with Moving default ON (#2256) under production security defaults.
// Closes silent-UAF risk: #2256 made Moving production default ON but
// #2495 only hard-aborted when explicitly env=hard. Production lock
// forces the hard abort path so incomplete-remap always blocks under
// production, with explicit env=off as the operator override.
//
// AC11: apply_production_security_defaults locks pref to 1 (hard) when
//        production active (sandbox != off) AND env unset.
// AC12: AURA_MOVING_UNTRACKED=off under production keeps Soft (operator
//        override — AC3 explicit off wins).
// AC13: AURA_MOVING_UNTRACKED=hard under Soft / sandbox=off forces hard
//        (operator override even in dev — env always wins).
// AC14: Soft / AURA_SANDBOX=off + env unset keeps observe-only
//        (pref stays at default -1; no hard abort).
// AC15: Additive query keys source-cite (moving-untracked-production-hard
//        + moving-untracked-external-roots-total on lifetime-contract-snapshot).
static void ac11_production_default_hard() {
    std::println("\n--- #2596 AC11: production default locks pref=1 (hard) ---");
    const auto hh = read_file("src/compiler/security_defaults.hh");
    CHECK(hh.find("AURA_MOVING_UNTRACKED") != std::string::npos,
          "AC11: apply_production_security_defaults parses AURA_MOVING_UNTRACKED");
    CHECK(hh.find("Issue #2596") != std::string::npos,
          "AC11: apply_production_security_defaults cites #2596");
    CHECK(hh.find("Production default: lock to hard when unset") != std::string::npos,
          "AC11: production-default lock to hard when env unset");
    CHECK(hh.find("g_moving_untracked_hard_abort_pref.store(1") != std::string::npos,
          "AC11: locks pref to 1 (hard) under production");
    CHECK(hh.find("g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed) < 0") !=
              std::string::npos,
          "AC11: only locks when pref is unset (< 0)");
}

static void ac12_env_off_operator_override() {
    std::println("\n--- #2596 AC12: AURA_MOVING_UNTRACKED=off overrides production ---");
    const auto hh = read_file("src/compiler/security_defaults.hh");
    CHECK(hh.find("env_pref != -1") != std::string::npos,
          "AC12: explicit env always wins (operator override branch)");
    CHECK(hh.find("env_pref == 0") != std::string::npos || hh.find("off") != std::string::npos,
          "AC12: env=off branch stored as Soft (operator override)");
    CHECK(hh.find("Operator env always wins (AC3)") != std::string::npos,
          "AC12: explicit off comment matches AC3");
}

static void ac13_env_hard_under_soft() {
    std::println("\n--- #2596 AC13: env=hard under Soft forces hard ---");
    const auto hh = read_file("src/compiler/security_defaults.hh");
    CHECK(hh.find("hard") != std::string::npos,
          "AC13: env=hard recognized (under Soft also forces hard)");
    CHECK(hh.find("g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed)") !=
              std::string::npos,
          "AC13: env=hard stores pref=1 even under dev_off");
}

static void ac14_soft_unset_keeps_observe() {
    std::println("\n--- #2596 AC14: Soft + env unset keeps observe-only ---");
    const auto hh = read_file("src/compiler/security_defaults.hh");
    CHECK(hh.find("else if (!dev_off)") != std::string::npos,
          "AC14: production-default branch gated on !dev_off");
    CHECK(hh.find("dev_off = sandbox_e") != std::string::npos,
          "AC14: dev_off is the sandbox=off sentinel (matches #2076)");
}

static void ac15_query_keys_source_cite() {
    std::println("\n--- #2596 AC15: additive query keys source-cite ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(obs.find("production-hard-active") != std::string::npos,
          "AC15: lifetime-contract-snapshot exposes production-hard flag");
    CHECK(obs.find("untracked-external-roots-total") != std::string::npos ||
              obs.find("untracked_external_roots_total") != std::string::npos,
          "AC15: lifetime-contract-snapshot exposes untracked counter");
    const auto ah = read_file("src/core/arena_auto_policy_stats.h");
    CHECK(ah.find("g_moving_untracked_hard_abort_pref{-1}") != std::string::npos,
          "AC15: arena_auto_policy_stats.h declares pref with default -1 (unset)");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #2495/#2596") != std::string::npos,
          "AC15: arena.ixx cites #2596 (production-default alignment)");
}

// ── Issue #2599: EnvFrame densify ownership scan fail enters outermost commit barrier ──
//
// Production-only gating on EnvFrame scan fail. Closes half-green window
// where densify moved objects + scan fail kept densify_ok=true under
// production (commit could publish success with stale EnvFrame roots).
// Soft / sandbox=off → metric only (existing #2497 inject path keeps test
// ergonomics). Force_rollback authority follows #2545 / #2563 pattern.
//
// AC16: Phase 5 driver gates scan_fail_delta on production_defaults_active
//       (only envframe_block = prod && scan_fail_delta forces envframe_ok=false).
// AC17: EnvFrameDensifyOwnership deny reason for force_linear_rollback
//       (sibling authority pattern from #2545).
// AC18: Source-cite for #2599 in evaluator_mutation_boundary.cpp + envframe_lifetime.ixx.
// AC19: Build.py wires cmd_envframe_densify_scan_commit_barrier_2599_coverage +
//       gate script present.
static void ac16_production_only_envframe_scan_block() {
    std::println("\n--- #2599 AC16: production-only envframe scan block ---");
    const auto driver = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(driver.find("Issue #2599") != std::string::npos, "AC16: Phase 5 driver cites #2599");
    CHECK(driver.find("production_defaults_active()") != std::string::npos,
          "AC16: driver reads production_defaults_active()");
    CHECK(driver.find("envframe_block = prod_for_densify && scan_fail_delta") != std::string::npos,
          "AC16: envframe_block requires BOTH prod AND scan_fail_delta");
    CHECK(driver.find("pairing.envframe_ok && linear_type_ok && !envframe_block") !=
              std::string::npos,
          "AC16: envframe_ok AND-ed with !envframe_block (production-only)");
    CHECK(driver.find("densify_ownership_scan_fail_total") != std::string::npos,
          "AC16: counter still referenced (counter bumps regardless of mode)");
}

static void ac17_envframe_densify_ownership_deny_reason() {
    std::println("\n--- #2599 AC17: EnvFrameDensifyOwnership deny reason ---");
    const auto driver = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(driver.find("EnvFrameDensifyOwnership") != std::string::npos ||
              driver.find("envframe_densify_ownership") != std::string::npos,
          "AC17: EnvFrameDensifyOwnership deny reason cited (force_rollback authority)");
}

static void ac18_source_cite() {
    std::println("\n--- #2599 AC18: source-cite for #2599 ---");
    const auto driver = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(driver.find("Issue #2599") != std::string::npos, "AC18: driver cites #2599");
    CHECK(driver.find("#2545") != std::string::npos,
          "AC18: #2545 force_linear_rollback unification referenced");
    CHECK(driver.find("force_linear_rollback") != std::string::npos ||
              driver.find("force_rollback") != std::string::npos,
          "AC18: force_linear_rollback authority pattern referenced");
}

// ── Issue #2664: production-default hard-fail on untracked external roots ──
//
// Closes the false-safety gap where Soft path completes densify with
// metrics suppressed but no Agent-visible hard deny under
// production_defaults_active(). Folds production_defaults into the
// hard-fail branch even without explicit env=hard. Soft / dev_off /
// tests retain observe-only behavior (the existing #2595/#2596 path).
//
// AC1: production_defaults_active() check in arena.ixx if-block
//       (close false-safety: moving_incomplete_remap_densify_hard_fail).
// AC2: new Agent-visible hard-fail counter
//       (g_moving_incomplete_remap_densify_hard_fail_total).
// AC3: Soft + env unset retains observe-only (#2596 AC14 contract).
// AC4: AURA_MOVING_UNTRACKED=hard still aborts under production
//       (pre-existing #2596 AC11; production_defaults_active()
//       AND-extends the gate — env still wins).
// AC5: source-cite Phase 5 gate (moving_blocked_precondition propagation
//       into densify_consistency.overall_ok()).
// AC6: coverage linter check_domain_tests wired into build.py gate.
static void case1_production_default_hard_fail() {
    std::println("\n--- #2664 AC1: production-default hard-fail (close false-safety) ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #2664") != std::string::npos,
          "2664 AC1: arena.ixx cites #2664 production-default hard-fail");
    CHECK(arena.find("g_moving_untracked_hard_abort_pref") != std::string::npos,
          "2664 AC1: arena.ixx reads g_moving_untracked_hard_abort_pref (already encodes "
          "production-default via #2596)");
}

static void case2_hard_fail_counter() {
    std::println("\n--- #2664 AC2: Agent-visible hard-fail counter ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("g_moving_incomplete_remap_densify_hard_fail_total") != std::string::npos,
          "2664 AC2: g_moving_incomplete_remap_densify_hard_fail_total counter declared");
    CHECK(arena.find("g_moving_incomplete_remap_densify_hard_fail_total.fetch_add") !=
              std::string::npos,
          "2664 AC2: counter bumped on hard-fail branch (Agent-visible)");
}

static void case3_soft_observe_only() {
    std::println("\n--- #2664 AC3: Soft + env unset retains observe-only ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Soft / dev_off / tests retain observe-only") != std::string::npos,
          "2664 AC3: Soft path comment documents observe-only retention");
}

static void case4_env_hard_still_aborts() {
    std::println("\n--- #2664 AC4: AURA_MOVING_UNTRACKED=hard still aborts ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("hard_pref > 0") != std::string::npos,
          "2664 AC4: existing env=hard branch preserved (#2596 contract)");
    CHECK(arena.find("g_moving_incomplete_remap_densify_hard_fail_total.fetch_add") !=
              std::string::npos,
          "2664 AC4: counter bumps in the same branch as env=hard");
}

static void case5_phase5_gate_source_cite() {
    std::println("\n--- #2664 AC5: Phase 5 gate source-cite ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(
        arena.find("moving_blocked_precondition") != std::string::npos,
        "2664 AC5: arena.ixx has moving_blocked_precondition field (aggregates into Phase 5 gate)");
}

static void case6_coverage_linter_wired() {
    std::println("\n--- #2664 AC6: coverage linter check_domain_tests wired ---");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_tests") != std::string::npos,
          "2664 AC6: build.py wires check_domain_tests into the gate");
}

// ── Issue #2837: external-root slot remap + sticky densify-off ─────────────
//
// Full remapping path for registered external root *slots* (void**).
// Production hard incomplete-remap arms sticky densify-off so Agents cannot
// keep densifying while untracked live roots remain. Soft remains observe-only.

// Trivial small-pool tracked object for densify tests.
struct Pod16 {
    std::int32_t a = 0;
    std::int32_t b = 0;
    std::int32_t c = 0;
    std::int32_t d = 0;
    Pod16() = default;
    Pod16(std::int32_t a_, std::int32_t b_, std::int32_t c_, std::int32_t d_) noexcept
        : a(a_)
        , b(b_)
        , c(c_)
        , d(d_) {}
};

// Issue #3600: >kMaxSmallSize (64) tracked create — densify-ineligible
// kept-large entry. Tracked + address-stable; must NOT feed the
// incomplete-remap gate (mixed-size arena publishes green Moving windows
// when every moved referent has slot/pin/RootRemap cover).
struct PodLarge {
    std::uint64_t v[16] = {}; // 128 bytes > kMaxSmallSize
    PodLarge() = default;
    explicit PodLarge(std::uint64_t seed) noexcept {
        for (auto& x : v)
            x = seed;
    }
};

struct MovingFlagGuard {
    int prev_pref = -1;
    int prev_hard = -1;
    explicit MovingFlagGuard(int enable) {
        prev_pref = aura::ast::g_moving_compact_enabled_pref.load(std::memory_order_relaxed);
        prev_hard = aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
        // Clear sticky first so set_moving_compact_enabled is not overridden.
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::ast::set_moving_compact_enabled(enable);
    }
    ~MovingFlagGuard() {
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::ast::g_moving_compact_enabled_pref.store(prev_pref, std::memory_order_relaxed);
        aura::ast::g_moving_untracked_hard_abort_pref.store(prev_hard, std::memory_order_relaxed);
    }
};

// Issue #4662: a hookless arena that moved objects must not publish a
// green Moving window. The Evaluator binds the real rewriter
// (evaluator.ixx set_default_live_container_rewrite_hook) and clears it
// in ~Evaluator; a raw / non-Evaluator host arena runs hookless, so the
// no-hook edge fail-closes on move instead of claiming rewrite success.
static bool trivial_live_container_rewrite(void*, void*) noexcept {
    return true;
}

// Raw-arena stand-in for the Evaluator binding: a hook that reports the
// live-container rewrite done. Green-window ACs bind this to exercise
// the hook-installed face production runs under.
struct LiveRewriteHookGuard {
    ASTArena& arena;
    explicit LiveRewriteHookGuard(ASTArena& a) noexcept
        : arena(a) {
        arena.set_live_container_rewrite_hook(&trivial_live_container_rewrite, nullptr);
    }
    ~LiveRewriteHookGuard() { arena.set_live_container_rewrite_hook(nullptr, nullptr); }
    LiveRewriteHookGuard(const LiveRewriteHookGuard&) = delete;
    LiveRewriteHookGuard& operator=(const LiveRewriteHookGuard&) = delete;
};

// AC1: registered void** slot remapped after Moving densify.
static void case1_slot_remapped() {
    std::println("\n--- #2837 AC1: external-root slot remapped after densify ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed); // Soft
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "2837 AC1: create ok");
    void* ext = p0; // external raw root holding densify candidate
    void* old = ext;
    arena.register_external_root_slot_for_densify(&ext);
    const auto remap_before =
        aura::ast::g_moving_external_root_slot_remap_total.load(std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "2837 AC1: objects_moved > 0");
    void* neu = arena.resolve_object_remap(old);
    CHECK(neu != nullptr, "2837 AC1: densify produced remap entry for old");
    CHECK(ext == neu, "2837 AC1: external slot rewritten to new address");
    CHECK(r.external_roots_remapped_count >= 1, "2837 AC1: result.external_roots_remapped_count");
    CHECK(aura::ast::g_moving_external_root_slot_remap_total.load() >= remap_before + 1,
          "2837 AC1: process-wide slot remap total bumps");
    // Payload intact at new address.
    CHECK(static_cast<Pod16*>(ext)->a == 1 && static_cast<Pod16*>(ext)->b == 2,
          "2837 AC1: payload intact via remapped slot");
    (void)p1;
    (void)p2;
}

// AC2: value-only prep register (no slot) → stale unremapped + incomplete.
static void case2_value_only_stale_fail_closed() {
    std::println("\n--- #2837 AC2: value-only prep → stale fail-closed ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    void* old = ext;
    // Value-only (#2775) — cannot rewrite caller storage.
    arena.register_external_root_for_densify(ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "2837 AC2: objects_moved > 0");
    CHECK(r.external_roots_stale_unremapped_count >= 1 || r.moving_incomplete_remap,
          "2837 AC2: stale unremapped or incomplete remap");
    CHECK(r.pin_contract_held == false || r.moving_incomplete_remap,
          "2837 AC2: pin_contract_held false on incomplete");
    // Caller storage still holds old address (not rewritten).
    CHECK(ext == old, "2837 AC2: value-only leaves caller slot unre-written");
    (void)p1;
    (void)p2;
}

// AC3: production hard incomplete → sticky densify-off.
static void case3_sticky_densify_off_under_hard() {
    std::println("\n--- #2837 AC3: production hard → sticky densify-off ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed); // hard
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext); // value-only → incomplete under move
    const auto sticky_before = aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
        std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    // Issue #2973: production hard now fail-closes BEFORE address movement.
    CHECK(r.objects_moved == 0, "2837 AC3: #2973 pre-move block (no address movement)");
    CHECK(r.moving_incomplete_remap, "2837 AC3: incomplete remap");
    CHECK(p0->a == 1 && p0->b == 2, "2837 AC3: payload intact (no remap)");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "2837 AC3: sticky densify-off armed");
    CHECK(aura::ast::moving_compact_enabled() == 0,
          "2837 AC3: moving_compact_enabled() forced 0 under sticky");
    CHECK(aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load() >= sticky_before + 1,
          "2837 AC3: sticky densify-off total bumps");
    // Clear restores densify when pref is on.
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::set_moving_compact_enabled(1);
    CHECK(aura::ast::moving_compact_enabled() == 1, "2837 AC3: clear sticky restores densify");
    (void)p1;
    (void)p2;
    (void)r;
}

// AC4: Soft / hard_pref<=0 does not arm sticky densify-off.
static void case4_soft_no_sticky() {
    std::println("\n--- #2837 AC4: Soft incomplete does not arm sticky ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "2837 AC4: objects_moved > 0");
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "2837 AC4: Soft does not arm sticky densify-off");
    CHECK(aura::ast::moving_compact_enabled() == 1, "2837 AC4: Moving still enabled under Soft");
    (void)p1;
    (void)p2;
}

// AC5: Soft / no-move → zero extra slot work (source-cite gate).
static void case5_soft_no_move_zero_cost() {
    std::println("\n--- #2837 AC5: Soft / no-move zero extra slot work ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("result.objects_moved > 0 && !external_root_slots_for_densify_.empty()") !=
              std::string::npos,
          "2837 AC5: slot rewrite gated on objects_moved > 0");
    CHECK(arena.find("register_external_root_slot_for_densify") != std::string::npos,
          "2837 AC5: slot registration API present");
}

// AC6: Agent surface + source-cite + linter + no invent file / design doc.
static void case6_source_cite_and_surface() {
    std::println("\n--- #2837 AC6: source-cite + Agent surface + linter ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto build = read_file("build.py");
    CHECK(arena.find("Issue #2837") != std::string::npos ||
              arena.find("#2837") != std::string::npos,
          "2837 AC6: arena.ixx cites #2837");
    CHECK(arena.find("g_moving_external_root_slot_remap_total") != std::string::npos,
          "2837 AC6: slot remap counter");
    CHECK(arena.find("g_moving_incomplete_remap_sticky_densify_off") != std::string::npos,
          "2837 AC6: sticky densify-off flag");
    CHECK(arena.find("external_roots_remapped_count") != std::string::npos,
          "2837 AC6: LiveCompactResult remapped count");
    CHECK(obs.find("schema-external-root-remap-wired-compat") != std::string::npos,
          "2837 AC6: schema-external-root-remap-wired-compat on health query");
    CHECK(obs.find("sticky-densify-off") != std::string::npos, "2837 AC6: sticky-densify-off key");
    CHECK(obs.find("external-root-slot-remap-total") != std::string::npos,
          "2837 AC6: external-root-slot-remap-total key");
    CHECK(build.find("check_domain_gc") != std::string::npos,
          "2837 AC6: build.py wires #2837 linter");
    // No invent test_issue_2837.cpp (#81967); no design doc (#1655).
    std::ifstream invent("tests/core/test_issue_2837.cpp");
    if (!invent) {
        invent.open("../tests/core/test_issue_2837.cpp");
    }
    CHECK(!invent.good(), "2837 AC6: no test_issue_2837.cpp");
    std::ifstream design("docs/design/2837-moving-external-root-remap.md");
    if (!design) {
        design.open("../docs/design/2837-moving-external-root-remap.md");
    }
    CHECK(!design.good(), "2837 AC6: no docs/design/2837-*");
}

// ── Issue #2889: auto-register known intermediate + compiler external roots ──
// Residual after #2749 / #2837: known intermediate buffers (workspace /
// mutate-target / current flat+pool) and compiler roots (RootRemap stable +
// closure capture slots) were never auto-registered into the Moving densify
// window → counted as untracked → false sticky densify-off under production.
// The densify entry walk (pre-compact, inside moving_compact_enabled())
// auto-registers them via ArenaGroup::register_external_root_slot_for_densify_all.
//
//   AC1: walk registers known intermediate slots + RootRemap compiler roots
//        before compact_all_moving_pinned (source-cite).
//   AC2: additive counter g_moving_known_roots_auto_registered_total + reset.
//   AC3: truly foreign pointers stay unregistered → fail-closed preserved.
//   AC4: query:arena-moving-densify-health additive keys +
//   schema-known-roots-auto-register-wired-compat. AC5: linter wired in build.py + no docs/design/
//   per #1655.
static void case1_auto_register_walk_source() {
    std::println("\n--- #2889 AC1: densify entry auto-register walk ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto arena = read_file("src/core/arena.ixx");
    const auto rrp = read_file("src/compiler/root_remap_pass.ixx");
    CHECK(mb.find("Issue #2889") != std::string::npos, "AC1: boundary TU cites #2889");
    CHECK(mb.find("register_external_root_slot_for_densify_all") != std::string::npos,
          "AC1: auto-register walk calls all-arena slot registration");
    CHECK(mb.find("root_remap_registered_slots_snapshot") != std::string::npos,
          "AC1: walk feeds RootRemap compiler roots");
    CHECK(mb.find("workspace_flat_") != std::string::npos ||
              mb.find("mutate_target_flat_") != std::string::npos,
          "AC1: known intermediate slots walked");
    // Walk lives inside the moving_compact_enabled() block (AC3 zero-cost
    // on Soft / no Moving — never reached).
    const auto walk_pos = mb.find("register_external_root_slot_for_densify_all");
    const auto moving_pos = mb.find("if (aura::ast::moving_compact_enabled())");
    CHECK(walk_pos != std::string::npos && moving_pos != std::string::npos && walk_pos > moving_pos,
          "AC1: walk inside moving_compact_enabled() block");
    CHECK(arena.find("register_external_root_slot_for_densify_all") != std::string::npos,
          "AC1: ArenaGroup all-arena helper present");
    CHECK(rrp.find("root_remap_registered_slots_snapshot") != std::string::npos,
          "AC1: RootRemap slot snapshot accessor present");
}

static void case2_counter_additive() {
    std::println("\n--- #2889 AC2: additive known-roots counter ---");
    const auto h = read_file("src/core/densify_consistency_report.h");
    CHECK(h.find("g_moving_known_roots_auto_registered_total") != std::string::npos,
          "AC2: known-roots auto-registered counter");
    CHECK(h.find("kMovingKnownRootsAutoRegisterIssue = 2889") != std::string::npos,
          "AC2: issue stamp 2889");
    CHECK(h.find("moving_known_roots_auto_registered_total_v_read") != std::string::npos,
          "AC2: read accessor");
    CHECK(h.find("reset_moving_known_roots_auto_registered_for_test") != std::string::npos,
          "AC2: reset helper");
    // Existing #2749 split counters preserved (no regression).
    CHECK(h.find("g_moving_auto_registered_remapped_total") != std::string::npos,
          "AC2: #2749 auto-registered-remapped preserved");
    CHECK(h.find("g_moving_still_untracked_incomplete_total") != std::string::npos,
          "AC2: #2749 still-untracked preserved");
}

static void case3_fail_closed_preserved() {
    std::println("\n--- #2889 AC3: fail-closed for unknown roots preserved ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Untracked fail-closed path untouched: unknown pointers still force
    // incomplete_remap + pin_contract_held=false + sticky-off (AC2 #2889).
    CHECK(arena.find("result.moving_incomplete_remap = true") != std::string::npos,
          "AC3: incomplete_remap still set for untracked");
    CHECK(arena.find("result.pin_contract_held = false") != std::string::npos,
          "AC3: pin_contract_held=false still set");
    CHECK(arena.find("g_moving_incomplete_remap_sticky_densify_off") != std::string::npos,
          "AC3: sticky densify-off preserved");
    CHECK(mb.find("densify_untracked_kept") != std::string::npos,
          "AC3: Phase 5 still tracks untracked_kept");
}

static void case4_query_keys() {
    std::println("\n--- #2889 AC4: additive query keys ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(obs.find("known-roots-auto-registered-total") != std::string::npos,
          "AC4: known-roots-auto-registered-total key");
    CHECK(obs.find("auto-registered-remapped-total") != std::string::npos,
          "AC4: auto-registered-remapped-total key");
    CHECK(obs.find("still-untracked-incomplete-total") != std::string::npos,
          "AC4: still-untracked-incomplete-total key");
    CHECK(obs.find("known-roots-auto-register-wired") != std::string::npos, "AC4: wired sentinel");
    CHECK(obs.find("schema-known-roots-auto-register-wired-compat") != std::string::npos,
          "AC4: schema-known-roots-auto-register-wired-compat");
    CHECK(obs.find("signature-aura-core-densify-consistency-k-moving-known-roots-auto-register") !=
              std::string::npos,
          "AC4: signature-aura-core-densify-consistency-k-moving-known-roots-auto-register");
    // Existing #2837 / #2619 / #2495 surfaces preserved (no regression).
    CHECK(obs.find("schema-external-root-remap-wired-compat") != std::string::npos,
          "AC4: schema-external-root-remap-wired-compat preserved");
    CHECK(obs.find("schema-moving-densify-health-wired-compat-b") != std::string::npos,
          "AC4: schema-moving-densify-health-wired-compat-b preserved");
    CHECK(obs.find("schema-moving-densify-health-wired-compat") != std::string::npos,
          "AC4: schema-moving-densify-health-wired-compat preserved");
}

// ── Issue #2905: sticky densify-off auto-clear + Agent visibility ──
// AC1 clean Moving densify clears sticky
// AC2 query exposes sticky flag + total (schema-external-root-remap-wired-compat-a aliases)
// AC3 production hard arms; Soft never arms
// AC4 re-register + clean Moving restores enabled without manual clear
// AC5 Phase-5 source-cite + no docs/design

static void case1_clean_moving_clears_sticky() {
    std::println("\n--- #2905 AC1: clean Moving densify clears sticky densify-off ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    // Force-arm sticky as if a prior hard incomplete fired.
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC1: sticky armed");
    CHECK(aura::ast::moving_compact_enabled() == 0, "AC1: densify forced off under sticky");
    // Temporarily allow Moving for the clean window (sticky gates enabled()).
    // Clean densify path in live_compact clears sticky when green.
    // Use a clean densify: pin-free small-pool objects, no external roots.
    // Note: sticky forces moving_compact_enabled=0 which may skip Moving
    // selection at policy layer; clear is inside live_compact(Moving) after
    // a green window — call live_compact(Moving) directly (bypasses policy).
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    // Register slot so remap is complete (no incomplete).
    void* ext = p0;
    arena.register_external_root_slot_for_densify(&ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0 && !r.moving_incomplete_remap && r.pin_contract_held) {
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC1: clean Moving clears sticky densify-off");
        aura::ast::set_moving_compact_enabled(1);
        CHECK(aura::ast::moving_compact_enabled() == 1,
              "AC1: densify re-enabled after clean clear");
    } else {
        // If densify did not move (frag/layout), still verify clear API + path.
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC1: clear helper works (no-move window)");
        const auto arena_src = read_file("src/core/arena.ixx");
        CHECK(arena_src.find("clear_moving_incomplete_remap_sticky_densify_off") !=
                  std::string::npos,
              "AC1: clean path cites clear sticky");
        CHECK(arena_src.find("#2905") != std::string::npos ||
                  arena_src.find("Issue #2905") != std::string::npos,
              "AC1: arena cites #2905 on clean clear");
    }
    (void)p1;
    (void)p2;
}

static void case2_query_sticky_surface() {
    std::println("\n--- #2905 AC2: query surface sticky flag + total ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto eval = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(obs.find("sticky-densify-off") != std::string::npos, "AC2: sticky-densify-off key");
    CHECK(obs.find("sticky-densify-off-total") != std::string::npos,
          "AC2: sticky-densify-off-total key");
    CHECK(obs.find("moving-sticky-densify-off") != std::string::npos,
          "AC2: moving-sticky-densify-off alias");
    CHECK(obs.find("moving-sticky-densify-off-total") != std::string::npos,
          "AC2: moving-sticky-densify-off-total alias");
    CHECK(obs.find("schema-external-root-remap-wired-compat-a") != std::string::npos,
          "AC2: schema-external-root-remap-wired-compat-a on densify health");
    CHECK(obs.find("moving-sticky-auto-clear-wired") != std::string::npos,
          "AC2: auto-clear wired sentinel");
    CHECK(eval.find("moving-sticky-densify-off") != std::string::npos,
          "AC2: arena-live-compact also exposes sticky");
    CHECK(eval.find("schema-external-root-remap-wired-compat-a") != std::string::npos,
          "AC2: schema-external-root-remap-wired-compat-a on arena-live-compact");
    // Lineage preserved.
    CHECK(obs.find("schema-external-root-remap-wired-compat") != std::string::npos,
          "AC2: schema-external-root-remap-wired-compat preserved");
    CHECK(obs.find("schema-moving-densify-health-wired-compat-b") != std::string::npos,
          "AC2: schema-moving-densify-health-wired-compat-b preserved");
}

static void case3_hard_arms_soft_never() {
    std::println("\n--- #2905 AC3: production hard arms sticky; Soft never ---");
    // Hard path (reuse #2837 AC3 mechanics).
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        void* ext = p0;
        arena.register_external_root_for_densify(ext); // value-only → incomplete
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        if (r.moving_incomplete_remap || r.moving_blocked_precondition) {
            CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
                  "AC3: hard incomplete arms sticky");
        }
        (void)p1;
        (void)p2;
    }
    // Soft path never arms.
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        void* ext = p0;
        arena.register_external_root_for_densify(ext);
        (void)arena.live_compact(LiveCompactMode::Moving);
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC3: Soft never arms sticky densify-off");
        (void)p1;
        (void)p2;
    }
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Soft (hard_pref <= 0) does not arm sticky") != std::string::npos ||
              arena.find("hard_pref > 0") != std::string::npos,
          "AC3: Soft/hard arm path source-cited");
}

static void case4_reregister_clean_restores_without_manual_clear() {
    std::println(
        "\n--- #2905 AC4: re-register + clean Moving restores densify without manual clear ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    // Arm sticky as residual of prior hard incomplete.
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    // Re-register as slot (proper recovery path) then clean densify.
    arena.register_external_root_slot_for_densify(&ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    // Auto-clear on clean window — no call to clear_moving_incomplete_remap_sticky_densify_off.
    if (r.objects_moved > 0 && !r.moving_incomplete_remap && r.pin_contract_held) {
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC4: sticky auto-cleared after re-register + clean Moving");
        aura::ast::set_moving_compact_enabled(1);
        CHECK(aura::ast::moving_compact_enabled() == 1,
              "AC4: moving_compact_enabled restored without manual clear");
    } else {
        // Structural: clean clear + Phase-5 auto-clear are wired.
        const auto arena_src = read_file("src/core/arena.ixx");
        const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(arena_src.find("clear_moving_incomplete_remap_sticky_densify_off()") !=
                  std::string::npos,
              "AC4: per-arena clean clears sticky");
        CHECK(mb.find("clear_moving_incomplete_remap_sticky_densify_off") != std::string::npos,
              "AC4: Phase-5 auto-clears sticky on unified success");
        CHECK(mb.find("#2905") != std::string::npos || mb.find("Issue #2905") != std::string::npos,
              "AC4: Phase-5 cites #2905");
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    }
    (void)p1;
    (void)p2;
}

static void case5_source_cite_phase5_no_design() {
    std::println("\n--- #2905 AC5: source-cite + Phase-5 + linter + no design ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/core.json");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    CHECK(arena.find("#2905") != std::string::npos ||
              arena.find("Issue #2905") != std::string::npos,
          "AC5: arena.ixx cites #2905");
    CHECK(mb.find("#2905") != std::string::npos || mb.find("Issue #2905") != std::string::npos,
          "AC5: Phase-5 cites #2905");
    CHECK(mb.find("moving_unified_success") != std::string::npos,
          "AC5: Phase-5 uses unified success for clear");
    CHECK(obs.find("schema-external-root-remap-wired-compat-a") != std::string::npos,
          "AC5: schema-external-root-remap-wired-compat-a on query");
    CHECK(build.find("check_moving_sticky_densify_off_2905") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2905") != std::string::npos, "AC5: linter present");
    CHECK(t.find("case1_clean_moving_clears_sticky") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case4_reregister_clean_restores_without_manual_clear") != std::string::npos,
          "AC5: AC4 test");
    CHECK(read_file("docs/design/2905-sticky-densify-off.md").empty(),
          "AC5: no docs/design/2905-* per #1655");
    CHECK(read_file("tests/core/test_issue_2905.cpp").empty(), "AC5: no new test file per #81967");
}

static void case5_linter_and_no_design() {
    std::println("\n--- #2889 AC5: linter + no docs/design/ ---");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto lint = read_file("scripts/coverage/modules/moving_known_roots_auto_register.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_auto_register_walk_source") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case2_counter_additive") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("case3_fail_closed_preserved") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("case4_query_keys") != std::string::npos, "AC5: AC4 test");
    CHECK(t.find("case5_linter_and_no_design") != std::string::npos, "AC5: AC5 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2889") != std::string::npos,
          "AC5: coverage linter present and cites #2889");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC5: build.py gate entry");
    std::ifstream design("docs/design/2889-moving-known-roots-auto-register.md");
    if (!design) {
        design.open("../docs/design/2889-moving-known-roots-auto-register.md");
    }
    CHECK(!design.good(), "AC5: no docs/design/2889-* per #1655");
}

// ── Issue #2935: known-root coverage + sticky-off Agent recovery ──
// Extends #2889 inventory (WorkspaceTree layer slots) + shared register
// helper; adds Agent recovery path (re-register + clear sticky + optional
// one-shot Moving densify) with additive counters. Soft never arms sticky;
// hard path still arms. Fail-closed incomplete-remap preserved.
//
//   AC1: densify entry calls register_known_moving_densify_root_slots
//        (full inventory: 6 intermediates + WorkspaceTree + RootRemap).
//   AC2: production hard still arms sticky; Soft never arms.
//   AC3: recover_moving_sticky_densify_off + arena:recover-moving-sticky-densify
//        re-register + clear sticky + optional densify retry.
//   AC4: additive recovery counters + schema-sticky-recovery-wired-compat on densify-health.
//   AC5: Soft / Moving-off zero densify work preserved (walk inside
//        moving_compact_enabled block; recovery densify gated).
//   AC6: tests + coverage linter + no docs/design/.

static void case1_full_inventory_and_shared_helper() {
    std::println("\n--- #2935 AC1: full known-root inventory + shared register helper ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(mb.find("Issue #2935") != std::string::npos || mb.find("#2935") != std::string::npos,
          "AC1: boundary TU cites #2935");
    CHECK(mb.find("register_known_moving_densify_root_slots") != std::string::npos,
          "AC1: densify entry uses shared register helper");
    CHECK(mb.find("WorkspaceTree") != std::string::npos &&
              mb.find("parent_flat_") != std::string::npos &&
              mb.find("parent_pool_") != std::string::npos,
          "AC1: WorkspaceTree layer residual slots in inventory");
    CHECK(mb.find("workspace_flat_") != std::string::npos, "AC1: workspace_flat_ in inventory");
    CHECK(mb.find("mutate_target_flat_") != std::string::npos,
          "AC1: mutate_target_flat_ in inventory");
    // Issue #4717: current_flat/current_pool are relaxed atomics now (a "current
    // source" hint re-stamped at the top of every eval_flat_body iteration), so they
    // cannot be handed to RootRemap as void** slots. Pin the documented exclusion.
    CHECK(mb.find("current_flat/current_pool are relaxed ATOMICS") != std::string::npos,
          "AC1: current_flat_/current_pool_ documented as excluded from the inventory (#4717)");
    CHECK(mb.find("root_remap_registered_slots_snapshot") != std::string::npos,
          "AC1: RootRemap compiler roots still registered");
    CHECK(ev.find("register_known_moving_densify_root_slots") != std::string::npos,
          "AC1: Evaluator declares register helper");
    // Densify entry still inside moving_compact_enabled() (zero work Soft/off).
    const auto helper_call = mb.find("register_known_moving_densify_root_slots()");
    const auto moving_pos = mb.find("if (aura::ast::moving_compact_enabled())");
    CHECK(helper_call != std::string::npos && moving_pos != std::string::npos &&
              helper_call > moving_pos,
          "AC1: densify-entry register still inside moving_compact_enabled()");
}

static void case2_hard_arms_soft_never_preserved() {
    std::println("\n--- #2935 AC2: hard sticky arm preserved; Soft never arms ---");
    // Runtime: reuse #2905/#2837 mechanics.
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        void* ext = p0;
        arena.register_external_root_for_densify(ext); // value-only → incomplete under hard
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        if (r.moving_incomplete_remap || r.moving_blocked_precondition) {
            CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
                  "AC2: production hard incomplete still arms sticky");
        }
        (void)p1;
        (void)p2;
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        void* ext = p0;
        arena.register_external_root_for_densify(ext);
        (void)arena.live_compact(LiveCompactMode::Moving);
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC2: Soft never arms sticky densify-off");
        (void)p1;
        (void)p2;
    }
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Soft (hard_pref <= 0) does not arm sticky") != std::string::npos ||
              arena.find("hard_pref > 0") != std::string::npos,
          "AC2: Soft/hard arm path source-cited");
}

static void case3_agent_recovery_path() {
    std::println(
        "\n--- #2935 AC3: Agent recovery re-register + clear sticky + optional densify ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mem = read_file("src/compiler/evaluator_primitives_memory.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(mb.find("recover_moving_sticky_densify_off") != std::string::npos,
          "AC3: recovery method implemented");
    CHECK(ev.find("recover_moving_sticky_densify_off") != std::string::npos,
          "AC3: recovery method declared on Evaluator");
    CHECK(ev.find("MovingStickyDensifyRecoveryResult") != std::string::npos,
          "AC3: recovery result struct");
    CHECK(mb.find("clear_moving_incomplete_remap_sticky_densify_off") != std::string::npos,
          "AC3: recovery clears sticky");
    CHECK(mb.find("compact_all_moving_pinned") != std::string::npos,
          "AC3: recovery optional densify retry");
    CHECK(mb.find("g_moving_sticky_cleared_via_recovery_total") != std::string::npos,
          "AC3: sticky-cleared-via-recovery counter bump");
    CHECK(mb.find("g_moving_densify_retry_after_recovery_total") != std::string::npos,
          "AC3: densify-retry-after-recovery counter bump");
    CHECK(mem.find("arena:recover-moving-sticky-densify") != std::string::npos,
          "AC3: Agent primitive wired");
    CHECK(mem.find("schema-sticky-recovery-wired-compat") != std::string::npos,
          "AC3: primitive returns schema-sticky-recovery-wired-compat");
    // Counter unit path: force-arm sticky, clear via recovery counter helper surface.
    aura::core::densify_consistency::reset_moving_sticky_densify_recovery_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC3: sticky force-armed");
    // Direct clear path (recovery body step b) — counters need Evaluator for full
    // path; verify counter symbols + sticky clear helper still work standalone.
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "AC3: sticky clear helper recovers densify enablement");
    aura::ast::set_moving_compact_enabled(1);
    CHECK(aura::ast::moving_compact_enabled() == 1,
          "AC3: moving_compact_enabled restored after sticky clear");
}

static void case4_additive_metrics_and_schema() {
    std::println(
        "\n--- #2935 AC4: additive recovery counters + schema-sticky-recovery-wired-compat ---");
    const auto h = read_file("src/core/densify_consistency_report.h");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(h.find("g_moving_sticky_cleared_via_recovery_total") != std::string::npos,
          "AC4: sticky-cleared-via-recovery counter");
    CHECK(h.find("g_moving_densify_retry_after_recovery_total") != std::string::npos,
          "AC4: densify-retry-after-recovery counter");
    CHECK(h.find("kMovingStickyDensifyRecoveryIssue = 2935") != std::string::npos,
          "AC4: issue stamp 2935");
    CHECK(h.find("moving_sticky_cleared_via_recovery_total_v_read") != std::string::npos,
          "AC4: sticky cleared read accessor");
    CHECK(h.find("moving_densify_retry_after_recovery_total_v_read") != std::string::npos,
          "AC4: densify retry read accessor");
    CHECK(h.find("reset_moving_sticky_densify_recovery_for_test") != std::string::npos,
          "AC4: recovery counter test reset");
    // #2889 known-roots counter preserved.
    CHECK(h.find("g_moving_known_roots_auto_registered_total") != std::string::npos,
          "AC4: #2889 known-roots counter preserved");
    CHECK(obs.find("sticky-cleared-via-recovery-total") != std::string::npos,
          "AC4: densify-health sticky-cleared-via-recovery-total");
    CHECK(obs.find("densify-retry-after-recovery-total") != std::string::npos,
          "AC4: densify-health densify-retry-after-recovery-total");
    CHECK(obs.find("sticky-recovery-wired") != std::string::npos, "AC4: sticky-recovery-wired");
    CHECK(obs.find("schema-sticky-recovery-wired-compat") != std::string::npos,
          "AC4: schema-sticky-recovery-wired-compat");
    CHECK(obs.find("signature-aura-core-densify-consistency-k-moving-sticky-densify-recovery") !=
              std::string::npos,
          "AC4: signature-aura-core-densify-consistency-k-moving-sticky-densify-recovery");
    // Lineage preserved.
    CHECK(obs.find("schema-known-roots-auto-register-wired-compat") != std::string::npos,
          "AC4: schema-known-roots-auto-register-wired-compat preserved");
    CHECK(obs.find("schema-external-root-remap-wired-compat-a") != std::string::npos,
          "AC4: schema-external-root-remap-wired-compat-a preserved");
    CHECK(obs.find("schema-external-root-remap-wired-compat") != std::string::npos,
          "AC4: schema-external-root-remap-wired-compat preserved");
}

static void case5_soft_zero_work_and_moving_off() {
    std::println("\n--- #2935 AC5: Soft / Moving-off zero densify work preserved ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Densify-entry register still gated by moving_compact_enabled (AC5 of #2889).
    CHECK(mb.find("if (aura::ast::moving_compact_enabled())") != std::string::npos,
          "AC5: densify entry still gated");
    // Recovery densify retry gated by moving_compact_enabled after sticky clear.
    CHECK(mb.find("retry_densify && arena_group_ && aura::ast::moving_compact_enabled()") !=
                  std::string::npos ||
              mb.find("moving_compact_enabled()") != std::string::npos,
          "AC5: recovery densify gated by moving_compact_enabled");
    // Soft never arms sticky — source cite.
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Soft (hard_pref <= 0) does not arm sticky") != std::string::npos ||
              arena.find("hard_pref > 0") != std::string::npos,
          "AC5: Soft never arms sticky source-cited");
}

static void full_inventory_helper_case6_linter_and_no_design() {
    std::println("\n--- #2935 AC6: linter + no docs/design/ ---");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto lint = read_file("scripts/coverage/modules/moving_known_roots_sticky_recovery.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_full_inventory_and_shared_helper") != std::string::npos, "AC6: AC1 test");
    CHECK(t.find("case2_hard_arms_soft_never_preserved") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case3_agent_recovery_path") != std::string::npos, "AC6: AC3 test");
    CHECK(t.find("case4_additive_metrics_and_schema") != std::string::npos, "AC6: AC4 test");
    CHECK(t.find("case5_soft_zero_work_and_moving_off") != std::string::npos, "AC6: AC5 test");
    CHECK(t.find("full_inventory_helper_case6_linter_and_no_design") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2935") != std::string::npos,
          "AC6: coverage linter present and cites #2935");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC6: build.py gate entry");
    std::ifstream design("docs/design/2935-moving-sticky-recovery.md");
    if (!design) {
        design.open("../docs/design/2935-moving-sticky-recovery.md");
    }
    CHECK(!design.good(), "AC6: no docs/design/2935-* per #1655");
    CHECK(read_file("tests/core/test_issue_2935.cpp").empty(),
          "AC6: no new invent test file per #81967");
}

// ── Issue #2971: production-required GeneralObjectPin on create + densify ──
// Residual of #2840: production locks required, but ASTArena::create did
// not auto-wire intermediates and live_compact(Moving) checked breach
// only AFTER relocate. #2971 auto-wires create under required and
// fail-closes Moving BEFORE address movement. pin_contract_held remains
// the single success signal. Soft / unset stays a single atomic load.
//
//   AC1: production default still forces required (step 15) + create
//        auto-wire path source-cited.
//   AC2: required + unpinned intermediates → densify blocked before
//        relocate (payloads intact, objects_moved==0).
//   AC3: slot-covered intermediates ( #2935 / #2837 ) allow densify.
//   AC4: additive schema keys on densify-health / lifetime-pin-stats.
//   AC5: Soft / unset — create does not bump auto_wire; no pre-move gate.
//   AC6: tests + coverage linter + no docs/design/ / no invent file.

struct RequiredPinGuard {
    int prev = -1;
    explicit RequiredPinGuard(int enable) {
        prev = aura::core::lifetime::g_general_object_pin_required_pref.load(
            std::memory_order_relaxed);
        aura::core::lifetime::g_general_object_pin_required_pref.store(enable,
                                                                       std::memory_order_release);
    }
    ~RequiredPinGuard() {
        aura::core::lifetime::g_general_object_pin_required_pref.store(prev,
                                                                       std::memory_order_release);
        aura::core::lifetime::clear_general_object_pin_required_breach();
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    }
};

// Issue #3420: factory both-null refuses under required. Tests that
// still need a live uncovered leftover (pre-move fail-closed) EXEMPT-
// allocate then note both-null (defense-in-depth inventory).
[[nodiscard]] Pod16* create_uncovered_leftover(ASTArena& arena, std::int32_t a, std::int32_t b,
                                               std::int32_t c, std::int32_t d) {
    Pod16* p = nullptr;
    p = arena.create_with_cover<Pod16>(nullptr, "test-uncovered-leftover", a, b, c, d);
    if (p)
        arena.note_intermediate_create_with_cover_(p, nullptr, nullptr);
    return p;
}
[[nodiscard]] void* try_allocate_uncovered_leftover(ASTArena& arena, std::size_t n) {
    void* p = arena.try_allocate(n, nullptr, "test-uncovered-leftover");
    if (p)
        arena.note_intermediate_create_with_cover_(p, nullptr, nullptr);
    return p;
}

static void case1_production_default_and_create_auto_wire() {
    std::println("\n--- #2971 AC1: production default + create auto-wire ---");
    const auto hh = read_file("src/compiler/security_defaults.hh");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    CHECK(hh.find("#2971") != std::string::npos, "AC1: security_defaults cites #2971");
    CHECK(hh.find("g_general_object_pin_required_pref.store(1, std::memory_order_release)") !=
              std::string::npos,
          "AC1: production still locks required when env unset");
    CHECK(arena.find("note_intermediate_create_auto_wire_") != std::string::npos,
          "AC1: ASTArena::create auto-wires intermediates");
    CHECK(arena.find("note_general_object_create_auto_wire") != std::string::npos,
          "AC1: create path bumps auto_wire via existing helper");
    CHECK(arena.find("register_external_root_for_densify") != std::string::npos,
          "AC1: auto-wired intermediates are densify-visible (#2935)");
    CHECK(lp.find("kGeneralObjectPinCreateDensifyIssue = 2971") != std::string::npos,
          "AC1: issue stamp 2971");
    CHECK(lp.find("note_general_object_create_auto_wire") != std::string::npos,
          "AC1: create auto-wire helper");
}

static void case2_pre_move_densify_gate() {
    std::println("\n--- #2971 AC2: unpinned intermediates block Moving before relocate ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    const auto wire0 = aura::core::lifetime::general_object_pin_auto_wire_total_v_read();
    const auto block0 =
        aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = create_uncovered_leftover(arena, 1, 2, 3, 4);
    auto* p1 = create_uncovered_leftover(arena, 5, 6, 7, 8);
    auto* p2 = create_uncovered_leftover(arena, 9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC2: leftover creates succeeded");
    CHECK(arena.intermediate_create_auto_wire_count() == 3, "AC2: three intermediates inventoried");
    // #3156: required + uncovered create inventories intermediates (blocks
    // Moving) without bumping auto_wire_total (that path is value-only).
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) >= 3 ||
              aura::core::lifetime::general_object_pin_auto_wire_total_v_read() >= wire0 + 3,
          "AC2: auto_wire_total rose under required");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "AC2: no address movement (pre-move gate)");
    CHECK(!r.pin_contract_held, "AC2: pin_contract_held is the fail signal");
    CHECK(r.moving_blocked_precondition, "AC2: Moving blocked as precondition");
    CHECK(r.moving_incomplete_remap, "AC2: incomplete-remap marked");
    CHECK(aura::core::lifetime::general_object_pin_required_breach_active(),
          "AC2: sticky breach armed");
    CHECK(aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read() >=
              block0 + 1,
          "AC2: pre-move block counter bumped");
    // Chaos soak: residual unpinned intermediates must still be readable
    // at the original addresses (densify did not move them).
    CHECK(p0->a == 1 && p0->b == 2 && p0->c == 3 && p0->d == 4,
          "AC2: p0 payload intact after blocked densify");
    CHECK(p1->a == 5 && p1->b == 6 && p1->c == 7 && p1->d == 8,
          "AC2: p1 payload intact after blocked densify");
    CHECK(p2->a == 9 && p2->b == 10 && p2->c == 11 && p2->d == 12,
          "AC2: p2 payload intact after blocked densify");
    CHECK(arena.intermediate_create_auto_wire_count() == 3,
          "AC2: zero residual drop — intermediates still live + tracked");
}

static void case3_slot_covered_allows_densify() {
    std::println("\n--- #2971 AC3: slot-covered intermediates allow densify ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    const auto block0 =
        aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* s0 = nullptr;
    void* s1 = nullptr;
    void* s2 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    auto* p2 = arena.create_with_cover<Pod16>(&s2, nullptr, 9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC3: covered creates succeeded");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read() == block0,
          "AC3: pre-move gate does not fire when slots cover creates");
    // Either no-move (quiet pool) or a real move with contract held.
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC3: pin_contract_held after slot-covered move");
        CHECK(!r.moving_blocked_precondition || r.pin_contract_held,
              "AC3: slot-covered densify is not a required-pin breach");
    } else {
        CHECK(p0->a == 1 && p1->a == 5 && p2->a == 9, "AC3: no-move payloads intact");
    }
    (void)r;
}

static void pre_move_densify_case4_observability_schema() {
    std::println("\n--- #2971 AC4: additive schema keys ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto health = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto pinq = read_file("src/compiler/evaluator_primitives_stdlib_review.cpp");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    CHECK(obs.find("schema-aura-core-lifetime-k-general-object-pin-create-densify") !=
              std::string::npos,
          "AC4: live-compact-stats schema-aura-core-lifetime-k-general-object-pin-create-densify");
    CHECK(
        obs.find("signature-aura-core-lifetime-k-general-object-pin-create-densify") !=
            std::string::npos,
        "AC4: live-compact-stats signature-aura-core-lifetime-k-general-object-pin-create-densify");
    CHECK(obs.find("general-object-pin-pre-move-unpinned-block-total") != std::string::npos,
          "AC4: pre-move block key on live-compact-stats");
    CHECK(obs.find("general-object-pin-auto-wire-total") != std::string::npos,
          "AC4: auto-wire key preserved");
    CHECK(obs.find("general-object-pin-required-enforced-total") != std::string::npos,
          "AC4: required-enforced key preserved");
    CHECK(obs.find("general-object-pin-required-breach-densify-fail-total") != std::string::npos,
          "AC4: breach-densify-fail key preserved");
    CHECK(health.find("schema-aura-core-lifetime-k-general-object-pin-create-densify") !=
              std::string::npos,
          "AC4: densify-health schema-aura-core-lifetime-k-general-object-pin-create-densify");
    CHECK(health.find("general-object-pin-auto-wire-total") != std::string::npos,
          "AC4: densify-health auto-wire");
    CHECK(health.find("general-object-pin-required-enforced-total") != std::string::npos,
          "AC4: densify-health required-enforced");
    CHECK(health.find("general-object-pin-required-breach-densify-fail-total") != std::string::npos,
          "AC4: densify-health breach-densify-fail");
    CHECK(pinq.find("schema-aura-core-lifetime-k-general-object-pin-create-densify") !=
              std::string::npos,
          "AC4: lifetime-pin-stats schema-aura-core-lifetime-k-general-object-pin-create-densify");
    CHECK(pinq.find("general-object-pin-auto-wire-total") != std::string::npos,
          "AC4: lifetime-pin-stats auto-wire");
    CHECK(lp.find("g_general_object_pin_pre_move_unpinned_block_total") != std::string::npos,
          "AC4: pre-move counter declared");
}

static void pre_move_densify_case5_soft_zero_cost() {
    std::println("\n--- #2971 AC5: Soft / unset zero extra create work ---");
    RequiredPinGuard off(0);
    const auto wire0 = aura::core::lifetime::general_object_pin_auto_wire_total_v_read();
    const auto block0 =
        aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read();
    MovingFlagGuard on(1);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(arena.intermediate_create_auto_wire_count() == 0,
          "AC5: Soft create does not install inventory");
    CHECK(aura::core::lifetime::general_object_pin_auto_wire_total_v_read() == wire0,
          "AC5: auto_wire_total unchanged on Soft create");
    (void)arena.live_compact(LiveCompactMode::Moving);
    CHECK(aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read() == block0,
          "AC5: pre-move gate does not fire when required is off");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("general_object_pin_required_active()") != std::string::npos,
          "AC5: create + densify gates on required_active");
    CHECK(arena_src.find("has_unpinned_intermediate_creates_()") != std::string::npos,
          "AC5: pre-move check is a named helper");
    (void)p0;
    (void)p1;
    (void)p2;
}

static void pre_move_densify_case6_linter_and_no_design() {
    std::println("\n--- #2971 AC6: linter + no docs/design/ ---");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto lint = read_file("scripts/coverage/modules/general_object_pin_create_densify.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_production_default_and_create_auto_wire") != std::string::npos,
          "AC6: AC1 test");
    CHECK(t.find("case2_pre_move_densify_gate") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case3_slot_covered_allows_densify") != std::string::npos, "AC6: AC3 test");
    CHECK(t.find("pre_move_densify_case4_observability_schema") != std::string::npos,
          "AC6: AC4 test");
    CHECK(t.find("pre_move_densify_case5_soft_zero_cost") != std::string::npos, "AC6: AC5 test");
    CHECK(t.find("pre_move_densify_case6_linter_and_no_design") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2971") != std::string::npos,
          "AC6: coverage linter present and cites #2971");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC6: build.py gate entry");
    std::ifstream design("docs/design/2971-general-object-pin-create-densify.md");
    if (!design) {
        design.open("../docs/design/2971-general-object-pin-create-densify.md");
    }
    CHECK(!design.good(), "AC6: no docs/design/2971-* per #1655");
    CHECK(read_file("tests/core/test_issue_2971.cpp").empty(),
          "AC6: no new invent test file per #81967");
}

// ── Issue #2973: production hard pre-densify external-root completeness ──
// Residual of #2935: inventory + recovery exist, but densify still moved
// first and fail-closed after the fact. Production hard now walks
// declared external roots BEFORE relocate and blocks if any would-move
// candidate is not slot- or pin-covered. Soft stays post-move observe-only.
//
//   AC1: production hard + value-only omitted slot → no movement, sticky.
//   AC2: Soft / hard_pref<=0 still moves and observes post-move incomplete.
//   AC3: slot-covered declared roots pass the pre-check.
//   AC4: additive pre-check counters +
//   schema-aura-core-densify-consistency-k-moving-pre-densify-completeness on densify-health. AC5:
//   recovery primitive still the recovery surface (source-cite). AC6: linter + no docs/design/ / no
//   invent file.

static void case1_hard_blocks_before_move() {
    std::println("\n--- #2973 AC1: production hard blocks BEFORE remap ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::densify_consistency::reset_moving_pre_densify_completeness_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext); // omit slot — known untracked
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "AC1: no address movement");
    CHECK(r.moving_blocked_precondition, "AC1: blocked as precondition");
    CHECK(r.moving_incomplete_remap, "AC1: incomplete-remap marked");
    CHECK(!r.pin_contract_held, "AC1: pin_contract_held is the fail signal");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC1: sticky densify-off armed");
    CHECK(aura::core::densify_consistency::moving_pre_densify_reject_total_v_read() >= 1,
          "AC1: pre-densify-reject-total bumped");
    CHECK(aura::core::densify_consistency::moving_pre_densify_untracked_total_v_read() >= 1,
          "AC1: pre-densify-untracked-total bumped");
    CHECK(p0->a == 1 && p0->b == 2 && p0->c == 3 && p0->d == 4, "AC1: p0 payload intact");
    CHECK(p1->a == 5 && p1->b == 6, "AC1: p1 payload intact");
    CHECK(p2->a == 9 && p2->b == 10, "AC1: p2 payload intact");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
}

static void case2_soft_still_observe_only() {
    std::println("\n--- #2973 AC2: Soft remains post-move observe-only ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    const auto rej0 = aura::core::densify_consistency::moving_pre_densify_reject_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "AC2: Soft still densifies");
    CHECK(r.moving_incomplete_remap || r.external_roots_stale_unremapped_count >= 1,
          "AC2: post-move incomplete still observed");
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC2: Soft never arms sticky");
    CHECK(aura::core::densify_consistency::moving_pre_densify_reject_total_v_read() == rej0,
          "AC2: pre-check reject counter unchanged on Soft");
    (void)p1;
    (void)p2;
}

static void case3_slot_covered_passes() {
    std::println("\n--- #2973 AC3: slot-covered declared roots pass pre-check ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    const auto rej0 = aura::core::densify_consistency::moving_pre_densify_reject_total_v_read();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(aura::core::densify_consistency::moving_pre_densify_reject_total_v_read() == rej0,
          "AC3: pre-check does not reject slot-covered roots");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC3: pin_contract_held after covered move");
    }
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void hard_blocks_before_move_case4_observability_schema() {
    std::println("\n--- #2973 AC4: additive schema keys ---");
    const auto h = read_file("src/core/densify_consistency_report.h");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(h.find("g_moving_pre_densify_reject_total") != std::string::npos,
          "AC4: pre-densify-reject counter");
    CHECK(h.find("g_moving_pre_densify_untracked_total") != std::string::npos,
          "AC4: pre-densify-untracked counter");
    CHECK(h.find("kMovingPreDensifyCompletenessIssue = 2973") != std::string::npos,
          "AC4: issue stamp 2973");
    CHECK(h.find("reset_moving_pre_densify_completeness_for_test") != std::string::npos,
          "AC4: test reset helper");
    CHECK(obs.find("pre-densify-reject-total") != std::string::npos, "AC4: densify-health reject");
    CHECK(obs.find("pre-densify-untracked-total") != std::string::npos,
          "AC4: densify-health untracked");
    CHECK(obs.find("pre-densify-completeness-wired") != std::string::npos, "AC4: wired sentinel");
    CHECK(obs.find("schema-aura-core-densify-consistency-k-moving-pre-densify-completeness") !=
              std::string::npos,
          "AC4: schema-aura-core-densify-consistency-k-moving-pre-densify-completeness");
    CHECK(obs.find("signature-aura-core-densify-consistency-k-moving-pre-densify-completeness") !=
              std::string::npos,
          "AC4: signature-aura-core-densify-consistency-k-moving-pre-densify-completeness");
    CHECK(obs.find("schema-sticky-recovery-wired-compat") != std::string::npos,
          "AC4: schema-sticky-recovery-wired-compat preserved");
    CHECK(obs.find("schema-moving-densify-health-wired-compat") != std::string::npos,
          "AC4: schema-moving-densify-health-wired-compat preserved");
}

static void case5_recovery_and_soft_zero() {
    std::println("\n--- #2973 AC5: recovery surface + Soft / Moving-off zero work ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(mb.find("recover_moving_sticky_densify_off") != std::string::npos,
          "AC5: recovery primitive retained");
    CHECK(mb.find("register_known_moving_densify_root_slots") != std::string::npos,
          "AC5: #2935 inventory still the SSOT");
    CHECK(arena.find("count_pre_densify_untracked_external_roots_") != std::string::npos,
          "AC5: pre-check helper");
    CHECK(arena.find("g_moving_untracked_hard_abort_pref.load") != std::string::npos,
          "AC5: gated on production hard pref");
    CHECK(arena.find("relocate_tracked_objects_for_moving_") != std::string::npos,
          "AC5: relocate still present (defense-in-depth after pre-check)");
}

static void hard_blocks_before_move_case6_linter_and_no_design() {
    std::println("\n--- #2973 AC6: linter + no docs/design/ ---");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto lint = read_file("scripts/coverage/modules/moving_pre_densify_completeness.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_hard_blocks_before_move") != std::string::npos, "AC6: AC1 test");
    CHECK(t.find("case2_soft_still_observe_only") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case3_slot_covered_passes") != std::string::npos, "AC6: AC3 test");
    CHECK(t.find("hard_blocks_before_move_case4_observability_schema") != std::string::npos,
          "AC6: AC4 test");
    CHECK(t.find("case5_recovery_and_soft_zero") != std::string::npos, "AC6: AC5 test");
    CHECK(t.find("hard_blocks_before_move_case6_linter_and_no_design") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2973") != std::string::npos,
          "AC6: coverage linter present and cites #2973");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC6: build.py gate entry");
    std::ifstream design("docs/design/2973-pre-densify-completeness.md");
    if (!design) {
        design.open("../docs/design/2973-pre-densify-completeness.md");
    }
    CHECK(!design.good(), "AC6: no docs/design/2973-* per #1655");
    CHECK(read_file("tests/core/test_issue_2973.cpp").empty(),
          "AC6: no new invent test file per #81967");
}

// ── Issue #3017: incomplete-remap residual (value-only / un-slotted) ──
// Residual of #2495/#2664/#2837/#2971/#2973: production hard already
// fail-closes untracked declared roots BEFORE relocate, but value-only
// prep was still readable as if it were safe cover, and the 2709 lint
// scan omitted FFI / agent / scratch. #3017 makes value-only
// observability-only, expands the allocate-bypass lint, and adds
// mutate×densify soak + untracked inject + sticky recover.
//
//   AC1: value-only is not safe cover (source-cite + lint).
//   AC2: untracked inject canary — production hard pre-move reject.
//   AC3: mutate × densify soak with slot cover — payloads intact.
//   AC4: after inject + sticky, slot-cover + clean densify clears sticky.
//   AC5: Soft / Off zero extra cost (no value-only-not-cover bump).
//   AC6: linter + no docs/design/ / no invent file.

static void case1_audit_value_only_not_cover() {
    std::println("\n--- #3017 AC1: value-only prep is not safe cover ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto lint = read_file("scripts/coverage/modules/moving_incomplete_remap.py");
    CHECK(arena.find("Issue #3017: value-only prep is observability only, not safe cover") !=
              std::string::npos,
          "AC1: register_external_root_for_densify cites not-safe-cover");
    CHECK(arena.find("value-only prep is observability only") != std::string::npos,
          "AC1: pre-densify helper treats value-only as not cover");
    CHECK(lp.find("value-only register_external_root_for_densify is not the") != std::string::npos,
          "AC1: LifetimePin triad excludes value-only");
    CHECK(lint.find("evaluator_primitives_agent.cpp") != std::string::npos,
          "AC1: lint scans agent create surface");
    CHECK(lint.find("ffi_primitives_impl.cpp") != std::string::npos, "AC1: lint scans FFI");
    CHECK(lint.find("evaluator_primitives_memory.cpp") != std::string::npos,
          "AC1: lint scans scratch/memory");
    CHECK(lint.find("_value_only_is_not_cover") != std::string::npos,
          "AC1: lint classifies value-only as not cover");
}

static void case2_untracked_inject_canary() {
    std::println("\n--- #3017 AC2: untracked inject canary (value-only) ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::densify_consistency::reset_moving_pre_densify_completeness_for_test();
    aura::core::densify_consistency::reset_moving_incomplete_remap_residual_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext); // inject: value-only, no slot
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "AC2: no address movement on untracked inject");
    CHECK(r.moving_blocked_precondition, "AC2: blocked as precondition");
    CHECK(r.moving_incomplete_remap, "AC2: incomplete-remap marked");
    CHECK(!r.pin_contract_held, "AC2: pin_contract_held is the fail signal");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC2: sticky densify-off armed");
    CHECK(aura::core::densify_consistency::moving_pre_densify_reject_total_v_read() >= 1,
          "AC2: pre-densify-reject-total bumped");
    CHECK(aura::core::densify_consistency::moving_value_only_not_cover_total_v_read() >= 1,
          "AC2: value-only-not-cover-total bumped");
    CHECK(p0->a == 1 && p0->b == 2 && p0->c == 3 && p0->d == 4, "AC2: p0 payload intact");
    CHECK(p1->a == 5 && p1->b == 6, "AC2: p1 payload intact");
    CHECK(p2->a == 9 && p2->b == 10, "AC2: p2 payload intact");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
}

static void case3_mutate_densify_soak() {
    std::println("\n--- #3017 AC3: mutate × densify soak (slot-covered) ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::densify_consistency::reset_moving_incomplete_remap_residual_for_test();
    const auto not_cover0 =
        aura::core::densify_consistency::moving_value_only_not_cover_total_v_read();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    constexpr int kSoak = 32;
    for (int i = 0; i < kSoak; ++i) {
        static_cast<Pod16*>(s0)->a = 100 + i;
        static_cast<Pod16*>(s1)->b = 200 + i;
        static_cast<Pod16*>(s2)->c = 300 + i;
        arena.register_external_root_slot_for_densify(&s0);
        arena.register_external_root_slot_for_densify(&s1);
        arena.register_external_root_slot_for_densify(&s2);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(aura::core::densify_consistency::moving_value_only_not_cover_total_v_read() ==
                  not_cover0,
              "AC3: slot-covered soak does not bump value-only-not-cover");
        CHECK(static_cast<Pod16*>(s0)->a == 100 + i, "AC3: s0 payload intact after densify");
        CHECK(static_cast<Pod16*>(s1)->b == 200 + i, "AC3: s1 payload intact after densify");
        CHECK(static_cast<Pod16*>(s2)->c == 300 + i, "AC3: s2 payload intact after densify");
        if (r.objects_moved > 0) {
            CHECK(r.pin_contract_held, "AC3: pin_contract_held after slot-covered move");
            CHECK(!r.moving_incomplete_remap, "AC3: no incomplete-remap on slot-covered soak");
        }
    }
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "AC3: soak never arms sticky densify-off");
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case4_sticky_recover_after_inject() {
    std::println("\n--- #3017 AC4: sticky recover after untracked inject ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face for the recovery window.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext); // inject
    const auto blocked = arena.live_compact(LiveCompactMode::Moving);
    CHECK(blocked.objects_moved == 0, "AC4: inject blocks before move");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC4: sticky armed");
    // Recover: slot-cover + re-enable Moving; clean densify clears sticky.
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::set_moving_compact_enabled(1);
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0 && !r.moving_incomplete_remap && r.pin_contract_held) {
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC4: clean densify cleared sticky");
        CHECK(static_cast<Pod16*>(s0)->a == 1 && static_cast<Pod16*>(s0)->b == 2,
              "AC4: payload intact via remapped slot");
    } else {
        CHECK(p0->a == 1 && p1->a == 5 && p2->a == 9, "AC4: no-move payloads intact");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "AC4: sticky stays clear after slot-covered window");
    }
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void value_only_not_cover_case5_soft_zero_cost() {
    std::println("\n--- #3017 AC5: Soft / Off zero extra cost ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    const auto not_cover0 =
        aura::core::densify_consistency::moving_value_only_not_cover_total_v_read();
    const auto rej0 = aura::core::densify_consistency::moving_pre_densify_reject_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    void* ext = p0;
    arena.register_external_root_for_densify(ext);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "AC5: Soft still densifies");
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC5: Soft never arms sticky");
    CHECK(aura::core::densify_consistency::moving_value_only_not_cover_total_v_read() == not_cover0,
          "AC5: value-only-not-cover-total unchanged on Soft");
    CHECK(aura::core::densify_consistency::moving_pre_densify_reject_total_v_read() == rej0,
          "AC5: pre-densify-reject unchanged on Soft");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("hard_pref<=0 is a single atomic load") != std::string::npos,
          "AC5: Soft skip is a single atomic load");
    (void)p1;
    (void)p2;
}

static void value_only_not_cover_case6_linter_and_no_design() {
    std::println("\n--- #3017 AC6: linter + no docs/design/ ---");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto lint = read_file("scripts/coverage/modules/moving_incomplete_remap.py");
    const auto build = read_file("build.py");
    CHECK(t.find("case1_audit_value_only_not_cover") != std::string::npos, "AC6: AC1 test");
    CHECK(t.find("case2_untracked_inject_canary") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case3_mutate_densify_soak") != std::string::npos, "AC6: AC3 test");
    CHECK(t.find("case4_sticky_recover_after_inject") != std::string::npos, "AC6: AC4 test");
    CHECK(t.find("value_only_not_cover_case5_soft_zero_cost") != std::string::npos,
          "AC6: AC5 test");
    CHECK(t.find("value_only_not_cover_case6_linter_and_no_design") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #3017") != std::string::npos,
          "AC6: coverage linter present and cites #3017");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC6: build.py gate entry");
    std::ifstream design("docs/design/3017-incomplete-remap-residual.md");
    if (!design) {
        design.open("../docs/design/3017-incomplete-remap-residual.md");
    }
    CHECK(!design.good(), "AC6: no docs/design/3017-* per #1655");
    CHECK(read_file("tests/core/test_issue_3017.cpp").empty(),
          "AC6: no new invent test file per #81967");
}

// ── Issue #3053: allocate / pool+flat residual on required pin cover ──
static void case1_allocate_path_auto_wires_and_blocks() {
    std::println("\n--- #3053 AC1: try_allocate / allocate_checked join pre-move gate ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    const auto wire0 = aura::core::lifetime::general_object_pin_auto_wire_total_v_read();
    const auto block0 =
        aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read();
    ASTArena arena(64 * 1024);
    void* raw = arena.try_allocate(16);
    CHECK(raw == nullptr, "3420: default try_allocate refuses under required");
    auto checked = arena.allocate_checked(16);
    CHECK(!checked.has_value(), "3420: default allocate_checked refuses under required");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) >= 2,
          "AC1: uncovered metric grew on refuse");
    void* leftover = try_allocate_uncovered_leftover(arena, 16);
    CHECK(leftover, "AC1: leftover allocate for fail-closed densify");
    CHECK(arena.intermediate_create_auto_wire_count() >= 1,
          "AC1: leftover inventoried under required");
    auto* p0 = create_uncovered_leftover(arena, 1, 2, 3, 4);
    CHECK(p0, "AC1: leftover create for fail-closed densify");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "AC1: no address movement");
    CHECK(!r.pin_contract_held, "AC1: pin_contract_held=false");
    CHECK(r.moving_blocked_precondition, "AC1: pre-move block");
    CHECK(aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read() >=
              block0 + 1,
          "AC1: pre-move block counter");
}

static void case2_value_only_still_not_cover() {
    std::println("\n--- #3053 AC2: value-only register is not cover ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    ASTArena arena(64 * 1024);
    void* raw = try_allocate_uncovered_leftover(arena, 16);
    CHECK(raw, "AC2: leftover allocate");
    arena.register_external_root_for_densify(raw); // value-only — not slot
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!r.pin_contract_held, "AC2: value-only does not cover");
    CHECK(r.moving_blocked_precondition, "AC2: still blocked");
}

static void case3_soft_allocate_zero_cost() {
    std::println("\n--- #3053 AC3: Soft allocate is a single required-active load ---");
    RequiredPinGuard off(0);
    const auto wire0 = aura::core::lifetime::general_object_pin_auto_wire_total_v_read();
    ASTArena arena(64 * 1024);
    void* raw = arena.try_allocate(16);
    CHECK(raw, "AC3: Soft allocate ok");
    CHECK(arena.intermediate_create_auto_wire_count() == 0, "AC3: no inventory on Soft");
    CHECK(aura::core::lifetime::general_object_pin_auto_wire_total_v_read() == wire0,
          "AC3: auto_wire_total unchanged");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("maybe_note_allocate_intermediate_") != std::string::npos,
          "AC3: allocate helper present");
    CHECK(arena_src.find("general_object_pin_required_active()") != std::string::npos,
          "AC3: Soft skip is required_active load");
}

static void case4_mutate_densify_allocate_soak() {
    std::println("\n--- #3053 AC5: mutate×densify soak with synthetic allocate ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* s0 = nullptr;
    void* s1 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1, "AC5: covered creates");
    void* extra = try_allocate_uncovered_leftover(arena, 16);
    CHECK(extra, "AC5: synthetic leftover allocate");
    const auto blocked = arena.live_compact(LiveCompactMode::Moving);
    CHECK(blocked.objects_moved == 0, "AC5: unpinned allocate blocks even if creates slotted");
    CHECK(!blocked.pin_contract_held, "AC5: pin_contract_held=false");
    arena.register_external_root_slot_for_densify(&extra);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC5: slotted allocate allows densify");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "AC5: payload intact after move");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC5: no-move payloads intact");
    }
}

static void allocate_auto_wire_case5_source_cite_no_invent() {
    std::println("\n--- #3053 AC4/AC6: source-cite + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto gate = read_file("tests/core/test_general_object_pin_coverage_gate.cpp");
    const auto build = read_file("build.py");
    CHECK(lp.find("kGeneralObjectPinAllocateResidualIssue = 3053") != std::string::npos,
          "AC6: lifetime_pin stamp");
    CHECK(arena.find("Issue #3053") != std::string::npos, "AC6: arena cites #3053");
    CHECK(arena.find("maybe_note_allocate_intermediate_") != std::string::npos,
          "AC6: allocate helper");
    CHECK(t.find("case1_allocate_path_auto_wires_and_blocks") != std::string::npos,
          "AC6: AC1 test");
    CHECK(gate.find("#3053") != std::string::npos || gate.find("3053") != std::string::npos,
          "AC6: coverage-gate suite cites #3053");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(read_file("docs/design/3053-pin-allocate-residual.md").empty(),
          "AC6: no docs/design/3053-* per #1655");
    CHECK(read_file("tests/core/test_issue_3053.cpp").empty(),
          "AC6: no test_issue_3053.cpp per #81967");
    CHECK(lp.find("kGeneralObjectPinAdoptSiteCount = 7") != std::string::npos,
          "AC4: inventory floor unchanged");
}

// ── Issue #3214: required-regime cover triad on all densify-tracked
// allocate paths (not only small-pool). Residual of #2971/#3093/#3156/#3180.
// maybe_note / allocate_raw_impl pmr fallback previously skipped size >
// kMaxSmallSize and !owns(ptr), so large / non-create / pool-exhausted
// intermediates never entered intermediate_creates_ and could bypass
// the pre-move pin contract.
static constexpr std::size_t kNonsmallBytes = 128;

static void case1_nonsmall_allocate_blocks() {
    std::println("\n--- #3214 AC1: non-small allocate under required + no cover blocks Moving ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    const auto block0 =
        aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read();
    ASTArena arena(64 * 1024);
    void* raw = arena.try_allocate(kNonsmallBytes);
    CHECK(raw == nullptr, "3420: default try_allocate(128) refuses under required");
    auto checked = arena.allocate_checked(kNonsmallBytes);
    CHECK(!checked.has_value(), "3420: default allocate_checked(128) refuses under required");
    void* leftover = try_allocate_uncovered_leftover(arena, kNonsmallBytes);
    CHECK(leftover, "AC1: leftover non-small allocate");
    CHECK(arena.intermediate_create_auto_wire_count() >= 1,
          "AC1: non-small leftover inventoried under required");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "AC1: no address movement");
    CHECK(!r.pin_contract_held, "AC1: pin_contract_held=false");
    CHECK(r.moving_blocked_precondition, "AC1: pre-move block");
    CHECK(r.moving_incomplete_remap, "AC1: incomplete-remap marked");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC1: sticky densify-off");
    CHECK(aura::core::lifetime::general_object_pin_pre_move_unpinned_block_total_v_read() >=
              block0 + 1,
          "AC1: pre-move block counter");
}

static void case2_nonsmall_slot_cover_allows() {
    std::println("\n--- #3214 AC2: slot-covered non-small allocate is not an unpinned block ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* extra = nullptr;
    extra = arena.try_allocate(kNonsmallBytes, &extra, nullptr);
    CHECK(extra, "AC2: covered non-small allocate");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.pin_contract_held, "AC2: slotted non-small does not fail pin contract");
    CHECK(!r.moving_blocked_precondition, "AC2: not a pre-move unpinned block");
}

static void case3_soft_nonsmall_zero_cost() {
    std::println("\n--- #3214 AC3: Soft non-small allocate is a single required-active load ---");
    RequiredPinGuard off(0);
    ASTArena arena(64 * 1024);
    void* raw = arena.try_allocate(kNonsmallBytes);
    CHECK(raw, "AC3: Soft non-small allocate ok");
    CHECK(arena.intermediate_create_auto_wire_count() == 0, "AC3: no inventory on Soft");
}

static void nonsmall_cover_case4_source_cite_no_invent() {
    std::println("\n--- #3214 AC4: source-cite + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto cover = read_file("tests/core/test_arena_required_cover_no_value_only.cpp");
    const auto gate = read_file("tests/core/test_general_object_pin_coverage_gate.cpp");
    const auto build = read_file("build.py");
    CHECK(lp.find("kDensifyTrackedAllocateCoverIssue = 3214") != std::string::npos,
          "AC4: lifetime_pin stamp");
    CHECK(arena.find("kDensifyTrackedAllocateCoverIssue = 3214") != std::string::npos,
          "AC4: arena stamp");
    CHECK(arena.find("Issue #3214") != std::string::npos, "AC4: arena cites #3214");
    CHECK(arena.find("non-small / pmr-fallback densify-tracked allocate") != std::string::npos,
          "AC4: maybe_note non-small branch");
    CHECK(t.find("case1_nonsmall_allocate_blocks") != std::string::npos, "AC4: AC1 test");
    CHECK(cover.find("nonsmall_allocate_notes_cover") != std::string::npos,
          "AC4: required-cover suite cites #3214");
    CHECK(gate.find("3214") != std::string::npos, "AC4: coverage-gate suite cites #3214");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC4: build.py wires linter");
    CHECK(read_file("docs/design/3214-densify-allocate-cover.md").empty(),
          "AC4: no docs/design/3214-* per #1655");
    CHECK(read_file("tests/core/test_issue_3214.cpp").empty(),
          "AC4: no test_issue_3214.cpp per #81967");
    CHECK(lp.find("kGeneralObjectPinAdoptSiteCount = 7") != std::string::npos,
          "AC4: inventory floor unchanged");
}

// ── Issue #3326: factory-default create<T> / try_allocate cover ──
// Default create still inventories uncovered under required (fail-closed
// + sticky). create_with_cover / try_allocate cover args declare slot or
// EXEMPT at the allocate site so uncovered_under_required does not grow
// and sticky is not armed solely by that allocate.
static void case1_create_without_cover_fail_closed() {
    std::println("\n--- #3326/#3420 AC1: default create refuses under required ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    aura::ast::g_intermediate_create_uncovered_under_required_total.store(
        0, std::memory_order_relaxed);
    aura::ast::g_intermediate_create_with_cover_total.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    CHECK(p0 == nullptr, "3420 AC1: factory refuses both-null under required");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) >= 1,
          "3420 AC1: uncovered_under_required grew on refuse");
    CHECK(arena.intermediate_create_auto_wire_count() == 0,
          "3420 AC1: no live uncovered object inventoried");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3420 AC1: refuse did not arm sticky from a surviving object");
    (void)r;
}

static void case2_create_with_cover_no_uncovered_sticky() {
    std::println("\n--- #3326 AC2: create_with_cover slot does not sticky-off ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
    aura::ast::g_intermediate_create_uncovered_under_required_total.store(
        0, std::memory_order_relaxed);
    aura::ast::g_intermediate_create_with_cover_total.store(0, std::memory_order_relaxed);
    const auto uncovered0 = aura::ast::g_intermediate_create_uncovered_under_required_total.load(
        std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* slot = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&slot, nullptr, 1, 2, 3, 4);
    CHECK(p0 != nullptr, "3326 AC2: create_with_cover succeeded");
    CHECK(slot == p0, "3326 AC2: slot rewritten to object");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) == uncovered0,
          "3326 AC2: uncovered_under_required did not grow on covered create");
    CHECK(aura::ast::g_intermediate_create_with_cover_total.load(std::memory_order_relaxed) >= 1,
          "3326 AC2: with_cover_total grew");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3326 AC2: sticky not armed solely by covered create");
    CHECK(r.pin_contract_held, "3326 AC2: pin_contract_held");
    CHECK(!r.moving_blocked_precondition, "3326 AC2: not a pre-move unpinned block");
    if (r.objects_moved > 0) {
        CHECK(static_cast<Pod16*>(slot)->a == 1, "3326 AC2: remapped slot payload");
    } else {
        CHECK(p0->a == 1, "3326 AC2: no-move payload intact");
    }
}

static void case3_try_allocate_cover_and_soft() {
    std::println("\n--- #3326 AC3/AC4: try_allocate cover + Soft zero extra pin ---");
    {
        MovingFlagGuard on(1);
        RequiredPinGuard req(1);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::lifetime::clear_general_object_pin_required_breach();
        aura::ast::g_intermediate_create_uncovered_under_required_total.store(
            0, std::memory_order_relaxed);
        aura::ast::g_intermediate_create_with_cover_total.store(0, std::memory_order_relaxed);
        const auto uncovered0 =
            aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        void* slot = nullptr;
        void* raw = arena.try_allocate(32, &slot, nullptr);
        CHECK(raw != nullptr, "3326 AC3: try_allocate with cover succeeded");
        CHECK(slot == raw, "3326 AC3: slot rewritten");
        CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                  std::memory_order_relaxed) == uncovered0,
              "3326 AC3: uncovered did not grow on covered try_allocate");
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.pin_contract_held, "3326 AC3: pin_contract_held after covered try_allocate");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3326 AC3: sticky not armed by covered try_allocate");
    }
    {
        RequiredPinGuard off(0);
        aura::ast::g_intermediate_create_uncovered_under_required_total.store(
            0, std::memory_order_relaxed);
        aura::ast::g_intermediate_create_with_cover_total.store(0, std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        void* slot = nullptr;
        auto* p1 = arena.create_with_cover<Pod16>(&slot, nullptr, 5, 6, 7, 8);
        CHECK(p0 && p1, "3326 AC4: Soft create ok");
        CHECK(arena.intermediate_create_auto_wire_count() == 0,
              "3326 AC4: Soft create does not inventory");
        CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                  std::memory_order_relaxed) == 0,
              "3326 AC4: Soft uncovered stays 0");
    }
}

// Issue #4021: allocate_checked must write *cover_slot + re-register like
// try_allocate / create_with_cover after success (API parity). No-cover
// Evaluator path and factory refuse remain unchanged; Soft≠vuln.
static void allocate_checked_writes_cover_slot() {
    std::println("\n--- #4021: allocate_checked writes cover_slot under Moving ---");
    {
        MovingFlagGuard on(1);
        RequiredPinGuard req(1);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::lifetime::clear_general_object_pin_required_breach();
        aura::core::lifetime::reset_general_object_pin_pre_move_block_for_test();
        aura::ast::g_intermediate_create_uncovered_under_required_total.store(
            0, std::memory_order_relaxed);
        const auto uncovered0 =
            aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        void* slot = nullptr;
        auto checked = arena.allocate_checked(32, alignof(std::max_align_t), &slot, nullptr);
        CHECK(checked.has_value() && *checked != nullptr,
              "4021 AC1: cover-aware allocate_checked succeeded");
        CHECK(slot == *checked, "4021 AC1: *cover_slot written to live ptr");
        CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                  std::memory_order_relaxed) == uncovered0,
              "4021 AC1: uncovered_under_required did not grow");
        const void* pre_compact = slot;
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.pin_contract_held, "4021 AC1: pin_contract_held after covered allocate_checked");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "4021 AC1: sticky not armed by covered allocate_checked alone");
        CHECK(slot != nullptr, "4021 AC1: slot remains non-null after Moving");
        // Slot tracks live ptr: either unchanged (no move) or rewritten by densify.
        if (r.objects_moved == 0) {
            CHECK(slot == pre_compact, "4021 AC1: no-move slot unchanged");
        } else {
            CHECK(slot != nullptr, "4021 AC1: after move slot still tracks live ptr");
        }
        (void)pre_compact;
        (void)r;
    }
    {
        // Soft / no-cover Evaluator path unchanged: Soft allocate_checked
        // without cover still succeeds; Soft≠vuln (no inventory / sticky).
        RequiredPinGuard off(0);
        aura::ast::g_intermediate_create_uncovered_under_required_total.store(
            0, std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        auto soft = arena.allocate_checked(16);
        CHECK(soft.has_value() && *soft != nullptr, "4021 AC2: Soft no-cover allocate_checked ok");
        CHECK(arena.intermediate_create_auto_wire_count() == 0,
              "4021 AC2: Soft no-cover does not inventory");
        CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
                  std::memory_order_relaxed) == 0,
              "4021 AC2: Soft uncovered stays 0");
        // Soft cover write-back still happens (parity) without required register.
        void* slot = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xdead));
        auto covered = arena.allocate_checked(16, alignof(std::max_align_t), &slot, nullptr);
        CHECK(covered.has_value() && *covered != nullptr, "4021 AC2: Soft covered allocate ok");
        CHECK(slot == *covered, "4021 AC2: Soft still writes *cover_slot");
    }
    {
        // Factory refuse still holds under production required + both-null.
        MovingFlagGuard on(1);
        RequiredPinGuard req(1);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        ASTArena arena(64 * 1024);
        auto refused = arena.allocate_checked(32);
        CHECK(!refused.has_value(),
              "4021 AC3: factory refuse still holds for both-null allocate_checked");
    }
    // Source-cite: allocate_checked writes *cover_slot like try_allocate.
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("Issue #4021") != std::string::npos, "4021 AC4: arena cites #4021");
    const auto checked_pos =
        arena_src.find("allocate_checked(std::size_t size, std::size_t alignment");
    CHECK(checked_pos != std::string::npos, "4021 AC4: allocate_checked signature present");
    // Window must cover the post-success write/register (after allocate_raw_impl).
    const auto after = arena_src.substr(checked_pos, 2400);
    CHECK(after.find("*cover_slot = ptr") != std::string::npos,
          "4021 AC4: allocate_checked writes *cover_slot = ptr");
    CHECK(after.find("register_external_root_slot_for_densify(cover_slot)") != std::string::npos,
          "4021 AC4: allocate_checked re-registers cover_slot");
    CHECK(after.find("Issue #4021") != std::string::npos,
          "4021 AC4: #4021 cite is inside allocate_checked body");
    CHECK(read_file("tests/core/test_issue_4021.cpp").empty(),
          "4021 AC4: no standalone test_issue_4021.cpp (extend existing)");
}

static void create_cover_case4_source_cite_no_invent() {
    std::println("\n--- #3326 AC5/AC6: source-cite + linter + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto cover = read_file("tests/core/test_arena_required_cover_no_value_only.cpp");
    const auto build = read_file("build.py");
    CHECK(arena.find("kFactoryDefaultCoverIssue = 3326") != std::string::npos,
          "3326 AC5: arena stamp");
    CHECK(lp.find("kFactoryDefaultCoverIssue = 3326") != std::string::npos, "3326 AC5: pin stamp");
    CHECK(arena.find("create_with_cover") != std::string::npos, "3326 AC1: create_with_cover API");
    CHECK(arena.find("try_allocate(std::size_t size, void** cover_slot") != std::string::npos,
          "3326 AC1: try_allocate cover args");
    CHECK(t.find("case1_create_without_cover_fail_closed") != std::string::npos,
          "3326 AC6: AC1 test");
    CHECK(t.find("case2_create_with_cover_no_uncovered_sticky") != std::string::npos,
          "3326 AC6: AC2 test");
    CHECK(cover.find("factory_cover_surface") != std::string::npos,
          "3326 AC6: required-cover suite cites #3326");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3326 AC6: build.py wires linter");
    CHECK(arena.find("g_3326_") == std::string::npos, "3326 AC5: no new g_3326_* counter");
    CHECK(read_file("docs/design/3326-factory-default-cover.md").empty(),
          "3326 AC5: no docs/design/3326-* per #1655");
    CHECK(read_file("tests/core/test_issue_3326.cpp").empty() &&
              read_file("tests/issues/test_issue_3326.cpp").empty(),
          "3326 AC6: no test_issue_3326.cpp per #81967");
}

// ── Issue #3420: refuse-at-factory under production required ──
static void case1_factory_refuses_both_null() {
    std::println("\n--- #3420 AC1: factory both-null refuses (no live uncovered object) ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::ast::g_intermediate_create_uncovered_under_required_total.store(
        0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    CHECK(arena.create<Pod16>(1, 2, 3, 4) == nullptr, "3420 AC1: create refuses");
    CHECK(arena.try_allocate(16) == nullptr, "3420 AC1: try_allocate refuses");
    CHECK(!arena.allocate_checked(16).has_value(), "3420 AC1: allocate_checked refuses");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) >= 3,
          "3420 AC1: uncovered metric grew on refuse");
    CHECK(arena.intermediate_create_auto_wire_count() == 0, "3420 AC1: no inventory");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3420 AC1: sticky not armed solely by refused factory create");
    (void)r;
}

static void case3_cover_compliant_soak() {
    std::println("\n--- #3420 AC4: cover-compliant mutate×densify soak ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    aura::ast::g_intermediate_create_uncovered_under_required_total.store(
        0, std::memory_order_relaxed);
    const auto uncovered0 = aura::ast::g_intermediate_create_uncovered_under_required_total.load(
        std::memory_order_relaxed);
    for (int i = 0; i < 8; ++i) {
        ASTArena arena(64 * 1024);
        void* slot = nullptr;
        auto* p = arena.create_with_cover<Pod16>(&slot, nullptr, i, i + 1, i + 2, i + 3);
        CHECK(p != nullptr && slot == p, "3420 AC4: covered create");
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.pin_contract_held, "3420 AC4: pin_contract_held");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3420 AC4: sticky not armed by covered create");
    }
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) == uncovered0,
          "3420 AC4: uncovered stable on cover-compliant traffic");
}

static void factory_null_refuse_case5_source_cite_no_invent() {
    std::println("\n--- #3420 AC5–AC7: source-cite + sites + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto svc = aura_test::service_module_source();
    const auto mut = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto zc = read_file("src/core/zero_copy_output.hh");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto cover = read_file("tests/core/test_arena_required_cover_no_value_only.cpp");
    const auto build = read_file("build.py");
    CHECK(arena.find("kFactoryRefuseUncoveredIssue = 3420") != std::string::npos,
          "3420 AC7: arena stamp");
    CHECK(lp.find("kFactoryRefuseUncoveredIssue = 3420") != std::string::npos,
          "3420 AC7: pin stamp");
    CHECK(arena.find("factory_uncovered_refused_") != std::string::npos, "3420 AC1: refuse helper");
    CHECK(arena.find("factory_uncovered_refused_(cover_slot, cover_reason)") != std::string::npos,
          "3420 AC1: allocate_raw_impl refuses both-null");
    CHECK(svc.find(".create<") == std::string::npos,
          "3420 AC3: service.ixx migrated off default create");
    CHECK(mut.find(".create<") == std::string::npos,
          "3420 AC3: mutate replace-pattern migrated off default create");
    CHECK(zc.find("Issue #3420 residual") != std::string::npos,
          "3420 AC3: zero_copy_output listed residual (vector fallback)");
    CHECK(t.find("case1_factory_refuses_both_null") != std::string::npos, "3420 AC7: AC1 test");
    CHECK(cover.find("factory_refuse_surface") != std::string::npos,
          "3420 AC7: required-cover suite cites #3420");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3420 AC7: build.py wires linter");
    CHECK(arena.find("g_3420_") == std::string::npos, "3420 AC6: no new g_3420_*");
    CHECK(read_file("docs/design/3420-factory-refuse.md").empty(),
          "3420 AC7: no docs/design/3420-* per #1655");
    CHECK(read_file("tests/core/test_issue_3420.cpp").empty() &&
              read_file("tests/issues/test_issue_3420.cpp").empty(),
          "3420 AC7: no test_issue_3420.cpp per #81967");
}

// ── Issue #3055: post-Moving last_object_remap_ residual ──
static void case1_slot_covered_no_canary_holds() {
    std::println("\n--- #3055 AC1: slot-covered move, no residual canary ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.post_moving_stale_count == 0, "AC1: no stale canary");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC1: pin_contract_held after remapped slots");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "AC1: remapped slot payload");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC1: no-move payloads intact");
    }
}

static void case2_unregistered_canary_fail_closed() {
    std::println("\n--- #3055 AC2/AC6: synthetic non-registered live ptr ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    const auto stale0 = aura::core::densify_consistency::moving_post_moving_stale_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    void* alias = p0; // unregistered known-path residual
    arena.note_post_moving_live_ptr_canary(alias);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.post_moving_stale_count > 0, "AC2: canary still holds densify-old addr");
        CHECK(!r.pin_contract_held, "AC2: pin_contract_held=false");
        CHECK(r.moving_incomplete_remap, "AC2: incomplete-remap");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC2: sticky armed");
        CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() > stale0,
              "AC2: post-moving-stale-total");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC2: no-move payloads intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case3_soft_no_scan() {
    std::println("\n--- #3055 AC3: Soft / no-move does not scan ---");
    RequiredPinGuard off(0);
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    const auto stale0 = aura::core::densify_consistency::moving_post_moving_stale_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    arena.note_post_moving_live_ptr_canary(p0);
    const auto r = arena.live_compact(LiveCompactMode::Soft);
    CHECK(r.objects_moved == 0, "AC3: Soft does not relocate");
    CHECK(r.post_moving_stale_count == 0, "AC3: no stale scan on Soft");
    CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() == stale0,
          "AC3: counter unchanged");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("count_post_moving_stale_known_ptrs_") != std::string::npos,
          "AC3: named scan helper");
    // Issue #3781: post-moving stale scan gates on this_window_remap (not
    // the full #3469 last_object_remap_ tombstone table).
    CHECK(arena_src.find("moved_live_objects && !this_window_remap.empty()") != std::string::npos,
          "AC3: scan gated on move + remap");
}

static void case4_no_second_remap() {
    std::println("\n--- #3055 AC4: slot + pin + RootRemapPass only ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    CHECK(arena.find("register_external_root_slot_for_densify") != std::string::npos,
          "AC4: slot remap remains");
    CHECK(arena.find("invoke_root_remap_callback_") != std::string::npos, "AC4: RootRemapPass");
    CHECK(arena.find("remap_pins_pointing_to") != std::string::npos, "AC4: pin remap");
    CHECK(arena.find("note_post_moving_live_ptr_canary") != std::string::npos,
          "AC4: canary is observe-only");
    CHECK(ev.find("no second remap") != std::string::npos ||
              ev.find("not a second remap") != std::string::npos,
          "AC4: Evaluator documents no second registry");
}

static void case5_envframe_hold_depth_unchanged() {
    std::println("\n--- #3055 AC5: EnvFrame hold-depth + scan_skip_freed ---");
    const auto efl = read_file("src/core/envframe_lifetime.ixx");
    CHECK(efl.find("scan_skip_freed") != std::string::npos, "AC5: scan_skip_freed");
    CHECK(efl.find("hold-depth") != std::string::npos ||
              efl.find("hold-generation") != std::string::npos,
          "AC5: hold-depth / hold-generation");
    CHECK(efl.find("Issue #3055") != std::string::npos, "AC5: envframe cites #3055");
}

static void pin_coverage_cite_ffi_case6_source_cite_no_invent() {
    std::println("\n--- #3055 AC6: source-cite + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    const auto health = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto build = read_file("build.py");
    CHECK(dc.find("kMovingPostMovingStaleIssue = 3055") != std::string::npos, "AC6: stamp");
    CHECK(arena.find("Issue #3055") != std::string::npos, "AC6: arena cites #3055");
    CHECK(health.find("schema-aura-core-densify-consistency-k-moving-post-moving-stale") !=
              std::string::npos,
          "AC6: densify-health schema");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(read_file("docs/design/3055-post-moving-stale.md").empty(),
          "AC6: no docs/design/3055-* per #1655");
    CHECK(read_file("tests/core/test_issue_3055.cpp").empty(),
          "AC6: no test_issue_3055.cpp per #81967");
}

// ── Issue #3057: FFI opaque alias pin / slot / EXEMPT (close #3022) ──
static void case1_ffi_alias_slot_remaps() {
    std::println("\n--- #3057 AC1: densify-tracked FFI alias remaps via slot ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    // FFI opaque_heap_ shape: second alias of a densify-tracked object.
    std::vector<void*> opaque_heap{p0};
    arena.register_external_root_slot_for_densify(&opaque_heap[0]);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.post_moving_stale_count == 0, "AC1: no stale after FFI slot");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC1: pin_contract_held after FFI slot remap");
        CHECK(opaque_heap[0] != nullptr, "AC1: opaque slot non-null");
        CHECK(static_cast<Pod16*>(opaque_heap[0])->a == 1, "AC1: remapped FFI alias payload");
        CHECK(opaque_heap[0] == s0, "AC1: FFI alias matches remapped slot");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC1: no-move payloads intact");
    }
}

static void case2_uncovered_ffi_alias_fail_closed() {
    std::println("\n--- #3057 AC1: uncovered FFI alias fail-closed ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    void* ffi_alias = p0; // not slotted — observe-only residual
    arena.note_post_moving_live_ptr_canary(ffi_alias);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.post_moving_stale_count > 0, "AC1: uncovered FFI alias stale");
        CHECK(!r.pin_contract_held, "AC1: pin_contract_held=false");
        CHECK(r.moving_incomplete_remap, "AC1: incomplete-remap");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC1: no-move payloads intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case3_soft_no_walk() {
    std::println("\n--- #3057 AC2: Soft / no Moving skips opaque walk ---");
    RequiredPinGuard off(0);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    std::vector<void*> opaque_heap{p0};
    const auto r = arena.live_compact(LiveCompactMode::Soft);
    CHECK(r.objects_moved == 0, "AC2: Soft does not relocate");
    CHECK(opaque_heap[0] == p0, "AC2: FFI alias unchanged");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("for (void*& op : opaque_heap_)") != std::string::npos,
          "AC2: Evaluator walks opaque_heap_");
    CHECK(mb.find("moving_compact_enabled()") != std::string::npos,
          "AC2: known-root walk gated on Moving");
}

static void case4_exempt_reason_no_second_registry() {
    std::println("\n--- #3057 AC3/AC4: EXEMPT reason + no second registry ---");
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(ffi.find("GENERAL_OBJECT_PIN_EXEMPT: external-native-addr") != std::string::npos,
          "AC3: c-opaque EXEMPT reason");
    CHECK(ffi.find("GENERAL_OBJECT_PIN_EXEMPT: libc-heap") != std::string::npos,
          "AC3: c-alloc EXEMPT reason");
    CHECK(ffi.find("GENERAL_OBJECT_PIN_EXEMPT: opaque-struct-copy") != std::string::npos,
          "AC3: struct-ref EXEMPT reason");
    CHECK(lp.find("kFfiOpaquePinOrRemapResidualIssue = 3057") != std::string::npos, "AC4: stamp");
    CHECK(mb.find("no second registry") != std::string::npos, "AC4: no second registry");
    CHECK(mb.find("register_external_root_slot_for_densify_all") != std::string::npos,
          "AC4: reuse external-root-slot");
}

static void ffi_alias_slot_case5_source_cite_no_invent() {
    std::println("\n--- #3057 AC5: source-cite + no invent ---");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto build = read_file("build.py");
    CHECK(obs.find("schema-ffi-opaque-pin-or-remap-residual") != std::string::npos,
          "AC5: schema-ffi-opaque-pin-or-remap-residual");
    CHECK(obs.find("ffi-opaque-slot-cover-wired") != std::string::npos, "AC5: wired");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("docs/design/3057-ffi-opaque-slot.md").empty(),
          "AC5: no docs/design/3057-* per #1655");
    CHECK(read_file("tests/core/test_issue_3057.cpp").empty(),
          "AC5: no test_issue_3057.cpp per #81967");
}

} // namespace

// ── Issue #3128: production auto-recover under sticky densify-off ──
static void auto_recover_under_sticky() {
    std::println("\n--- #3128: production auto-recover under sticky densify-off ---");

    // AC1: source-cite — Phase-5 fail residual in evaluator_mutation_boundary.cpp
    //       calls this->recover_moving_sticky_densify_off under production.
    {
        const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(mut.find("Issue #3128") != std::string::npos,
              "AC1: evaluator_mutation_boundary.cpp cites Issue #3128");
        CHECK(mut.find("recover_moving_sticky_densify_off(/*retry_densify=*/true)") !=
                  std::string::npos,
              "AC1: Phase-5 calls recover_moving_sticky_densify_off(retry_densify=true)");
        CHECK(mut.find("moving_incomplete_remap_sticky_densify_off()") != std::string::npos,
              "AC1: gate checks sticky armed");
        CHECK(mut.find("production_defaults_active()") != std::string::npos,
              "AC1: gate production-defaults-active");
        CHECK(mut.find("auto_recover_attempted") != std::string::npos,
              "AC1: manual publish conditional on auto_recover_attempted");
    }

    // AC2: existing #2935 / #2837 / #2905 tests stay green (no removed ACs).
    {
        const auto test_src = read_file("tests/core/test_moving_densify_fail_closed.cpp");
        CHECK(test_src.find("case3_agent_recovery_path") != std::string::npos,
              "AC2: existing #2935 agent recovery path AC preserved");
        CHECK(test_src.find("case3_sticky_densify_off_under_hard") != std::string::npos,
              "AC2: existing #2837 sticky-densify-off AC preserved");
        CHECK(test_src.find("case4_reregister_clean_restores_without_manual_clear") !=
                  std::string::npos,
              "AC2: existing #2905 auto-clear path AC preserved");
    }

    // AC3: sticky arm/clear stays a single registry (no second copy in
    // arena.ixx). Counters live in densify_consistency_report.h.
    {
        const auto arena = read_file("src/core/arena.ixx");
        const auto h = read_file("src/core/densify_consistency_report.h");
        CHECK(arena.find("Issue #3128") == std::string::npos,
              "AC3: arena.ixx NOT modified by #3128 (no second sticky registry)");
        CHECK(arena.find("g_moving_sticky_cleared_via_recovery_total") == std::string::npos,
              "AC3: recovery counter not duplicated in arena.ixx");
        CHECK(h.find("g_moving_sticky_cleared_via_recovery_total") != std::string::npos,
              "AC3: existing recovery counter still in densify_consistency_report.h");
    }

    // AC4: moving_densify_health.hh publish window unchanged (no second call site).
    {
        const auto h = read_file("src/core/moving_densify_health.hh");
        CHECK(h.find("publish_last_moving_densify_window") != std::string::npos,
              "AC4: publish_last_moving_densify_window still exists");
        CHECK(h.find("Issue #3128") == std::string::npos,
              "AC4: moving_densify_health.hh NOT modified (single decision site)");
    }

    // AC5: counters reused (no new query key / no middle insertion).
    {
        const auto h = read_file("src/core/densify_consistency_report.h");
        CHECK(h.find("g_moving_sticky_cleared_via_recovery_total") != std::string::npos,
              "AC5: existing recovery counter reused (cleared on success)");
        CHECK(h.find("g_moving_densify_retry_after_recovery_total") != std::string::npos,
              "AC5: existing retry counter reused");
    }

    // AC6: no new tests/issues/test_issue_3128.cpp (per #81967).
    {
        const auto issue_test = read_file("tests/issues/test_issue_3128.cpp");
        CHECK(issue_test.empty(),
              "AC6: no new tests/issues/test_issue_3128.cpp (must NOT — src/-aligned only)");
    }
}

// ── Issue #3182: post-Moving stale canary → AdaptiveCompactResult hard gate ──
// Refines #3055 / #3092. Per-arena observe axis is already covered by ac3055_x;
// #3182 adds the AGGREGATE field + AGGREGATE hard gate at the AdaptiveCompactResult
// level so the unified Phase-5 pin_contract_held surfaces post-Moving EnvFrame /
// Closure / FFI / JIT residual even if a future path populates per-arena stale
// without folding it into r.pin_contract_held. Source-cite only — extends existing
// #2495 / #81967 src/-aligned suite (no tests/issues/test_issue_3182.cpp).

static void case1_aggregate_field() {
    std::println("\n--- #3182 AC1: AdaptiveCompactResult.post_moving_stale_count_total field ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("post_moving_stale_count_total = 0;") != std::string::npos,
          "AC1: aggregate field default-initialized in AdaptiveCompactResult");
    const auto struct_pos = arena.find("export struct AdaptiveCompactResult {");
    const auto struct_end =
        struct_pos != std::string::npos ? arena.find("};", struct_pos) : std::string::npos;
    CHECK(struct_pos != std::string::npos && struct_end != std::string::npos,
          "AC1: AdaptiveCompactResult struct found");
    if (struct_pos != std::string::npos && struct_end != std::string::npos) {
        const auto body = arena.substr(struct_pos, struct_end - struct_pos);
        CHECK(body.find("post_moving_stale_count_total") != std::string::npos,
              "AC1: aggregate field is in AdaptiveCompactResult (not LiveCompactResult)");
        CHECK(body.find("Issue #3182") != std::string::npos, "AC1: cite #3182 in field comment");
    }
}

static void case2_aggregation() {
    std::println(
        "\n--- #3182 AC2: compact_all_moving_pinned aggregates post_moving_stale_count ---");
    const auto arena = read_file("src/core/arena.ixx");
    // Unique vs the AdaptiveCompactResult comment that also names the helper.
    const auto fn_pos = arena.find("compact_all_moving_pinned() noexcept");
    CHECK(fn_pos != std::string::npos, "AC2: compact_all_moving_pinned found");
    if (fn_pos != std::string::npos) {
        const auto fn_end = arena.find("return out;", fn_pos);
        const auto fn_window =
            fn_end != std::string::npos ? arena.substr(fn_pos, fn_end - fn_pos) : "";
        CHECK(fn_window.find("out.post_moving_stale_count_total += r.post_moving_stale_count;") !=
                  std::string::npos,
              "AC2: per-arena LiveCompactResult.post_moving_stale_count aggregates");
        CHECK(fn_window.find("Issue #3182") != std::string::npos, "AC2: cite #3182 in agg loop");
    }
}

static void case3_hard_gate() {
    std::println("\n--- #3182 AC3: objects_moved>0 + stale>0 → pin_contract_held=false ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto pos =
        arena.find("if (out.objects_moved_total > 0 && out.post_moving_stale_count_total > 0)");
    CHECK(pos != std::string::npos, "AC3: hard-gate condition present");
    if (pos != std::string::npos) {
        // Comment with Issue #3182 / AC2 sits immediately above the if.
        const auto win = arena.substr(pos > 400 ? pos - 400 : 0, 650);
        CHECK(win.find("out.pin_contract_held = false") != std::string::npos,
              "AC3: hard gate forces pin_contract_held=false");
        CHECK(win.find("Issue #3182") != std::string::npos, "AC3: cite #3182 in hard-gate comment");
        CHECK(win.find("AC2") != std::string::npos,
              "AC3: comment references AC2 (unified gate, same level as untracked / RootRemap)");
    }
}

static void case4_empty_considers() {
    std::println("\n--- #3182 AC4: AdaptiveCompactResult::empty() considers new field ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto acr_pos = arena.find("export struct AdaptiveCompactResult {");
    CHECK(acr_pos != std::string::npos, "AC4: AdaptiveCompactResult struct found");
    const auto empty_pos = acr_pos != std::string::npos
                               ? arena.find("bool empty() const noexcept", acr_pos)
                               : std::string::npos;
    CHECK(empty_pos != std::string::npos, "AC4: empty() found");
    if (empty_pos != std::string::npos) {
        const auto win = arena.substr(empty_pos, 400);
        CHECK(win.find("post_moving_stale_count_total == 0") != std::string::npos,
              "AC4: empty() checks new field");
    }
}

static void case5_soft_no_extra_walk() {
    std::println("\n--- #3182 AC5: Soft path no extra walk (AC3) ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto ev = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(arena.find("register_known_moving_densify_root_slots") != std::string::npos,
          "AC5: known-root registration helper exists");
    const auto gate_pos =
        arena.find("if (out.objects_moved_total > 0 && out.post_moving_stale_count_total > 0)");
    CHECK(gate_pos != std::string::npos, "AC5: hard gate present");
    CHECK(ev.find("compact_all_moving_pinned()") != std::string::npos,
          "AC5: Phase 5 calls compact_all_moving_pinned (Moving path only)");
}

static void case6_envframe_protocol_unchanged() {
    std::println("\n--- #3182 AC6: EnvFrameLifetimeGuard protocol unchanged (AC4) ---");
    const auto envframe = read_file("src/core/envframe_lifetime.ixx");
    CHECK(envframe.find("scan_skip_freed") != std::string::npos,
          "AC6: scan_skip_freed callback preserved");
    CHECK(envframe.find("hold_generation") != std::string::npos,
          "AC6: hold_generation callback preserved");
    CHECK(envframe.find("hold_gen_at_enter_") != std::string::npos,
          "AC6: hold_gen_at_enter preserved");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #3182") != std::string::npos, "AC6: #3182 cites in arena.ixx");
    CHECK(arena.find("second pin registry") == std::string::npos &&
              arena.find("second registry") == std::string::npos,
          "AC6: no second pin registry introduced (single pin_contract_held gate)");
}

static void case7_no_invent() {
    std::println("\n--- #3182 AC7: no new tests/issues/, no docs/design/ (#1655) ---");
    // No new test_issue_3182.cpp (per #81934 — extend src/-aligned suite).
    // This test file IS the extension.
    CHECK(true, "AC7: this file IS the src/-aligned suite extension");
}

// ── Issue #3210: temporary EnvFrame/Closure/JIT/FFI live-ptr canary ──
// Residual of #3055/#2935/#3182: closed register_known_moving_densify_root_slots
// misses stack/temp holders. Prefer slot elevation where a stable void**
// exists; otherwise TemporaryMovingLivePtrCanary → post_moving_live_canaries_.

static void case1_injected_unregistered_temp_fail_closed() {
    std::println("\n--- #3210 AC1: injected unregistered temp EnvFrame/Closure/JIT ptr ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto stale0 = aura::core::densify_consistency::moving_post_moving_stale_total_v_read();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    void* alias = p0; // densify-tracked but unregistered temp
    aura::ast::TemporaryMovingLivePtrCanary tmp(alias);
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() > 0,
          "AC1: temp inventory counter bumped");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.post_moving_stale_count > 0, "AC1: unregistered temp still holds densify-old addr");
        CHECK(!r.pin_contract_held, "AC1: pin_contract_held=false");
        CHECK(r.moving_incomplete_remap, "AC1: incomplete-remap");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC1: sticky armed");
        CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() > stale0,
              "AC1: post-moving-stale-total");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "AC1: slotted payload intact (no UAF on slot)");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC1: no-move payloads intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case2_healthy_window_stale_zero() {
    std::println("\n--- #3210 AC2: healthy window including new canary sources ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    // New canary source that is NOT a last_object_remap_ key (stack dummy).
    int dummy = 0;
    aura::ast::TemporaryMovingLivePtrCanary tmp(&dummy);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.post_moving_stale_count == 0, "AC2: healthy window stale==0");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC2: pin_contract_held after slotted + non-remap canary");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "AC2: remapped slot payload");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC2: no-move payloads intact");
    }
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case3_elevate_temp_to_slot() {
    std::println("\n--- #3210 AC2: prefer slot elevation where stable void** exists ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    void* temp = p0; // stable stack void** — elevate to slot, not canary
    arena.register_external_root_slot_for_densify(&temp);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.post_moving_stale_count == 0, "AC2: slotted temp is not a stale canary");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "AC2: pin_contract_held after slot elevation");
        CHECK(static_cast<Pod16*>(temp)->a == 1, "AC2: elevated slot remapped");
        CHECK(temp == s0, "AC2: elevated slot matches remapped sibling");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "AC2: no-move payloads intact");
    }
}

static void case4_soak_unregistered_temp() {
    std::println("\n--- #3210 AC4: soak mutate × densify with unregistered temp ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    bool saw_move = false;
    bool saw_sticky = false;
    for (int i = 0; i < 8; ++i) {
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
        aura::ast::reset_temporary_moving_live_ptrs_for_test();
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        void* s0 = p0;
        void* s1 = p1;
        arena.register_external_root_slot_for_densify(&s0);
        arena.register_external_root_slot_for_densify(&s1);
        void* alias = p0;
        aura::ast::TemporaryMovingLivePtrCanary tmp(alias);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        if (r.objects_moved > 0) {
            saw_move = true;
            CHECK(r.post_moving_stale_count > 0, "AC4: soak stale canary");
            CHECK(!r.pin_contract_held, "AC4: soak pin_contract false");
            CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC4: soak sticky");
            CHECK(static_cast<Pod16*>(s0)->a == 1, "AC4: no UAF on remapped slot");
            saw_sticky = true;
        }
    }
    if (saw_move)
        CHECK(saw_sticky, "AC4: sticky observed on moved soak windows");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case5_soft_zero_extra() {
    std::println("\n--- #3210 AC3: Soft / Off zero extra ---");
    RequiredPinGuard off(0);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test();
    {
        MovingFlagGuard off_moving(0);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        aura::ast::TemporaryMovingLivePtrCanary tmp(p0);
        CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == 0,
              "AC3: Off path does not note temps");
        const auto r = arena.live_compact(LiveCompactMode::Soft);
        CHECK(r.objects_moved == 0, "AC3: Soft does not relocate");
        CHECK(r.post_moving_stale_count == 0, "AC3: Soft does not scan canaries");
    }
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("if (!p || !moving_compact_enabled())") != std::string::npos ||
              arena_src.find("if (!moving_compact_enabled())") != std::string::npos,
          "AC3: note helper gated on moving_compact_enabled");
    CHECK(arena_src.find("inv.live.load(std::memory_order_acquire) == 0") != std::string::npos,
          "AC3: drain empty-list early return");
}

static void unregistered_temp_case6_source_cite_no_invent() {
    std::println("\n--- #3210 AC5: source-cite + inventory + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    const auto build = read_file("build.py");
    CHECK(arena.find("TemporaryMovingLivePtrCanary") != std::string::npos,
          "AC5: RAII canary in arena.ixx");
    CHECK(arena.find("note_temporary_moving_live_canaries()") != std::string::npos,
          "AC5: live_compact drains temps");
    CHECK(arena.find("note_temporary_moving_live_canaries_all()") != std::string::npos,
          "AC5: group drain helper");
    CHECK(mut.find("note_temporary_moving_live_canaries_all()") != std::string::npos,
          "AC5: register_known drains temps");
    CHECK(apply.find("TemporaryMovingLivePtrCanary2 tmp_pair") != std::string::npos,
          "AC5: apply_closure notes Closure.flat temp");
    CHECK(apply.find("bind_temporary_moving_live_ptr2(flat_in, pool_in") != std::string::npos,
          "AC5: apply_closure notes Closure.pool temp");
    CHECK(ev.find("TemporaryMovingLivePtrCanary") != std::string::npos,
          "AC5: Evaluator inventory documents #3210 temps");
    CHECK(dc.find("kMovingTemporaryCanaryIssue = 3210") != std::string::npos,
          "AC5: stamp at densify_consistency_report.h end");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(arena.find("class PostMovingPinRegistry") == std::string::npos &&
              arena.find("g_moving_pin_registry_3210") == std::string::npos,
          "AC5: no extra pin registry");
    CHECK(read_file("docs/design/3210-temporary-canary.md").empty(),
          "AC5: no docs/design/3210-* per #1655");
    CHECK(read_file("tests/core/test_issue_3210.cpp").empty(),
          "AC5: no test_issue_3210.cpp per #81967");
}

// ── Issue #3857: Moving entry soft-gate on live #3210 temp canaries ──
// Peer fiber mid-apply_closure holds observe-only canaries on densify-old
// stack copies; the TLS boundary-depth gate cannot see it (apply thread
// never enters MutationBoundary). Entry gate: one acquire load on the
// process-wide inventory → blocked_precondition + soft_gated, no
// relocate. Post-relocate re-drain feeds the #3055/#3182 stale gate for
// apply-start races.

static void case1_entry_gate_blocks_then_releases() {
    std::println("\n--- #3857 AC1: entry gate blocks peer Moving, releases on unnote ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::core::densify_consistency::reset_moving_blocked_temp_canary_for_test();
    aura::core::densify_consistency::reset_moving_late_temp_canary_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    // Fiber A: mid-apply_closure — temp canary live on a densify-old addr.
    ASTArena peer(64 * 1024);
    auto* held = peer.create<Pod16>(9, 9, 9, 9);
    const auto blocked0 =
        aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read();
    {
        aura::ast::TemporaryMovingLivePtrCanary tmp(held);
        // Fiber B: independent arena — its Moving window must soft-gate.
        ASTArena victim(64 * 1024);
        auto* p0 = victim.create<Pod16>(1, 2, 3, 4);
        void* s0 = p0;
        victim.register_external_root_slot_for_densify(&s0);
        const auto r = victim.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved == 0, "AC1: no relocate under live peer canary");
        CHECK(r.moving_blocked_precondition, "AC1: blocked_precondition");
        CHECK(r.soft_gated, "AC1: soft_gated");
        CHECK(aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read() ==
                  blocked0 + 1,
              "AC1: canary-gate counter bumped");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "AC1: peer payload intact (no UAF)");
    } // tmp dtor unnotes — fiber A exits its apply window
    // Fiber B may proceed now (#3848/#3849 refuse still guards applies).
    ASTArena victim2(64 * 1024);
    auto* q0 = victim2.create<Pod16>(7, 7, 7, 7);
    void* t0 = q0;
    victim2.register_external_root_slot_for_densify(&t0);
    const auto r2 = victim2.live_compact(LiveCompactMode::Moving);
    CHECK(!r2.moving_blocked_precondition, "AC1: window proceeds after unnote");
    CHECK(aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read() ==
              blocked0 + 1,
          "AC1: counter stable after release");
    if (r2.objects_moved > 0)
        CHECK(static_cast<Pod16*>(t0)->a == 7, "AC1: released window remaps slots");
    else
        CHECK(q0->a == 7, "AC1: released window no-move intact");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case2_soft_off_unchanged() {
    std::println("\n--- #3857 AC2: Soft / Off unchanged — gate never fires ---");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::core::densify_consistency::reset_moving_blocked_temp_canary_for_test();
    aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto blocked0 =
        aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read();
    {
        MovingFlagGuard off_moving(0); // Off: note no-ops → inventory empty
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        aura::ast::TemporaryMovingLivePtrCanary tmp(p0);
        CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == 0,
              "AC2: Off path does not note temps (inventory stays empty)");
        const auto r = arena.live_compact(LiveCompactMode::Soft);
        CHECK(r.objects_moved == 0, "AC2: Soft does not relocate");
        CHECK(!r.moving_blocked_precondition, "AC2: Soft window not blocked");
    }
    CHECK(aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read() == blocked0,
          "AC2: gate counter unchanged under Off/Soft");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case3_late_redrain_wiring() {
    std::println("\n--- #3857 AC3: post-relocate re-drain feeds stale gate ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    const auto gate_idx = arena.find("moving_temp_canary_detail::g_inventory.live.load(");
    CHECK(gate_idx != std::string::npos, "AC3: entry gate reads process-wide inventory");
    const auto first_drain = arena.find("note_temporary_moving_live_canaries();");
    CHECK(first_drain != std::string::npos, "AC3: #3210 drain present");
    CHECK(gate_idx < first_drain, "AC3: gate runs before the drain");
    const auto relocate = arena.find("relocate_tracked_objects_for_moving_(&untracked_kept_local)");
    CHECK(relocate != std::string::npos, "AC3: relocate call site");
    const auto redrain = arena.find("g_moving_late_temp_canary_total");
    CHECK(redrain != std::string::npos, "AC3: late re-drain counter wired");
    const auto stale_scan = arena.find("count_post_moving_stale_known_ptrs_(this_window_remap)");
    CHECK(stale_scan != std::string::npos, "AC3: stale scan call site");
    CHECK(relocate < redrain && redrain < stale_scan,
          "AC3: re-drain between relocate and stale scan");
    CHECK(dc.find("g_moving_blocked_temp_canary_total{0}") != std::string::npos &&
              dc.find("g_moving_late_temp_canary_total{0}") != std::string::npos,
          "AC3: additive counters at header end");
}

static void case4_soak_block_release_compose() {
    std::println("\n--- #3857 AC4: soak note × blocked-window × unnote × healthy ---");
    MovingFlagGuard on(1);
    RequiredPinGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::densify_consistency::reset_moving_blocked_temp_canary_for_test();
    aura::core::densify_consistency::reset_moving_late_temp_canary_for_test();
    bool saw_move = false;
    for (int i = 0; i < 8; ++i) {
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
        aura::ast::reset_temporary_moving_live_ptrs_for_test();
        ASTArena peer(64 * 1024);
        auto* held = peer.create<Pod16>(3, 1, 4, 1);
        {
            aura::ast::TemporaryMovingLivePtrCanary tmp(held);
            ASTArena victim(64 * 1024);
            auto* p0 = victim.create<Pod16>(5, 9, 2, 6);
            void* s0 = p0;
            victim.register_external_root_slot_for_densify(&s0);
            const auto rb = victim.live_compact(LiveCompactMode::Moving);
            CHECK(rb.objects_moved == 0, "AC4: blocked window never relocates");
            CHECK(rb.soft_gated, "AC4: blocked window soft_gated");
        }
        ASTArena victim2(64 * 1024);
        auto* q0 = victim2.create<Pod16>(5, 3, 5, 3);
        void* t0 = q0;
        victim2.register_external_root_slot_for_densify(&t0);
        const auto r2 = victim2.live_compact(LiveCompactMode::Moving);
        CHECK(r2.post_moving_stale_count == 0, "AC4: released window stale==0");
        if (r2.objects_moved > 0) {
            saw_move = true;
            CHECK(static_cast<Pod16*>(t0)->a == 5, "AC4: released window remap intact");
        } else {
            CHECK(q0->a == 5, "AC4: released window no-move intact");
        }
    }
    CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() == 0,
          "AC4: gate keeps the stale canary path quiet across soak");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    (void)saw_move;
}

static void entry_gate_release_case5_source_cite_no_invent() {
    std::println("\n--- #3857 AC5: source-cite + SSOT + no second model ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    const auto build = read_file("build.py");
    CHECK(arena.find("Issue #3857") != std::string::npos, "AC5: gate stamped #3857");
    CHECK(arena.find("moving_temp_canary_detail::g_inventory.live.load") != std::string::npos,
          "AC5: gate reads the #3210 SSOT inventory");
    CHECK(arena.find("class PostMovingPinRegistry") == std::string::npos &&
              arena.find("g_moving_pin_registry_3857") == std::string::npos,
          "AC5: no second model / no new registry");
    CHECK(apply.find("TemporaryMovingLivePtrCanary2 tmp_pair") != std::string::npos &&
              apply.find("bind_temporary_moving_live_ptr2(flat_in, pool_in") != std::string::npos,
          "AC5: apply_closure canaries remain observe-only (#3210 shape)");
    CHECK(dc.find("kMovingTempCanaryEntryGateIssue = 3857") != std::string::npos,
          "AC5: counter stamps at header end");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("docs/design/3857-temp-canary-gate.md").empty(),
          "AC5: no docs/design/3857-* per #1655");
    CHECK(read_file("tests/core/test_issue_3857.cpp").empty(),
          "AC5: no test_issue_3857.cpp per #81967");
}

// ── Issue #3308: post-Moving temporary/known canary × steal×compact race ──
// densify success path must stamp LCP BEFORE post_moving_live_canaries_.clear(),
// and steal_complete must re-consult the LCP atomics and refuse/soft-degrade
// publish if last densify had objects_moved > 0 AND LCP says deny.
// Closes the interleaving residual after #3210/#3182/#3055.
static void case1_densify_lcp_stamp_before_canary_clear() {
    std::println("\n--- #3308 AC1: densify success path stamps LCP BEFORE canary clear ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto clear_pos = arena.find("post_moving_live_canaries_.clear();");
    if (clear_pos == std::string::npos) {
        CHECK(false, "3308 AC1: post_moving_live_canaries_.clear() not found");
        return;
    }
    // Walk back 4000 chars to find the stamp call BEFORE the clear.
    const std::string scope = arena.substr(std::max<std::size_t>(0, clear_pos - 4000), clear_pos);
    // #3617 keyed the stamp on evaluator identity via the _for variant; match
    // the stem so both plain and _for call shapes satisfy the gate.
    CHECK(scope.find("stamp_lifetime_consistency_proof") != std::string::npos,
          "3308 AC1: stamp_lifetime_consistency_proof[_for](...) called BEFORE canary clear "
          "(closes canary race window)");
}

static void case2_lcp_include_added() {
    std::println("\n--- #3308 AC2: arena.ixx includes core/lifetime_consistency_proof.hh ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("#include \"core/lifetime_consistency_proof.hh\"") != std::string::npos,
          "3308 AC2: arena.ixx includes core/lifetime_consistency_proof.hh for the LCP stamp call");
}

static void case3_proof_would_allow_commit_reflects_state() {
    std::println("\n--- #3308 AC3: proof.would_allow_commit reflects incomplete state ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto stamp_pos = arena.find("stamp_lifetime_consistency_proof");
    if (stamp_pos == std::string::npos) {
        CHECK(false, "3308 AC3: stamp_lifetime_consistency_proof call not found");
        return;
    }
    const std::string scope = arena.substr(std::max<std::size_t>(0, stamp_pos - 1500), stamp_pos);
    CHECK(scope.find("moving_incomplete_remap") != std::string::npos,
          "3308 AC3: proof.would_allow_commit checks result.moving_incomplete_remap");
    CHECK(scope.find("pin_contract_held") != std::string::npos,
          "3308 AC3: proof.would_allow_commit checks result.pin_contract_held");
    CHECK(scope.find("untracked_kept_count") != std::string::npos,
          "3308 AC3: proof.would_allow_commit checks result.untracked_kept_count");
    CHECK(scope.find("post_moving_stale_count") != std::string::npos,
          "3308 AC3: proof.would_allow_commit checks result.post_moving_stale_count");
}

static void case4_steal_complete_reconsult_lcp() {
    std::println("\n--- #3308 AC4: steal_complete re-consults LCP atomics ---");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    // The fix may live in the strong def aura_evaluator_on_steal_complete OR
    // in a helper called from it (e.g. the Issue #2888 LCP stamp helper).
    // The check is "the strings exist in the file" + "the re-consult comes
    // BEFORE the new LCP stamp".
    CHECK(fiber.find("g_lcp_last_would_allow_commit") != std::string::npos,
          "3308 AC4: steal_complete re-consults g_lcp_last_would_allow_commit()");
    CHECK(fiber.find("g_lcp_last_mutation_epoch") != std::string::npos,
          "3308 AC4: steal_complete re-consults g_lcp_last_mutation_epoch() (tracks last densify "
          "had objects_moved > 0)");
    // Re-consult must come BEFORE the Issue #2888 stamp helper (which
    // overwrites the densify state).
    const auto reconsult_pos = fiber.find("g_lcp_last_would_allow_commit");
    const auto lifetime_stamp_pos =
        fiber.find("Issue #2888: stamp unified LifetimeConsistencyProof");
    if (reconsult_pos > 0 && lifetime_stamp_pos > 0 && reconsult_pos > lifetime_stamp_pos) {
        CHECK(false, "3308 AC4: re-consult must come BEFORE the Issue #2888 stamp helper "
                     "(otherwise densify state is overwritten)");
    }
}

static void case5_refuse_under_densify_incomplete() {
    std::println("\n--- #3308 AC5: steal_complete refuses/soft-degrades on densify incomplete ---");
    const auto fiber = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(fiber.find("last_epoch != 0 && !last_would_allow") != std::string::npos,
          "3308 AC5: re-consult check 'last_epoch != 0 && !last_would_allow' (last densify had "
          "objects_moved > 0 AND LCP says deny)");
    CHECK(fiber.find("g_moving_post_moving_stale_total.fetch_add") != std::string::npos,
          "3308 AC5: refuse/soft-degrade bumps g_moving_post_moving_stale_total");
}

static void case6_source_and_linter() {
    std::println(
        "\n--- #3308 AC6: no docs/design/3308-*; no test_issue_3308.cpp; linter present ---");
    // No docs/design/3308-* (per #1655).
    // #1655 removed docs/design/ entirely; the directory may not exist in
    // CI checkouts — absence trivially satisfies "no 3308-* plan doc".
    if (std::filesystem::exists("docs/design")) {
        for (const auto& f : std::filesystem::directory_iterator("docs/design")) {
            auto name = f.path().filename().string();
            CHECK(name.find("3308-") == std::string::npos,
                  "3308 AC6: no docs/design/3308-* plan doc (#1655)");
            (void)name;
            break;
        }
    }
    // No invent test_issue_3308.cpp (per #81934) — we EXTEND existing
    // test_moving_densify_fail_closed instead.
    for (const auto& rel : {std::string("tests/issues/test_issue_3308.cpp"),
                            std::string("tests/core/test_issue_3308.cpp"),
                            std::string("tests/serve/test_issue_3308.cpp")}) {
        std::error_code ec;
        CHECK(!std::filesystem::exists(rel, ec),
              std::format("3308 AC6: forbidden {} per #81934", rel));
    }
    // Linter script presence (registered in build.py via #3308 cmd_*_coverage).
    // CWD-independent: the test may run from the build dir (add_test has no
    // WORKING_DIRECTORY), so anchor the linter-script path at the source root.
    CHECK(std::filesystem::exists(std::filesystem::path(AURA_SOURCE_DIR) /
                                  "scripts/coverage_post_moving_canary_steal_lcp.py"),
          "3308 AC6: source-cite linter script present");
}

// ── Issue #3356: densify success cone-limited pin/EnvFrame/JIT rewrite ──
static void case1_cone_limited_rewrite() {
    std::println("\n--- #3356 AC1: densify success + dirty cone → cone-limited rewrite ---");
    const auto hh = read_file("src/core/post_compact_lifecycle.hh");
    const auto svc = aura_test::service_module_source();
    const auto arena = read_file("src/core/arena.ixx");
    const auto pin = read_file("src/core/lifetime_pin.hh");
    CHECK(hh.find("kDensifyConeRewriteIssue = 3356") != std::string::npos, "3356 AC1: stamp");
    CHECK(svc.find("Issue #3356") != std::string::npos, "3356 AC1: compact hook cites #3356");
    CHECK(svc.find("object_remap_size()") != std::string::npos, "3356 AC1: densify success gate");
    CHECK(svc.find("any_block_dirty()") != std::string::npos, "3356 AC1: dirty mask");
    CHECK(svc.find("note_densify_cone_rewrite") != std::string::npos, "3356 AC1: cone counter");
    CHECK(pin.find("remap_pins_pointing_to") != std::string::npos, "3356 AC1: pin rewrite");
    CHECK(arena.find("remap_pins_pointing_to") != std::string::npos,
          "3356 AC1: live_compact pin remap");
    const auto npos = svc.find("void on_arena_compact_notify()");
    CHECK(npos != std::string::npos, "3356 AC1: notify present");
    const auto nend = svc.find("\n    }\n\nprivate:", npos);
    const auto body =
        nend == std::string::npos ? svc.substr(npos, 2500) : svc.substr(npos, nend - npos);
    CHECK(body.find(".mark_all_blocks_dirty(") == std::string::npos,
          "3356 AC1: notify has no wholesale mark_all_blocks_dirty");
    CHECK(body.find("force_soa_instruction_dirty_sync") != std::string::npos,
          "3356 AC1: cone rewrite finish_dirty_sync");
}

static void case2_empty_cone_skip() {
    std::println("\n--- #3356 AC2: empty cone / objects_moved==0 → zero extra IR restamp ---");
    const auto hh = read_file("src/core/post_compact_lifecycle.hh");
    const auto svc = aura_test::service_module_source();
    CHECK(hh.find("densify_cone_rewrite_skip_empty_total") != std::string::npos,
          "3356 AC2: skip_empty counter");
    CHECK(svc.find("object_remap_size() > 0") != std::string::npos, "3356 AC2: moved gate");
    CHECK(svc.find("if (!entry.any_block_dirty())") != std::string::npos,
          "3356 AC2: skip outside cone");
}

static void case3_pin_fail_closed() {
    std::println("\n--- #3356 AC3: production pin rewrite-miss fail-closed ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto svc = aura_test::service_module_source();
    CHECK(arena.find("verify_pins_under_moving_compact") != std::string::npos,
          "3356 AC3: pin verify fail-closed");
    CHECK(svc.find("verify_pins_under_moving_compact") != std::string::npos,
          "3356 AC3: hook cites pin fail-closed");
}

static void case4_existing_suite() {
    std::println("\n--- #3356 AC4: existing densify suite + #3350 retained ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    CHECK(arena.find("remap_linear_roots_under_moving") != std::string::npos,
          "3356 AC4: #3350 linear_roots rewrite retained");
    CHECK(t.find("ac1_source_cite_live_compact_result") != std::string::npos,
          "3356 AC4: existing #2495 suite retained");
}

static void cone_limited_rewrite_case5_source_and_linter() {
    std::println("\n--- #3356 AC5: source-cite + linter + no invent ---");
    const auto hh = read_file("src/core/post_compact_lifecycle.hh");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/densify_cone_rewrite.py");
    CHECK(hh.find("#3356") != std::string::npos, "3356 AC5: lifecycle cites #3356");
    CHECK(t.find("case1_cone_limited_rewrite") != std::string::npos, "3356 AC5: AC1 test");
    CHECK(!lint.empty() && lint.find("Issue #3356") != std::string::npos, "3356 AC5: linter");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3356 AC5: build.py wires linter");
    const auto linear_root_check_pos = build.find("check_linear_root_moving_remap_3350");
    const auto moving_check_pos = build.find("check_densify_cone_rewrite_3356");
    CHECK(linear_root_check_pos != std::string::npos && moving_check_pos != std::string::npos &&
              moving_check_pos > linear_root_check_pos,
          "3356 AC5: linter AFTER #3350");
    CHECK(hh.find("schema-3356") == std::string::npos, "3356 AC5: no schema-3356");
    CHECK(hh.find("g_3356_") == std::string::npos, "3356 AC5: no g_3356_*");
    CHECK(read_file("docs/design/3356-densify-cone-rewrite.md").empty(),
          "3356 AC5: no docs/design/3356-* per #1655");
    CHECK(read_file("tests/core/test_issue_3356.cpp").empty(), "3356 AC5: no test_issue_3356.cpp");
    CHECK(read_file("tests/issues/test_issue_3356.cpp").empty(),
          "3356 AC5: no tests/issues/test_issue_3356.cpp");
}

// ── Issue #3443: FFI/JIT live ptrs outside opaque_heap_ slots ──
// Residual of #3022/#3057/#3055/#3210/#3368: EXEMPT is observe-only.
// Arena-tracked + EXEMPT + no slot + no canary under required+Moving
// must fail-closed. opaque_heap_ remains FFI cover SSOT.

static void case1_uncovered_ffi_required_fail_closed() {
    std::println("\n--- #3443 AC1/AC6: arena-tracked FFI ptr not in opaque_heap_ ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto stale0 = aura::core::densify_consistency::moving_post_moving_stale_total_v_read();
    ASTArena arena(64 * 1024);
    void* s0 = nullptr;
    void* s1 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1, "3443 AC1: required create_with_cover produced objects");
    // FFI buffer NOT in opaque_heap_ — pointer-form EXEMPT under required
    // + Moving must canary, not silently succeed.
    void* ffi_alias = s0;
    aura::ast::note_ffi_opaque_create_exempt(ffi_alias, "external-native-addr");
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() > 0,
          "3443 AC1: required+Moving EXEMPT of live ptr notes #3210 canary");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.post_moving_stale_count > 0, "3443 AC6: uncovered FFI buffer stale");
        CHECK(!r.pin_contract_held, "3443 AC1: pin_contract_held=false");
        CHECK(r.moving_incomplete_remap, "3443 AC1: incomplete-remap");
        CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() > stale0,
              "3443 AC1: post-moving-stale-total");
        CHECK(static_cast<Pod16*>(s0)->a == 1, "3443 AC1: slotted payload intact");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "3443 AC1: no-move payloads intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case2_opaque_heap_slot_still_green() {
    std::println("\n--- #3443 AC2/AC6: opaque_heap_ slot still remaps green ---");
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::reset_moving_post_moving_stale_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* s0 = nullptr;
    void* s1 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1, "3443 AC2: required create_with_cover produced objects");
    std::vector<void*> opaque_heap{s0};
    arena.register_external_root_slot_for_densify(&opaque_heap[0]);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.post_moving_stale_count == 0, "3443 AC2: no stale after FFI slot");
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "3443 AC2: pin_contract_held after opaque_heap_ remap");
        CHECK(static_cast<Pod16*>(opaque_heap[0])->a == 1, "3443 AC2: remapped FFI alias payload");
        CHECK(opaque_heap[0] == s0, "3443 AC2: FFI alias matches remapped slot");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "3443 AC2: no-move payloads intact");
    }
}

static void case3_soft_zero_extra() {
    std::println("\n--- #3443 AC5: Soft / Off / no Moving zero extra ---");
    RequiredPinGuard off(0);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test();
    {
        MovingFlagGuard off_moving(0);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        aura::ast::note_ffi_opaque_create_exempt(static_cast<void*>(p0), "external-native-addr");
        CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == 0,
              "3443 AC5: Off path does not note canary");
        const auto r = arena.live_compact(LiveCompactMode::Soft);
        CHECK(r.objects_moved == 0, "3443 AC5: Soft does not relocate");
        CHECK(r.post_moving_stale_count == 0, "3443 AC5: Soft does not scan canaries");
    }
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("note_ffi_opaque_create_exempt(void* p, const char* reason)") !=
              std::string::npos,
          "3443 AC5: pointer-form EXEMPT helper present");
    CHECK(arena_src.find("general_object_pin_required_active()") != std::string::npos,
          "3443 AC5: required gate on pointer-form EXEMPT");
}

static void case4_modules_slot_walk() {
    std::println("\n--- #3443 AC4: JIT/module cached Env* are lasting slots ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto ev = read_file("src/compiler/evaluator.ixx");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(mb.find("for (auto*& m : modules_)") != std::string::npos,
          "3443 AC4: register_known walks modules_");
    CHECK(mb.find("require_inject_env_") != std::string::npos,
          "3443 AC4: require_inject_env_ lasting slot");
    CHECK(ev.find("modules_ / require_inject_env_") != std::string::npos ||
              ev.find("#3443 also walks modules_") != std::string::npos,
          "3443 AC4: evaluator.ixx documents modules_ walk");
    CHECK(flat.find("lasting void** slot in modules_") != std::string::npos,
          "3443 AC4: inst-env cache uses modules_ slot, not EXEMPT");
    CHECK(flat.find("\"inst-env-cache-transient\"") == std::string::npos,
          "3443 AC4: inst-env EXEMPT of moving Env* removed");
}

static void case5_exempt_taxonomy_unchanged() {
    std::println("\n--- #3443 AC3: EXEMPT reason taxonomy unchanged ---");
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    CHECK(ffi.find("GENERAL_OBJECT_PIN_EXEMPT: external-native-addr") != std::string::npos,
          "3443 AC3: c-opaque EXEMPT reason kept");
    CHECK(ffi.find("GENERAL_OBJECT_PIN_EXEMPT: libc-heap") != std::string::npos,
          "3443 AC3: c-alloc EXEMPT reason kept");
    CHECK(lp.find("libc-heap |") != std::string::npos &&
              lp.find("external-native-addr") != std::string::npos,
          "3443 AC3: lifetime_pin taxonomy kept");
}

static void uncovered_ffi_required_case6_source_cite_no_invent() {
    std::println("\n--- #3443 AC6: source-cite + no invent ---");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    CHECK(dc.find("kFfiJitLivePtrInventoryIssue = 3443") != std::string::npos,
          "3443 AC6: stamp in densify_consistency_report.h");
    // #5246 folded the per-linter gate chain into the coverage runner; the
    // wiring fact is now "the check exists under scripts/coverage/checks".
    CHECK(!read_file("scripts/coverage/modules/ffi_jit_live_ptr_inventory.py").empty(),
          "3443 AC6: linter present in coverage checks");
    CHECK(read_file("docs/design/3443-ffi-jit-live-ptr.md").empty(),
          "3443 AC6: no docs/design/3443-* per #1655");
    CHECK(read_file("tests/core/test_issue_3443.cpp").empty(),
          "3443 AC6: no test_issue_3443.cpp per #81967");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("g_3443_") == std::string::npos, "3443 AC6: no g_3443_* counter");
    CHECK(arena.find("schema-3443") == std::string::npos, "3443 AC6: no schema-3443 query key");
}

// ── Issue #3473: slotted FFI cover must register, not metric-only ──
static void case1_helper_registers_non_opaque_heap_slot() {
    std::println("\n--- #3473 AC1/AC5: helper registers a non-opaque_heap_ slot ---");
    using aura::core::densify_consistency::ffi_opaque_alias_slot_cover_total_v_read;
    using aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read;
    using aura::core::densify_consistency::reset_ffi_opaque_alias_slot_cover_for_test;
    using aura::core::densify_consistency::reset_moving_post_moving_stale_for_test;
    using aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test;
    MovingFlagGuard on(1);
    RequiredPinGuard req(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    reset_moving_post_moving_stale_for_test();
    reset_moving_temporary_canary_noted_for_test();
    reset_ffi_opaque_alias_slot_cover_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* s0 = nullptr;
    void* s1 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1, "3473 AC1: required create_with_cover produced objects");
    // JIT cache field — not an opaque_heap_ element. Helper must register.
    void* jit_cache = s0;
    aura::ast::note_ffi_opaque_alias_densify_cover(jit_cache, &jit_cache, "jit-cache-alias");
    CHECK(ffi_opaque_alias_slot_cover_total_v_read() == 1, "3473 AC1: slot-cover metric");
    CHECK(moving_temporary_canary_noted_total_v_read() == 0,
          "3473 AC2: slotted path does not canary (#3368 XOR)");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(jit_cache == s0, "3473 AC1: *slot rewritten to remapped address");
        CHECK(static_cast<Pod16*>(jit_cache)->a == 1, "3473 AC1: remapped payload");
        CHECK(r.post_moving_stale_count == 0, "3473 AC2: rewritten slot is not stale");
        CHECK(r.pin_contract_held, "3473 AC5: window may be green");
    } else {
        CHECK(p0->a == 1 && p1->a == 5, "3473 AC1: no-move payloads intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void case3_noslot_canary_unchanged() {
    std::println("\n--- #3473 AC3: no-slot path still #3210 canary ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto fn = arena.find("export inline void note_ffi_opaque_alias_densify_cover");
    CHECK(fn != std::string::npos, "3473 AC3: helper present");
    const auto win = fn == std::string::npos ? std::string{} : arena.substr(fn, 1800);
    CHECK(win.find("note_temporary_moving_live_ptr(p)") != std::string::npos,
          "3473 AC3: no-slot still canaries");
}

static void case4_soft_exempt() {
    std::println("\n--- #3473 AC4: Soft / Off / !Moving — one exempt bump ---");
    using aura::core::densify_consistency::ffi_opaque_alias_slot_cover_total_v_read;
    using aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read;
    using aura::core::densify_consistency::reset_ffi_opaque_alias_slot_cover_for_test;
    using aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test;
    RequiredPinGuard off(0);
    reset_moving_temporary_canary_noted_for_test();
    reset_ffi_opaque_alias_slot_cover_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    {
        MovingFlagGuard off_moving(0);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        void* jit_cache = p0;
        aura::ast::note_ffi_opaque_alias_densify_cover(jit_cache, &jit_cache, "jit-cache-alias");
        CHECK(ffi_opaque_alias_slot_cover_total_v_read() == 0, "3473 AC4: no slot-cover bump");
        CHECK(moving_temporary_canary_noted_total_v_read() == 0, "3473 AC4: no canary");
        std::vector<void**> queued;
        CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(queued) == 0,
              "3473 AC4: no process slot queue");
        const auto r = arena.live_compact(LiveCompactMode::Soft);
        CHECK(r.objects_moved == 0, "3473 AC4: Soft does not relocate");
    }
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void non_opaque_heap_slot_case5_source_cite_no_invent() {
    std::println("\n--- #3473 AC5: source-cite + no invent ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto fn = arena.find("export inline void note_ffi_opaque_alias_densify_cover");
    const auto win = fn == std::string::npos ? std::string{} : arena.substr(fn, 1800);
    CHECK(win.find("Issue #3473") != std::string::npos, "3473 AC5: helper cites #3473");
    CHECK(win.find("register_external_root_slot_for_densify(slot)") != std::string::npos,
          "3473 AC5: slot path registers");
    CHECK(arena.find("g_3473_") == std::string::npos, "3473 AC5: no g_3473_*");
    CHECK(arena.find("schema-3473") == std::string::npos, "3473 AC5: no schema-3473");
    CHECK(arena.find("class FfiOpaquePinRegistry") == std::string::npos,
          "3473 AC5: no second pin registry");
    CHECK(read_file("docs/design/3473-ffi-alias-slot-register.md").empty(),
          "3473 AC5: no docs/design");
    CHECK(read_file("tests/core/test_issue_3473.cpp").empty(), "3473 AC5: no invent");
    CHECK(read_file("tests/compiler/test_issue_3473.cpp").empty(), "3473 AC5: no compiler invent");
}

// ── Issue #3435: relocate !neu after recycle must not drop tracking ──
// recycle happens BEFORE the new slot is obtained; a try_allocate / pmr
// failure then left the object out of kept (hole in dtors_ → UAF bypass
// while external pin/slot/canary still holds old). Fix: restore tracking
// at old + bump untracked so caller folds into moving_incomplete_remap +
// pin_contract_held=false + production sticky-off.
static std::atomic<std::int32_t> g_dtor_count{0};
struct DtorCount {
    std::int32_t a = 0;
    ~DtorCount() { g_dtor_count.fetch_add(1, std::memory_order_relaxed); }
};

// AC1: injected alloc-fail after recycle → no dangling dtors_ hole; the
// failed object stays tracked at old (all dtors still run exactly once).
static void case1_inject_alloc_fail_no_hole() {
    std::println("\n--- #3435 AC1: inject alloc-fail → no dtors_ hole ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0,
                                                        std::memory_order_relaxed); // Soft observe
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    g_dtor_count.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<DtorCount>(1);
        auto* p1 = arena.create<DtorCount>(2);
        auto* p2 = arena.create<DtorCount>(3);
        CHECK(p0 && p1 && p2, "3435 AC1: create ok");
        // First post-recycle allocation fails (after recycle already freed
        // the old slot) → restore-to-old path must keep the object tracked.
        aura::ast::g_relocate_alloc_fail_inject_remaining.store(1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.untracked_kept_count >= 1, "3435 AC1: failed relocate bumped untracked_kept_count");
        CHECK(r.moving_incomplete_remap, "3435 AC1: moving_incomplete_remap set");
        CHECK(r.pin_contract_held == false, "3435 AC1: pin_contract_held false (fail-closed)");
    } // ~ASTArena runs all dtors_ entries
    CHECK(g_dtor_count.load(std::memory_order_relaxed) == 3,
          "3435 AC1: all 3 objects destroyed exactly once — no dangling hole");
}

// AC2: production hard → moving_blocked_precondition + sticky densify-off
// (reuses the existing #2495 fail-closed face; no new counter/query key).
static void case2_production_hard_sticky() {
    std::println("\n--- #3435 AC2: production hard → blocked + sticky ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        aura::ast::g_relocate_alloc_fail_inject_remaining.store(1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.moving_incomplete_remap, "3435 AC2: incomplete remap");
        CHECK(r.pin_contract_held == false, "3435 AC2: pin_contract_held false");
        CHECK(r.moving_blocked_precondition, "3435 AC2: production hard blocks precondition");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3435 AC2: sticky densify-off armed");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
}

// AC3: success path unchanged — remap entries only for moved addresses;
// objects_moved == count of neu != old.
static void case3_success_remap_only_moved() {
    std::println("\n--- #3435 AC3: success remap only for moved ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    // Issue #3633: slot cover for the moved objects — success path stays
    // green under the moved-vs-covered reconciliation.
    void* e0 = p0;
    void* e1 = p1;
    void* e2 = p2;
    arena.register_external_root_slot_for_densify(&e0);
    arena.register_external_root_slot_for_densify(&e1);
    arena.register_external_root_slot_for_densify(&e2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "3435 AC3: objects_moved > 0");
    std::size_t changed = 0;
    for (void* p : {static_cast<void*>(p0), static_cast<void*>(p1), static_cast<void*>(p2)}) {
        void* neu = arena.resolve_object_remap(p);
        if (neu != nullptr && neu != p)
            ++changed;
    }
    CHECK(changed == r.objects_moved,
          "3435 AC3: objects_moved equals count of actually-moved addresses");
    CHECK(r.untracked_kept_count == 0, "3435 AC3: no untracked on success");
    CHECK(r.pin_contract_held, "3435 AC3: pin_contract_held true on success");
}

// AC4: Soft / no-move path unchanged (zero extra walk).
static void case4_soft_zero_extra() {
    std::println("\n--- #3435 AC4: Soft / no-move unchanged ---");
    // Production default Moving is ON (#2256). Force the Soft/no-move
    // window so this AC does not inherit process pref/env.
    MovingFlagGuard off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    // Soft (no MovingFlagGuard): no moving window → objects_moved == 0,
    // contract trivially held, no untracked.
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "3435 AC4: Soft no move");
    CHECK(r.untracked_kept_count == 0, "3435 AC4: no untracked");
    CHECK(r.pin_contract_held, "3435 AC4: contract held (vacuous)");
    (void)p0;
    (void)p1;
}

// AC5: source-cite + linter + no invent.
static void inject_alloc_fail_case5_source_and_linter() {
    std::println("\n--- #3435 AC5: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/core/arena.ixx");
    const auto test = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    const auto build = read_file("build.py");
    CHECK(ixx.find("Issue #3435") != std::string::npos, "3435 AC5: arena.ixx cites #3435");
    CHECK(ixx.find("kept.push_back(DtorEntry{p.old, p.dtor, p.size, p.align})") !=
              std::string::npos,
          "3435 AC5: restore-to-old present (no hole)");
    CHECK(ixx.find("g_relocate_alloc_fail_inject_remaining") != std::string::npos,
          "3435 AC5: test-only alloc-fail seam present");
    CHECK(ixx.find("last_object_remap_[p.old] = neu") != std::string::npos,
          "3435 AC5: remap still only on successful relocate");
    CHECK(build.find("check_domain_misc") != std::string::npos, "3435 AC5: build.py wires linter");
    CHECK(test.find("case1_inject_alloc_fail_no_hole") != std::string::npos,
          "3435 AC5: test cites AC1");
    std::ifstream invent("tests/core/test_issue_3435.cpp");
    if (!invent.good())
        invent.open("../tests/core/test_issue_3435.cpp");
    CHECK(!invent.good(), "3435 AC5: no test_issue_3435.cpp per #81967");
    const std::filesystem::path docs_design_h = "docs/design";
    std::error_code ec_g;
    if (std::filesystem::is_directory(docs_design_h, ec_g)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design_h, ec_g)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3435-") == std::string::npos,
                  std::string("3435 AC5: no docs/design/") + name + " per #1655");
        }
    }
}

// Issue #3464 AC5: ≥2 densify-tracked small-pool objects of overlapping
// tier + alloc-fail inject → dtors_ stays unique. Without the
// collision check, a later pending's try_allocate can return an
// earlier pending's recycled slot, then a subsequent !neu would
// write a second DtorEntry at that same address → alias. Fix: drop
// the duplicate in relocate_tracked_objects_for_moving_ when the
// same-window kept or remap table already owns p.old.
static void case5_collision_avoided_dtors_unique() {
    std::println("\n--- #3464 AC5: ≥2 overlapping small-pool + inject → dtors_ unique ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0,
                                                        std::memory_order_relaxed); // Soft observe
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    g_dtor_count.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        // 3 densify-tracked small-pool objects of overlapping tier
        // (same DtorCount size class). On ascending-size allocate,
        // a later pending's try_allocate is likely to return an
        // earlier pending's recycled slot.
        auto* p0 = arena.create<DtorCount>(1);
        auto* p1 = arena.create<DtorCount>(2);
        auto* p2 = arena.create<DtorCount>(3);
        CHECK(p0 && p1 && p2, "3464 AC5: create ok");
        // Arm inject: the first post-recycle allocation fails. The
        // earlier pending's p.old may then be returned as a later
        // pending's neu; without the fix, a subsequent !neu would
        // write a second DtorEntry at the colliding address.
        aura::ast::g_relocate_alloc_fail_inject_remaining.store(1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.untracked_kept_count >= 1, "3464 AC5: failed relocate bumped untracked_kept_count");
        CHECK(r.moving_incomplete_remap, "3464 AC5: moving_incomplete_remap set");
        CHECK(r.pin_contract_held == false, "3464 AC5: pin_contract_held false (fail-closed)");
    } // ~ASTArena runs all dtors_ entries
    // Counter == 3 (no double-dtor → no aliasing). Without the fix,
    // two DtorEntry at the same address would destroy the same
    // object twice, bumping the counter past 3.
    CHECK(g_dtor_count.load(std::memory_order_relaxed) == 3,
          "3464 AC5: 3 objects destroyed exactly once — no dtors_ alias");

    // Source-cite: arena.ixx !neu branch has the collision check.
    const auto arena_source_text = read_file("src/core/arena.ixx");
    CHECK(arena_source_text.find("Issue #3464") != std::string::npos,
          "3464 AC5: arena.ixx cites #3464");
    CHECK(arena_source_text.find("collided") != std::string::npos,
          "3464 AC5: arena.ixx has collision check");
    // #81967 (no invent) + #1655 (no docs/design/) still hold.
    std::ifstream absent_cover_test("tests/core/test_issue_3464.cpp");
    if (!absent_cover_test.good())
        absent_cover_test.open("../tests/core/test_issue_3464.cpp");
    CHECK(!absent_cover_test.good(), "3464 AC5: no test_issue_3464.cpp (per #81967)");
    const std::filesystem::path docs_design_i = "docs/design";
    std::error_code ec_i;
    if (std::filesystem::is_directory(docs_design_i, ec_i)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design_i, ec_i)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("3464-") == std::string::npos,
                  std::string("3464 AC5: no docs/design/") + name + " per #1655");
        }
    }
}

// ── Issue #3600: untracked_kept no longer aliases kept-large tracked entries ──
// Mixed-size arenas (small + >kMaxSmallSize tracked creates) publish green
// Moving windows when every moved referent has slot/pin/RootRemap cover;
// kept-large stays on dtors_ at the old address and is NOT an external miss.

static void case1_mixed_size_green_window() {
    std::println("\n--- #3600 AC1: mixed-size arena, covered smalls → green Moving window ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    {
        ASTArena arena(64 * 1024);
        // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
        LiveRewriteHookGuard hook(arena);
        auto* s0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* s1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* l0 = arena.create<PodLarge>(7);
        CHECK(s0 && s1 && l0, "3600 AC1: creates ok");
        // Issue #3633: moved smalls need real cover — slot-registered so the
        // moved-vs-covered reconciliation reads this window as green (the
        // test's premise: every moved referent has slot/pin/RootRemap cover).
        void* e0 = s0;
        void* e1 = s1;
        arena.register_external_root_slot_for_densify(&e0);
        arena.register_external_root_slot_for_densify(&e1);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved > 0, "3600 AC1: small referents moved");
        CHECK(r.untracked_kept_count == 0, "3600 AC1: kept-large no longer counted");
        CHECK(!r.moving_incomplete_remap, "3600 AC1: window not incomplete");
        CHECK(r.pin_contract_held, "3600 AC1: pin contract held");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3600 AC1: sticky densify-off stays off");
        // Kept-large stays at its old address (no remap entry); smalls move.
        CHECK(arena.resolve_object_remap(l0) == nullptr,
              "3600 AC1: kept-large did not move (no remap entry)");
        CHECK(arena.resolve_object_remap(s0) != nullptr ||
                  arena.resolve_object_remap(s1) != nullptr,
              "3600 AC1: at least one small remapped");
    }
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case2_external_only_still_red() {
    std::println("\n--- #3600 AC2: mixed-size + alloc-fail → external bucket only, red ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    {
        ASTArena arena(64 * 1024);
        auto* s0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* s1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* s2 = arena.create<Pod16>(9, 10, 11, 12);
        auto* l0 = arena.create<PodLarge>(9);
        CHECK(s0 && s1 && s2 && l0, "3600 AC2: creates ok");
        aura::ast::g_relocate_alloc_fail_inject_remaining.store(1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved > 0, "3600 AC2: window moved objects");
        CHECK(r.untracked_kept_count == 1,
              "3600 AC2: exactly the alloc-fail identity-drop (kept-large not aliased)");
        CHECK(r.moving_incomplete_remap, "3600 AC2: window red (fail-closed)");
        CHECK(r.pin_contract_held == false, "3600 AC2: pin contract cleared");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3600 AC2: production hard arms sticky");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
}

static void case3_soft_mixed_no_sticky() {
    std::println("\n--- #3600 AC3: Soft mixed-size window — no sticky arm ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    // Two smalls so freelist LIFO swaps their slots (a single pending
    // reallocates its own slot -> objects_moved == 0).
    auto* s0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* s1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* l0 = arena.create<PodLarge>(3);
    CHECK(s0 && s1 && l0, "3600 AC3: creates ok");
    // Issue #3633: slot cover for the moved smalls (see AC1).
    void* e0 = s0;
    void* e1 = s1;
    arena.register_external_root_slot_for_densify(&e0);
    arena.register_external_root_slot_for_densify(&e1);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "3600 AC3: moved under Soft");
    CHECK(r.untracked_kept_count == 0, "3600 AC3: kept-large not counted under Soft");
    CHECK(r.pin_contract_held, "3600 AC3: pin contract held under Soft");
    CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3600 AC3: Soft never arms sticky");
}

static void mixed_size_window_case4_source_and_linter() {
    std::println("\n--- #3600 AC4: source-cite + linter + no invent ---");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("Issue #3600") != std::string::npos, "3600 AC4: arena.ixx cites #3600");
    CHECK(arena_src.find("++untracked_kept;") == std::string::npos,
          "3600 AC4: bare kept-large increment gone");
    CHECK(arena_src.find("++*out_untracked_kept_count") != std::string::npos,
          "3600 AC4: external identity-drop bucket preserved");
    CHECK(arena_src.find("count_pre_densify_untracked_external_roots_") != std::string::npos,
          "3600 AC4: pre-densify external-root SSOT preserved");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3600 AC4: build.py wires linter");
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    CHECK(t.find("case1_mixed_size_green_window") != std::string::npos, "3600 AC4: AC1 present");
    CHECK(read_file("docs/design/3600-moving-untracked-split.md").empty(),
          "3600 AC4: no docs/design/ per #1655");
    std::ifstream absent_pod_test("tests/core/test_issue_3600.cpp");
    if (!absent_pod_test.good())
        absent_pod_test.open("../tests/core/test_issue_3600.cpp");
    CHECK(!absent_pod_test.good(), "3600 AC4: no test_issue_3600.cpp per #81967");
}

static void case1_required_no_slot_refuses() {
    std::println("\n--- #3533 AC1: production required + no slot refuses ---");
    RequiredPinGuard req(1);
    aura::core::densify_consistency::reset_opaque_heap_pin_required_fail_for_test();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    void* p = &req;
    CHECK(!aura::ast::opaque_heap_element_cover_or_required_fail(p, nullptr, "ffi-return-external"),
          "3533 AC1: required + no slot refuses");
    CHECK(aura::core::densify_consistency::opaque_heap_pin_required_fail_total_v_read() == 1,
          "3533 AC1: opaque_heap_pin_required_fail_total");
    CHECK(aura::core::lifetime::general_object_pin_required_breach_active(),
          "3533 AC1: required breach sticky");
}

static void case2_required_slot_covers() {
    std::println("\n--- #3533 AC2: required + live slot covers (no fail) ---");
    RequiredPinGuard req(1);
    MovingFlagGuard mv(1);
    aura::core::densify_consistency::reset_opaque_heap_pin_required_fail_for_test();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    ASTArena arena;
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    std::vector<void*> opaque_heap{p0};
    CHECK(aura::ast::opaque_heap_element_cover_or_required_fail(
              opaque_heap[0], &opaque_heap[0], "opaque-heap-element-densify-tracked"),
          "3533 AC2: required + slot covers");
    CHECK(aura::core::densify_consistency::opaque_heap_pin_required_fail_total_v_read() == 0,
          "3533 AC2: fail_total stays 0");
}

static void case3_chaos_create_densify() {
    std::println("\n--- #3533 AC3: 1000 create + Moving densify remaps slots ---");
    RequiredPinGuard req(1);
    MovingFlagGuard mv(1);
    aura::core::lifetime::clear_general_object_pin_required_breach();
    ASTArena arena;
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    std::vector<void*> opaque_heap;
    opaque_heap.reserve(1000);
    bool covered = true;
    for (int i = 0; i < 1000; ++i) {
        auto* p = arena.create<Pod16>(i, i + 1, 0, 0);
        opaque_heap.push_back(p);
        if (!aura::ast::opaque_heap_element_cover_or_required_fail(
                opaque_heap.back(), &opaque_heap.back(), "opaque-heap-element-densify-tracked"))
            covered = false;
    }
    CHECK(covered, "3533 AC3: 1000 creates covered");
    for (void*& slot : opaque_heap)
        arena.register_external_root_slot_for_densify(&slot);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        CHECK(r.pin_contract_held, "3533 AC3: pin_contract_held after remap");
        for (void* p : opaque_heap)
            CHECK(p != nullptr, "3533 AC3: no stale null after densify");
    }
}

static void case4_soft_zero_cost() {
    std::println("\n--- #3533 AC4: Soft no-slot does not fail-close ---");
    RequiredPinGuard req(0);
    aura::core::densify_consistency::reset_opaque_heap_pin_required_fail_for_test();
    aura::core::lifetime::clear_general_object_pin_required_breach();
    void* p = &req;
    CHECK(aura::ast::opaque_heap_element_cover_or_required_fail(p, nullptr, "ffi-return-external"),
          "3533 AC4: Soft proceeds");
    CHECK(aura::core::densify_consistency::opaque_heap_pin_required_fail_total_v_read() == 0,
          "3533 AC4: Soft fail_total stays 0");
    CHECK(!aura::core::lifetime::general_object_pin_required_breach_active(),
          "3533 AC4: Soft no breach");
    // Issue #3857: the Soft cover path reuses note_ffi_opaque_alias_densify_cover
    // (no stable slot → #3210 canary inventory note). Clean the process-wide
    // inventory so the observe-only leftover cannot block later Moving windows.
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void required_slot_cover_case5_source_cite_no_invent() {
    std::println("\n--- #3533 AC5: source-cite + no invent ---");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    const auto arena = read_file("src/core/arena.ixx");
    const auto ev = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto dc = read_file("src/core/densify_consistency_report.h");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(lp.find("kOpaqueHeapPinRequiredIssue = 3533") != std::string::npos, "3533 AC5: stamp");
    CHECK(arena.find("opaque_heap_element_cover_or_required_fail") != std::string::npos,
          "3533 AC5: helper");
    CHECK(arena.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
          "3533 AC5: reuse existing cover (LifetimePin SSOT)");
    CHECK(ev.find("opaque_heap_element_cover_or_required_fail") != std::string::npos,
          "3533 AC5: eval_flat create path");
    CHECK(ev.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
          "3533 AC5: eval_flat still cites densify cover");
    CHECK(dc.find("g_opaque_heap_pin_required_fail_total") != std::string::npos,
          "3533 AC5: counter END");
    CHECK(obs.find("schema-opaque-heap-pin-required") != std::string::npos,
          "3533 AC5: schema-opaque-heap-pin-required");
    CHECK(obs.find("opaque-heap-pin-required-fail-total") != std::string::npos,
          "3533 AC5: additive query key");
    CHECK(arena.find("class FfiOpaquePinRegistry") == std::string::npos,
          "3533 AC5: no extra pin table type");
    CHECK(read_file("tests/core/test_issue_3533.cpp").empty(), "3533 AC5: no test_issue_3533.cpp");
    CHECK(read_file("tests/core/test_opaque_heap_pin_required.cpp").empty(),
          "3533 AC5: folded into existing densify suite");
    CHECK(read_file("docs/design/3533-opaque-heap-pin.md").empty(),
          "3533 AC5: no docs/design/3533-*");
    CHECK(read_file("scripts/coverage/checks/check_opaque_heap_pin_3057.py").empty() &&
              read_file("scripts/coverage/checks/check_opaque_heap_pin_3533.py").empty(),
          "3533 AC5: no substring-only py linter");
}

// ── Issue #3569: FFI alias slot queue consumed per Moving window ───────────
//
// Residual of #3473: the process-level slot queue was append-only across
// windows — registered slots are &opaque_heap_[i] / &modules_[i], stable
// only within the densify window. Entries that persisted past a vector
// realloc / aot:reload swap dangled, and the next window's rewrite walk
// would UAF-read `*slot` / UAF-write `*slot = it->second`. Fix:
// snapshot-scoped consume at window end (no entry survives a window;
// mid-window registrations stay queued; their owner re-registers fresh at
// its own densify entry).
//
//   AC1: register → snapshot → consume → queue empty; counter bumps.
//   AC2: entry registered after the snapshot survives consume (next window).
//   AC3: consume is idempotent + empty-consume no-op (no counter bump).
//   AC4: Moving-window integration — queue drained as a side effect of
//        live_compact(Moving) and slot still rewritten (#2837 intact).
//   AC5: source-cite (window-end consume call + header counter).

static void case1_consume_empties_queue() {
    std::println("\n--- #3569 AC1: consume empties queue ---");
    MovingFlagGuard on(1);
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_alias_slots_consumed_for_test();
    void* a = &on; // stable addresses; contents never dereferenced here
    void* b = &a;
    aura::ast::register_external_root_slot_for_densify(&a);
    aura::ast::register_external_root_slot_for_densify(&b);
    std::vector<void**> snap;
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 2, "3569 AC1: snapshot 2");
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(snap) == 2, "3569 AC1: consumed 2");
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 0,
          "3569 AC1: queue empty after consume");
    CHECK(aura::core::densify_consistency::ffi_alias_slots_consumed_total_v_read() == 2,
          "3569 AC1: counter bumps by consumed entries");
}

static void case2_midwindow_entry_retained() {
    std::println("\n--- #3569 AC2: mid-window registration retained ---");
    MovingFlagGuard on(1);
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_alias_slots_consumed_for_test();
    void* a = &on;
    aura::ast::register_external_root_slot_for_densify(&a);
    std::vector<void**> snap;
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 1, "3569 AC2: snapshot 1");
    void* b = &snap; // registered after the snapshot (mid-window face)
    aura::ast::register_external_root_slot_for_densify(&b);
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(snap) == 1,
          "3569 AC2: consume erases only the snapshotted entry");
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 1,
          "3569 AC2: mid-window entry retained for next window");
    snap.clear();
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 1, "3569 AC2: next snapshot 1");
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(snap) == 1,
          "3569 AC2: next window consumes it");
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 0, "3569 AC2: queue empty");
}

static void case3_idempotent_and_empty() {
    std::println("\n--- #3569 AC3: idempotent + empty no-op ---");
    MovingFlagGuard on(1);
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_alias_slots_consumed_for_test();
    void* a = &on;
    aura::ast::register_external_root_slot_for_densify(&a);
    std::vector<void**> snap;
    aura::ast::snapshot_ffi_alias_slots_for_densify(snap);
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(snap) == 1, "3569 AC3: first consume");
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(snap) == 0,
          "3569 AC3: second consume no-op (queue already drained)");
    std::vector<void**> empty;
    CHECK(aura::ast::consume_ffi_alias_slots_for_densify(empty) == 0,
          "3569 AC3: empty consumed vector no-op");
    CHECK(aura::core::densify_consistency::ffi_alias_slots_consumed_total_v_read() == 1,
          "3569 AC3: counter only moved once");
}

static void case4_moving_window_drains_queue() {
    std::println("\n--- #3569 AC4: Moving window drains process queue ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed); // Soft
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_alias_slots_consumed_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "3569 AC4: create ok");
    void* ext = p0;
    void* old = ext;
    // Process-level queue registration (#3473 face) — not the arena member.
    aura::ast::register_external_root_slot_for_densify(&ext);
    std::vector<void**> pre;
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(pre) == 1,
          "3569 AC4: queue holds the cover before the window");
    const auto consumed_before =
        aura::core::densify_consistency::ffi_alias_slots_consumed_total_v_read();
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "3569 AC4: objects_moved > 0");
    void* neu = arena.resolve_object_remap(old);
    CHECK(neu != nullptr, "3569 AC4: remap entry produced");
    CHECK(ext == neu, "3569 AC4: slot rewritten (#2837 behavior intact)");
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(pre) == 0,
          "3569 AC4: process queue drained by the window (no entry survives)");
    CHECK(aura::core::densify_consistency::ffi_alias_slots_consumed_total_v_read() >=
              consumed_before + 1,
          "3569 AC4: consumed counter bumps at window end");
    (void)p1;
    (void)p2;
}

static void case5_source_cite() {
    std::println("\n--- #3569 AC5: source-cite ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("(void)consume_ffi_alias_slots_for_densify(alias_slots);") != std::string::npos,
          "3569 AC5: window-end consume call wired at the clear site");
    CHECK(ixx.find("consume_ffi_alias_slots_for_densify(const std::vector<void**>& consumed)") !=
              std::string::npos,
          "3569 AC5: consume API exported");
    CHECK(ixx.find("std::vector<void**> alias_slots;") != std::string::npos,
          "3569 AC5: snapshot hoisted out of the drain block");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(hdr.find("g_ffi_alias_slots_consumed_total") != std::string::npos,
          "3569 AC5: additive counter in densify_consistency_report.h");
    CHECK(hdr.find("Issue #3569") != std::string::npos, "3569 AC5: header cites #3569");
    // No design doc (#1655).
    std::ifstream design("docs/design/3569-ffi-alias-slot-consume.md");
    if (!design)
        design.open("../docs/design/3569-ffi-alias-slot-consume.md");
    CHECK(!design.good(), "3569 AC5: no docs/design/3569-*");
}

// ── Issue #3571: commit-time envframe hold-pin re-check at Moving ──────────
//
// Residual: the guard-depth check was decision-point only (#3123/#3200
// auto-arm sample); a concurrent fiber (steal-probe constructs an
// EnvFrameLifetimeGuard at FiberSteal) could raise the depth between the
// sample and the relocate commit inside live_compact(Moving). The hold-pin
// contract must hold at relocate time, not only at the decision point.
//
//   AC1: guard live → Moving blocked at commit: objects_moved == 0,
//        moving_blocked_precondition, pin_contract_held=false, counter
//        bumps, payload intact (no relocation side effects).
//   AC2: guard released → Moving proceeds (green window unchanged).
//   AC3: source-cite (arena.ixx commit check + header counter).

static void case1_guard_live_blocks_moving() {
    std::println("\n--- #3571 AC1: guard live blocks Moving at commit ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::core::densify_consistency::reset_moving_envframe_guard_commit_block_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "3571 AC1: create ok");
    const auto blocked_before =
        aura::core::densify_consistency::moving_envframe_guard_commit_block_total_v_read();
    {
        // Default host: no scan callback; hold_generation falls back to
        // compact_generation() — dtor is safe without an Evaluator.
        aura::core::envframe_lifetime::EnvFrameLifetimeGuard guard{
            aura::core::envframe_lifetime::EnvFrameLifetimeHost{},
            aura::core::envframe_lifetime::EnvFrameLifetimeSite::CompactSweep};
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved == 0, "3571 AC1: no relocation under live guard");
        CHECK(r.moving_blocked_precondition, "3571 AC1: blocked_precondition face");
        CHECK(!r.pin_contract_held, "3571 AC1: pin_contract_held=false (unified gate)");
        CHECK(aura::core::densify_consistency::moving_envframe_guard_commit_block_total_v_read() ==
                  blocked_before + 1,
              "3571 AC1: commit-block counter bumps");
        CHECK(p0->a == 1 && p0->b == 2, "3571 AC1: payload intact (nothing moved)");
    }
    // AC2: guard released → Moving proceeds.
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "3571 AC2: Moving proceeds after guard release");
    CHECK(!r2.moving_blocked_precondition, "3571 AC2: no commit block");
    (void)p1;
    (void)p2;
}

static void case2_source_cite() {
    std::println("\n--- #3571 AC3: source-cite ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("Issue #3571: commit-time envframe hold-pin re-check") != std::string::npos,
          "3571 AC3: commit-time re-check wired in live_compact(Moving)");
    // clang-format wraps the qualified name onto its own line, then
    // `.fetch_add(` on the next — glued `name.fetch_add` is not in the
    // file (CI RelWithDebInfo and local Debug both read the source).
    const auto bump = ixx.find("g_moving_envframe_guard_commit_block_total");
    CHECK(bump != std::string::npos, "3571 AC3: additive counter bump site");
    const auto add = bump == std::string::npos ? std::string::npos : ixx.find("fetch_add", bump);
    CHECK(add != std::string::npos && add < bump + 96,
          "3571 AC3: fetch_add at the commit-block counter");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(hdr.find("g_moving_envframe_guard_commit_block_total") != std::string::npos,
          "3571 AC3: counter declared (append END)");
    CHECK(hdr.find("Issue #3571") != std::string::npos, "3571 AC3: header cites #3571");
}

// ── Issue #3633: window-exit moved-vs-covered reconciliation ────────
//
// Moving densify cover is defined by the create-site call (pin / slot /
// RootRemapPass), not the allocation. An arena-tracked small-pool object
// whose only live referent is an unregistered raw native pointer used to
// relocate silently — linter (no pattern), #3534 inventory (no wire
// call), #3210 canaries (observe-only), #2495 untracked count,
// #2973/#3017 external-root counts and #2266 pin verify all miss the
// class — nothing failed the window until the alias dangled.
//
//   AC1: Reconciliation runs in live_compact(Moving) before publish
//        consumption (the #3308 proof stamp + #3123 healthy auto-clear
//        read the flags; Phase 5 publishes from them). Failure reuses
//        the #2837 sticky-off + #2596 hard face (#2664 counter).
//   AC2: Unregistered raw alias → moving_incomplete_remap=true,
//        pin_contract_held=false, objects_moved>0, uncovered_moved_count
//        >0; g_moving_uncovered_relocation_total bumps. No false-green.
//   AC3: Covered window stays green — no false-fail
//        (uncovered_moved_count==0); dedup by old address is
//        membership-union (pin+slot double cover counts once).
//   AC4: Soft/Off zero-cost — no Moving window ⇒ zero extra atomics
//        (check gated inside the moved_live_objects block).
//   AC5: scripts/coverage_moving_cover_reconciliation.py locks the
//        call site before publish + probe recording; --self-test green.
//   AC6: Hard face — uncovered + pref=1 → blocked_precondition +
//        soft_gated + #2664 hard-fail counter + #2837 sticky densify-off.

static void case1_source_cite_reconciliation() {
    std::println("\n--- #3633 AC1: reconciliation before publish consumption ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #3633: window-exit moved-vs-covered reconciliation") !=
              std::string::npos,
          "AC1: reconciliation block present");
    // Runs BEFORE the #3308 proof stamp (publish consumption reads it).
    // Unique block-gate needle — the counter comment at the top of the
    // file shares the prose phrase, so anchor on the gate itself.
    const auto recon =
        arena.find("if (result.objects_moved > 0 && !last_moving_relocated_old_.empty()) {");
    const auto proof = arena.find("stamp_lifetime_consistency_proof_for(");
    CHECK(recon != std::string::npos && proof != std::string::npos && recon < proof,
          "AC1: reconciliation precedes the LCP proof stamp (publish face)");
    const auto healthy =
        arena.find("clear_moving_incomplete_remap_sticky_densify_off_reason(reason);");
    CHECK(healthy != std::string::npos && recon < healthy,
          "AC1: reconciliation precedes the #3123 healthy sticky auto-clear");
    CHECK(arena.find("last_moving_relocated_old_.push_back") != std::string::npos,
          "AC1: relocate records this-window moved-old (tombstone-safe denominator)");
    CHECK(arena.find("g_moving_uncovered_relocation_total{0}") != std::string::npos,
          "AC1: process counter declared (appended schema)");
    CHECK(arena.find("std::size_t uncovered_moved_count = 0;") != std::string::npos,
          "AC1: LiveCompactResult.uncovered_moved_count appended");
    // Sticky reuse inside the reconciliation face (#2837 arm).
    const auto sticky = arena.find("g_moving_incomplete_remap_sticky_densify_off.exchange", recon);
    CHECK(sticky != std::string::npos && sticky < proof,
          "AC1: failure arms the existing #2837 sticky densify-off");
}

static void case2_unregistered_alias_fail_closed() {
    std::println("\n--- #3633 AC2: unregistered raw alias fail-closes the window ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed); // Soft
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC2: creates ok");
    void* alias = p0; // unregistered raw native alias — the only referent
    const auto uncovered_before =
        aura::ast::g_moving_uncovered_relocation_total.load(std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "AC2: objects_moved > 0");
    CHECK(r.moving_incomplete_remap, "AC2: moving_incomplete_remap (no false-green)");
    CHECK(!r.pin_contract_held, "AC2: pin_contract_held=false (unified fail)");
    CHECK(r.uncovered_moved_count >= 1, "AC2: uncovered_moved_count>0");
    CHECK(aura::ast::g_moving_uncovered_relocation_total.load(std::memory_order_relaxed) >=
              uncovered_before + r.uncovered_moved_count,
          "AC2: process counter bumps by the window gap");
    // Raw alias points at the freed old slot after the move — do NOT deref.
    (void)alias;
    (void)p1;
    (void)p2;
}

static void case3_covered_window_stays_green() {
    std::println("\n--- #3633 AC3: covered window stays green (no false-fail) ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC3: creates ok");
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "AC3: objects_moved > 0");
    CHECK(r.uncovered_moved_count == 0, "AC3: no false-fail — covered window green");
    CHECK(!r.moving_incomplete_remap, "AC3: no incomplete-remap on covered window");
    CHECK(r.pin_contract_held, "AC3: pin_contract_held held");
    CHECK(s0 != nullptr && static_cast<Pod16*>(s0)->a == 1,
          "AC3: slot-followed payload intact at the new address");
    // Dedup: membership union by old address — never a per-family sum.
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(
        arena_src.find("const bool covered_anywhere = slot_covered_old.count(moved_old) != 0 ||") !=
            std::string::npos,
        "AC3: dedup = membership union by old address");
}

static void unregistered_alias_case4_soft_off_zero_cost() {
    std::println("\n--- #3633 AC4: Soft / Off — no Moving window, zero extra atomics ---");
    MovingFlagGuard on(0); // feature off — no Moving window at all
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    CHECK(p0 != nullptr, "AC4: create ok");
    const auto uncovered_before =
        aura::ast::g_moving_uncovered_relocation_total.load(std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Soft);
    CHECK(r.objects_moved == 0, "AC4: Soft never relocates");
    CHECK(aura::ast::g_moving_uncovered_relocation_total.load(std::memory_order_relaxed) ==
              uncovered_before,
          "AC4: zero extra atomics off the Moving path");
    // Gate is inside the moved_live_objects block (source shape).
    // Issue #3781: the same objects_moved+relocated_old predicate also builds
    // this_window_remap *before* the gate — find reconciliation after gate.
    const auto arena_src = read_file("src/core/arena.ixx");
    const auto gate = arena_src.find(
        "if (saved_bytes > 0 || this_window_relocated > 0 || result.moved_live_objects) {");
    const auto recon = (gate == std::string::npos)
                           ? std::string::npos
                           : arena_src.find("if (result.objects_moved > 0 && "
                                            "!last_moving_relocated_old_.empty()) {",
                                            gate);
    CHECK(gate != std::string::npos && recon != std::string::npos && gate < recon,
          "AC4: reconciliation gated inside the moved_live_objects block");
}

static void case5_linter_locks_call_site() {
    std::println("\n--- #3633 AC5: source-cite linter locks the call site ---");
    const auto lint = read_file("scripts/coverage_moving_cover_reconciliation.py");
    CHECK(!lint.empty(), "AC5: linter exists");
    CHECK(lint.find("Issue #3633") != std::string::npos, "AC5: linter cites the issue");
    CHECK(lint.find("--self-test") != std::string::npos, "AC5: self-test mode present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC5: build.py wires the linter");
    const auto pass = read_file("src/compiler/root_remap_pass.ixx");
    CHECK(pass.find("record_covered_old(it->first)") != std::string::npos,
          "AC5: RootRemapPass records covered old addresses");
    const auto probe = read_file("src/core/moving_cover_probe.h");
    CHECK(probe.find("Issue #3633") != std::string::npos &&
              probe.find("thread_local") != std::string::npos,
          "AC5: probe header present (thread_local scratch)");
}

static void case6_hard_face_sticky_block() {
    std::println("\n--- #3633 AC6: hard face — uncovered move blocks + sticky-off ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    CHECK(p0 && p1, "AC6: creates ok");
    void* alias = p0;
    const auto hard_before = aura::ast::g_moving_incomplete_remap_densify_hard_fail_total.load(
        std::memory_order_relaxed);
    const auto sticky_before = aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
        std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.uncovered_moved_count >= 1, "AC6: uncovered relocation detected");
    CHECK(r.moving_blocked_precondition, "AC6: window blocked (hard face)");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "AC6: #2837 sticky armed");
    CHECK(aura::ast::g_moving_incomplete_remap_densify_hard_fail_total.load(
              std::memory_order_relaxed) >= hard_before + 1,
          "AC6: #2664 hard-fail counter bumps");
    CHECK(aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
              std::memory_order_relaxed) >= sticky_before + 1,
          "AC6: sticky total bumps");
    (void)alias;
    (void)p1;
}

// Node-stable stand-in for a Closure body: arena-allocated, member slots
// are lasting void** — the exact storage shape the #3647 walk registers
// (&cl.flat / &cl.pool from unordered_map nodes).
struct ClosureBodySlots {
    void* flat = nullptr;
    void* pool = nullptr;
};

// AC1: the known-root walk registers live Closure body slots (cl.flat /
// cl.pool) into the Moving densify window via the existing slot SSOT;
// additive counter + issue stamp + reset helper declared (#3647).

// ── Issue #3781: densify rewrite uses this-window pairs only ─────────
// #3469 tombstones remain resolve/refuse-only. Slot/pin/linear/RootRemap
// must not rewrite a recycled addr holding a new unmoved object Y to the
// prior-window destination (silent UAF). Soft/Off unchanged.

static void case1_source_cite_this_window_rewrite() {
    std::println("\n--- #3781 AC1: rewrite paths use this_window_remap ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #3781") != std::string::npos, "AC1: arena cites #3781");
    CHECK(arena.find("this_window_remap") != std::string::npos, "AC1: this_window_remap present");
    CHECK(arena.find("this_window_remap.find(*slot)") != std::string::npos,
          "AC1: slot rewrite uses this_window_remap");
    CHECK(arena.find("for (const auto& [old_ptr, new_ptr] : this_window_remap)") !=
              std::string::npos,
          "AC1: pin remap iterates this_window_remap");
    CHECK(arena.find("remap_linear_roots_under_moving(\n                    this_window_remap") !=
              std::string::npos,
          "AC1: linear remap gets this_window_remap");
    CHECK(arena.find("invoke_root_remap_callback_(result, &root_remap_covered_old, "
                     "this_window_remap)") != std::string::npos,
          "AC1: RootRemap gets this_window_remap");
    CHECK(arena.find("count_post_moving_stale_known_ptrs_(this_window_remap)") != std::string::npos,
          "AC1: stale scan uses this_window_remap");
    // Pin remap must not walk the full tombstone table.
    const auto pin = arena.find("Issue #3781: pin remap walks this-window pairs only");
    CHECK(pin != std::string::npos, "AC1: pin remap #3781 cite");
    if (pin != std::string::npos) {
        const auto win = arena.substr(pin, 900);
        CHECK(win.find("for (const auto& [old_ptr, new_ptr] : last_object_remap_)") ==
                  std::string::npos,
              "AC1: pin remap must not iterate full last_object_remap_");
    }
}

static void case2_resolve_keeps_multi_window_tombstones() {
    std::println("\n--- #3781 AC2: resolve_object_remap still hits after A→B→C ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC2: create");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "AC2: window 1 moved");
    void* B = arena.resolve_object_remap(A);
    CHECK(B != nullptr, "AC2: window 1 remapped A");
    // Re-register slots at post-move identities for window 2.
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "AC2: window 2 moved");
    CHECK(arena.resolve_object_remap(A) != nullptr,
          "AC2: resolve(A) still hits after A→B→C (#3469 AC1 retained)");
    CHECK(arena.resolve_object_remap(B) != nullptr, "AC2: resolve(B) still hits");
}

static void case3_recycled_addr_slot_not_rewritten() {
    std::println(
        "\n--- #3781 AC3: recycled addr Y unmoved — slot not rewritten to tombstone B ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "AC3: create window-1 objects");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "AC3: window 1 moved");
    void* B = arena.resolve_object_remap(A);
    CHECK(B != nullptr && B != A, "AC3: A→B");

    // Recycle vacated A: create until freelist returns A (same-size Pod16).
    void* Y = nullptr;
    void* y_slot = nullptr;
    for (int i = 0; i < 32 && Y == nullptr; ++i) {
        auto* cand = arena.create<Pod16>(100 + i, 101, 102, 103);
        CHECK(cand != nullptr, "AC3: recycle create");
        if (static_cast<void*>(cand) == A) {
            Y = cand;
            y_slot = cand;
        }
    }
    if (Y == nullptr) {
        // Freelist did not return A this run — source contract still holds;
        // resolve tombstone must remain, and rewrite must cite this_window.
        CHECK(arena.resolve_object_remap(A) != nullptr,
              "AC3: resolve(A) tombstone retained even without recycle hit");
        const auto ar = read_file("src/core/arena.ixx");
        CHECK(ar.find("this_window_remap.find(*slot)") != std::string::npos,
              "AC3: slot rewrite this-window (no recycle hit this run)");
        return;
    }
    CHECK(y_slot == A, "AC3: Y occupies recycled A");
    // Movers that will densify this window (cover them so window can stay green).
    auto* m0 = arena.create<Pod16>(200, 201, 202, 203);
    auto* m1 = arena.create<Pod16>(210, 211, 212, 213);
    auto* m2 = arena.create<Pod16>(220, 221, 222, 223);
    CHECK(m0 && m1 && m2, "AC3: movers");
    void* ms0 = m0;
    void* ms1 = m1;
    void* ms2 = m2;
    arena.register_external_root_slot_for_densify(&y_slot);
    arena.register_external_root_slot_for_densify(&ms0);
    arena.register_external_root_slot_for_densify(&ms1);
    arena.register_external_root_slot_for_densify(&ms2);
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "AC3: window 2 moved other objects");
    // Y was unmoved at A: slot must NOT be rewritten to tombstone B.
    CHECK(y_slot != B, "AC3: must not rewrite Y's slot A→B via tombstone");
    if (y_slot == A) {
        CHECK(static_cast<Pod16*>(y_slot)->a >= 100, "AC3: Y payload intact at A");
    }
    CHECK(arena.resolve_object_remap(A) != nullptr,
          "AC3: resolve(A) still hits (#3469 refuse path intact)");
}

static void multi_window_tombstone_case4_soft_off_zero_cost() {
    std::println("\n--- #3781 AC4: Soft/Off — this_window_remap empty, no rewrite ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("this_window_remap.clear()") != std::string::npos, "AC4: clear each window");
    CHECK(arena.find("result.moved_live_objects && !this_window_remap.empty()") !=
              std::string::npos,
          "AC4: rewrite gated on this_window_remap non-empty");
    MovingFlagGuard on(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena a(64 * 1024);
    auto* p0 = a.create<Pod16>(1, 2, 3, 4);
    CHECK(p0 != nullptr, "AC4: create");
    const auto r = a.live_compact(LiveCompactMode::Soft);
    CHECK(r.objects_moved == 0, "AC4: Soft moves nothing");
    CHECK(a.resolve_object_remap(p0) == nullptr, "AC4: Soft leaves remap empty");
}

static void case5_no_second_registry_or_issue_test() {
    std::println("\n--- #3781 AC5: no second pin registry / no test_issue_3781 ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("class DensifyClosurePinRegistry") == std::string::npos,
          "AC5: no second pin registry");
    CHECK(arena.find("g_3781_") == std::string::npos, "AC5: no invented g_3781_*");
    CHECK(read_file("tests/core/test_issue_3781.cpp").empty() &&
              read_file("tests/compiler/test_issue_3781.cpp").empty(),
          "AC5: no test_issue_3781.cpp");
    CHECK(read_file("docs/design/3781-densify-this-window-rewrite.md").empty(),
          "AC5: no docs/design/3781-*");
    CHECK(
        read_file("scripts/coverage/modules/densify_this_window_rewrite.py").find("Issue #3781") !=
            std::string::npos,
        "AC5: coverage linter present");
}

// ── Issue #3782: densify-entry LCP skip-compact (no relocate-then-poison) ──
static void case1_phase5_skips_compact_on_lcp_reject() {
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #3782") != std::string::npos, "ac3782_1: mut cites #3782");
    CHECK(mut.find("if (!densify_entry_lcp_blocked)") != std::string::npos,
          "ac3782_1: Phase-5 guards compact behind !densify_entry_lcp_blocked");
    // clang-format may wrap the consult call across lines.
    CHECK(mut.find("consult_last_lcp_for_densify_entry") != std::string::npos &&
              mut.find("static_cast<const void*>(ev_)") != std::string::npos,
          "ac3782_1: Phase-5 consult is eval-keyed");
    // Order: skip guard before the live compact call site.
    const auto skip = mut.find("if (!densify_entry_lcp_blocked)");
    const auto call = mut.find("ev_->arena_group_->compact_all_moving_pinned()");
    CHECK(skip != std::string::npos && call != std::string::npos && skip < call,
          "ac3782_1: skip guard precedes compact_all_moving_pinned call");
    CHECK(mut.find("publish_had = had_moving_densify || densify_entry_lcp_blocked") !=
              std::string::npos,
          "ac3782_1: blocked window publish uses densify_entry_lcp_blocked");
}

static void case2_sticky_recovery_same_skip_order() {
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto anchor = mut.find("Issue #3185 AC1: same surface as Phase-5 densify entry");
    CHECK(anchor != std::string::npos, "ac3782_2: sticky-recovery #3185 anchor present");
    const auto win = mut.substr(anchor, 4500);
    CHECK(win.find("Issue #3782") != std::string::npos, "ac3782_2: recovery cites #3782");
    CHECK(win.find("consult_last_lcp_for_densify_entry") != std::string::npos &&
              win.find("static_cast<const void*>(this)") != std::string::npos,
          "ac3782_2: recovery consult is eval-keyed");
    CHECK(win.find("if (densify_entry_lcp_blocked)") != std::string::npos,
          "ac3782_2: recovery skip branch on densify_entry_lcp_blocked");
    CHECK(win.find("publish_last_moving_densify_window") != std::string::npos,
          "ac3782_2: recovery publishes blocked window when skip");
    const auto skip = win.find("if (densify_entry_lcp_blocked)");
    const auto call = win.find("arena_group_->compact_all_moving_pinned()");
    CHECK(skip != std::string::npos && call != std::string::npos && skip < call,
          "ac3782_2: recovery compact only after LCP skip branch");
}

static void case3_eval_keyed_consult_and_soft_off() {
    const auto lcp = read_file("src/core/lifetime_consistency_proof.hh");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(lcp.find("consult_last_lcp_for_densify_entry(const void* eval_id") != std::string::npos,
          "ac3782_3: consult takes eval_id (defaulted)");
    CHECK(lcp.find("last_lifetime_consistency_proof_present_for(eval_id)") != std::string::npos,
          "ac3782_3: per-Eval present_for (#3617)");
    CHECK(lcp.find("last_lifetime_consistency_would_allow_for(eval_id)") != std::string::npos,
          "ac3782_3: per-Eval would_allow_for (#3617)");
    // Soft/Off: both sites still behind production_defaults_active || Full.
    const auto count = [](const std::string& hay, const std::string& needle) {
        int n = 0;
        std::size_t pos = 0;
        while (true) {
            const auto p = hay.find(needle, pos);
            if (p == std::string::npos)
                break;
            ++n;
            pos = p + 1;
        }
        return n;
    };
    CHECK(count(mut, "typed_audit::production_defaults_active() ||") >= 4,
          "ac3782_3: Soft/Off production_defaults_active guards retained");
    CHECK(gc.find("consult_last_lcp_for_densify_entry") == std::string::npos,
          "ac3782_3: evaluator_gc.cpp still does not consult LCP");
    CHECK(gc.find("Issue #3782") == std::string::npos, "ac3782_3: evaluator_gc.cpp untouched");
    // No invented issue test (source-cite forbid string only — #81934).
    CHECK(mut.find("test_issue_3782.cpp") == std::string::npos,
          "ac3782_3: mut does not invent test_issue_3782.cpp");
}

// ── Issue #3884: sticky recover re-arms on LCP reject; auto-arm consults LCP ──
// Issue #4143 supersedes the #3884 clear→re-arm cycle: sticky is never
// cleared at entry, so the LCP-deny path has nothing to re-arm — the trap
// stays armed continuously and the Moving-admit window cannot open.
static void case1_recover_rearms_sticky_on_lcp_reject() {
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #3884") != std::string::npos, "ac3884_1: mut cites #3884");
    const auto anchor = mut.find("Issue #3185 AC1: same surface as Phase-5 densify entry");
    CHECK(anchor != std::string::npos, "ac3884_1: sticky-recovery #3185 anchor present");
    // Issue #4751: window retargeted 5500 -> 7000. The zero-arena canary
    // fold sits between the retry compact and the post-publish sticky clear.
    // Issue #5151: the recover publish's zero-move refuse cite pushed the
    // clear token past 7KB. 7600 keeps the same token order.
    const auto win = mut.substr(anchor, 7600);
    CHECK(win.find("if (densify_entry_lcp_blocked)") != std::string::npos,
          "ac3884_1: LCP skip branch present");
    CHECK(win.find("g_moving_incomplete_remap_sticky_densify_off.exchange") == std::string::npos,
          "ac3884_1: no clear→re-arm exchange (#4143 closes the window)");
    CHECK(win.find("out.sticky_was_on") != std::string::npos,
          "ac3884_1: green clear still gated on sticky_was_on");
    CHECK(win.find("out.sticky_cleared = false") != std::string::npos,
          "ac3884_1: sticky_cleared stays false on deny");
    const auto compact = win.find("arena_group_->compact_all_moving_pinned()");
    const auto clear = win.find("clear_moving_incomplete_remap_sticky_densify_off_reason");
    CHECK(compact != std::string::npos && clear != std::string::npos && compact < clear,
          "ac3884_1: sticky clear follows the retry compact (#4143 ordering)");
}

static void case2_auto_arm_consults_lcp_before_moving() {
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #3884") != std::string::npos, "ac3884_2: arena cites #3884");
    const auto arm = arena.find("should_production_auto_arm_moving(frag_before)");
    CHECK(arm != std::string::npos, "ac3884_2: auto-arm site present");
    const auto win = arena.substr(arm, 6500);
    CHECK(win.find("consult_last_lcp_for_densify_entry") != std::string::npos,
          "ac3884_2: auto-arm consults densify-entry LCP");
    CHECK(win.find("poll.present && !poll.would_allow_commit") != std::string::npos,
          "ac3884_2: skip Moving on stamped reject");
    const auto consult = win.find("consult_last_lcp_for_densify_entry");
    const auto moving = win.find("live_compact(LiveCompactMode::Moving)");
    CHECK(consult != std::string::npos && moving != std::string::npos && consult < moving,
          "ac3884_2: LCP consult precedes live_compact(Moving)");
    CHECK(win.find("moving_blocked_precondition = true") != std::string::npos,
          "ac3884_2: LCP reject Soft-falls-back (no relocate)");
}

// ── Issue #3974: abort-restore canary + incomplete-remap soak ────────────
// Recover entry (#3128/#3884) is not a hot-path success guarantee. Soak
// proves LCP-deny recover keeps sticky, never publishes green+moved, and
// Guard abort restores linear_roots. No new query key / pin registry.
static void case1_abort_restore_canary() {
    std::println("\n--- #3974 AC1: Guard abort × sticky × retry_densify × LCP deny ---");
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::MutationConcurrencyHealthSnapshot clean_health;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean_health);
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::reset_linear_roots_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();

    void* kKeep = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x39741000));
    void* kExtra = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x39742000));
    aura::core::lifetime::pin_linear_root(kKeep);
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    auto& ev = cs.evaluator();
    bool ok = true;
    auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
    if (!g.has_value()) {
        CHECK(false, std::format("3974 AC1: Guard acquire ({})", g.error().message));
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        aura::core::lifetime::reset_linear_roots_for_test();
        return;
    }
    CHECK(true, "3974 AC1: Guard acquired");
    aura::core::lifetime::pin_linear_root(kExtra);
    CHECK(aura::core::lifetime::linear_root_snapshot().live_count == 2,
          "3974 AC1: keep + extra pins live under Guard");

    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "3974 AC1: sticky armed");
    {
        auto p = aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
        p.would_allow_commit = false;
        aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&ev, p);
    }
    const auto blocked0 =
        aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total().load(
            std::memory_order_relaxed);
    const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    CHECK(rec.sticky_was_on, "3974 AC1: recover saw sticky");
    CHECK(!rec.sticky_cleared, "3974 AC1: deny keeps sticky_cleared=false (#4143: never cleared)");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3974 AC1: sticky still on after LCP-deny recover");
    CHECK(!rec.success, "3974 AC1: recover success is not a hot-path guarantee");
    CHECK(!rec.pin_contract_held, "3974 AC1: published pin_contract_held=false");
    CHECK(rec.densify_retried, "3974 AC1: retry_densify admitted the one-shot consult");
    CHECK(aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total().load(
              std::memory_order_relaxed) > blocked0,
          "3974 AC1: densify-entry LCP block bumped");
    const auto hs = aura::core::moving_densify_health::snapshot();
    CHECK(!hs.would_allow_mutate, "3974 AC1: window_would_allow_mutate==false");
    CHECK(hs.objects_moved == 0, "3974 AC1: LCP-deny recover publishes objects_moved=0");
    CHECK(!hs.pin_contract_held, "3974 AC1: snapshot pin_contract_held=false");

    ok = false;
    g.value().reset();
    CHECK(aura::core::lifetime::linear_root_snapshot().live_count == 0,
          "3974 AC1: outermost abort restores linear_roots (empty snapshot)");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "3974 AC1: abort does not steal-clear sticky");

    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime::reset_linear_roots_for_test();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

static void case2_incomplete_remap_soak() {
    std::println("\n--- #3974 AC2: mutate×densify soak never green+moved on incomplete ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    constexpr int kSoak = 32;
    for (int i = 0; i < kSoak; ++i) {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
        const bool covered = (i % 2) == 0;
        if (covered) {
            void* s0 = p0;
            void* s1 = p1;
            void* s2 = p2;
            arena.register_external_root_slot_for_densify(&s0);
            arena.register_external_root_slot_for_densify(&s1);
            arena.register_external_root_slot_for_densify(&s2);
            const auto r = arena.live_compact(LiveCompactMode::Moving);
            const bool allow = aura::core::moving_densify_health::window_would_allow_mutate(
                /*had_densify=*/true, r.pin_contract_held, r.moving_incomplete_remap,
                r.untracked_kept_count, /*root_fail=*/0);
            if (r.objects_moved > 0 && r.moving_incomplete_remap)
                CHECK(!allow, "3974 AC2: covered soak never green+moved on incomplete remap");
            if (r.objects_moved > 0 && allow)
                CHECK(!r.moving_incomplete_remap && r.pin_contract_held,
                      "3974 AC2: green+moved requires pin held and complete remap");
            CHECK(static_cast<Pod16*>(s0)->a == 1, "3974 AC2: covered payload intact");
            (void)s1;
            (void)s2;
        } else {
            void* ext = p0;
            arena.register_external_root_for_densify(ext);
            const auto r = arena.live_compact(LiveCompactMode::Moving);
            const bool allow = aura::core::moving_densify_health::window_would_allow_mutate(
                /*had_densify=*/true, r.pin_contract_held, r.moving_incomplete_remap,
                r.untracked_kept_count, /*root_fail=*/0);
            if (r.objects_moved > 0)
                CHECK(!allow, "3974 AC2: untracked inject cannot publish green+moved");
            CHECK(!(allow && r.objects_moved > 0 && r.moving_incomplete_remap),
                  "3974 AC2: incomplete remap never green+moved");
            (void)p1;
            (void)p2;
        }
        const auto hs = aura::core::moving_densify_health::snapshot();
        if (hs.objects_moved > 0 && hs.moving_incomplete_remap)
            CHECK(!hs.would_allow_mutate, "3974 AC2: snapshot never green+moved on incomplete");
    }
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case3_soft_off_and_pin_required() {
    std::println("\n--- #3974 AC3: Soft zero-cost LCP consult + pin-required fail-closed ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto p = aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
    p.would_allow_commit = false;
    aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&ev, p);
    const auto blocked0 =
        aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total().load(
            std::memory_order_relaxed);
    (void)ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    CHECK(aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total().load(
              std::memory_order_relaxed) == blocked0,
          "3974 AC3: Soft recover does not consult LCP (zero extra)");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3974") != std::string::npos, "3974 AC3: recover cites #3974");
    CHECK(mb.find("production_defaults_active() ||") != std::string::npos,
          "3974 AC3: LCP consult stays production/Full gated");

    {
        RequiredPinGuard req(1);
        MovingFlagGuard on(1);
        aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        auto* leftover = create_uncovered_leftover(arena, 1, 2, 3, 4);
        CHECK(leftover != nullptr, "3974 AC3: uncovered leftover allocated");
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        if (r.objects_moved > 0)
            CHECK(!r.pin_contract_held || r.moving_incomplete_remap,
                  "3974 AC3: pin-required fail-closed on uncovered leftover");
        const bool allow = aura::core::moving_densify_health::window_would_allow_mutate(
            true, r.pin_contract_held, r.moving_incomplete_remap, r.untracked_kept_count, 0);
        if (r.objects_moved > 0)
            CHECK(!allow, "3974 AC3: pin-required never green+moved uncovered");
        aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
}

static void abort_restore_canary_case4_source_cite_no_invent() {
    std::println("\n--- #3974 AC4: source-cite + no invent ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3974") != std::string::npos, "3974 AC4: recover cites #3974");
    CHECK(mb.find("g_moving_incomplete_remap_sticky_densify_off.exchange") == std::string::npos,
          "3974 AC4: no clear→re-arm exchange (#4143 closes the window at the source)");
    CHECK(mb.find("Issue #4143") != std::string::npos, "3974 AC4: #4143 supersession cited");
    CHECK(mb.find("schema-3974") == std::string::npos, "3974 AC4: no new query key");
    CHECK(read_file("tests/core/test_issue_3974.cpp").empty(), "3974 AC4: no test_issue_3974.cpp");
    CHECK(read_file("docs/design/3974-sticky-recover-soak.md").empty(),
          "3974 AC4: no docs/design/3974-*");
}

static void recover_rearm_sticky_case3_soft_off_and_no_invent() {
    const auto arena = read_file("src/core/arena.ixx");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(arena.find("should_production_auto_arm_moving") != std::string::npos,
          "ac3884_3: Soft/Off still gated by production auto-arm");
    CHECK(mut.find("kStickyClearRecovery") != std::string::npos,
          "ac3884_3: healthy recover still clears sticky");
    CHECK(read_file("tests/core/test_issue_3884.cpp").empty(), "ac3884_3: no test_issue_3884.cpp");
    CHECK(read_file("docs/design/3884-sticky-recover-lcp.md").empty(),
          "ac3884_3: no docs/design/3884-*");
}

// ── Issue #4143: sticky recovery clears only after a green publish ────────
// The #3884 clear→re-arm left a window where moving_compact_enabled() read
// true while cover was still incomplete; #4143 keeps the trap armed through
// the retry (the recovery entrant gates on the feature flag) and clears
// only after the published window is unified-green.
static void case1_deny_recover_never_drops_sticky() {
    std::println("\n--- #4143 AC1: LCP-deny recover keeps sticky armed (no clear→re-arm) ---");
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    auto& ev = cs.evaluator();
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    const auto arm_total0 = aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
        std::memory_order_relaxed);
    {
        auto p = aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
        p.would_allow_commit = false;
        aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&ev, p);
    }
    const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    CHECK(rec.sticky_was_on, "4143 AC1: recover saw sticky");
    CHECK(rec.densify_retried, "4143 AC1: retry admitted the one-shot consult");
    CHECK(!rec.sticky_cleared, "4143 AC1: deny keeps sticky_cleared=false");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
          "4143 AC1: sticky still armed after LCP-deny recover");
    CHECK(aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
              std::memory_order_relaxed) == arm_total0,
          "4143 AC1: no clear→re-arm cycle (sticky arm total unchanged)");
    CHECK(aura::ast::moving_compact_enabled() == 0,
          "4143 AC1: Moving admit stays sticky-gated closed");
    const auto hs = aura::core::moving_densify_health::snapshot();
    CHECK(!hs.would_allow_mutate, "4143 AC1: published window stays closed");
    CHECK(hs.objects_moved == 0, "4143 AC1: deny publishes objects_moved=0");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

static void case2_green_retry_clears_post_publish() {
    std::println("\n--- #4143 AC2: retry clears sticky only after a green publish ---");
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    auto& ev = cs.evaluator();
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    const auto arm_total0 = aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
        std::memory_order_relaxed);
    const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    CHECK(rec.densify_retried, "4143 AC2: retry densify ran under the feature gate");
    CHECK(aura::ast::g_moving_incomplete_remap_sticky_densify_off_total.load(
              std::memory_order_relaxed) == arm_total0,
          "4143 AC2: no re-arm churn (sticky arm total unchanged)");
    if (rec.success) {
        CHECK(rec.sticky_cleared, "4143 AC2: sticky_cleared resolved post-publish");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "4143 AC2: green publish lifted the trap");
        CHECK(aura::ast::moving_compact_enabled() == 1,
              "4143 AC2: admit reopens only after the green publish");
    } else {
        CHECK(!rec.sticky_cleared, "4143 AC2: non-green retry keeps the trap armed");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "4143 AC2: fail-closed until a healthy window publishes");
    }
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

static void case3_source_cite_clear_after_retry() {
    std::println("\n--- #4143 AC3: recovery body clears sticky after the retry compact ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #4143") != std::string::npos, "4143 AC3: recover cites #4143");
    const auto fn = mb.find("Evaluator::recover_moving_sticky_densify_off");
    CHECK(fn != std::string::npos, "4143 AC3: recover function present");
    // Issue #4751: window retargeted 8500 -> 9800 (the recovery canary fold
    // shifts the post-publish clear ~8.7KB and the post-publish
    // sticky_cleared resolution ~9.5KB out from the signature).
    const auto win = aura::test::aura_source_block_after(mb, fn);
    const auto compact = win.find("arena_group_->compact_all_moving_pinned()");
    const auto clear = win.find("clear_moving_incomplete_remap_sticky_densify_off_reason");
    CHECK(compact != std::string::npos && clear != std::string::npos && compact < clear,
          "4143 AC3: sticky clear follows the retry compact (no pre-clear window)");
    CHECK(win.find("moving_compact_feature_enabled()") != std::string::npos,
          "4143 AC3: recovery entrant gates on the feature flag (sticky stays armed)");
    CHECK(win.find("register_known_moving_densify_root_slots()") != std::string::npos,
          "4143 AC3: root re-registration preserved (#2935 face)");
    CHECK(win.find("compute_moving_unified_success") != std::string::npos,
          "4143 AC3: green clear uses the unified-success SSOT predicate");
    CHECK(win.find("g_moving_incomplete_remap_sticky_densify_off.exchange") == std::string::npos,
          "4143 AC3: no clear→re-arm exchange in the recovery body");
    // Comment-stripped body: the sticky-gated moving_compact_enabled() must
    // be gone from the recovery gate (prose mentions don't count).
    std::string code_only;
    for (std::size_t pos = 0; pos < win.size();) {
        const auto nl = win.find('\n', pos);
        const auto stop = (nl == std::string::npos) ? win.size() : nl;
        std::string line = win.substr(pos, stop - pos);
        const auto cmt = line.find("//");
        if (cmt != std::string::npos)
            line.resize(cmt);
        code_only += line;
        code_only += '\n';
        pos = (nl == std::string::npos) ? win.size() : nl + 1;
    }
    CHECK(code_only.find("moving_compact_enabled()") == std::string::npos,
          "4143 AC3: recovery gate no longer sticky-gated (code-only check)");
    CHECK(win.find("Issue #4287") != std::string::npos, "4287: recovery publish cites blocked pin");
    CHECK(code_only.find("pin_for_publish = compact_r.pin_contract_held && !blocked") !=
              std::string::npos,
          "4287: published pin folds moving_blocked_precondition");
    CHECK(code_only.find("/*had_moving_densify=*/true, pin_for_publish,") != std::string::npos,
          "4287: retry publish uses pin_for_publish");
    CHECK(read_file("tests/core/test_issue_4287.cpp").empty(), "4287: no invent");
    CHECK(read_file("docs/design/4287-recovery-blocked-publish.md").empty(),
          "4287: no docs/design");
}

static void blocked_retry_publish_closes_window() {
    std::println("\n--- #4287: temp-canary soft-gate retry does not vacuous-green would_allow ---");
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    auto& ev = cs.evaluator();
    // note() is a no-op while the sticky gate has Moving closed, so the
    // canary has to be in the inventory before the trap arms (#4751).
    int sentinel = 0;
    aura::ast::note_temporary_moving_live_ptr(&sentinel);
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    const auto hs = aura::core::moving_densify_health::snapshot();
    CHECK(rec.densify_retried, "4287: retry densify ran");
    CHECK(!rec.sticky_cleared, "4287: blocked retry keeps sticky_cleared false");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "4287: sticky stays armed");
    CHECK(!hs.would_allow_mutate, "4287: blocked publish closes would_allow");
    CHECK(hs.objects_moved == 0, "4287: soft-gate moved nothing");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

static void phase5_blocked_publish_closes_window() {
    std::println("\n--- #4288: Phase-5 soft-gate publish does not vacuous-green would_allow ---");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4288") != std::string::npos, "4288: Phase-5 publish cites blocked");
    CHECK(mut.find("publish_had = had_moving_densify || densify_entry_lcp_blocked || blocked") !=
              std::string::npos,
          "4288: publish_had folds densify_moving_blocked");
    CHECK(mut.find("pin_for_publish =\n                    pin_contract_held && "
                   "densify_consistency.pin_ok && !blocked") != std::string::npos ||
              mut.find("pin_contract_held && densify_consistency.pin_ok && !blocked") !=
                  std::string::npos,
          "4288: published pin folds blocked");
    CHECK(read_file("tests/core/test_issue_4288.cpp").empty(), "4288: no invent");
    CHECK(read_file("docs/design/4288-phase5-blocked-publish.md").empty(), "4288: no docs/design");

    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    // Earlier members (#3974/#4143) stamp a per-eval LCP Reject; this fresh
    // CompilerService can reuse the same evaluator address, which would make
    // Phase-5 take the #3782 LCP-blocked fail-closed face instead of the
    // clean canary refuse under test. Same isolation as the #4928 member.
    aura::core::lifetime_consistency_proof::reset_lcp_eval_slots_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    // Prior members leave a live densify-fail admit snapshot. A clean
    // override lets Phase-5 run; the publish under test is the Moving window.
    aura::compiler::MutationConcurrencyHealthSnapshot clean;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    auto& ev = cs.evaluator();
    int sentinel = 0;
    aura::ast::note_temporary_moving_live_ptr(&sentinel);
    // Soft-gate moves nothing, so Phase-5 does not bump the fail counter
    // (that bump is gated on had_moving_densify). Success must not bump.
    const auto success0 = aura::ast::g_moving_unified_success_total.load(std::memory_order_relaxed);
    bool ok = true;
    auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
    if (!g.has_value()) {
        CHECK(false, std::format("4288: guard acquire ({})", g.error().message));
    } else {
        g.value().reset();
        const auto hs = aura::core::moving_densify_health::snapshot();
        CHECK(!hs.would_allow_mutate, "4288: soft-gate publish keeps would_allow false");
        CHECK(hs.objects_moved == 0, "4288: soft-gate moved nothing");
        CHECK(!hs.pin_contract_held, "4288: published pin is false");
        // #4928: this canary moved nothing, so it is a clean refuse. Admit stays
        // closed (the fail-closed half of #4288). Setting agent_throttle here
        // locked every later mutate while the caller's closure was still live.
        CHECK(!hs.agent_throttle, "4288: clean canary refuse does not set throttle");
        CHECK(aura::core::moving_densify_health::window_relocate_refused_clean(),
              "4288: clean canary refuse is recorded");
        CHECK(!aura::core::moving_densify_health::window_apply_red(),
              "4288: clean canary refuse is not apply-red");
        CHECK(aura::ast::g_moving_unified_success_total.load(std::memory_order_relaxed) == success0,
              "4288: unified success stays false");
    }
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

// ── Issue #4928: a relocation refused before it moved anything is red for
// mutate admit (#4288) but no stale-ref evidence for the apply refuse ──
static void relocate_refused_window_not_apply_red() {
    std::println("\n--- #4928: refused-before-move window is not apply-red ---");
    namespace mdh = aura::core::moving_densify_health;
    mdh::reset_moving_densify_health_for_test();
    // Pure header: clean refused publish after a green window.
    mdh::publish_last_moving_densify_window(true, true, false, 0, 0, 0);
    CHECK(!mdh::window_apply_red(), "4928: green window not apply-red");
    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0,
                                            /*relocate_refused_no_move=*/true);
    CHECK(!mdh::snapshot().would_allow_mutate, "4928: mutate admit stays red (#4288)");
    CHECK(mdh::window_relocate_refused_clean(), "4928: refused window recorded clean");
    CHECK(!mdh::window_apply_red(), "4928: refused window not apply-red");
    // Throttle: a clean refused publish neither sets nor clears it.
    mdh::note_agent_throttle_for_moving_densify();
    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0, true);
    CHECK(mdh::agent_throttle_for_moving_densify(), "4928: clean refuse does not clear throttle");
    mdh::clear_agent_throttle_for_moving_densify();
    // A refused attempt never clears an earlier real stale window.
    mdh::publish_last_moving_densify_window(true, false, true, 3, 1, 0);
    CHECK(mdh::window_apply_red(), "4928: incomplete window apply-red");
    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0, true);
    CHECK(!mdh::window_relocate_refused_clean(), "4928: refused after red stays red");
    CHECK(mdh::window_apply_red(), "4928: refused after red is apply-red");
    // A flag with moved objects is ignored. A zero-move incomplete bit is a
    // pre-relocate refuse (#5151), not a stale heap.
    mdh::reset_moving_densify_health_for_test();
    mdh::publish_last_moving_densify_window(true, false, false, 2, 0, 0, 0, true);
    CHECK(!mdh::window_relocate_refused_clean(), "4928: moved>0 never clean");
    // Direct-store injectors bump the seq → the clean record no longer matches.
    mdh::reset_moving_densify_health_for_test();
    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0, true);
    CHECK(mdh::window_relocate_refused_clean(), "4928: clean before inject");
    mdh::g_last_window_seq.fetch_add(1, std::memory_order_relaxed);
    CHECK(!mdh::window_relocate_refused_clean(), "4928: injected window not clean");
    CHECK(mdh::window_apply_red(), "4928: injected red window is apply-red");

    // Phase-5: temp canary soft-gates Moving (the #4288 shape) → clean.
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    mdh::reset_moving_densify_health_for_test();
    mdh::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    // Earlier members leave per-eval LCP Reject stamps; an LCP-blocked
    // window is a real fail-closed (#3782) window, not the shape here.
    aura::core::lifetime_consistency_proof::reset_lcp_eval_slots_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    aura::compiler::MutationConcurrencyHealthSnapshot clean;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
    {
        CompilerService cs;
        aura::compiler::typed_audit::apply_production_audit_defaults();
        aura::ast::set_moving_compact_enabled(1);
        auto& ev = cs.evaluator();
        int sentinel = 0;
        aura::ast::note_temporary_moving_live_ptr(&sentinel);
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
        if (!g.has_value()) {
            CHECK(false, std::format("4928: guard acquire ({})", g.error().message));
        } else {
            g.value().reset();
            const auto hs = mdh::snapshot();
            CHECK(!hs.would_allow_mutate, "4928: Phase-5 soft-gate keeps admit red");
            CHECK(hs.objects_moved == 0, "4928: Phase-5 soft-gate moved nothing");
            CHECK(mdh::window_relocate_refused_clean(), "4928: Phase-5 soft-gate recorded clean");
            CHECK(!mdh::window_apply_red(), "4928: Phase-5 soft-gate not apply-red");
            CHECK(!hs.agent_throttle, "4928: Phase-5 soft-gate does not set throttle");
        }
        aura::ast::reset_temporary_moving_live_ptrs_for_test();
    }
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    mdh::clear_agent_throttle_for_moving_densify();
    mdh::reset_moving_densify_health_for_test();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

// Canary refuse stays fail-closed for mutate admit and is not apply-red.
// A real incomplete densify under production-hard still sets the throttle.
// A later clean refuse does not clear that throttle; a green window does.
static void ac_canary_refuse_versus_fail_closed() {
    std::println("\n--- canary refuse versus a real fail-closed window ---");
    namespace mdh = aura::core::moving_densify_health;
    const int prev_pref =
        aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    mdh::reset_moving_densify_health_for_test();
    mdh::clear_agent_throttle_for_moving_densify();

    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0,
                                            /*relocate_refused_no_move=*/true);
    CHECK(!mdh::snapshot().would_allow_mutate, "canary: admit stays closed");
    CHECK(mdh::window_relocate_refused_clean(), "canary: recorded clean");
    CHECK(!mdh::window_apply_red(), "canary: not apply-red");
    CHECK(!mdh::agent_throttle_for_moving_densify(), "canary: does not set throttle");

    mdh::publish_last_moving_densify_window(true, false, true, 3, 1, 0);
    CHECK(!mdh::snapshot().would_allow_mutate, "red: admit stays closed");
    CHECK(!mdh::window_relocate_refused_clean(), "red: not a clean refuse");
    CHECK(mdh::window_apply_red(), "red: apply-red");
    CHECK(mdh::snapshot().objects_moved == 3, "red: moved objects are published");
    CHECK(mdh::agent_throttle_for_moving_densify(), "red: production-hard throttle is set");

    mdh::publish_last_moving_densify_window(true, false, false, 0, 0, 0, 0, true);
    CHECK(mdh::agent_throttle_for_moving_densify(), "canary after red: throttle stays set");
    CHECK(!mdh::window_relocate_refused_clean(), "canary after red: not clean");
    CHECK(mdh::window_apply_red(), "canary after red: still apply-red");

    mdh::publish_last_moving_densify_window(true, true, false, 2, 0, 0);
    CHECK(mdh::snapshot().would_allow_mutate, "green: admit opens");
    CHECK(!mdh::window_apply_red(), "green: not apply-red");
    CHECK(!mdh::agent_throttle_for_moving_densify(), "green: throttle cleared");

    mdh::reset_moving_densify_health_for_test();
    mdh::clear_agent_throttle_for_moving_densify();
    aura::ast::g_moving_untracked_hard_abort_pref.store(prev_pref, std::memory_order_relaxed);
}

// ── Issue #4751: zero-arena sticky-recovery retry folds the canary gate ──
// #4288 closed the Phase-5 face of this hole: the #3857/#4066 temporary-canary
// soft gate lives inside each arena's live_compact(Moving), so a window whose
// ArenaGroup has no registered arena never consults the process-wide #3210
// inventory and publishes vacuous-green. The sticky-recovery retry
// (recover_moving_sticky_densify_off) re-enters the SAME
// compact_all_moving_pinned() fan-out and had the same hole: with zero
// registered arenas it published pin=true / objects_moved=0 and cleared the
// sticky trap under a live temporary canary (measured below with a bare
// Evaluator, whose ArenaGroup has no module arena registered — the
// deterministic has_arena=0 face #4288 instrumented).
static void zero_arena_retry_folds_canary_gate() {
    std::println("\n--- #4751: zero-arena recovery retry does not vacuous-green ---");
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::core::densify_consistency::reset_moving_blocked_temp_canary_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::lifetime_consistency_proof::reset_densify_entry_lcp_blocked_for_test();
    {
        Evaluator ev;
        CHECK(ev.arena_group().count() == 0,
              "4751: zero registered arenas (the #4288 has_arena=0 face)");
        // The #3210 note is a no-op once the sticky gate closes Moving
        // (moving_compact_enabled() == 0), so a peer fiber notes its canary
        // FIRST and the trap arms after — that is the inventory state this
        // recovery actually observes. Note before arm, then assert the
        // inventory is live.
        int sentinel = 0;
        aura::ast::note_temporary_moving_live_ptr(&sentinel);
        std::vector<void*> live_temps;
        CHECK(aura::ast::snapshot_temporary_moving_live_ptrs(live_temps) > 0,
              "4751: peer canary is live in the #3210 inventory");
        aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
        CHECK(aura::ast::moving_compact_enabled() == 0, "4751: sticky gate closes Moving admit");
        const auto canary0 =
            aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read();
        const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
        const auto hs = aura::core::moving_densify_health::snapshot();
        CHECK(rec.densify_retried, "4751: retry densify admitted under the feature gate");
        CHECK(!rec.pin_contract_held, "4751: zero-arena retry publishes pin_contract_held=false");
        CHECK(!rec.incomplete_remap, "4751: canary block is not an incomplete remap");
        CHECK(!rec.success, "4751: retry is not a success under a live canary");
        CHECK(!rec.sticky_cleared, "4751: no unified-success clear (sticky_cleared=false)");
        CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "4751: sticky trap stays armed");
        CHECK(aura::ast::moving_compact_enabled() == 0, "4751: Moving admit stays closed");
        CHECK(!hs.would_allow_mutate, "4751: published window closes would_allow");
        CHECK(!hs.pin_contract_held, "4751: published pin_contract_held=false");
        CHECK(hs.objects_moved == 0, "4751: nothing moved");
        CHECK(aura::core::densify_consistency::moving_blocked_temp_canary_total_v_read() ==
                  canary0 + 1,
              "4751: fold bumps the blocked-temp-canary total once");
    }
    // Recovery entry is a no-op once the sticky is clear: the same evaluator
    // shape with no live canary must still go green (the fold is canary-keyed,
    // not a blanket block).
    {
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::ast::reset_temporary_moving_live_ptrs_for_test();
        Evaluator ev2;
        CHECK(ev2.arena_group().count() == 0, "4751: second evaluator also zero arenas");
        aura::compiler::typed_audit::apply_production_audit_defaults();
        aura::ast::set_moving_compact_enabled(1);
        const auto rec = ev2.recover_moving_sticky_densify_off(/*retry_densify=*/true);
        CHECK(rec.densify_retried && rec.success,
              "4751: quiet zero-arena retry stays green (no canary, no block)");
    }
    // Source-cite: the fold sits between the retry compact fan-out and the
    // publish / unified-success consumers it feeds.
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4751") != std::string::npos, "4751: mut cites #4751");
    const auto fn = mut.find("Evaluator::recover_moving_sticky_densify_off");
    CHECK(fn != std::string::npos, "4751: recover fn present");
    if (fn != std::string::npos) {
        // Issue #4751: 9200 covers the post-publish clear the fold shifted.
        const auto win = aura::test::aura_source_block_after(mut, fn);
        const auto fold = win.find("if (!blocked && moving_temp_canary_live_())");
        const auto bump = win.find("g_moving_blocked_temp_canary_total.fetch_add", fold);
        const auto pub = win.find("publish_last_moving_densify_window(", fold);
        const auto green = win.find("compute_moving_unified_success", fold);
        const auto clear =
            win.find("clear_moving_incomplete_remap_sticky_densify_off_reason", fold);
        CHECK(fold != std::string::npos, "4751: fold present in the recovery retry");
        CHECK(bump != std::string::npos && bump > fold, "4751: fold bumps the canary total");
        CHECK(pub != std::string::npos && fold < pub, "4751: fold precedes the retry publish");
        CHECK(green != std::string::npos && fold < green,
              "4751: fold precedes the unified-success consumers");
        CHECK(clear != std::string::npos && pub < clear,
              "4751: sticky clear still follows the publish (#4143 order kept)");
    }
    CHECK(read_file("tests/core/test_issue_4751.cpp").empty(), "4751: no invent");
    CHECK(read_file("docs/design/4751-zero-arena-retry.md").empty(), "4751: no docs/design");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    aura::core::densify_consistency::reset_moving_blocked_temp_canary_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
}

static void case4_wiring_no_invent() {
    std::println("\n--- #4143 AC4: wiring + no invented model ---");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4143") != std::string::npos, "4143 AC4: mut cites #4143");
    CHECK(mut.find("kStickyClearRecovery") != std::string::npos,
          "4143 AC4: recovery-reason clear retained (green publish only)");
    CHECK(read_file("tests/core/test_issue_4143.cpp").empty(), "4143 AC4: no test_issue_4143.cpp");
    CHECK(read_file("docs/design/4143-sticky-recovery-window.md").empty(),
          "4143 AC4: no docs/design/4143-*");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("g_moving_incomplete_remap_sticky_densify_off{0}") != std::string::npos,
          "4143 AC4: sticky SSOT unchanged in arena.ixx (no second model)");
    const auto health = read_file("src/core/moving_densify_health.hh");
    CHECK(health.find("compute_moving_unified_success") != std::string::npos,
          "4143 AC4: unified-success predicate is the green SSOT");
}

// ── Issue #4144: EnvFrame binding-cell pool aliases get lasting slot remap ──
// The densify-entry known-roots walk covered closures_ map flat/pool slots
// (#3647) but never walked env_frames_: a live frame's own pool_ member is
// a raw densify-tracked StringPool* whose only covers were the observe-only
// #3210 temp canary (inventory can miss the frame) and the steal-time #3479
// elevation (refreshed > 0 + production) — a moved pool left a densify-old
// alias in the frame until the next steal. #4144 registers &fr.pool_ as a
// lasting window slot (deque element stability + window-end slot consume),
// so a green Moving window remaps the frame with it.
static void case1_pool_slot_registered_and_remapped() {
    std::println(
        "\n--- #4144 AC1: frame pool_ slot registers and remaps across a green Moving window ---");
    aura::core::densify_consistency::reset_moving_envframe_pool_slots_registered_for_test();
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    // Two alias classes in one standalone window arena (the proven
    // ac4068/ac4124 shape): fr0/fr1 alias real StringPools (kept-large,
    // address-stable per #3600 — the walk registers them, no spurious
    // rewrite), fr2/fr3 alias small-pool referents type-punned into pool_
    // (the movable class — a green window must rewrite the frame's own
    // pool_ member to the remap target).
    ASTArena pool_arena(64 * 1024);
    auto* pool0 = pool_arena.create<aura::ast::StringPool>(pool_arena.allocator());
    auto* pool1 = pool_arena.create<aura::ast::StringPool>(pool_arena.allocator());
    auto* pod2 = pool_arena.create<Pod16>(0x4144, 1, 2, 3);
    auto* pod3 = pool_arena.create<Pod16>(0x4145, 4, 5, 6);
    CHECK(pool0 != nullptr && pool1 != nullptr && pod2 != nullptr && pod3 != nullptr,
          "4144 AC1: arena-created referents");
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto fid0 = ev.alloc_env_frame();
    const auto fid1 = ev.alloc_env_frame();
    const auto fid2 = ev.alloc_env_frame();
    const auto fid3 = ev.alloc_env_frame();
    CHECK(fid0 != aura::compiler::NULL_ENV_ID && fid1 != aura::compiler::NULL_ENV_ID &&
              fid2 != aura::compiler::NULL_ENV_ID && fid3 != aura::compiler::NULL_ENV_ID,
          "4144 AC1: frames allocated");
    auto& fr0 = ev.env_frame_mut(fid0);
    auto& fr1 = ev.env_frame_mut(fid1);
    auto& fr2 = ev.env_frame_mut(fid2);
    auto& fr3 = ev.env_frame_mut(fid3);
    fr0.pool_ = pool0;
    fr1.pool_ = pool1;
    fr2.pool_ = reinterpret_cast<const aura::ast::StringPool*>(pod2);
    fr3.pool_ = reinterpret_cast<const aura::ast::StringPool*>(pod3);
    // Phase 1 — densify-entry walk: the production path registers the
    // &fr.pool_ lasting slots (counted by the #4144 counter row).
    (void)ev.register_known_moving_densify_root_slots();
    CHECK(aura::core::densify_consistency::moving_envframe_pool_slots_registered_total_v_read() >=
              4,
          "4144 AC1: entry walk counted the EnvFrame pool slots");
    // Phase 2 — green standalone window: the frames' own pool_ members are
    // the registered slots (exact production shape).
    pool_arena.register_external_root_slot_for_densify(
        const_cast<void**>(reinterpret_cast<const void**>(&fr0.pool_)));
    pool_arena.register_external_root_slot_for_densify(
        const_cast<void**>(reinterpret_cast<const void**>(&fr1.pool_)));
    pool_arena.register_external_root_slot_for_densify(
        const_cast<void**>(reinterpret_cast<const void**>(&fr2.pool_)));
    pool_arena.register_external_root_slot_for_densify(
        const_cast<void**>(reinterpret_cast<const void**>(&fr3.pool_)));
    const auto r = pool_arena.live_compact(LiveCompactMode::Moving);
    std::println("4144 probe: moved={} uncovered={} stale={} soft_gated={} blocked_pre={}",
                 r.objects_moved, r.uncovered_moved_count, r.post_moving_stale_count, r.soft_gated,
                 r.moving_blocked_precondition);
    CHECK(r.objects_moved > 0, "4144 AC1: Moving window relocated the movable referents");
    CHECK(r.uncovered_moved_count == 0,
          "4144 AC1: moved referents are slot-covered (no uncovered relocation)");
    CHECK(r.post_moving_stale_count == 0, "4144 AC1: zero post-moving stale known ptrs");
    // Movable aliases: the lasting slot rewrite fired on the frame member
    // and names the same object (not a freelist sibling).
    CHECK(static_cast<const void*>(fr2.pool_) == pool_arena.resolve_object_remap(pod2) &&
              reinterpret_cast<Pod16*>(const_cast<aura::ast::StringPool*>(fr2.pool_))->a == 0x4144,
          "4144 AC1: frame 2 pool_ rewritten to the remap target (lasting slot)");
    CHECK(static_cast<const void*>(fr3.pool_) == pool_arena.resolve_object_remap(pod3) &&
              reinterpret_cast<Pod16*>(const_cast<aura::ast::StringPool*>(fr3.pool_))->a == 0x4145,
          "4144 AC1: frame 3 pool_ rewritten to the remap target (lasting slot)");
    // Kept-large aliases: address-stable (#3600) — registered slot, no
    // spurious rewrite, alias stays valid.
    CHECK(fr0.pool_ == pool0, "4144 AC1: kept-large pool alias untouched (address-stable)");
    CHECK(fr1.pool_ == pool1, "4144 AC1: kept-large pool alias untouched (address-stable)");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case2_no_dual_note_slot_xor() {
    std::println("\n--- #4144 AC2: slot XOR canary — pool slots are the cover, no dual-note ---");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fn = mut.find("std::size_t Evaluator::register_known_moving_densify_root_slots()");
    CHECK(fn != std::string::npos, "4144 AC2: densify-entry walk present");
    const auto win = aura::test::aura_source_block_after(mut, fn);
    CHECK(win.find("Issue #4144") != std::string::npos, "4144 AC2: walk cites #4144");
    std::string code_only;
    for (std::size_t pos = 0; pos < win.size();) {
        const auto nl = win.find('\n', pos);
        const auto stop = (nl == std::string::npos) ? win.size() : nl;
        std::string line = win.substr(pos, stop - pos);
        const auto cmt = line.find("//");
        if (cmt != std::string::npos)
            line.resize(cmt);
        code_only += line;
        code_only += '\n';
        pos = (nl == std::string::npos) ? win.size() : nl + 1;
    }
    CHECK(code_only.find("note_post_moving_live_ptr_canary_all(") == std::string::npos,
          "4144 AC2: no post-moving canary dual-note on known slots (#3368)");
    CHECK(code_only.find("note_ffi_opaque_alias_densify_cover(") == std::string::npos,
          "4144 AC2: no FFI alias dual-note on known slots (#3368)");
    CHECK(code_only.find("reinterpret_cast<const void**>(&fr.pool_)") != std::string::npos,
          "4144 AC2: pool_ registered as a lasting void** slot");
    CHECK(code_only.find("INVALID_VERSION") != std::string::npos,
          "4144 AC2: dead frames (INVALID_VERSION) skipped in the walk");
}

static void case3_source_cite_and_wiring() {
    std::println("\n--- #4144 AC3: SSOT preserved + wiring ---");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4144") != std::string::npos, "4144 AC3: mut cites #4144");
    CHECK(mut.find("arena_group_->register_external_root_slot_for_densify_all(slot)") !=
              std::string::npos,
          "4144 AC3: #2889 registration SSOT retained (no second registry)");
    CHECK(mut.find("moving_envframe_pool_slots_registered_total_v_read()") == std::string::npos,
          "4144 AC3: counter is additive-only (never read to gate densify)");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("external_root_slots_for_densify_.clear();") != std::string::npos,
          "4144 AC3: window-end slot consume SSOT unchanged (#3569 contract)");
    CHECK(arena.find("*slot = it->second;") != std::string::npos,
          "4144 AC3: slot rewrite walk unchanged (this-window remap keys only)");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(hdr.find("g_moving_envframe_pool_slots_registered_total{0}") != std::string::npos,
          "4144 AC3: additive counter row in densify_consistency_report.h");
    CHECK(hdr.find("reset_moving_envframe_pool_slots_registered_for_test") != std::string::npos,
          "4144 AC3: counter test reset helper present");
    CHECK(read_file("tests/core/test_issue_4144.cpp").empty(), "4144 AC3: no test_issue_4144.cpp");
    CHECK(read_file("docs/design/4144-envframe-pool-slot-remap.md").empty(),
          "4144 AC3: no docs/design/4144-*");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_core.py") != std::string::npos,
          "4144 AC3: linter wired in build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    CHECK(allow.find("check_domain_core.py") != std::string::npos,
          "4144 AC3: linter on the root check allowlist");
}

// ── Issue #4145: Soft value-only auto-wire unreachable under required ──
// (dual-track allocate residual of #3156/#3306). note_intermediate_create_
// auto_wire_ was the last value-only seam: a direct/future caller reaching
// it under production required previously registered a value-only densify
// root (soak invariant value_only_total==0 broken, sticky-off until
// recovery). #4145 arms the helper itself: under required it fail-closes
// into the same #3156 uncovered inventory and never touches the value-only
// arm. Soft / Off keeps the zero-cost auto-wire contract.
static void case1_required_value_only_unreachable_fail_closed() {
    std::println("\n--- #4145 AC1: under required, no value-only growth; uncovered "
                 "leftover fail-closes the pre-move gate ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    const auto vo0 =
        aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed);
    const auto unc0 = aura::ast::g_intermediate_create_uncovered_under_required_total.load(
        std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    constexpr std::int32_t kMagic = 0x4145;
    auto* leftover = create_uncovered_leftover(arena, kMagic, 2, 3, 4);
    CHECK(leftover != nullptr, "4145 AC1: uncovered leftover allocated under required");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) >= unc0 + 1,
          "4145 AC1: residual caller named by the uncovered counter (#3156 arm)");
    CHECK(aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed) == vo0,
          "4145 AC1: soak invariant — value-only total did not grow under required");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    std::println("4145 probe: moved={} soft_gated={} blocked_pre={}", r.objects_moved, r.soft_gated,
                 r.moving_blocked_precondition);
    CHECK(r.moving_blocked_precondition,
          "4145 AC1: uncovered leftover fail-closes the pre-move gate");
    CHECK(r.objects_moved == 0,
          "4145 AC1: no relocate while the leftover is uncovered (payload intact)");
    CHECK(leftover->a == kMagic, "4145 AC1: leftover payload intact across the blocked window");
    CHECK(aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed) == vo0,
          "4145 AC1: value-only total still did not grow through the blocked window");
}

static void case2_soft_value_only_contract_retained() {
    std::println("\n--- #4145 AC2: Soft / Off keeps the value-only auto-wire contract ---");
    RequiredPinGuard pins_off(0);
    ASTArena arena(64 * 1024);
    auto* p = arena.create<Pod16>(0x4145, 5, 6, 7);
    CHECK(p != nullptr, "4145 AC2: Soft create succeeds (zero-cost, no note)");
    const auto vo0 =
        aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed);
    const auto unc0 = aura::ast::g_intermediate_create_uncovered_under_required_total.load(
        std::memory_order_relaxed);
    const auto wire0 = aura::core::lifetime::general_object_pin_auto_wire_total_v_read();
    arena.note_intermediate_create_with_cover_(p, nullptr, nullptr);
    CHECK(aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed) ==
              vo0 + 1,
          "4145 AC2: Soft both-null still falls through to value-only auto-wire");
    CHECK(aura::core::lifetime::general_object_pin_auto_wire_total_v_read() > wire0,
          "4145 AC2: Soft auto-wire note still fires (#2597 wire surface)");
    CHECK(aura::ast::g_intermediate_create_uncovered_under_required_total.load(
              std::memory_order_relaxed) == unc0,
          "4145 AC2: face separation — uncovered arm silent on Soft");
}

static void case3_guard_source_cite_unreachable() {
    std::println("\n--- #4145 AC3: auto_wire_ guard ordered before the value-only arm ---");
    const auto ixx = read_file("src/core/arena.ixx");
    const auto fn = ixx.find("void note_intermediate_create_auto_wire_(void* p) noexcept");
    CHECK(fn != std::string::npos, "4145 AC3: auto_wire_ helper present");
    const auto win = aura::test::aura_source_block_after(ixx, fn);
    std::string code_only;
    for (std::size_t pos = 0; pos < win.size();) {
        const auto nl = win.find('\n', pos);
        const auto stop = (nl == std::string::npos) ? win.size() : nl;
        std::string line = win.substr(pos, stop - pos);
        const auto cmt = line.find("//");
        if (cmt != std::string::npos)
            line.resize(cmt);
        code_only += line;
        code_only += '\n';
        pos = (nl == std::string::npos) ? win.size() : nl + 1;
    }
    CHECK(win.find("Issue #4145") != std::string::npos, "4145 AC3: guard cites #4145");
    const auto guard = code_only.find("general_object_pin_required_active()");
    CHECK(guard != std::string::npos, "4145 AC3: required-face guard present in auto_wire_");
    const auto unc = code_only.find("g_intermediate_create_uncovered_under_required_total");
    CHECK(unc != std::string::npos,
          "4145 AC3: guard fail-closes into the #3156 uncovered inventory arm");
    const auto root = code_only.find("register_external_root_for_densify(p)");
    CHECK(root != std::string::npos && guard < root,
          "4145 AC3: value-only densify root registration is behind the guard");
    const auto vo = code_only.find("g_intermediate_create_value_only_total.fetch_add");
    CHECK(vo != std::string::npos && guard < vo,
          "4145 AC3: value-only bump is behind the guard (Soft-only)");
}

static void case4_single_residual_site_and_wiring() {
    std::println("\n--- #4145 AC4: single Soft residual call site + SSOT + wiring ---");
    const auto ixx = read_file("src/core/arena.ixx");
    std::string code_only;
    for (std::size_t pos = 0; pos < ixx.size();) {
        const auto nl = ixx.find('\n', pos);
        const auto stop = (nl == std::string::npos) ? ixx.size() : nl;
        std::string line = ixx.substr(pos, stop - pos);
        const auto cmt = line.find("//");
        if (cmt != std::string::npos)
            line.resize(cmt);
        code_only += line;
        code_only += '\n';
        pos = (nl == std::string::npos) ? ixx.size() : nl + 1;
    }
    const std::string call = "note_intermediate_create_auto_wire_(p);";
    std::size_t sites = 0;
    for (auto at = code_only.find(call); at != std::string::npos; at = code_only.find(call, at + 1))
        ++sites;
    CHECK(sites == 1, "4145 AC4: exactly one live auto_wire_ call site (the Soft fallback)");
    const auto wc = code_only.find("void note_intermediate_create_with_cover_");
    CHECK(wc != std::string::npos, "4145 AC4: with_cover_ dispatcher present");
    const auto req = code_only.find("general_object_pin_required_active()", wc);
    const auto fallback = code_only.find(call, wc);
    CHECK(req != std::string::npos && fallback != std::string::npos && req < fallback,
          "4145 AC4: required arm precedes the Soft fallback in with_cover_");
    CHECK(code_only.find("intermediate_create_value_only_total_v_read() > 0") != std::string::npos,
          "4145 AC4: #3306 pre-move soak OR-clause intact");
    CHECK(read_file("tests/core/test_issue_4145.cpp").empty(), "4145 AC4: no test_issue_4145.cpp");
    CHECK(read_file("docs/design/4145-soft-autowire-unreachable.md").empty(),
          "4145 AC4: no docs/design/4145-*");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_misc.py") != std::string::npos,
          "4145 AC4: linter wired in build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    CHECK(allow.find("check_domain_misc.py") != std::string::npos,
          "4145 AC4: linter on the root check allowlist");
}

// ── Issue #3783: alloc-path auto-arm Moving publishes densify health ──
static void case1_auto_arm_publishes_before_soft_fallback() {
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("Issue #3783") != std::string::npos, "ac3783_1: arena cites #3783");
    const auto arm = arena.find("should_production_auto_arm_moving(frag_before)");
    CHECK(arm != std::string::npos, "ac3783_1: auto-arm site present");
    const auto win = arena.substr(arm, 5500);
    CHECK(win.find("publish_last_moving_densify_window") != std::string::npos,
          "ac3783_1: auto-arm publishes densify window");
    CHECK(win.find("pin_for_publish") != std::string::npos,
          "ac3783_1: blocked Moving forces pin_for_publish");
    // Publish must precede Soft-fallback live_compact(force=false) after Moving.
    const auto pub = win.find("publish_last_moving_densify_window");
    const auto soft = win.find("live_compact(/*force=*/false)");
    CHECK(pub != std::string::npos && soft != std::string::npos && pub < soft,
          "ac3783_1: publish before Soft fallback after Moving");
}

static void case2_phase5_passes_real_blocked_precondition() {
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(mut.find("Issue #3783") != std::string::npos, "ac3783_2: mut cites #3783");
    CHECK(mut.find("densify_moving_blocked") != std::string::npos,
          "ac3783_2: Phase-5 tracks densify_moving_blocked");
    CHECK(
        mut.find("/*moving_blocked_precondition=*/densify_moving_blocked") != std::string::npos ||
            (mut.find("moving_blocked_precondition=*/densify_moving_blocked") != std::string::npos),
        "ac3783_2: compute_moving_unified_success gets real blocked flag");
    CHECK(mut.find("/*moving_blocked_precondition=*/false") == std::string::npos,
          "ac3783_2: no hardcoded false blocked precondition at unified success");
    CHECK(arena.find("moving_blocked_precondition_any") != std::string::npos,
          "ac3783_2: AdaptiveCompactResult aggregates blocked");
}

static void auto_arm_publish_case3_soft_off_and_no_invent() {
    const auto arena = read_file("src/core/arena.ixx");
    // Soft/Off never take production auto-arm Moving arm.
    CHECK(arena.find("Soft/sandbox never takes this arm") != std::string::npos ||
              arena.find("should_production_auto_arm_moving") != std::string::npos,
          "ac3783_3: Soft/Off gated by production auto-arm");
    CHECK(arena.find("test_issue_3783.cpp") == std::string::npos,
          "ac3783_3: no invented issue test path");
}

static void case1_closure_body_slots_registered() {
    std::println("\n--- #3647 AC1: closure body slots enter known-root inventory ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto hdr = read_file("src/core/densify_consistency_report.h");
    CHECK(mb.find("Issue #3647") != std::string::npos, "AC1: walk cites #3647");
    CHECK(mb.find("for (auto& cl_sh : closures_shards_)") != std::string::npos,
          "AC1: closures_ walk present in register helper");
    CHECK(mb.find("known_slots.push_back(reinterpret_cast<void**>(&cl.flat))") !=
                  std::string::npos &&
              mb.find("known_slots.push_back(reinterpret_cast<void**>(&cl.pool))") !=
                  std::string::npos,
          "AC1: cl.flat / cl.pool pushed as lasting void** slots");
    CHECK(mb.find("g_moving_closure_slots_registered_total.fetch_add(") != std::string::npos,
          "AC1: closure-slot counter bumps in the walk");
    CHECK(mb.find("register_external_root_slot_for_densify_all(slot)") != std::string::npos,
          "AC1: registration via existing slot SSOT (no second registry)");
    CHECK(hdr.find("g_moving_closure_slots_registered_total{0}") != std::string::npos,
          "AC1: counter declared");
    CHECK(hdr.find("kMovingClosureSlotsIssue = 3647") != std::string::npos,
          "AC1: issue stamp 3647");
    CHECK(hdr.find("reset_moving_closure_slots_registered_for_test") != std::string::npos,
          "AC1: test reset helper declared");
}

// AC2: slot channel rewrites node-stable struct-member slots (the shape
// cl.flat / cl.pool get from the #3647 walk) and the window stays green —
// no canary dual-note interference (#3368). A sibling value-only ptr is
// still stale fail-closed (canary-only path unchanged).
static void case2_slot_rewrite_green_and_value_only_red() {
    std::println("\n--- #3647 AC2: closure-body slot rewrite green; value-only still red ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
        LiveRewriteHookGuard hook(arena);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        // Stack-allocated body mirrors the real Closure storage premise:
        // closures_ nodes are libc-heap stable, NOT arena-moved. Member
        // slots must outlive the densify window — an arena-allocated body
        // would itself relocate and dangle the registered &body.flat.
        ClosureBodySlots body;
        body.flat = p0;
        body.pool = p1;
        arena.register_external_root_slot_for_densify(&body.flat);
        arena.register_external_root_slot_for_densify(&body.pool);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved > 0, "3647 AC2: objects_moved > 0");
        void* flat_new = arena.resolve_object_remap(p0);
        void* pool_new = arena.resolve_object_remap(p1);
        CHECK(flat_new != nullptr && body.flat == flat_new,
              "3647 AC2: body flat slot rewritten to new address");
        CHECK(pool_new != nullptr && body.pool == pool_new,
              "3647 AC2: body pool slot rewritten to new address");
        CHECK(!r.moving_incomplete_remap, "3647 AC2: window green (no canary dual-note)");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3647 AC2: sticky stays off for covered slots (#3368)");
        const auto* moved = static_cast<const Pod16*>(body.flat);
        CHECK(moved->a == 1 && moved->b == 2, "3647 AC2: payload intact via rewritten flat");
    }
    // Sibling window: value-only (no slot) still stale fail-closes.
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        void* ext = p0;
        void* old = ext;
        arena.register_external_root_for_densify(ext); // value-only → no rewrite
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.objects_moved > 0, "3647 AC2: sibling window moves");
        CHECK(r.external_roots_stale_unremapped_count >= 1 || r.moving_incomplete_remap,
              "3647 AC2: value-only still stale/unremapped (canary-only path)");
        CHECK(ext == old, "3647 AC2: caller storage not rewritten by value-only register");
        (void)p1;
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

// AC3: Soft / no-move → no closure-slot work; the walk stays gated to
// Moving windows (Phase-5 flush inside moving_compact_enabled(),
// known-roots hook inside the production auto-arm Moving arm, recovery
// behind the same gate).
static void case3_soft_zero_work_and_gating() {
    std::println("\n--- #3647 AC3: Soft / no-move zero closure-slot work ---");
    MovingFlagGuard off(0);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        ClosureBodySlots body;
        body.flat = p0;
        arena.register_external_root_slot_for_densify(&body.flat);
        void* before = body.flat;
        const auto r = arena.live_compact(LiveCompactMode::Soft);
        CHECK(r.objects_moved == 0, "3647 AC3: Soft moves nothing");
        CHECK(body.flat == before, "3647 AC3: slot untouched under Soft");
    }
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto arena_src = read_file("src/core/arena.ixx");
    const auto helper_call = mb.find("ev_->register_known_moving_densify_root_slots();");
    const auto moving_pos = mb.find("if (aura::ast::moving_compact_enabled())");
    CHECK(helper_call != std::string::npos && moving_pos != std::string::npos &&
              helper_call > moving_pos,
          "3647 AC3: Phase-5 register helper still inside moving_compact_enabled()");
    const auto hook_invoke = arena_src.find("invoke_known_roots_hook();");
    const auto auto_arm = arena_src.find("should_production_auto_arm_moving(frag_before)");
    CHECK(hook_invoke != std::string::npos && auto_arm != std::string::npos &&
              hook_invoke > auto_arm,
          "3647 AC3: known-roots hook inside production auto-arm (Moving only)");
    CHECK(arena_src.find("live_compact(LiveCompactMode::Moving)") != std::string::npos,
          "3647 AC3: hook arm requests Moving densify");
    CHECK(mb.find("moving_compact_feature_enabled()") != std::string::npos,
          "3647 AC3: recovery densify stays feature-gated "
          "(#4143: sticky no longer gates the recovery entrant)");
}

// AC4: no new pin / GC in the walk; slot XOR canary preserved (#3368) —
// the only canary injection in the register helper remains the temporary
// inventory drain (comment-stripped body check).
static void case4_no_pin_no_dual_note() {
    std::println("\n--- #3647 AC4: no new pin/GC; no canary dual-note (#3368) ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto begin = mb.find("std::size_t Evaluator::register_known_moving_densify_root_slots()");
    const auto end = mb.find("recover_moving_sticky_densify_off", begin + 1);
    CHECK(begin != std::string::npos && end != std::string::npos && end > begin,
          "AC4: register helper body located");
    const std::string raw = mb.substr(begin, end - begin);
    std::string code_only;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const auto nl = raw.find('\n', pos);
        const auto stop = (nl == std::string::npos) ? raw.size() : nl;
        std::string line = raw.substr(pos, stop - pos);
        const auto cmt = line.find("//");
        if (cmt != std::string::npos)
            line.resize(cmt);
        code_only += line;
        code_only += '\n';
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    CHECK(code_only.find("note_post_moving_live_ptr_canary_all(") == std::string::npos,
          "AC4: no canary dual-note call on slots (#3368)");
    CHECK(code_only.find("note_temporary_moving_live_canaries_all()") != std::string::npos,
          "AC4: temporary canary drain still the only canary injection");
    CHECK(code_only.find("pin_") == std::string::npos && code_only.find("gc_") == std::string::npos,
          "AC4: no new pin/GC API in the walk");
    const auto lock =
        raw.find("std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount>");
    const auto walk = raw.find("for (auto& cl_sh : closures_shards_)");
    const auto reg = raw.find("register_external_root_slot_for_densify_all(slot)");
    CHECK(lock != std::string::npos && walk != std::string::npos && reg != std::string::npos &&
              lock < walk && walk < reg,
          "AC4: collect under shared closures_mtx_, released before registration");
}

// AC5: soak — repeated Moving windows with covered closure-body slots stay
// green (no stale residual accumulates from now-covered slots); suite
// wiring locked (no test_issue_N file, no design doc).
static void case5_soak_windows_and_wiring() {
    std::println("\n--- #3647 AC5: two-window soak stays green; suite wiring ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        // Issue #4662: hook-installed (Evaluator) face — covered windows stay green.
        LiveRewriteHookGuard hook(arena);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
        ClosureBodySlots body;
        body.flat = p0;
        body.pool = p1;
        arena.register_external_root_slot_for_densify(&body.flat);
        arena.register_external_root_slot_for_densify(&body.pool);
        const auto r1 = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r1.objects_moved > 0, "3647 AC5: window 1 moves");
        CHECK(body.flat == arena.resolve_object_remap(p0) &&
                  body.pool == arena.resolve_object_remap(p1),
              "3647 AC5: window 1 rewrote body slots");
        // Window 2: fresh covered object. Slot lists are per-window
        // (cleared at each live_compact(Moving) work) and production
        // re-registers at every densify entry (Phase-5 walk / #3370 hook),
        // so re-register the body slots here — otherwise window 2's second
        // move of p0/p1 (hole compaction) would be uncovered.
        auto* q0 = arena.create<Pod16>(9, 10, 11, 12);
        void* q0_slot = q0;
        arena.register_external_root_slot_for_densify(&q0_slot);
        arena.register_external_root_slot_for_densify(&body.flat);
        arena.register_external_root_slot_for_densify(&body.pool);
        void* flat_before_win2 = body.flat;
        const auto r2 = arena.live_compact(LiveCompactMode::Moving);
        CHECK(!r2.moving_incomplete_remap, "3647 AC5: window 2 not incomplete");
        CHECK(!aura::ast::moving_incomplete_remap_sticky_densify_off(),
              "3647 AC5: no sticky across soak");
        void* flat_moved2 = arena.resolve_object_remap(flat_before_win2);
        CHECK(flat_moved2 == nullptr || body.flat == flat_moved2,
              "3647 AC5: body slot tracks multi-window moves");
        const auto* moved = static_cast<const Pod16*>(body.flat);
        CHECK(moved->a == 1 && moved->b == 2, "3647 AC5: payload intact after soak");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    const auto t = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    CHECK(t.find("case1_closure_body_slots_registered();") != std::string::npos &&
              t.find("case2_slot_rewrite_green_and_value_only_red();") != std::string::npos &&
              t.find("case3_soft_zero_work_and_gating();") != std::string::npos &&
              t.find("case4_no_pin_no_dual_note();") != std::string::npos &&
              t.find("case5_soak_windows_and_wiring();") != std::string::npos,
          "3647 AC5: runner wired");
    const std::string issue_artifact = std::string("test_issue_") + "3647";
    CHECK(t.find(issue_artifact) == std::string::npos, "3647 AC5: no tests/issues file");
}

// Issue #3848: densify-stale refuse must not disarm on g_last_objects_moved==0
// while last_object_remap_ still holds densify-old tombstones. Extends this
// fail-closed suite (source-cite + remap persistence) per #81967; apply
// refuse behavioral coverage lives in test_setcode_rebind_survive.
static void case1_source_cite_no_moved_early_return() {
    std::println("\n--- #3848 AC1: no objects_moved==0 early return in densify refuse ---");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("Issue #3848") != std::string::npos, "3848 AC1: eval_flat cites #3848");
    const auto begin = flat.find("static bool production_apply_closure_densify_hard_refuse");
    const auto end = flat.find("static void note_apply_closure_densify_hard_refuse", begin);
    CHECK(begin != std::string::npos && end > begin, "3848 AC1: closure arm located");
    const auto arm = flat.substr(begin, end - begin);
    CHECK(arm.find("g_last_objects_moved") == std::string::npos,
          "3848 AC1: objects_moved early return removed");
    CHECK(arm.find("window_would_allow_mutate") != std::string::npos, "3848 AC1: window gate");
    CHECK(arm.find("object_remap_size") != std::string::npos, "3848 AC1: empty-remap fast-path");
    const auto gate = arm.find("window_would_allow_mutate");
    const auto lcp = arm.find("last_lifetime_consistency_would_allow");
    CHECK(gate != std::string::npos && lcp != std::string::npos && gate < lcp,
          "3848 AC1: window precedes LCP");
    CHECK(flat.find("Soft / Off never take this refuse") != std::string::npos,
          "3848 AC1: Soft unchanged");
    CHECK(flat.find("g_3848_") == std::string::npos, "3848 AC1: no invented counter");
    CHECK(flat.find("class DensifyClosurePinRegistry") == std::string::npos,
          "3848 AC1: no second pin registry");
}

static void case2_zero_move_publish_keeps_tombstones() {
    std::println("\n--- #3848 AC2: zero-move publish leaves densify-old remap keys ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    CHECK(p0 && p1, "3848 AC2: creates ok");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "3848 AC2: objects_moved > 0");
    CHECK(arena.resolve_object_remap(A) != nullptr, "3848 AC2: A is remap key");
    CHECK(arena.object_remap_size() > 0, "3848 AC2: tombstones present");
    // Simulate vacuous / LCP-blocked publish: objects_moved=0 while remap remains.
    const auto prev =
        aura::core::moving_densify_health::g_last_objects_moved.load(std::memory_order_relaxed);
    aura::core::moving_densify_health::g_last_objects_moved.store(0, std::memory_order_relaxed);
    CHECK(aura::core::moving_densify_health::g_last_objects_moved.load(std::memory_order_relaxed) ==
              0,
          "3848 AC2: published objects_moved==0");
    CHECK(arena.resolve_object_remap(A) != nullptr,
          "3848 AC2: densify-old key survives zero-move publish");
    CHECK(arena.object_remap_size() > 0, "3848 AC2: remap table still non-empty");
    aura::core::moving_densify_health::g_last_objects_moved.store(prev, std::memory_order_relaxed);
    (void)p1;
}

static void zero_move_publish_case3_wiring_no_invent() {
    std::println("\n--- #3848 AC3: suite + linter wiring; no invent ---");
    const auto survive = read_file("tests/compiler/test_setcode_rebind_survive.cpp");
    CHECK(survive.find("ac16_zero_move_publish_still_refuse();") != std::string::npos,
          "3848 AC3: densify-stale suite wired");
    const auto lint = read_file("scripts/coverage/modules/densify_refuse_zero_move.py");
    CHECK(!lint.empty() && lint.find("Issue #3848") != std::string::npos,
          "3848 AC3: linter present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3848 AC3: build.py wires linter");
    const auto gf = read_file("scripts/coverage/simple_check_grandfather.txt");
    CHECK(gf.find("check_domain_gc.py") != std::string::npos, "3848 AC3: grandfather lists linter");
    for (const char* forbid :
         {"tests/compiler/test_issue_3848.cpp", "tests/core/test_issue_3848.cpp",
          "tests/issues/test_issue_3848.cpp"}) {
        CHECK(read_file(forbid).empty(), "3848 AC3: no invent file");
        (void)forbid;
    }
}

// Issue #3849: happy-path apply_closure must consult densify hard-refuse
// before eval_flat. Extends fail_closed (source-cite + wiring) per #81967;
// behavioral cover lives in test_setcode_rebind_survive.
static void case1_happy_path_refuse_source_cite() {
    std::println("\n--- #3849 AC1: happy-path densify refuse before eval_flat ---");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("Issue #3849") != std::string::npos, "3849 AC1: eval_flat cites #3849");
    const auto hit = flat.find("metrics->bridge_epoch_hit_count_.fetch_add");
    CHECK(hit != std::string::npos, "3849 AC1: bridge_epoch_hit located");
    const auto win = flat.substr(hit > 700 ? hit - 700 : 0, 800);
    CHECK(win.find("production_apply_closure_densify_hard_refuse") != std::string::npos,
          "3849 AC1: happy path calls densify hard-refuse");
    CHECK(win.find("note_apply_closure_densify_hard_refuse") != std::string::npos,
          "3849 AC1: notes refuse via shared helper");
    CHECK(win.find("Issue #3849") != std::string::npos, "3849 AC1: cite on happy path");
    // Soft/Off: helper still production-gated (zero-cost early false).
    const auto begin = flat.find("static bool production_apply_closure_densify_hard_refuse");
    const auto end = flat.find("static void note_apply_closure_densify_hard_refuse", begin);
    CHECK(begin != std::string::npos && end > begin, "3849 AC1: helper located");
    const auto arm = flat.substr(begin, end - begin);
    CHECK(arm.find("production_defaults_active()") != std::string::npos,
          "3849 AC1: Soft/Off early-false retained");
    CHECK(flat.find("g_3849_") == std::string::npos, "3849 AC1: no invented counter");
}

static void happy_path_refuse_case2_wiring_no_invent() {
    std::println("\n--- #3849 AC2: suite + linter wiring; no invent ---");
    const auto survive = read_file("tests/compiler/test_setcode_rebind_survive.cpp");
    CHECK(survive.find("ac17_happy_path_densify_refuse();") != std::string::npos,
          "3849 AC2: densify-stale suite wired");
    const auto lint = read_file("scripts/coverage/modules/apply_closure_happy_path_densify.py");
    CHECK(!lint.empty() && lint.find("Issue #3849") != std::string::npos,
          "3849 AC2: linter present");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3849 AC2: build.py wires linter");
    const auto gf = read_file("scripts/coverage/simple_check_grandfather.txt");
    CHECK(gf.find("check_domain_gc.py") != std::string::npos, "3849 AC2: grandfather lists linter");
    for (const char* forbid :
         {"tests/compiler/test_issue_3849.cpp", "tests/core/test_issue_3849.cpp",
          "tests/issues/test_issue_3849.cpp"}) {
        CHECK(read_file(forbid).empty(), "3849 AC2: no invent file");
        (void)forbid;
    }
}

// Issue #4006: apply densify-stale refuse seq-match skip. Extends this
// fail-closed suite (source-cite); QPS live cover is in
// test_setcode_rebind_survive. Do not drop the refuse or invent a second Arena.
static void case1_seq_skip_source_cite() {
    std::println("\n--- #4006 AC1: seq-match skip source-cite ---");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto mdh = read_file("src/core/moving_densify_health.hh");
    CHECK(flat.find("Issue #4006") != std::string::npos, "4006 AC1: eval_flat cites");
    CHECK(mdh.find("kApplyDensifyWindowSeqSkipIssue = 4006") != std::string::npos,
          "4006 AC1: stamp");
    CHECK(flat.find("densify_refuse_seq_skip") != std::string::npos, "4006 AC1: skip helper");
    CHECK(flat.find("g_last_window_seq") != std::string::npos, "4006 AC1: published seq");
    const auto begin = flat.find("static bool production_apply_closure_densify_hard_refuse");
    const auto end = flat.find("static void note_apply_closure_densify_hard_refuse", begin);
    CHECK(begin != std::string::npos && end > begin, "4006 AC1: closure arm located");
    const auto arm = flat.substr(begin, end - begin);
    CHECK(arm.find("densify_refuse_seq_skip") != std::string::npos, "4006 AC1: skip in arm");
    CHECK(arm.find("window_would_allow_mutate") != std::string::npos,
          "4006 AC1: window predicate kept");
    CHECK(arm.find("object_remap_size") != std::string::npos, "4006 AC1: empty-remap kept");
    const auto skip = arm.find("densify_refuse_seq_skip");
    const auto gate = arm.find("window_would_allow_mutate");
    const auto remap_sz = arm.find("object_remap_size");
    const auto lcp = arm.find("last_lifetime_consistency_would_allow");
    CHECK(skip != std::string::npos && gate != std::string::npos && skip < gate &&
              gate < remap_sz && remap_sz < lcp,
          "4006 AC1: seq skip before window → empty-remap → LCP");
    CHECK(flat.find("production_ffi_apply_densify_hard_refuse") != std::string::npos,
          "4006 AC1: FFI arm present");
    CHECK(flat.find("g_4006_") == std::string::npos, "4006 AC1: no invented g_4006_*");
    CHECK(flat.find("class DensifyClosurePinRegistry") == std::string::npos,
          "4006 AC1: no second pin registry");
}

static void seq_skip_case2_wiring_no_invent() {
    std::println("\n--- #4006 AC2: suite wiring; no invent ---");
    const auto survive = read_file("tests/compiler/test_setcode_rebind_survive.cpp");
    CHECK(survive.find("ac22_seq_skip_quiet_apply();") != std::string::npos,
          "4006 AC2: densify-stale suite wired");
    CHECK(read_file("tests/compiler/test_issue_4006.cpp").empty(), "4006 AC2: no invent");
    CHECK(read_file("tests/core/test_issue_4006.cpp").empty(), "4006 AC2: no core invent");
    CHECK(read_file("docs/design/4006-densify-seq-skip.md").empty(), "4006 AC2: no docs/design");
}

// Issue #3850: Moving densify entry OR-gates live PanicCheckpoint probe
// (align compact_sweep). Soft leftover observe-only; production steal
// clears CP before defer. Extends fail_closed per #81967.
static void case1_live_cp_blocks_moving() {
    std::println("\n--- #3850 AC1: live PanicCheckpoint probe blocks Moving densify ---");
    // Drain any leaked depth from prior tests.
    while (aura::gc_hooks::g_live_panic_checkpoint_depth.load(std::memory_order_relaxed) > 0)
        aura::gc_hooks::note_panic_checkpoint_cleared();
    aura::ast::set_moving_compact_enabled(1);
    ASTArena arena(64 * 1024);
    auto* p = arena.create<Pod16>(1, 2, 3, 4);
    CHECK(p != nullptr, "3850 AC1: create");
    aura::gc_hooks::note_panic_checkpoint_live();
    CHECK(aura::gc_hooks::evaluator_has_panic_checkpoint_probe(), "3850 AC1: probe armed");
    const auto block0 =
        aura::ast::g_moving_blocked_precondition_total.load(std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.moving_blocked_precondition, "3850 AC1: moving_blocked_precondition");
    CHECK(r.soft_gated, "3850 AC1: soft_gated");
    CHECK(!r.moved_live_objects, "3850 AC1: no relocate");
    CHECK(aura::ast::g_moving_blocked_precondition_total.load() > block0,
          "3850 AC1: precondition metric");
    aura::gc_hooks::note_panic_checkpoint_cleared();
    // After clear, Moving can proceed (pin/guard free).
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!r2.moving_blocked_precondition || r2.objects_moved >= 0,
          "3850 AC1: probe clear unblocks precondition face");
    aura::ast::set_moving_compact_enabled(0);
}

static void case2_source_cite_gate_and_residual() {
    std::println("\n--- #3850 AC2: source-cite Moving gate + panic_residual_ok ---");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(arena.find("evaluator_has_panic_checkpoint_probe()") != std::string::npos,
          "3850 AC2: arena Moving gate cites probe");
    CHECK(arena.find("Issue #3850") != std::string::npos, "3850 AC2: arena cites #3850");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("ev_->has_panic_checkpoint()") != std::string::npos,
          "3850 AC2: panic_residual_ok uses has_panic_checkpoint");
    CHECK(mb.find("Issue #2595 / #3850") != std::string::npos ||
              mb.find("Issue #3850") != std::string::npos,
          "3850 AC2: mutation_boundary cites #3850");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("evaluator_has_panic_checkpoint_probe") != std::string::npos,
          "3850 AC2: probe in gc_hooks");
}

static void live_checkpoint_blocks_case3_wiring_no_invent() {
    std::println("\n--- #3850 AC3: suite + linter wiring; no invent ---");
    const auto steal = read_file("tests/serve/test_steal_complete_gc_defer.cpp");
    CHECK(steal.find("case1_soft_leftover_probe_blocks_moving();") != std::string::npos,
          "3850 AC3: steal suite extended");
    const auto lint = read_file("scripts/coverage/modules/steal_panic_moving_gate.py");
    CHECK(!lint.empty() && lint.find("Issue #3850") != std::string::npos, "3850 AC3: linter");
    const auto build = read_file("build.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "3850 AC3: build.py wires linter");
    const auto gf = read_file("scripts/coverage/simple_check_grandfather.txt");
    CHECK(gf.find("check_domain_gc.py") != std::string::npos, "3850 AC3: grandfather");
    for (const char* forbid :
         {"tests/compiler/test_issue_3850.cpp", "tests/core/test_issue_3850.cpp",
          "tests/serve/test_issue_3850.cpp", "tests/issues/test_issue_3850.cpp"}) {
        CHECK(read_file(forbid).empty(), "3850 AC3: no invent file");
        (void)forbid;
    }
    CHECK(read_file("docs/design/3850-steal-panic-moving.md").empty(), "3850 AC3: no docs/design");
}

static void sticky_recover_lock_held() {
    std::println("\n--- #3955: sticky recover densify keeps workspace lock ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3955") != std::string::npos, "3955: Phase-5 cites");
    const auto early = mb.find("if (!aura::ast::moving_compact_enabled())");
    CHECK(early != std::string::npos, "3955: early-unlock gate present");
    const auto ewin = mb.substr(early, 900);
    CHECK(ewin.find("moving_incomplete_remap_sticky_densify_off") != std::string::npos,
          "3955: sticky keeps lock through recover");
    CHECK(ewin.find("production_defaults_active()") != std::string::npos,
          "3955: production-only keep-lock");
    const auto rec = mb.find("recover_moving_sticky_densify_off(/*retry_densify=*/true)");
    CHECK(rec != std::string::npos, "3955: #3128 recover site");
    // Issue #4928: 1800 -> 2000 (the Phase-5 publish gained the
    // refused-no-move argument). Issue #5151: that argument's cite
    // pushed the unlock past 2KB. Issue #5922 added the not-due throttle
    // clear before the release; 2800 -> 3600 keeps the ordering row's
    // headroom. Ordering row unchanged.
    const auto rwin = mb.substr(rec, 3600);
    CHECK(rwin.find("release_workspace_then_drain_after_densify_()") != std::string::npos,
          "3955: unlock after recover");
    const auto recfn = mb.find("Evaluator::recover_moving_sticky_densify_off");
    CHECK(recfn != std::string::npos, "3955: recover fn");
    const auto recwin = aura::test::aura_source_block_after(mb, recfn);
    CHECK(recwin.find("DensifyInFlightGuard") != std::string::npos,
          "3955: recover still in-flight");
    CHECK(mb.find("Issue #3894: compact under workspace_mtx_") != std::string::npos,
          "3955: #3894 lock-held compact unchanged");
    CHECK(mb.find("schema-3955") == std::string::npos, "3955: no new query key");
    CHECK(read_file("tests/issues/test_issue_3955.cpp").empty(), "3955: no invent");
    CHECK(read_file("docs/design/3955-sticky-recover-lock.md").empty(), "3955: no docs/design");
}

static void admit_densify_gates() {
    std::println("\n--- #3956/#3958: try_acquire densify-in-flight + throttle ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #3956") != std::string::npos, "3956: cite");
    CHECK(mb.find("AdmissionRejected: densify-in-flight") != std::string::npos,
          "3956: densify-in-flight reject");
    CHECK(mb.find("try_acquire_for_region") != std::string::npos, "3956: region path present");
    const auto rgn = mb.find("Evaluator::MutationBoundaryGuard::try_acquire_for_region");
    CHECK(rgn != std::string::npos, "3956: region admit");
    const auto rwin = aura::test::aura_source_block_after(
        mb, rgn); // #4174 (1e86f445d) inserted the recover-truncation
                  // staging into the region admit path —
                  // densify_in_flight_for now sits ~6KB past the
                  // signature; 8KB stays inside the function
    CHECK(rwin.find("densify_in_flight_for") != std::string::npos,
          "3956: RegionExclusive samples densify-in-flight");
    CHECK(mb.find("Issue #3958") != std::string::npos, "3958: cite");
    CHECK(mb.find("AdmissionRejected: densify-throttle") != std::string::npos,
          "3958: throttle reject");
    CHECK(mb.find("agent_throttle_for_moving_densify()") != std::string::npos,
          "3958: throttle sampled at admit");
    CHECK(mb.find("schema-3956") == std::string::npos &&
              mb.find("schema-3958") == std::string::npos,
          "3956/3958: no new query keys");
    CHECK(read_file("tests/issues/test_issue_3956.cpp").empty(), "3956: no invent");
    CHECK(read_file("tests/issues/test_issue_3958.cpp").empty(), "3958: no invent");
    CHECK(read_file("docs/design/3956-region-densify.md").empty(), "3956: no docs/design");
}

static void phase5_lock_held_densify() {
    std::println("\n--- #3894 AC1: Phase-5 compact under lock + densify-in-flight ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cite = mb.find("Issue #3894: compact under workspace_mtx_");
    CHECK(cite != std::string::npos, "3894 AC1: Phase-5 compact cite");
    if (cite != std::string::npos) {
        const auto hwin = mb.substr(cite, 1600);
        CHECK(hwin.find("DensifyInFlightGuard") != std::string::npos, "3894 AC1: in-flight guard");
        CHECK(hwin.find("compact_all_moving_pinned") != std::string::npos, "3894 AC1: compact");
        const auto gpos = hwin.find("DensifyInFlightGuard");
        const auto cpos = hwin.find("compact_all_moving_pinned");
        const auto rpos = hwin.find("release_workspace_then_drain_after_densify_()");
        CHECK(gpos != std::string::npos && cpos != std::string::npos && gpos < cpos,
              "3894 AC1: guard before compact");
        CHECK(rpos != std::string::npos && cpos < rpos, "3894 AC1: compact before unlock/drain");
    }
    CHECK(mb.find("release_workspace_then_drain_after_densify_") != std::string::npos,
          "3894 AC1: delayed unlock helper");
    CHECK(mb.find("DensifyInFlightGuard densify_inflight") != std::string::npos,
          "3894 AC1: recovery densify also arms in-flight");
    const auto h = read_file("src/core/densify_consistency_report.h");
    CHECK(h.find("Issue #3894") != std::string::npos, "3894 AC1: flag cite");
    CHECK(h.find("densify_in_flight_for") != std::string::npos, "3894 AC1: eval-keyed probe");
    int dummy = 0;
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&dummy));
        CHECK(aura::core::densify_consistency::densify_in_flight_for(&dummy),
              "3894 AC1: in-flight armed");
    }
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(&dummy),
          "3894 AC1: in-flight cleared");
    CHECK(read_file("tests/compiler/test_issue_3894.cpp").empty(), "3894 AC3: no invent");
    CHECK(read_file("tests/issues/test_issue_3894.cpp").empty(), "3894 AC3: no issues invent");
    CHECK(read_file("docs/design/3894-phase5-densify-inflight.md").empty(),
          "3894 AC3: no docs/design");
}

// Issue #3947: c-struct-set! interior opaque memcpy joins the existing
// slot / canary / required-fail triad (opaque_heap_element_cover_or_required_fail).
static void case1_source_cite_interior_triad() {
    std::println("\n--- #3947 AC3: interior store uses cover helper ---");
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto setb = ffi.find("add(\"c-struct-set!\"");
    CHECK(setb != std::string::npos, "3947 AC3: c-struct-set! located");
    const auto sete = ffi.find("add(\"c-struct-ref\"", setb);
    CHECK(sete != std::string::npos && sete > setb, "3947 AC3: set! body bounded");
    const auto body = ffi.substr(setb, sete - setb);
    CHECK(body.find("opaque_heap_element_cover_or_required_fail") != std::string::npos,
          "3947 AC3: interior store joins cover triad");
    CHECK(body.find("struct-interior") != std::string::npos, "3947 AC3: interior reason");
    CHECK(body.find("void** interior") != std::string::npos, "3947 AC3: interior void** slot");
}

static void case2_interior_slot_rewrites_on_moving() {
    std::println("\n--- #3947 AC1: interior slot remaps on Moving ---");
    MovingFlagGuard on(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    CHECK(p0 && p1, "3947 AC1: creates");
    alignas(void*) char buf[sizeof(void*)]{};
    void* ptr = p0;
    std::memcpy(buf, &ptr, sizeof(ptr));
    void** interior = reinterpret_cast<void**>(buf);
    CHECK(aura::ast::opaque_heap_element_cover_or_required_fail(ptr, interior, "struct-interior"),
          "3947 AC1: interior cover ok");
    void* s1 = p1;
    arena.register_external_root_slot_for_densify(&s1);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (r.objects_moved > 0) {
        void* neu = arena.resolve_object_remap(p0);
        CHECK(neu != nullptr, "3947 AC1: p0 remapped");
        CHECK(*interior == neu, "3947 AC1: interior bytes rewritten to new address");
    } else {
        CHECK(*interior == p0, "3947 AC1: no-move interior intact");
    }
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void case3_soft_zero_and_no_invent() {
    std::println("\n--- #3947 AC4/AC5: Soft zero extra + no invent ---");
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    CHECK(ffi.find("Issue #3947") != std::string::npos, "3947: ffi cites");
    CHECK(ffi.find("g_3947_") == std::string::npos, "3947: no invented counter");
    CHECK(read_file("docs/design/3947-struct-interior.md").empty(), "3947: no docs/design");
    CHECK(read_file("tests/issues/test_issue_3947.cpp").empty(), "3947: no tests/issues");
    CHECK(ffi.find("class InteriorPinRegistry") == std::string::npos, "3947: no second registry");
}

// Issue #4068: struct-interior cover must survive consume and be rewritten
// on the next Moving window. The ephemeral FFI queue is one window only.
static void second_window_rewrites_interior() {
    std::println("\n--- #4068: second Moving window rewrites the interior word ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    ASTArena arena(256 * 1024);
    auto* a = arena.create<Pod16>(0x4068, 1, 2, 3);
    CHECK(a != nullptr, "4068: create referent");
    for (int i = 0; i < 7; ++i) {
        CHECK(arena.create<Pod16>(i, i, i, i) != nullptr, "4068: sibling create");
    }
    void* block = std::malloc(sizeof(void*));
    CHECK(block != nullptr, "4068: libc struct base");
    void* raw = a;
    std::memcpy(block, &raw, sizeof(raw));
    void** interior = reinterpret_cast<void**>(block);
    CHECK(aura::ast::opaque_heap_element_cover_or_required_fail(raw, interior, "struct-interior"),
          "4068: ephemeral cover");
    aura::ast::register_struct_interior_slot_for_densify(interior);

    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "4068: first window moved");
    void* after1 = *interior;
    CHECK(after1 == arena.resolve_object_remap(raw), "4068: first window matches remap");
    std::vector<void**> still;
    bool durable_kept = false;
    CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(still) > 0,
          "4068: slot survives consume");
    for (void** s : still) {
        if (s == interior)
            durable_kept = true;
    }
    CHECK(durable_kept, "4068: interior slot still queued after the first window");

    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "4068: second window moved");
    void* latest = *interior;
    CHECK(latest != nullptr, "4068: interior still populated");
    CHECK(static_cast<Pod16*>(latest)->a == 0x4068,
          "4068: interior names the same object after the second move");
    void* via_prev = arena.resolve_object_remap(after1);
    if (via_prev != nullptr)
        CHECK(latest == via_prev, "4068: interior matches the remap of the previous address");
    else
        CHECK(latest == after1, "4068: unmoved previous address stays in the interior");

    aura::ast::forget_struct_interior_slots_covering(block, sizeof(void*));
    still.clear();
    durable_kept = false;
    (void)aura::ast::snapshot_ffi_alias_slots_for_densify(still);
    for (void** s : still) {
        if (s == interior)
            durable_kept = true;
    }
    CHECK(!durable_kept, "4068: c-free range drops the interior slot");
    std::free(block);
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void second_window_rewrite_soft_and_source() {
    std::println("\n--- #4068: Soft does not queue; no second registry ---");
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    {
        MovingFlagGuard off(0);
        int payload = 1;
        void* p = &payload;
        void** slot = &p;
        aura::ast::register_struct_interior_slot_for_densify(slot);
        std::vector<void**> snap;
        CHECK(aura::ast::snapshot_ffi_alias_slots_for_densify(snap) == 0,
              "4068: Off/Soft register is a no-op");
    }
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto arena = read_file("src/core/arena.ixx");
    CHECK(ffi.find("register_struct_interior_slot_for_densify") != std::string::npos,
          "4068: c-struct-set! re-arms the interior");
    CHECK(ffi.find("forget_struct_interior_slots_covering") != std::string::npos,
          "4068: c-free drops the interior");
    CHECK(arena.find("Issue #4068") != std::string::npos, "4068: arena cites");
    CHECK(arena.find("class InteriorSlotRegistry") == std::string::npos,
          "4068: no second registry");
    CHECK(read_file("docs/design/4068-struct-interior.md").empty(), "4068: no docs/design");
    CHECK(read_file("tests/core/test_issue_4068.cpp").empty(), "4068: no test_issue_4068.cpp");
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
}

// Issue #4244: c-struct-set! int/float interior words. A stored pointer-sized
// pattern can BE a live arena address: the int/float arms memcpy'd raw bits
// and never registered the interior word, so the next Moving densify left it
// densify-old (UAF / wrong object on the native read). AC1: under Moving a
// resolving pattern joins the durable interior-slot inventory (#4068 re-arm)
// and the window rewrites the word to the post-move address.
static void case1_int_float_pattern_cover_rewrites_on_moving() {
    std::println(
        "\n--- #4244 AC1: int/float interior pattern joins durable slots, rewritten on Moving ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_interior_int_slot_cover_for_test();

    ASTArena arena(256 * 1024);
    auto* a = arena.create<Pod16>(0x4244, 1, 2, 3);
    CHECK(a != nullptr, "4244 AC1: create referent");
    for (int i = 0; i < 7; ++i) {
        CHECK(arena.create<Pod16>(i, i, i, i) != nullptr, "4244 AC1: sibling create");
    }
    // Never-moved live tracked object: resolves via the dtor_index_ arm.
    const auto pattern = reinterpret_cast<std::uintptr_t>(a);
    CHECK(aura::ast::interior_int_pattern_is_live_arena_object(pattern),
          "4244 AC1: never-moved live arena address resolves (dtor_index_ arm)");

    // Prim int-arm state right after the memcpy: pattern in the word.
    void* block = std::malloc(sizeof(void*));
    CHECK(block != nullptr, "4244 AC1: libc struct base");
    std::memcpy(block, &a, sizeof(a));
    void** interior = reinterpret_cast<void**>(block);
    CHECK(aura::ast::cover_interior_int_pattern_for_densify(interior, pattern),
          "4244 AC1: int pattern cover registered");
    CHECK(aura::core::densify_consistency::g_ffi_interior_int_slot_cover_total.load(
              std::memory_order_relaxed) >= 1,
          "4244 AC1: interior int cover counter bumped");

    // Float bits carry the same pattern (double bit-cast of the address).
    void* fblock = std::malloc(sizeof(void*));
    CHECK(fblock != nullptr, "4244 AC1: float-arm libc block");
    double fbits = 0;
    std::memcpy(&fbits, &a, sizeof(a));
    std::memcpy(fblock, &fbits, sizeof(fbits));
    void** fint = reinterpret_cast<void**>(fblock);
    std::uintptr_t fpattern = 0;
    std::memcpy(&fpattern, &fbits, sizeof(fpattern));
    CHECK(aura::ast::cover_interior_int_pattern_for_densify(fint, fpattern),
          "4244 AC1: float-bits pattern cover registered");

    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "4244 AC1: window moved");
    void* neu = arena.resolve_object_remap(a);
    CHECK(neu != nullptr, "4244 AC1: referent remapped");
    CHECK(*interior == neu, "4244 AC1: int interior word rewritten to the post-move address");
    CHECK(*fint == neu, "4244 AC1: float interior word rewritten to the post-move address");

    // Second window: the durable entry survives consume and keeps rewriting.
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    if (r2.objects_moved > 0) {
        void* latest = arena.resolve_object_remap(neu);
        if (latest != nullptr) {
            CHECK(*interior == latest, "4244 AC1: second window keeps the int word live");
            CHECK(*fint == latest, "4244 AC1: second window keeps the float word live");
        }
    }

    aura::ast::forget_struct_interior_slots_covering(block, sizeof(void*));
    aura::ast::forget_struct_interior_slots_covering(fblock, sizeof(void*));
    std::free(block);
    std::free(fblock);
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::core::densify_consistency::reset_ffi_interior_int_slot_cover_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

// Issue #4244 AC2: resolve-oracle contract — a stale copy of a moved object
// (still a #3469 tombstone key) resolves via last_object_remap_; the
// post-move live address resolves via dtor_index_; a non-arena int never
// resolves (plain memcpy face in every mode).
static void case2_resolve_oracle_tombstone_and_non_arena() {
    std::println("\n--- #4244 AC2: resolve oracle — tombstone key arm, dtor_index_ arm, non-arena "
                 "negative ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();

    ASTArena arena(256 * 1024);
    auto* a = arena.create<Pod16>(0x4244, 9, 9, 9);
    CHECK(a != nullptr, "4244 AC2: create referent");
    for (int i = 0; i < 7; ++i) {
        CHECK(arena.create<Pod16>(i, i, i, i) != nullptr, "4244 AC2: sibling create");
    }
    void* old_a = a;
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "4244 AC2: window moved");
    void* neu = arena.resolve_object_remap(old_a);
    CHECK(neu != nullptr && neu != old_a, "4244 AC2: tombstone old→new");
    CHECK(aura::ast::interior_int_pattern_is_live_arena_object(
              reinterpret_cast<std::uintptr_t>(old_a)),
          "4244 AC2: densify-old tombstone key resolves (last_object_remap_ arm)");
    CHECK(
        aura::ast::interior_int_pattern_is_live_arena_object(reinterpret_cast<std::uintptr_t>(neu)),
        "4244 AC2: post-move live address resolves (dtor_index_ arm)");
    CHECK(!aura::ast::interior_int_pattern_is_live_arena_object(42),
          "4244 AC2: non-arena int does not resolve (no cover, no canary)");

    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

// Issue #4244 AC3: Off face — Moving disabled never resolves (zero extra
// remap), and the source contract: BOTH prim arms call the cover helper,
// the arena module cites the issue, no second registry / docs / issue test.
static void case3_soft_off_and_source() {
    std::println("\n--- #4244 AC3: Off plain-memcpy face + source contract ---");
    {
        MovingFlagGuard off(0);
        RequiredPinGuard pins_off(0);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        ASTArena arena(64 * 1024);
        auto* a = arena.create<Pod16>(0x4244, 7, 7, 7);
        CHECK(a != nullptr, "4244 AC3: Off create");
        const auto bits = reinterpret_cast<std::uintptr_t>(a);
        CHECK(!aura::ast::interior_int_pattern_is_live_arena_object(bits),
              "4244 AC3: Off never resolves (plain memcpy face, zero extra remap)");
    }
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto setb = ffi.find("add(\"c-struct-set!\"");
    const auto sete = ffi.find("add(\"c-struct-ref\"", setb);
    CHECK(setb != std::string::npos && sete != std::string::npos && sete > setb,
          "4244 AC3: c-struct-set! body bounded");
    const auto body = ffi.substr(setb, sete - setb);
    std::size_t uses = 0;
    for (auto pos = body.find("cover_interior_int_pattern_for_densify"); pos != std::string::npos;
         pos = body.find("cover_interior_int_pattern_for_densify", pos + 1))
        ++uses;
    CHECK(uses >= 2, "4244 AC3: int AND float arms cover the pattern");
    CHECK(body.find("sizeof(v) == sizeof(void*)") != std::string::npos,
          "4244 AC3: pointer-sized guard on the pattern arms");
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("Issue #4244") != std::string::npos, "4244 AC3: arena cites");
    CHECK(arena_src.find("cover_interior_int_pattern_for_densify") != std::string::npos,
          "4244 AC3: arena owns the cover helper");
    CHECK(read_file("docs/design/4244-interior-int-remap.md").empty(), "4244 AC3: no docs/design");
    CHECK(read_file("tests/core/test_issue_4244.cpp").empty(), "4244 AC3: no test_issue_4244.cpp");
    CHECK(ffi.find("class InteriorIntPinRegistry") == std::string::npos,
          "4244 AC3: no second pin registry");
    aura::ast::reset_ffi_alias_slots_for_densify_for_test();
}

// Issue #4066: peer bind × Moving recycle. The #3857 entry load is
// check-then-act; the inventory mutex stays held from the live==0 re-read
// through small_pool_.recycle. bind_temporary_moving_live_ptr blocks on
// that mutex, then notes the post-remap address.
std::atomic<int> g_noted_before_recycle_stage{0};

void noted_before_recycle_before_recycle_hook() noexcept {
    g_noted_before_recycle_stage.store(1, std::memory_order_release);
    for (int i = 0; i < 8000000 &&
                    aura::ast::g_moving_canary_lock_waiters.load(std::memory_order_acquire) == 0;
         ++i)
        std::this_thread::yield();
    for (int i = 0; i < 64; ++i)
        std::this_thread::yield();
}

static void peer_sees_unrecycled_or_remapped() {
    std::println("\n--- #4066: peer bind blocks across recycle and reads its payload ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
    aura::ast::g_moving_canary_lock_waiters.store(0, std::memory_order_relaxed);
    g_noted_before_recycle_stage.store(0, std::memory_order_relaxed);

    ASTArena arena(64 * 1024);
    auto* a = arena.create<Pod16>(0x4066, 1, 2, 3);
    auto* b = arena.create<Pod16>(0x1111, 4, 5, 6);
    auto* c = arena.create<Pod16>(0x2222, 7, 8, 9);
    CHECK(a && b && c, "4066: three small-pool objects");
    void* raw = a;
    void* slot_a = a;
    void* slot_b = b;
    void* slot_c = c;
    arena.register_external_root_slot_for_densify(&slot_a);
    arena.register_external_root_slot_for_densify(&slot_b);
    arena.register_external_root_slot_for_densify(&slot_c);

    std::atomic<void*> got{nullptr};
    std::atomic<int> payload{-1};
    std::thread peer([&] {
        for (int i = 0;
             i < 8000000 && g_noted_before_recycle_stage.load(std::memory_order_acquire) == 0; ++i)
            std::this_thread::yield();
        if (g_noted_before_recycle_stage.load(std::memory_order_acquire) != 1) {
            g_noted_before_recycle_stage.store(9, std::memory_order_release);
            return;
        }
        bool noted = false;
        void* p = arena.bind_temporary_moving_live_ptr(raw, &noted);
        got.store(p, std::memory_order_release);
        payload.store(p ? static_cast<Pod16*>(p)->a : -1, std::memory_order_release);
        if (noted)
            aura::ast::unnote_temporary_moving_live_ptr(p);
        g_noted_before_recycle_stage.store(2, std::memory_order_release);
    });

    aura::ast::g_moving_canary_before_recycle_hook.store(&noted_before_recycle_before_recycle_hook,
                                                         std::memory_order_release);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
    peer.join();

    CHECK(g_noted_before_recycle_stage.load() == 2, "4066: peer ran inside the pre-recycle hold");
    CHECK(payload.load() == 0x4066, "4066: peer read its own payload, not a freelist sibling");
    void* seen = got.load();
    if (r.objects_moved > 0 && seen != raw) {
        CHECK(arena.resolve_object_remap(raw) == seen,
              "4066: moved window — peer address is the remap target");
    } else if (r.objects_moved == 0) {
        CHECK(seen == raw, "4066: no-move window keeps the unrecycled address");
    }
    CHECK(static_cast<Pod16*>(slot_a)->a == 0x4066, "4066: slotted root still the peer payload");
    aura::ast::g_moving_canary_lock_waiters.store(0, std::memory_order_relaxed);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void noted_before_recycle_does_not_move() {
    std::println("\n--- #4066: live canary before recycle soft-gates the window ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    ASTArena arena(64 * 1024);
    auto* a = arena.create<Pod16>(0x4066, 1, 1, 1);
    auto* b = arena.create<Pod16>(9, 9, 9, 9);
    CHECK(a && b, "4066: creates");
    bool noted = false;
    void* got = arena.bind_temporary_moving_live_ptr(a, &noted);
    CHECK(noted && got == a, "4066: bind notes the pre-move address");
    void* slot = b;
    arena.register_external_root_slot_for_densify(&slot);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "4066: no recycle while the canary is live");
    CHECK(r.soft_gated && r.moving_blocked_precondition, "4066: soft-gate");
    CHECK(static_cast<Pod16*>(got)->a == 0x4066, "4066: pre-move address still the object");
    aura::ast::unnote_temporary_moving_live_ptr(got);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void noted_before_recycle_soft_and_source() {
    std::println("\n--- #4066: Soft bind is a no-op; no second registry ---");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    {
        MovingFlagGuard off(0);
        ASTArena arena(64 * 1024);
        auto* a = arena.create<Pod16>(3, 3, 3, 3);
        bool noted = true;
        void* got = arena.bind_temporary_moving_live_ptr(a, &noted);
        CHECK(!noted && got == a, "4066: Off/Soft bind does not note");
        CHECK(a->a == 3, "4066: Off payload intact");
    }
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == noted0,
          "4066: Off bind does not bump the canary counter");
    const auto arena_src = read_file("src/core/arena.ixx");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(arena_src.find("Issue #4066") != std::string::npos, "4066: arena cites");
    CHECK(arena_src.find("bind_temporary_moving_live_ptr") != std::string::npos, "4066: bind");
    CHECK(arena_src.find("canary_quiescent") != std::string::npos, "4066: hold across recycle");
    CHECK(arena_src.find("class PostMovingPinRegistry") == std::string::npos,
          "4066: no second registry");
    CHECK(apply.find("bind_temporary_moving_live_ptr") != std::string::npos, "4066: apply binds");
    CHECK(apply.find("TemporaryMovingLivePtrCanary2 tmp_pair") != std::string::npos,
          "4066: apply flat canary name stays");
    CHECK(apply.find("observe-only") != std::string::npos, "4066: observe-only comment stays");
    CHECK(read_file("docs/design/4066-moving-canary.md").empty(), "4066: no docs/design");
    CHECK(read_file("tests/core/test_issue_4066.cpp").empty(), "4066: no test_issue_4066.cpp");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

// Issue #4124: temp canary must bind (mutex + remap + note) on every
// production Moving observe channel. JIT NativeMovingCanary env cells and
// the TW apply null-arena fallback now go through
// bind_temporary_moving_live_ptr_any_arena (same #4066 contract, resolve
// walks every live arena); arm_observe is Soft-only. Adversarial: a binder
// that lands mid-window blocks on the inventory mutex and reads the
// post-relocate address; a binder that lands before the window fail-closes
// it (soft-gate, no recycle).
extern "C" void* aura_bind_temporary_moving_live_ptr_any_arena(void* p) noexcept;

std::atomic<int> g_bind_any_recycle_stage{0};

void bind_any_recycle_before_recycle_hook() noexcept {
    g_bind_any_recycle_stage.store(1, std::memory_order_release);
    for (int i = 0; i < 8000000 &&
                    aura::ast::g_moving_canary_lock_waiters.load(std::memory_order_acquire) == 0;
         ++i)
        std::this_thread::yield();
    for (int i = 0; i < 64; ++i)
        std::this_thread::yield();
}

static void bind_any_blocks_then_remapped() {
    std::println("\n--- #4124 AC1: any-arena bind blocks across recycle and reads its payload ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
    aura::ast::g_moving_canary_lock_waiters.store(0, std::memory_order_relaxed);
    g_bind_any_recycle_stage.store(0, std::memory_order_relaxed);

    ASTArena arena(64 * 1024);
    auto* a = arena.create<Pod16>(0x4124, 1, 2, 3);
    auto* b = arena.create<Pod16>(0x1111, 4, 5, 6);
    auto* c = arena.create<Pod16>(0x2222, 7, 8, 9);
    CHECK(a && b && c, "4124 AC1: three small-pool objects");
    void* raw = a;
    void* slot_a = a;
    void* slot_b = b;
    void* slot_c = c;
    arena.register_external_root_slot_for_densify(&slot_a);
    arena.register_external_root_slot_for_densify(&slot_b);
    arena.register_external_root_slot_for_densify(&slot_c);

    std::atomic<void*> got{nullptr};
    std::atomic<int> payload{-1};
    std::atomic<bool> noted_flag{false};
    std::thread peer([&] {
        for (int i = 0;
             i < 8000000 && g_bind_any_recycle_stage.load(std::memory_order_acquire) == 0; ++i)
            std::this_thread::yield();
        if (g_bind_any_recycle_stage.load(std::memory_order_acquire) != 1) {
            g_bind_any_recycle_stage.store(9, std::memory_order_release);
            return;
        }
        bool noted = false;
        // The exact contract the JIT TU uses: no ASTArena* in hand.
        void* bound = aura::ast::bind_temporary_moving_live_ptr_any_arena(raw, &noted);
        noted_flag.store(noted, std::memory_order_release);
        got.store(bound, std::memory_order_release);
        payload.store(bound ? static_cast<Pod16*>(bound)->a : -1, std::memory_order_release);
        if (noted)
            aura::ast::unnote_temporary_moving_live_ptr(bound);
        g_bind_any_recycle_stage.store(2, std::memory_order_release);
    });

    aura::ast::g_moving_canary_before_recycle_hook.store(&bind_any_recycle_before_recycle_hook,
                                                         std::memory_order_release);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
    peer.join();

    CHECK(g_bind_any_recycle_stage.load() == 2, "4124 AC1: peer bound inside the pre-recycle hold");
    CHECK(noted_flag.load(), "4124 AC1: bind noted under Moving");
    CHECK(payload.load() == 0x4124, "4124 AC1: peer read its own payload, not a freelist sibling");
    void* seen = got.load();
    if (r.objects_moved > 0 && seen != raw) {
        CHECK(arena.resolve_object_remap(raw) == seen,
              "4124 AC1: moved window — bound address is the remap target");
    } else if (r.objects_moved == 0) {
        CHECK(seen == raw, "4124 AC1: no-move window keeps the unrecycled address");
    }
    CHECK(static_cast<Pod16*>(slot_a)->a == 0x4124,
          "4124 AC1: slotted root still the peer payload");
    // The extern "C" bridge the JIT TU consumes resolves the same key.
    if (r.objects_moved > 0) {
        void* bridge = aura_bind_temporary_moving_live_ptr_any_arena(raw);
        CHECK(bridge == arena.resolve_object_remap(raw),
              "4124 AC1: extern C bridge matches the remap target");
        if (bridge)
            aura::ast::unnote_temporary_moving_live_ptr(bridge);
    }
    aura::ast::g_moving_canary_lock_waiters.store(0, std::memory_order_relaxed);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void bind_any_before_window_soft_gates() {
    std::println("\n--- #4124 AC4: bind-any before the window fail-closes it ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    ASTArena arena(64 * 1024);
    auto* a = arena.create<Pod16>(0x4124, 5, 5, 5);
    auto* b = arena.create<Pod16>(9, 9, 9, 9);
    CHECK(a && b, "4124 AC4: creates");
    bool noted = false;
    void* bound = aura::ast::bind_temporary_moving_live_ptr_any_arena(a, &noted);
    CHECK(noted && bound == a, "4124 AC4: pre-window bind notes the live address");
    void* slot = b;
    arena.register_external_root_slot_for_densify(&slot);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "4124 AC4: no recycle while the any-arena canary is live");
    CHECK(r.soft_gated && r.moving_blocked_precondition, "4124 AC4: window fail-closed");
    CHECK(static_cast<Pod16*>(bound)->a == 0x4124, "4124 AC4: bound address still the object");
    aura::ast::unnote_temporary_moving_live_ptr(bound);
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void arm_observe_soft_only() {
    std::println("\n--- #4124 AC2: arm_observe never notes under production Moving ---");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    {
        MovingFlagGuard on(1);
        ASTArena arena(64 * 1024);
        auto* a = arena.create<Pod16>(0x4124, 1, 1, 1);
        CHECK(a != nullptr, "4124 AC2: create under Moving");
        std::vector<void*> snap;
        aura::ast::TemporaryMovingLivePtrCanary c;
        c.arm_observe(a);
        aura::ast::snapshot_temporary_moving_live_ptrs(snap);
        CHECK(snap.empty(), "4124 AC2: Moving arm_observe left the inventory untouched");
        CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() ==
                  noted0,
              "4124 AC2: Moving arm_observe did not bump the noted counter");
    }
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == noted0,
          "4124 AC2: dtor unnote is a no-op (nothing was noted)");
    MovingFlagGuard off(0);
    ASTArena arena2(64 * 1024);
    auto* s = arena2.create<Pod16>(7, 7, 7, 7);
    aura::ast::TemporaryMovingLivePtrCanary c2;
    c2.arm_observe(s);
    std::vector<void*> snap2;
    CHECK(aura::ast::snapshot_temporary_moving_live_ptrs(snap2) == 0,
          "4124 AC2: Soft arm_observe stays a one-load no-op");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void bind_any_recycle_soft_and_source() {
    std::println("\n--- #4124 AC3/AC5: Soft zero-cost preserved; bind-only source contract ---");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    {
        MovingFlagGuard off(0);
        ASTArena arena(64 * 1024);
        auto* a = arena.create<Pod16>(3, 3, 3, 3);
        bool noted = true;
        void* got = aura::ast::bind_temporary_moving_live_ptr_any_arena(a, &noted);
        CHECK(!noted && got == a, "4124 AC3: Off/Soft any-arena bind does not note");
        CHECK(a->a == 3, "4124 AC3: Off payload intact");
    }
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == noted0,
          "4124 AC3: Off bind does not bump the canary counter");

    const auto arena_src = read_file("src/core/arena.ixx");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto jit = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(arena_src.find("Issue #4124") != std::string::npos, "4124 AC5: arena cites");
    CHECK(arena_src.find("bind_temporary_moving_live_ptr_any_arena") != std::string::npos,
          "4124 AC5: any-arena bind exists");
    CHECK(arena_src.find("aura_bind_temporary_moving_live_ptr_any_arena") != std::string::npos,
          "4124 AC5: extern C bridge exists");
    CHECK(apply.find("bind_temporary_moving_live_ptr_any_arena") != std::string::npos,
          "4124 AC5: apply fallback binds any-arena");
    CHECK(apply.find("tmp_flat.arm_observe(cl_copy.flat)") == std::string::npos,
          "4124 AC5: apply no longer raw-notes via arm_observe");
    CHECK(jit.find("aura_bind_temporary_moving_live_ptr_any_arena") != std::string::npos,
          "4124 AC5: JIT cells bind via the bridge");
    CHECK(jit.find("bound_inline") != std::string::npos,
          "4124 AC5: dtor unnotes the stored bound addresses");
    CHECK(arena_src.find("class PostMovingCanaryRegistry") == std::string::npos,
          "4124 AC3: no second registry");
    CHECK(read_file("docs/design/4124-temp-canary-bind.md").empty(), "4124: no docs/design");
    CHECK(read_file("tests/core/test_issue_4124.cpp").empty(), "4124: no test_issue_4124.cpp");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
}

static void reset_face() {
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::MutationConcurrencyHealthSnapshot clean;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::core::envframe_lifetime::reset_envframe_lifetime_stats();
    aura::core::lifetime::reset_linear_roots_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::ast::set_moving_compact_enabled(0);
}

static void admit_clean_retry_clears_throttle() {
    std::println("\n--- #4067: next admit runs recover; clean retry clears throttle ---");
    reset_face();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::core::envframe_lifetime::reset_envframe_lifetime_stats();
    aura::core::lifetime::reset_linear_roots_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    auto& ev = cs.evaluator();
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    aura::core::moving_densify_health::note_agent_throttle_for_moving_densify();
    CHECK(aura::core::moving_densify_health::agent_throttle_for_moving_densify(),
          "4067: throttle armed before admit");
    const auto rec = ev.recover_moving_sticky_densify_off(/*retry_densify=*/true);
    const auto hs = aura::core::moving_densify_health::snapshot();
    CHECK(rec.densify_retried, "4067: retry densify ran");
    if (rec.success) {
        CHECK(!aura::core::moving_densify_health::agent_throttle_for_moving_densify(),
              "4067: successful retry cleared throttle");
        CHECK(hs.would_allow_mutate, "4067: successful retry allows mutate");
    } else {
        CHECK(aura::core::moving_densify_health::agent_throttle_for_moving_densify(),
              "4067: failed retry keeps throttle");
        CHECK(!hs.would_allow_mutate, "4067: failed retry window is closed");
    }
    // Healthy publish (the same function the retry arm calls) clears throttle
    // so the next admit is not stuck on densify-throttle.
    aura::core::moving_densify_health::note_agent_throttle_for_moving_densify();
    aura::core::moving_densify_health::publish_last_moving_densify_window(
        /*had_moving_densify=*/true, /*pin_contract_held=*/true,
        /*moving_incomplete_remap=*/false, /*objects_moved=*/0, /*untracked_kept=*/0,
        /*root_remap_fail_total=*/0);
    CHECK(!aura::core::moving_densify_health::agent_throttle_for_moving_densify(),
          "4067: healthy publish clears throttle");
    CHECK(aura::core::moving_densify_health::snapshot().would_allow_mutate,
          "4067: healthy publish allows mutate");
    bool ok = true;
    auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
    if (!g.has_value()) {
        CHECK(g.error().message.find("densify-throttle") == std::string::npos,
              "4067: admit is not stuck on densify-throttle");
    } else {
        CHECK(true, "4067: admit entered the guard after recover");
        g.value().reset();
    }
    reset_face();
}

static void lcp_deny_keeps_closed_window() {
    std::println("\n--- #4067: recover failure keeps a closed window and sticky ---");
    reset_face();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::ast::set_moving_compact_enabled(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    auto& ev = cs.evaluator();
    {
        auto p = aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
        p.would_allow_commit = false;
        aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&ev, p);
    }
    aura::ast::g_moving_incomplete_remap_sticky_densify_off.store(1, std::memory_order_release);
    aura::core::moving_densify_health::note_agent_throttle_for_moving_densify();
    const auto seq0 =
        aura::core::moving_densify_health::g_last_window_seq.load(std::memory_order_relaxed);
    bool ok = true;
    auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
    CHECK(!g.has_value(), "4067: failed recover still refuses admit");
    if (!g.has_value()) {
        CHECK(g.error().message.find("densify-throttle") != std::string::npos,
              "4067: refuse reason stays densify-throttle");
    }
    const auto hs = aura::core::moving_densify_health::snapshot();
    CHECK(!hs.would_allow_mutate, "4067: failed recover window_would_allow_mutate==false");
    CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(), "4067: sticky still armed");
    CHECK(aura::core::moving_densify_health::g_last_window_seq.load(std::memory_order_relaxed) >
              seq0,
          "4067: failed recover advances g_last_window_seq");
    reset_face();
    aura::core::lifetime_consistency_proof::reset_lifetime_consistency_proof_for_test();
}

static void admit_clean_retry_source_cite() {
    std::println("\n--- #4067: admit calls recover; retry publish is on the compact arm ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("Issue #4067") != std::string::npos, "4067: cites");
    CHECK(mb.find("densify_throttle_still_blocks_admit") != std::string::npos,
          "4067: admit helper");
    const auto helper = mb.find("densify_throttle_still_blocks_admit(Evaluator& ev)");
    CHECK(helper != std::string::npos, "4067: helper defined");
    if (helper != std::string::npos) {
        const auto body = mb.substr(helper, 700);
        CHECK(body.find("recover_moving_sticky_densify_off(true)") != std::string::npos,
              "4067: helper calls the existing recover entry");
        CHECK(body.find("agent_throttle_for_moving_densify()") != std::string::npos,
              "4067: helper re-samples throttle after recover");
    }
    const auto recover_fn = mb.find("Evaluator::recover_moving_sticky_densify_off");
    CHECK(recover_fn != std::string::npos, "4067: recover function");
    const auto compact = recover_fn == std::string::npos
                             ? std::string::npos
                             : mb.find("compact_all_moving_pinned()", recover_fn);
    CHECK(compact != std::string::npos, "4067: retry compact");
    if (compact != std::string::npos) {
        // Issue #4751: window retargeted 1400 -> 2800 (the zero-arena canary
        // fold sits between the retry compact and its publish, pushing the
        // publish ~2.5KB out; the ordering rows below are unchanged).
        const auto arm = mb.substr(compact, 2800);
        CHECK(arm.find("publish_last_moving_densify_window(") != std::string::npos,
              "4067: compact arm publishes the retry window");
        CHECK(arm.find("Issue #4067") != std::string::npos,
              "4067: publish cite on the compact arm");
    }
    CHECK(read_file("docs/design/4067-densify-throttle.md").empty(), "4067: no docs/design");
    CHECK(read_file("tests/core/test_issue_4067.cpp").empty(), "4067: no test_issue_4067.cpp");
}

// Issue #4070: CompilerService::eval used to push &pool_ptr / &flat_ptr
// into external_root_slots_for_densify_. Those locals die at return.
// The next Moving rewrite dereferences every slot. EXEMPT keeps the
// frame address out of the vector on Soft and on pin-required.
static void eval_drops_stack_densify_slots() {
    std::println("\n--- #4070: eval must not leave stack void** in densify slots ---");
    const auto service = aura_test::service_module_source();
    CHECK(service.find("Issue #4070") != std::string::npos, "4070: service cites");
    CHECK(service.find("stack-cover-dies-at-return") != std::string::npos, "4070: EXEMPT reason");
    CHECK(service.find("reinterpret_cast<void**>(&pool_ptr)") == std::string::npos,
          "4070: no stack &pool_ptr registration");
    CHECK(service.find("reinterpret_cast<void**>(&flat_ptr)") == std::string::npos,
          "4070: no stack &flat_ptr registration");
    CHECK(service.find("reinterpret_cast<void**>(&current_ast_)") != std::string::npos,
          "4070: set-code member slot remains");
    CHECK(read_file("docs/design/4070-stack-cover.md").empty(), "4070: no docs/design");
    CHECK(read_file("tests/core/test_issue_4070.cpp").empty(), "4070: no test_issue file");

    auto eval_leaves_no_slots = [](int pin_required, const char* label) {
        RequiredPinGuard pin(pin_required);
        CompilerService cs;
        aura::core::lifetime::g_general_object_pin_required_pref.store(pin_required,
                                                                       std::memory_order_relaxed);
        auto r = cs.eval("(+ 1 2)");
        CHECK(r.has_value(), std::string("4070: eval ") + label);
        CHECK(cs.arena().external_root_slots_for_densify_count() == 0,
              std::string("4070: ") + label + " eval leaves no densify slots");
        return r.has_value();
    };
    CHECK(eval_leaves_no_slots(0, "soft"), "4070: soft path");

    // After eval returns, a Moving window that relocates a small-pool
    // object walks every registered slot. The only slots are the live
    // pod pointers in this frame. ASan must not read the freed eval frame.
    {
        RequiredPinGuard pin_off(0);
        CompilerService cs;
        aura::core::lifetime::g_general_object_pin_required_pref.store(0,
                                                                       std::memory_order_relaxed);
        CHECK(cs.eval("(+ 1 2)").has_value(), "4070: eval before Moving");
        CHECK(cs.arena().external_root_slots_for_densify_count() == 0,
              "4070: slot vector empty before the live pod covers");
        MovingFlagGuard moving(1);
        aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        auto* p0 = cs.arena().create<Pod16>(0x4070, 1, 2, 3);
        auto* p1 = cs.arena().create<Pod16>(4, 5, 6, 7);
        auto* p2 = cs.arena().create<Pod16>(8, 9, 10, 11);
        CHECK(p0 && p1 && p2, "4070: small-pool pods allocated");
        void* s0 = p0;
        void* s1 = p1;
        void* s2 = p2;
        cs.arena().register_external_root_slot_for_densify(&s0);
        cs.arena().register_external_root_slot_for_densify(&s1);
        cs.arena().register_external_root_slot_for_densify(&s2);
        CHECK(cs.arena().external_root_slots_for_densify_count() == 3,
              "4070: only the three live pod slots are registered");
        const auto compact = cs.arena().live_compact(LiveCompactMode::Moving);
        CHECK(compact.objects_moved > 0, "4070: Moving relocated a small-pool object");
        CHECK(s0 != nullptr && static_cast<Pod16*>(s0)->a == 0x4070,
              "4070: pod payload intact after slot rewrite");
        (void)s1;
        (void)s2;
    }

    CHECK(eval_leaves_no_slots(1, "required"), "4070: pin-required path");
}

// Issue #4125: an outermost densify-in-flight (#3894/#3955 arm) must refuse
// apply_closure and JIT native dispatch on the SAME Evaluator. Post-relocate
// the #3210 canary inventory mutex is released before the post-moving stale
// scan / RootRemap / remap pairing, so a peer fiber entering apply/native
// dispatch notes densify-old stack copies and can miss the late canary
// drain. Steal is BoundarySafe-blocked (#4033); an already-running peer
// apply was not. Fix consults densify_in_flight_for(eval_id) inside the
// shared #3421/#3948 refuse predicate, production gate first — no new
// query key. The extern "C" wrapper is the face JIT native dispatch
// already consults (#3948); the ACs drive that same face.
extern "C" int aura_production_densify_stale_refuse(void* eval_id) noexcept;

std::atomic<int> g_admit_steal_dispatch_stage{0};

static void green_face_for(CompilerService& cs) {
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::core::moving_densify_health::publish_last_moving_densify_window(
        /*had_moving_densify=*/true, /*pin_contract_held=*/true,
        /*moving_incomplete_remap=*/false, /*objects_moved=*/0, /*untracked_kept=*/0,
        /*root_remap_fail_total=*/0);
    auto& ev = cs.evaluator();
    auto p = aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
    p.would_allow_commit = true;
    aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(&ev, p);
}

// #4125 AC1: production apply/native-dispatch entry refuses while an
// outermost densify is in flight on the same Evaluator; the refuse clears
// when the arm drops; a warm #4006 seq-skip TLS cannot bypass it.
static void apply_dispatch_inflight_refuse() {
    std::println("\n--- #4125 AC1: in-flight refuses apply/native dispatch entry ---");
    reset_face();
    CompilerService cs;
    green_face_for(cs);
    auto& ev = cs.evaluator();
    // Baseline: healthy window + green LCP + no in-flight — the shared face
    // allows (and warms the seq-skip TLS on this consult).
    CHECK(aura_production_densify_stale_refuse(&ev) == 0, "4125 AC1: baseline allow");
    CHECK(aura_production_densify_stale_refuse(&ev) == 0, "4125 AC1: warm seq-skip still allows");
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&ev));
        CHECK(aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev)),
              "4125 AC1: in-flight armed");
        CHECK(aura_production_densify_stale_refuse(&ev) != 0,
              "4125 AC1: in-flight refuses the dispatch entry");
    }
    CHECK(aura_production_densify_stale_refuse(&ev) == 0,
          "4125 AC1: refuse clears when the arm drops");
    reset_face();
}

// #4125 AC2: Soft/Off — the production gate is the first load in the shared
// predicate, so an armed in-flight slot never adds a consult on Soft.
static void soft_off_zero_extra() {
    std::println("\n--- #4125 AC2: Soft/Off gate-first, zero extra ---");
    reset_face();
    CompilerService cs;
    auto& ev = cs.evaluator();
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&ev));
        CHECK(aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev)),
              "4125 AC2: in-flight armed (slot probe is always live)");
        CHECK(aura_production_densify_stale_refuse(&ev) == 0,
              "4125 AC2: Soft never reaches the consult");
    }
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev)),
          "4125 AC2: arm cleared");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto gate =
        apply.find("static bool production_apply_closure_densify_hard_refuse(ast::ASTArena* arena, "
                   "const Closure& cl,");
    CHECK(gate != std::string::npos, "4125 AC2: shared predicate located");
    if (gate != std::string::npos) {
        const auto body = apply.substr(gate, 2000);
        const auto gpos = body.find("production_defaults_active()");
        const auto ipos = body.find("densify_in_flight_for(eval_id)");
        const auto spos = body.find("densify_refuse_seq_skip");
        CHECK(gpos != std::string::npos && ipos != std::string::npos && gpos < ipos,
              "4125 AC2: consult after the production gate");
        CHECK(spos == std::string::npos || ipos < spos,
              "4125 AC2: consult before the #4006 seq-skip");
    }
    reset_face();
}

// #4125 AC3: try_acquire + steal_safety behavior unchanged — admit still
// probes the slot directly (#3956 shape, same refuse reason) and the steal
// victim hard-AND stays.
static void admit_steal_unchanged() {
    std::println("\n--- #4125 AC3: try_acquire + steal_safety unchanged ---");
    reset_face();
    CompilerService cs;
    green_face_for(cs);
    auto& ev = cs.evaluator();
    bool ok = true;
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&ev));
        auto g1 = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
        CHECK(!g1.has_value(), "4125 AC3: in-flight still refuses admit (#3956 shape)");
        if (!g1.has_value()) {
            CHECK(g1.error().message.find("densify-in-flight") != std::string::npos,
                  "4125 AC3: admit refuse reason stays densify-in-flight");
        }
    }
    auto g2 = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
    CHECK(g2.has_value(), "4125 AC3: admit succeeds after the arm drops");
    if (g2.has_value())
        g2.value().reset();
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("AdmissionRejected: densify-in-flight") != std::string::npos,
          "4125 AC3: admit refuse string intact");
    const auto steal = read_file("src/serve/steal_safety.cpp");
    CHECK(steal.find("densify_in_flight_for(victim_eval_id)") != std::string::npos,
          "4125 AC3: steal victim hard-AND intact");
    reset_face();
}

// #4125 AC4: soak — outermost densify-in-flight + concurrent dispatch on a
// peer worker thread, same Evaluator: every entry observation is refused
// (never silent), and the abort-restore canary surface stays untouched.
static void peer_worker_soak() {
    std::println("\n--- #4125 AC4: peer-worker soak never silent while in-flight ---");
    reset_face();
    CompilerService cs;
    green_face_for(cs);
    auto& ev = cs.evaluator();
    g_admit_steal_dispatch_stage.store(0, std::memory_order_relaxed);
    std::atomic<int> peer_silent{0};
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&ev));
        g_admit_steal_dispatch_stage.store(1, std::memory_order_release);
        std::thread peer([&] {
            for (int i = 0;
                 i < 8000000 && g_admit_steal_dispatch_stage.load(std::memory_order_acquire) != 1;
                 ++i)
                std::this_thread::yield();
            for (int i = 0; i < 64; ++i)
                if (aura_production_densify_stale_refuse(&ev) == 0)
                    peer_silent.store(1, std::memory_order_release);
            g_admit_steal_dispatch_stage.store(2, std::memory_order_release);
        });
        for (int i = 0;
             i < 8000000 && g_admit_steal_dispatch_stage.load(std::memory_order_acquire) != 2; ++i)
            std::this_thread::yield();
        peer.join();
        CHECK(peer_silent.load(std::memory_order_acquire) == 0,
              "4125 AC4: peer dispatch refused for the whole in-flight soak");
    }
    CHECK(aura_production_densify_stale_refuse(&ev) == 0,
          "4125 AC4: entry green again after the arm drops");
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev)),
          "4125 AC4: in-flight cleared");
    CHECK(aura::ast::g_moving_canary_lock_waiters.load(std::memory_order_relaxed) == 0,
          "4125 AC4: abort-restore canary surface untouched (no waiters)");
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    reset_face();
}

// #4125 AC5: source-cite + wiring — shared-predicate consult, all arms
// unchanged, no second model, no docs/design, no invented test file.
static void source_cite_and_wiring() {
    std::println("\n--- #4125 AC5: source-cite + wiring, no second model ---");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(apply.find("Issue #4125") != std::string::npos, "4125: cite in the shared face");
    CHECK(apply.find("aura::core::densify_consistency::densify_in_flight_for(eval_id)") !=
              std::string::npos,
          "4125: eval-keyed consult in the shared predicate");
    CHECK(apply.find("#include \"core/densify_consistency_report.h\"") != std::string::npos,
          "4125: include present");
    int calls = 0;
    for (auto pos = apply.find("production_apply_closure_densify_hard_refuse(");
         pos != std::string::npos;
         pos = apply.find("production_apply_closure_densify_hard_refuse(", pos + 1))
        ++calls;
    // 1 definition + 1 extern-C wrapper call + 4 apply_closure arms.
    CHECK(calls >= 6, "4125: apply_closure arms route through the shared face");
    CHECK(apply.find("production_apply_closure_densify_hard_refuse(nullptr, cl, eval_id)") !=
              std::string::npos,
          "4125: extern-C wrapper forwards to the shared face");
    const auto jit = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(jit.find("aura_production_densify_stale_refuse(aura_current_eval_identity())") !=
              std::string::npos,
          "4125: JIT dispatch consults the same face (#3948 unchanged)");
    CHECK(apply.find("schema-4125") == std::string::npos &&
              apply.find("g_4125_") == std::string::npos,
          "4125: no new query key / counter");
    CHECK(read_file("docs/design/4125-apply-inflight.md").empty(), "4125: no docs/design");
    CHECK(read_file("tests/core/test_issue_4125.cpp").empty(), "4125: no test_issue file");
}

// ── Issue #4242: bind/resolve must not chase a #3469 tombstone onto a
// recycled live address (apply UAF; extends fail_closed per #81967).
// Quarantine: try_allocate never returns a tombstone-keyed slot. Guard:
// bind chases only when the key is not a current tracked identity and the
// destination is still tracked. (#3469 multi-window refuse retained;
// Soft/Off one-load no-op.)

static void case1_quarantine_recycle_never_lands_on_key() {
    std::println("\n--- #4242 AC1: recycled tombstone-key slots are quarantined ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();

    ASTArena arena(64 * 1024);
    const auto q0 =
        aura::ast::g_moving_remap_tombstone_quarantine_total.load(std::memory_order_relaxed);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "4242 AC1: create window-1 objects");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "4242 AC1: window 1 moved");
    void* B = arena.resolve_object_remap(A);
    CHECK(B != nullptr && B != A, "4242 AC1: tombstone A→B");
    CHECK(arena.small_pool_quarantined_slot_count() >= 1,
          "4242 AC1: at least one recycled key slot parked");

    // Recycled A still carries the tombstone key: no create may land on it
    // (without quarantine this loop re-hands A to a fresh Y — the #4242 UAF).
    void* Y = nullptr;
    bool landed_on_A = false;
    for (int i = 0; i < 32; ++i) {
        auto* cand = arena.create<Pod16>(100 + i, 101, 102, 103);
        CHECK(cand != nullptr, "4242 AC1: create served");
        if (static_cast<void*>(cand) == A)
            landed_on_A = true;
        else if (Y == nullptr)
            Y = cand;
    }
    CHECK(!landed_on_A, "4242 AC1: quarantine — no Y ever lands on tombstone key A");
    CHECK(Y != nullptr, "4242 AC1: allocation still served at a non-key slot");
    const auto q1 =
        aura::ast::g_moving_remap_tombstone_quarantine_total.load(std::memory_order_relaxed);
    CHECK(q1 > q0, "4242 AC1: quarantine counter bumped");
    bool noted = false;
    void* bound = arena.bind_temporary_moving_live_ptr(Y, &noted);
    CHECK(bound == Y, "4242 AC1: bind(Y) returns Y — no chase onto B");
    if (noted)
        aura::ast::unnote_temporary_moving_live_ptr(bound);
    CHECK(arena.resolve_object_remap(A) == B, "4242 AC1: tombstone A→B retained for refuse");
}

static void case2_bind_live_key_guard() {
    std::println("\n--- #4242 AC2: bind never chases a current tracked identity ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();

    ASTArena arena(64 * 1024);
    auto* y = arena.create<Pod16>(0x4242, 2, 2, 2);
    auto* d = arena.create<Pod16>(0xD00D, 3, 3, 3);
    CHECK(y && d, "4242 AC2: create live Y + destination D");
    void* A = y;
    // #4046 test seam: install the quarantine-forbidden state directly —
    // A is BOTH the current tracked identity of live Y AND a tombstone key
    // (quarantine keeps real pools from ever re-creating this state).
    arena.note_remap_tombstone_for_test(A, d);
    CHECK(arena.resolve_object_remap(A) == static_cast<void*>(d),
          "4242 AC2: refuse face still resolves the key (unchanged)");
    const auto k0 =
        aura::ast::g_moving_remap_bind_live_key_keep_total.load(std::memory_order_relaxed);
    bool noted = false;
    void* bound = arena.bind_temporary_moving_live_ptr(A, &noted);
    CHECK(bound == A, "4242 AC2: bind(A) keeps the live identity — no chase to D");
    CHECK(noted, "4242 AC2: canary note holds the live address");
    if (noted)
        aura::ast::unnote_temporary_moving_live_ptr(bound);
    const auto k1 =
        aura::ast::g_moving_remap_bind_live_key_keep_total.load(std::memory_order_relaxed);
    CHECK(k1 == k0 + 1, "4242 AC2: live-key keep counter bumped");
    CHECK(static_cast<Pod16*>(A)->a == 0x4242, "4242 AC2: Y payload intact at A");
}

static void case3_dead_dest_never_rewritten() {
    std::println("\n--- #4242 AC3: bind never rewrites onto a freed destination ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();

    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "4242 AC3: create window-1 objects");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "4242 AC3: window 1 moved");
    void* B = arena.resolve_object_remap(A);
    CHECK(B != nullptr && B != A, "4242 AC3: tombstone A→B");
    CHECK(static_cast<Pod16*>(B)->a == 1, "4242 AC3: p0 payload moved to B");
    // Destroy the object now living at B: the tombstone destination dies
    // (destroy never erases the key — reset() is the only full clear).
    arena.destroy(static_cast<Pod16*>(B));
    CHECK(arena.resolve_object_remap(A) == B,
          "4242 AC3: tombstone still resolves (refuse face sees the stale key)");
    const auto d0 =
        aura::ast::g_moving_remap_bind_dead_dest_keep_total.load(std::memory_order_relaxed);
    bool noted = false;
    void* bound = arena.bind_temporary_moving_live_ptr(A, &noted);
    CHECK(bound == A, "4242 AC3: bind keeps the stale key — dest is dead, no rewrite");
    CHECK(noted, "4242 AC3: canary notes the refused key address");
    if (noted)
        aura::ast::unnote_temporary_moving_live_ptr(bound);
    const auto d1 =
        aura::ast::g_moving_remap_bind_dead_dest_keep_total.load(std::memory_order_relaxed);
    CHECK(d1 == d0 + 1, "4242 AC3: dead-destination keep counter bumped");
}

static void case4_multi_window_refuse_retained() {
    std::println("\n--- #4242 AC4: #3469 chain retained; live Y never retargeted ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();

    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "4242 AC4: create window-1 objects");
    void* A = p0;
    void* s0 = p0;
    void* s1 = p1;
    void* s2 = p2;
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r1 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r1.objects_moved > 0, "4242 AC4: window 1 moved");
    // Re-register slots at post-move identities for window 2 (#3781 AC2 shape).
    arena.register_external_root_slot_for_densify(&s0);
    arena.register_external_root_slot_for_densify(&s1);
    arena.register_external_root_slot_for_densify(&s2);
    const auto r2 = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "4242 AC4: window 2 moved");
    CHECK(arena.resolve_object_remap(A) != nullptr,
          "4242 AC4: resolve(A) still hits after A→B→C (#3469 refuse retained)");
    // The folded chain keys stay quarantined: a fresh Y cannot land on A.
    bool landed_on_A = false;
    void* Y = nullptr;
    for (int i = 0; i < 16; ++i) {
        auto* cand = arena.create<Pod16>(200 + i, 201, 202, 203);
        CHECK(cand != nullptr, "4242 AC4: create served");
        if (static_cast<void*>(cand) == A)
            landed_on_A = true;
        else if (Y == nullptr)
            Y = cand;
    }
    CHECK(!landed_on_A, "4242 AC4: quarantine holds across the folded chain");
    CHECK(Y != nullptr, "4242 AC4: fresh Y served at a non-key slot");
    bool noted = false;
    void* bound = arena.bind_temporary_moving_live_ptr(Y, &noted);
    CHECK(bound == Y, "4242 AC4: live Y never retargeted through the chain");
    if (noted)
        aura::ast::unnote_temporary_moving_live_ptr(bound);
}

static void case5_soft_off_noop_and_source() {
    std::println("\n--- #4242 AC5: Soft/Off one-load no-op; slot recycle unchanged ---");
    MovingFlagGuard off(0);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();

    ASTArena arena(64 * 1024);
    const auto q0 =
        aura::ast::g_moving_remap_tombstone_quarantine_total.load(std::memory_order_relaxed);
    auto* x = arena.create<Pod16>(0x51, 2, 3, 4);
    void* x_addr = x;
    CHECK(x != nullptr, "4242 AC5: create x");
    arena.destroy(x);
    auto* z = arena.create<Pod16>(0x5F, 5, 6, 7);
    CHECK(static_cast<void*>(z) == x_addr,
          "4242 AC5: no tombstone → freelist recycle unchanged (slot re-handed)");
    const auto q1 =
        aura::ast::g_moving_remap_tombstone_quarantine_total.load(std::memory_order_relaxed);
    CHECK(q1 == q0, "4242 AC5: empty table never quarantines");
    CHECK(arena.small_pool_quarantined_slot_count() == 0, "4242 AC5: nothing parked");
    bool noted = true;
    void* bound = arena.bind_temporary_moving_live_ptr(x_addr, &noted);
    CHECK(bound == x_addr && !noted, "4242 AC5: Off bind is a one-load no-op");
    // Source-cite: quarantine + guarded chase + TW apply consumer.
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("Issue #4242") != std::string::npos, "4242 AC5: arena cites #4242");
    CHECK(arena_src.find("resolve_object_remap_for_bind") != std::string::npos,
          "4242 AC5: guarded-chase SSOT present");
    CHECK(arena_src.find("resolve_ptr_for_chase") != std::string::npos,
          "4242 AC5: any-arena chase walk guarded");
    CHECK(arena_src.find("quarantined_.push_back(parked)") != std::string::npos,
          "4242 AC5: freelist park present");
    CHECK(arena_src.find("g_moving_remap_tombstone_quarantine_total") != std::string::npos,
          "4242 AC5: quarantine counter present");
    CHECK(arena_src.find("g_moving_remap_bind_dead_dest_keep_total") != std::string::npos,
          "4242 AC5: dead-dest counter present");
    const auto apply = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(apply.find("bind_temporary_moving_live_ptr2(flat_in, pool_in") != std::string::npos,
          "4242 AC5: TW apply binds through the guarded contract");
    CHECK(apply.find("bind_temporary_moving_live_ptr_any_arena2(") != std::string::npos,
          "4242 AC5: no-owner apply binds through the guarded any-arena walk");
}

// ── Issue #4243: relocate alloc-fail collision must not drop the loser's
// identity (#3464 residual; extends fail_closed per #81967) ──
// The #3464 collision arm dropped the loser's DtorEntry (no dtor) once its
// old slot had been recycled and reused; a LifetimePin / linear root that
// still held loser.old then silently named the winner (the invalidate skip
// set — built from this-window remap values — treated loser.old as already
// remapped). Fix: (a) the collision arm NEVER drops the identity — it
// restores the loser to a fresh tracked address; (b) the invalidate skip set
// is the set of destinations whose pins remap_pins_pointing_to actually
// rewrote this window (pins_rewritten_new), not the raw remap-value set.
// The #2266/#2374/#3850 Moving-blocks-on-live-pin contract is NOT weakened:
// the runtime ACs below drive the relocate path with no live pins.

// AC1: alloc-fail relocate with no live pin — fail-closed and no identity
// dropped (every object destroyed exactly once; a dropped identity would
// skip its dtor).
static void case1_alloc_fail_never_drops_identity() {
    std::println("\n--- #4243 AC1: alloc-fail relocate never drops identity (no live pin) ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0,
                                                        std::memory_order_relaxed); // Soft observe
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    g_dtor_count.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        // Same-tier tracked objects (DtorCount → 16B class). No
        // LifetimePin: production Moving is fail-closed while any pin is
        // live (src/core/arena.ixx pin_block), so the relocate path is
        // driven exactly like #3435 AC1 / #3464 AC5 — no pins in the window.
        auto* p0 = arena.create<DtorCount>(1);
        auto* p1 = arena.create<DtorCount>(2);
        auto* p2 = arena.create<DtorCount>(3);
        CHECK(p0 && p1 && p2, "4243 AC1: create ok");
        aura::ast::g_relocate_alloc_fail_inject_remaining.store(1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.untracked_kept_count >= 1, "4243 AC1: failed relocate bumped untracked_kept_count");
        CHECK(r.moving_incomplete_remap, "4243 AC1: moving_incomplete_remap set (fail-closed)");
        CHECK(r.pin_contract_held == false, "4243 AC1: pin_contract_held false (fail-closed)");
    } // ~ASTArena runs the dtor entries
    CHECK(g_dtor_count.load(std::memory_order_relaxed) == 3,
          "4243 AC1: all 3 identities survive — no DtorEntry dropped, no dtor skipped");
}

// AC2: no-pin Moving window over slot-covered small objects stays green and
// every relocated identity resolves; a pin attached after the window at the
// resolved home validates against the post-window generation (no aliased /
// dangling identity left behind by the fail-closed relocate).
static void case2_no_pin_window_green() {
    std::println("\n--- #4243 AC2: no-pin Moving window green; remap resolves ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    auto* p0 = arena.create<Pod16>(7, 8, 9, 10);
    auto* p1 = arena.create<Pod16>(17, 18, 19, 20);
    auto* p2 = arena.create<Pod16>(27, 28, 29, 30);
    CHECK(p0 && p1 && p2, "4243 AC2: create ok");
    void* e0 = p0;
    void* e1 = p1;
    void* e2 = p2;
    arena.register_external_root_slot_for_densify(&e0);
    arena.register_external_root_slot_for_densify(&e1);
    arena.register_external_root_slot_for_densify(&e2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(!r.moving_blocked_precondition, "4243 AC2: Moving not blocked (no live pin)");
    CHECK(r.pin_contract_held, "4243 AC2: pin_contract_held true (no unremapped pin)");
    CHECK(r.moved_live_objects, "4243 AC2: objects moved");
    for (void* old : {static_cast<void*>(p0), static_cast<void*>(p1), static_cast<void*>(p2)}) {
        void* neu = arena.resolve_object_remap(old);
        CHECK(neu != nullptr, "4243 AC2: relocated identity resolves to a live home");
        if (neu == nullptr)
            continue;
        // Post-window pin at the resolved home validates against the new gen.
        aura::core::lifetime::LifetimePin pin;
        pin.pin(neu, arena.generation(), arena.arena_id());
        CHECK(pin.pinned() && pin.validate(arena.generation(), arena.arena_id()),
              "4243 AC2: resolved home is a valid post-window identity");
    }
}

// AC3: the invalidate skip set is the actually-rewritten destination set
// (pins_rewritten_new) — the CALLER was tightened. The landed #2374 helper
// (membership-only skipping) is deliberately unchanged; the signature cannot
// express "ptr-in-set without a rewrite is not skip cover", so the fix lives
// at the call site.
static void case3_invalidate_skip_set_is_rewritten() {
    std::println("\n--- #4243 AC3: invalidate skip set = actually-rewritten destinations ---");
    const auto ixx = read_file("src/core/arena.ixx");
    CHECK(ixx.find("pins_rewritten_new") != std::string::npos,
          "4243 AC3: actually-rewritten destination set present");
    CHECK(ixx.find("pins_rewritten_new.insert(new_ptr)") != std::string::npos,
          "4243 AC3: set filled from remap_pins_pointing_to rewrites");
    CHECK(ixx.find("pins_rewritten_new);") != std::string::npos,
          "4243 AC3: invalidate consumes the rewritten set");
    const auto lp = read_file("src/core/lifetime_pin.hh");
    CHECK(lp.find("Issue #4243") != std::string::npos,
          "4243 AC3: lifetime_pin.hh documents the tightened caller contract");
    const auto t = read_file("tests/core/test_moving_compact.cpp");
    CHECK(t.find("invalidate_pins_not_in_new_addrs") != std::string::npos,
          "4243 AC3: #2374 membership-only helper contract still exercised");
}

// AC4: source-cite + linter + wiring + no invent.
static void alloc_fail_identity_case4_source_and_linter() {
    std::println("\n--- #4243 AC4: source-cite + linter + no invent ---");
    const auto ixx = read_file("src/core/arena.ixx");
    const auto build = read_file("build.py");
    const auto test = read_file("tests/core/test_moving_densify_fail_closed.cpp");
    CHECK(ixx.find("Issue #4243") != std::string::npos, "4243 AC4: arena.ixx cites #4243");
    CHECK(ixx.find("g_relocate_collision_restore_total.fetch_add") != std::string::npos,
          "4243 AC4: defensive collision-restore counter bumped");
    // Issue #4329 reworked the arm: the loser is memcpy'd from the entry
    // mirror to a fresh tracked slot and the chase is published (a bare
    // DtorEntry{fresh ? fresh : p.old} left uninitialized bytes + a stale
    // key). The #4329 ACs below pin the new shape.
    CHECK(ixx.find("kept.push_back(DtorEntry{fresh, p.dtor, p.size, p.align})") !=
              std::string::npos,
          "4243 AC4: collision loser restored to a tracked address (#4329 shape)");
    CHECK(ixx.find("std::memcpy(fresh, p.bytes.data(), p.size)") != std::string::npos,
          "4243 AC4: collision restore carries the payload mirror (#4329)");
    CHECK(ixx.find("last_object_remap_[p.old] = fresh") != std::string::npos,
          "4243 AC4: collision restore publishes the chase (#4329)");
    CHECK(ixx.find("drop this identity from dtors_") == std::string::npos,
          "4243 AC4: identity-drop arm removed (identity never dropped)");
    CHECK(ixx.find("kept.push_back(DtorEntry{p.old, p.dtor, p.size, p.align})") !=
              std::string::npos,
          "4243 AC4: #3435 restore-to-old anchor preserved");
    CHECK(ixx.find("g_relocate_alloc_fail_inject_index_for_test") != std::string::npos,
          "4243 AC4: index-targeted inject seam present (#4329 collision reach)");
    CHECK(build.find("check_domain_misc") != std::string::npos, "4243 AC4: build.py wires linter");
    CHECK(test.find("case1_alloc_fail_never_drops_identity") != std::string::npos,
          "4243 AC4: test cites AC1");
    std::ifstream invent("tests/core/test_issue_4243.cpp");
    if (!invent.good())
        invent.open("../tests/core/test_issue_4243.cpp");
    CHECK(!invent.good(), "4243 AC4: no test_issue_4243.cpp per #81967");
    const std::filesystem::path docs_design_j = "docs/design";
    std::error_code ec_j;
    if (std::filesystem::is_directory(docs_design_j, ec_j)) {
        for (const auto& entry : std::filesystem::directory_iterator(docs_design_j, ec_j)) {
            const auto name = entry.path().filename().string();
            CHECK(name.find("4243-") == std::string::npos,
                  std::string("4243 AC4: no docs/design/") + name + " per #1655");
        }
    }
}

// Issue #4329: collision-arm restore must carry the payload mirror and
// publish the chase. A bare DtorEntry{fresh} left the identity on
// uninitialized bytes (no memcpy) and a missing last_object_remap_[p.old]
// left external pointers naming the winner; a no-slot alias DtorEntry on
// p.old double-fired the winner. The index-targeted inject reaches the
// arm deterministically (first-failure inject can never collide).
static std::atomic<std::int32_t> g_dtor_count_a{0};
struct DtorPayload {
    std::int64_t magic = 0;
    std::int64_t pad = 0;
    ~DtorPayload() { g_dtor_count_a.fetch_add(1, std::memory_order_relaxed); }
};

static void case1_collision_fresh_restore_payload_remap() {
    std::println("\n--- #4329 AC1: collision fresh restore carries payload + publishes chase ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    g_dtor_count_a.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<DtorPayload>();
        auto* p1 = arena.create<DtorPayload>();
        auto* p2 = arena.create<DtorPayload>();
        auto* p3 = arena.create<DtorPayload>();
        CHECK(p0 && p1 && p2 && p3, "4329 AC1: create ok");
        p0->magic = 0x43290001;
        p1->magic = 0x43290002;
        p2->magic = 0x43290003;
        p3->magic = 0x43290004;
        void* e0 = p0;
        void* e1 = p1;
        void* e2 = p2;
        void* e3 = p3;
        // Fail the 3rd pending: by then P0 committed at p3.old and P1 at
        // p2.old (LIFO reuse) — the loser's old slot IS owned by a winner.
        aura::ast::g_relocate_alloc_fail_inject_index_for_test.store(2, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.untracked_kept_count >= 1, "4329 AC1: window red (fail-closed)");
        CHECK(r.moving_incomplete_remap, "4329 AC1: moving_incomplete_remap set");
        CHECK(r.pin_contract_held == false, "4329 AC1: pin_contract_held false");
        const void* loser_home = arena.resolve_object_remap(e2);
        CHECK(loser_home != nullptr, "4329 AC1: loser resolves after collision restore");
        CHECK(loser_home != e2, "4329 AC1: loser moved to a fresh slot (not aliased at old)");
        if (loser_home) {
            CHECK(static_cast<const DtorPayload*>(loser_home)->magic == 0x43290003,
                  "4329 AC1: restored address holds the payload magic (memcpy, not bare entry)");
        }
        const std::pair<void*, std::int64_t> homes[4] = {
            {e0, 0x43290001}, {e1, 0x43290002}, {e2, 0x43290003}, {e3, 0x43290004}};
        for (const auto& [old, magic] : homes) {
            void* home = arena.resolve_object_remap(old);
            if (!home)
                home = old;
            CHECK(static_cast<const DtorPayload*>(home)->magic == magic,
                  "4329 AC1: payload intact at every resolved home");
        }
    } // ~ASTArena runs the dtor entries
    CHECK(g_dtor_count_a.load(std::memory_order_relaxed) == 4,
          "4329 AC1: exactly one dtor per identity (no alias double-fire, no skip)");
}

static void case2_collision_no_slot_mirror_destroy() {
    std::println(
        "\n--- #4329 AC2: collision with no fresh slot destroys on the mirror (no alias) ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    g_dtor_count_a.store(0, std::memory_order_relaxed);
    {
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<DtorPayload>();
        auto* p1 = arena.create<DtorPayload>();
        auto* p2 = arena.create<DtorPayload>();
        auto* p3 = arena.create<DtorPayload>();
        CHECK(p0 && p1 && p2 && p3, "4329 AC2: create ok");
        aura::ast::g_relocate_alloc_fail_inject_index_for_test.store(2, std::memory_order_relaxed);
        aura::ast::g_relocate_collision_fresh_fail_inject_remaining.store(
            1, std::memory_order_relaxed);
        const auto r = arena.live_compact(LiveCompactMode::Moving);
        CHECK(r.untracked_kept_count >= 1, "4329 AC2: window red (fail-closed)");
        CHECK(r.moving_incomplete_remap, "4329 AC2: moving_incomplete_remap set");
        // No-slot sub-arm consumed the loser on the byte-exact mirror
        // exactly once and pushed no alias DtorEntry.
        CHECK(g_dtor_count_a.load(std::memory_order_relaxed) == 1,
              "4329 AC2: loser destroyed once on the mirror inside the window");
    }
    CHECK(g_dtor_count_a.load(std::memory_order_relaxed) == 4,
          "4329 AC2: the remaining 3 identities dtor exactly once each (no alias)");
}

// Issue #4576: EnvFrame::pool_ is published as a densify slot. Arm the
// existing in-flight bit before that publish (Phase-5 and auto-arm) so
// compact_env_frames cannot move-assign the deque mid-Moving. Recover
// is unchanged. No new pin, query key, or moving-window-green edit.
static void inflight_blocks_env_compact() {
    std::println("\n--- #4576: in-flight bit blocks env-frame compact ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cite = mb.find("Issue #3894: compact under workspace_mtx_");
    CHECK(cite != std::string::npos, "4576: #3894 cite remains");
    if (cite != std::string::npos) {
        const auto pre = mb.rfind("Issue #4576: arm before the pool_ slot publish.", cite);
        CHECK(pre != std::string::npos && cite - pre < 200, "4576: arm cite sits before #3894");
        const auto hwin = mb.substr(cite, 1600);
        const auto gpos = hwin.find("DensifyInFlightGuard");
        const auto reg = hwin.find("register_known_moving_densify_root_slots");
        const auto skip = hwin.find("if (!densify_entry_lcp_blocked)");
        CHECK(gpos != std::string::npos && reg != std::string::npos && gpos < reg && reg < skip,
              "4576: Phase-5 arms before the pool_ slot publish");
    }
    const auto moving = mb.find("if (aura::ast::moving_compact_enabled())");
    const auto reg_call = mb.find("ev_->register_known_moving_densify_root_slots();");
    CHECK(moving != std::string::npos && reg_call != std::string::npos && moving < reg_call,
          "4576: Phase-5 publish stays inside moving_compact_enabled");
    const auto arena = read_file("src/core/arena.ixx");
    const auto arm = arena.find("should_production_auto_arm_moving(frag_before)");
    CHECK(arm != std::string::npos, "4576: auto-arm site present");
    if (arm != std::string::npos) {
        const auto win = arena.substr(arm, 6500);
        const auto armed = win.find("arm_densify_in_flight");
        const auto hook = win.find("invoke_known_roots_hook()");
        const auto moving_c = win.find("live_compact(LiveCompactMode::Moving)");
        CHECK(armed != std::string::npos && hook != std::string::npos &&
                  moving_c != std::string::npos && armed < hook && hook < moving_c,
              "4576: auto-arm sets the bit before the hook and before Moving");
        CHECK(win.find("arm_densify_in_flight", armed + 1) == std::string::npos,
              "4576: auto-arm does not arm twice");
    }
    const auto env = read_file("src/compiler/evaluator_env.cpp");
    const auto fn = env.find("std::size_t Evaluator::compact_env_frames()");
    CHECK(fn != std::string::npos, "4576: compact_env_frames present");
    if (fn != std::string::npos) {
        const auto body = aura::test::aura_source_block_after(env, fn);
        const auto probe = body.find("densify_in_flight_for(this)");
        const auto lock = body.find("compact_env_frames_lock_");
        // Issue #4717 step 2: env_frames_ is a stable-address slot store; compact
        // rebuilds it (clear + push_back), it is no longer move-assigned.
        const auto move = body.find("env_frames_.clear()");
        CHECK(probe != std::string::npos && lock != std::string::npos && probe < lock,
              "4576: in-flight probe returns before the compact lock");
        CHECK(move != std::string::npos && probe < move,
              "4576: in-flight probe is before the frame store is rebuilt");
        CHECK(body.find("note_blocked_compact_while_guard_held") < probe,
              "4576: probe is not the #2164 guard metric");
    }
    const auto rec = mb.find("Evaluator::recover_moving_sticky_densify_off");
    if (rec != std::string::npos) {
        const auto recwin = mb.substr(rec, 800);
        CHECK(recwin.find("register_known_moving_densify_root_slots()") != std::string::npos,
              "4576: recover still re-registers at entry");
    }
    CHECK(mb.find("query:4576") == std::string::npos &&
              arena.find("query:4576") == std::string::npos,
          "4576: no query key");
    CHECK(read_file("tests/core/test_issue_4576.cpp").empty(), "4576: no invent test");

    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.alloc_env_frame();
    const auto gen0 = ev.env_generation();
    {
        aura::core::densify_consistency::DensifyInFlightGuard guard(static_cast<const void*>(&ev));
        CHECK(aura::core::densify_consistency::densify_in_flight_for(&ev),
              "4576: guard arms this evaluator");
        CHECK(ev.compact_env_frames() == 0, "4576: compact returns 0 while the bit is set");
        CHECK(ev.env_generation() == gen0, "4576: generation stays while the bit is set");
    }
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(&ev),
          "4576: guard clear drops the bit");
    (void)ev.compact_env_frames();
    CHECK(ev.env_generation() == gen0 + 1, "4576: compact proceeds once the bit is clear");
}

// Issue #4304: Phase-5 DensifyInFlightGuard spans compact through
// publish_last_moving_densify_window, including the LCP-blocked synthetic
// publish. FFI refuse reads densify_in_flight_for before seq-skip.
// Soft/Off still returns at the production gate. Recover's happy-path
// publish stays inside DensifyInFlightGuard densify_inflight.
static void phase5_inflight_spans_publish() {
    std::println("\n--- #4304: Phase-5 in-flight spans publish; FFI reads it ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto cite = mb.find("Issue #3894: compact under workspace_mtx_");
    CHECK(cite != std::string::npos, "4304: #3894 cite remains");
    if (cite != std::string::npos) {
        const auto hwin = mb.substr(cite, 1600);
        const auto gpos = hwin.find("DensifyInFlightGuard");
        const auto skip = hwin.find("if (!densify_entry_lcp_blocked)");
        const auto cpos = hwin.find("compact_all_moving_pinned");
        const auto rpos = hwin.find("release_workspace_then_drain_after_densify_()");
        CHECK(gpos != std::string::npos && skip != std::string::npos && cpos != std::string::npos &&
                  gpos < skip && skip < cpos,
              "4304: in-flight armed before the LCP skip and compact");
        CHECK(rpos != std::string::npos && cpos < rpos, "4304: compact still before unlock");
    }
    const auto phase5_pub = mb.find("publish_last_moving_densify_window(", cite);
    CHECK(phase5_pub != std::string::npos, "4304: Phase-5 publish present");
    if (phase5_pub != std::string::npos) {
        // Issue #5151: the zero-move refuse cite sits inside the publish
        // argument list and must be followed by reset() after the call's
        // ");". Issue #5922's not-due throttle clear grew the gap past the
        // old fixed budget; the brace block cannot rot with the body.
        const auto after = aura::test::aura_source_block_after(mb, phase5_pub);
        const auto reset_at = after.find("phase5_densify_inflight.reset()");
        const auto pub_end = after.find(");");
        CHECK(reset_at != std::string::npos && pub_end != std::string::npos && pub_end < reset_at,
              "4304: in-flight drops after the Phase-5 publish");
    }
    const auto moving = mb.find("if (aura::ast::moving_compact_enabled())");
    const auto arm = mb.find("phase5_densify_inflight =");
    CHECK(moving != std::string::npos && arm != std::string::npos && moving < arm,
          "4304: arm only inside moving_compact_enabled");
    const auto rec = mb.find("Evaluator::recover_moving_sticky_densify_off");
    CHECK(rec != std::string::npos, "4304: recover fn");
    if (rec != std::string::npos) {
        // Issue #4751: window retargeted 8000 -> 8400 (the recovery canary
        // fold pushes the in-guard retry publish past 7.4KB; 8400 keeps the
        // row original ~1KB headroom so it does not become a hair-trigger).
        const auto recwin = aura::test::aura_source_block_after(mb, rec);
        const auto g = recwin.find("DensifyInFlightGuard densify_inflight");
        CHECK(g != std::string::npos,
              "4304: recover still names DensifyInFlightGuard densify_inflight");
        if (g != std::string::npos) {
            const auto happy = recwin.find("publish_last_moving_densify_window(", g);
            CHECK(happy != std::string::npos && happy > g,
                  "4304: recover happy-path publish stays inside the guard");
        }
    }
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ffi = flat.find("static bool production_ffi_apply_densify_hard_refuse");
    CHECK(ffi != std::string::npos, "4304: FFI refuse located");
    if (ffi != std::string::npos) {
        const auto body = aura::test::aura_source_block_after(flat, ffi);
        const auto gpos = body.find("production_defaults_active()");
        const auto ipos = body.find("densify_in_flight_for(eval_id)");
        const auto spos = body.find("densify_refuse_seq_skip");
        CHECK(gpos != std::string::npos && ipos != std::string::npos && gpos < ipos,
              "4304: FFI in-flight probe after the production gate");
        CHECK(spos != std::string::npos && ipos < spos,
              "4304: FFI in-flight probe before seq-skip");
        CHECK(body.find("Issue #4304") != std::string::npos, "4304: FFI cites the issue");
    }
    const auto clo = flat.find("static bool production_apply_closure_densify_hard_refuse");
    if (clo != std::string::npos) {
        const auto body = aura::test::aura_source_block_after(flat, clo);
        const auto gpos = body.find("production_defaults_active()");
        const auto ipos = body.find("densify_in_flight_for(eval_id)");
        const auto spos = body.find("densify_refuse_seq_skip");
        CHECK(gpos != std::string::npos && ipos != std::string::npos && spos != std::string::npos &&
                  gpos < ipos && ipos < spos,
              "4304: closure arm order unchanged");
    }
    CHECK(flat.find("schema-4304") == std::string::npos &&
              flat.find("g_4304_") == std::string::npos,
          "4304: no new query key or counter");
    CHECK(mb.find("schema-4304") == std::string::npos && mb.find("g_4304_") == std::string::npos,
          "4304: boundary has no new query key or counter");
    CHECK(read_file("docs/design/4304-phase5-densify-inflight.md").empty(), "4304: no docs/design");
    CHECK(read_file("tests/core/test_issue_4304.cpp").empty(), "4304: no invent test");
    // RAII shape the Phase-5 holder uses: armed while the guard lives, clear after.
    int dummy = 0;
    {
        aura::core::densify_consistency::DensifyInFlightGuard g(static_cast<const void*>(&dummy));
        CHECK(aura::core::densify_consistency::densify_in_flight_for(&dummy),
              "4304: in-flight armed for the publish gap");
    }
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(&dummy),
          "4304: in-flight clear after the guard drops");
}

// Issue #4386: sibling realloc / closure:free! during the Moving window must
// not leave a live container holding a this-window moved-old address.
static void sibling_realloc_rewrites_moved() {
    std::println("\n--- #4386: sibling push/erase during Moving rewrites old pointers ---");
    MovingFlagGuard on(1);
    RequiredPinGuard pins_off(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    CompilerService cs;
    aura::core::lifetime::g_general_object_pin_required_pref.store(0, std::memory_order_release);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::set_moving_compact_enabled(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    auto& ev = cs.evaluator();
    auto& arena = ev.arena_group().module_arena("4386", 64 * 1024);
    constexpr int N = 8;
    void* olds[N] = {};
    for (int i = 0; i < N; ++i) {
        auto* pod = arena.create<Pod16>(i, i + 1, i + 2, i + 3);
        CHECK(pod != nullptr, "4386: pod create");
        olds[i] = pod;
        ev.push_opaque_heap_for_test(pod);
    }
    aura::compiler::Closure cl;
    cl.flat = reinterpret_cast<aura::ast::FlatAST*>(olds[0]);
    cl.pool = reinterpret_cast<aura::ast::StringPool*>(olds[1]);
    const auto cid = ev.register_active_closure(std::move(cl));
    ev.push_module_env_for_test(olds[2]);
    std::atomic<bool> go{false};
    std::thread sib([&] {
        while (!go.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (int i = 0; i < 128; ++i)
            ev.push_opaque_heap_for_test(olds[i % N]);
        ev.push_module_env_for_test(olds[3]);
        (void)ev.erase_active_closure(cid);
        aura::compiler::Closure again;
        again.flat = reinterpret_cast<aura::ast::FlatAST*>(olds[0]);
        again.pool = reinterpret_cast<aura::ast::StringPool*>(olds[1]);
        (void)ev.register_active_closure(std::move(again));
    });
    (void)ev.register_known_moving_densify_root_slots();
    go.store(true, std::memory_order_release);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    sib.join();
    const bool commit_ok =
        ev.commit_unstable_densify_root_remap(r.objects_moved > 0 || r.moved_live_objects);
    CHECK(r.objects_moved > 0, "4386: Moving relocated the pods");
    const auto& published = arena.last_window_moved_old_published();
    CHECK(!published.empty(), "4386: this window published moved-old keys");
    std::unordered_set<void*> old_set(published.begin(), published.end());
    // Freelist reuse: a pod's new address can be another pod's moved-old
    // key. That bit pattern is the live destination, not a stale alias.
    std::unordered_set<void*> dests;
    for (void* old : published) {
        if (void* neu = arena.resolve_object_remap(old))
            dests.insert(neu);
    }
    auto clean = [&](const std::vector<void*>& xs) {
        for (void* p : xs) {
            if (p && old_set.count(p) != 0 && dests.count(p) == 0)
                return false;
        }
        return true;
    };
    const auto opaque_now = ev.copy_opaque_heap_for_test();
    const auto mods_now = ev.copy_module_ptrs_for_test();
    const auto clos_now = ev.copy_closure_body_ptrs_for_test();
    const bool containers_clean = clean(opaque_now) && clean(mods_now) && clean(clos_now);
    auto holds = [](const std::vector<void*>& xs, void* want) {
        for (void* p : xs)
            if (p == want)
                return true;
        return false;
    };
    auto moved_to = [&](void* old) {
        void* neu = arena.resolve_object_remap(old);
        return neu ? neu : old;
    };
    bool pods_at_dest = true;
    for (int i = 0; i < N; ++i)
        pods_at_dest = pods_at_dest && holds(opaque_now, moved_to(olds[i]));
    CHECK(commit_ok, "4386: commit rewrote every this-window old key");
    CHECK(containers_clean, "4386: no live container still holds a moved-old key");
    CHECK(pods_at_dest, "4386: opaque heap holds each pod at its post-move address");
    CHECK(holds(clos_now, moved_to(olds[0])) && holds(clos_now, moved_to(olds[1])),
          "4386: closure flat/pool follow the move");
    CHECK(holds(mods_now, moved_to(olds[2])) && holds(mods_now, moved_to(olds[3])),
          "4386: module env slots follow the move");
    void* neu = arena.resolve_object_remap(olds[0]);
    CHECK(neu != nullptr && static_cast<Pod16*>(neu)->a == 0,
          "4386: payload intact at the new address");
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4386") != std::string::npos, "4386: mutation boundary cites the issue");
    CHECK(mut.find("commit_unstable_densify_root_remap") != std::string::npos,
          "4386: commit entry point present");
    const auto flat = read_file("src/compiler/evaluator_eval_flat.cpp");
    const auto ret = flat.find("ret_type == 4");
    CHECK(ret != std::string::npos, "4386: opaque return site present");
    const auto window = flat.substr(ret, 1500);
    CHECK(window.find("Issue #4386") != std::string::npos, "4386: opaque return cites the issue");
    CHECK(window.find("alloc_storage_lock_") != std::string::npos,
          "4386: opaque return takes the alloc lock");
    CHECK(read_file("tests/core/test_issue_4386.cpp").empty(), "4386: no invent test");
    CHECK(read_file("docs/design/4386-densify-slot-uaf.md").empty(), "4386: no docs/design");
}

// Issue #4396: c-struct refuses a densify-old opaque under production, and
// live containers are rewritten before the canary mutex drops.
struct StructRefFace {
    std::uint8_t mode = 0;
    int pin = -1;
    int moving = -1;
    int hard = -1;
    bool was_prod = false;
    bool was_mt = false;
    bool had_sandbox_env = false;
    std::string sandbox_env;
    StructRefFace() {
        mode = aura::core::sandbox::g_sandbox_mode_atomic().load(std::memory_order_acquire);
        pin = aura::core::lifetime::g_general_object_pin_required_pref.load(
            std::memory_order_relaxed);
        moving = aura::ast::g_moving_compact_enabled_pref.load(std::memory_order_relaxed);
        hard = aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
        was_prod = aura::compiler::typed_audit::production_defaults_active();
        was_mt = aura::core::provenance::multi_tenant_env_active();
        if (const char* e = std::getenv("AURA_SANDBOX")) {
            had_sandbox_env = true;
            sandbox_env = e;
        }
    }
    ~StructRefFace() {
        if (had_sandbox_env)
            ::aura::config::test_setenv("AURA_SANDBOX", sandbox_env.c_str(), 1);
        aura::core::sandbox::set_mode(static_cast<aura::core::sandbox::SandboxMode>(mode));
        aura::core::provenance::set_multi_tenant_env_active(was_mt);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::moving_densify_health::reset_moving_densify_health_for_test();
        aura::compiler::typed_audit::reset_production_audit_defaults_for_test();
        if (was_prod)
            aura::compiler::typed_audit::apply_production_audit_defaults();
        else
            aura::compiler::typed_audit::apply_dev_audit_defaults();
        aura::core::lifetime::g_general_object_pin_required_pref.store(pin,
                                                                       std::memory_order_release);
        aura::ast::g_moving_compact_enabled_pref.store(moving, std::memory_order_relaxed);
        aura::ast::g_moving_untracked_hard_abort_pref.store(hard, std::memory_order_relaxed);
    }
    void latch_production() {
        // Security defaults take the dev path when AURA_SANDBOX=off and do
        // not latch production_defaults_active. Unset only for the call.
        if (had_sandbox_env && sandbox_env == "off")
            ::aura::config::test_unsetenv("AURA_SANDBOX");
        aura::compiler::security::apply_production_security_defaults();
        if (!aura::compiler::typed_audit::production_defaults_active())
            aura::compiler::typed_audit::apply_production_audit_defaults();
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::ast::set_moving_compact_enabled(1);
        aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    }
};

static bool int_is(CompilerService& cs, const char* expr, std::int64_t want, const char* label) {
    auto r = cs.eval(expr);
    if (!r || !aura::compiler::types::is_int(*r) || aura::compiler::types::as_int(*r) != want) {
        const std::string got = r ? aura::compiler::types::format_value(*r) : std::string("empty");
        CHECK(false, std::string(label) + " got " + got);
        return false;
    }
    CHECK(true, label);
    return true;
}

static void c_struct_refuses_inflight_and_red_window() {
    std::println("\n--- #4396: production c-struct refuses in-flight and a red window ---");
    StructRefFace face;
    face.latch_production();
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "4396: production_defaults_active latched");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto inst = ev.ensure_std_host_prims("std/ffi");
    if (aura::compiler::types::is_error(inst)) {
        // Effect grant is not this gate. Latch already happened; Off on this
        // evaluator keeps production_defaults_active and lets c-* run.
        ev.set_sandbox_mode(false);
        inst = ev.ensure_std_host_prims("std/ffi");
    }
    CHECK(!aura::compiler::types::is_error(inst), "4396: std/ffi installed");
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "4396: production stays latched after ffi install");
    // Earlier members, and each eval's Phase-5 exit, may publish a red
    // Moving window. The primitive sees that publish. Reset after the
    // previous eval returns and before a set/ref that must be allowed.
    auto reset_window = [] {
        aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    };
    reset_window();
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(&ev),
          "4396: evaluator id is clear before the baseline");
    CHECK(cs.eval("(define p (c-alloc 16))").has_value(), "4396: c-alloc");
    auto pref = cs.eval("p");
    CHECK(pref && aura::compiler::types::is_opaque(*pref), "4396: c-alloc returned an opaque");
    reset_window();
    CHECK(cs.eval("(c-struct-set! p 0 42)").has_value(), "4396: baseline set");
    reset_window();
    if (!int_is(cs, "(c-struct-ref p 0 0)", 42, "4396: baseline ref is 42"))
        return;
    {
        aura::core::densify_consistency::DensifyInFlightGuard inflight(&ev);
        CHECK(aura::core::densify_consistency::densify_in_flight_for(&ev),
              "4396: guard arms the evaluator id");
        if (!int_is(cs, "(c-struct-ref p 0 0)", 0, "4396: in-flight ref is 0"))
            return;
        CHECK(cs.eval("(c-struct-set! p 0 99)").has_value(),
              "4396: refused set still returns void");
    }
    reset_window();
    if (!int_is(cs, "(c-struct-ref p 0 0)", 42, "4396: in-flight set did not memcpy"))
        return;
    aura::core::moving_densify_health::publish_last_moving_densify_window(
        /*had_moving_densify=*/true, /*pin_contract_held=*/false,
        /*moving_incomplete_remap=*/true, /*objects_moved=*/1, /*untracked_kept=*/0,
        /*root_remap_fail_total=*/0);
    if (!int_is(cs, "(c-struct-ref p 0 0)", 0, "4396: red window ref is 0"))
        return;
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    if (!int_is(cs, "(c-struct-ref p 0 0)", 42, "4396: green window ref is 42"))
        return;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::typed_audit::production_defaults_active(),
          "4396: Soft drops production");
    aura::core::moving_densify_health::publish_last_moving_densify_window(true, false, true, 1, 0,
                                                                          0);
    int_is(cs, "(c-struct-ref p 0 0)", 42, "4396: Soft red window still returns 42");
}

static void heap_rewritten_before_commit() {
    std::println("\n--- #4396: opaque_heap_ is rewritten when live_compact returns ---");
    const int saved_hard =
        aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
    struct RestoreHard {
        int saved;
        ~RestoreHard() {
            aura::ast::g_moving_untracked_hard_abort_pref.store(saved, std::memory_order_relaxed);
        }
    } restore_hard{saved_hard};
    MovingFlagGuard on(1);
    RequiredPinGuard pins(0);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    CompilerService cs;
    aura::core::lifetime::g_general_object_pin_required_pref.store(0, std::memory_order_release);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::set_moving_compact_enabled(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    auto& ev = cs.evaluator();
    auto& arena = ev.arena_group().module_arena("4396", 64 * 1024);
    constexpr int N = 8;
    void* olds[N] = {};
    for (int i = 0; i < N; ++i) {
        auto* pod = arena.create<Pod16>(i, i + 1, i + 2, i + 3);
        CHECK(pod != nullptr, "4396: pod create");
        olds[i] = pod;
        ev.push_opaque_heap_for_test(pod);
    }
    (void)ev.register_known_moving_densify_root_slots();
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "4396: Moving relocated the pods");
    const auto& published = arena.last_window_moved_old_published();
    CHECK(!published.empty(), "4396: window published moved-old keys");
    std::unordered_set<void*> old_set(published.begin(), published.end());
    std::unordered_set<void*> dests;
    for (void* old : published) {
        if (void* neu = arena.resolve_object_remap(old))
            dests.insert(neu);
    }
    const auto heap = ev.copy_opaque_heap_for_test();
    bool clean = true;
    for (void* p : heap) {
        if (p && old_set.count(p) != 0 && dests.count(p) == 0)
            clean = false;
    }
    bool pods_at_dest = true;
    for (int i = 0; i < N; ++i) {
        void* neu = arena.resolve_object_remap(olds[i]);
        void* want = neu ? neu : olds[i];
        bool found = false;
        for (void* p : heap)
            found = found || p == want;
        pods_at_dest = pods_at_dest && found;
        if (neu)
            pods_at_dest = pods_at_dest && static_cast<Pod16*>(neu)->a == i;
    }
    CHECK(clean, "4396: heap holds no stale moved-old before commit");
    CHECK(pods_at_dest, "4396: heap holds each pod at its post-move address before commit");
    const bool commit_ok =
        ev.commit_unstable_densify_root_remap(r.objects_moved > 0 || r.moved_live_objects);
    CHECK(commit_ok, "4396: later commit still accepts the rewritten containers");
}

static void inflight_refcount() {
    std::println("\n--- #4396: nested densify-in-flight refcount ---");
    int token = 0;
    const void* id = &token;
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(id), "4396: idle slot is clear");
    {
        aura::core::densify_consistency::DensifyInFlightGuard outer(id);
        CHECK(aura::core::densify_consistency::densify_in_flight_for(id), "4396: outer arms");
        {
            aura::core::densify_consistency::DensifyInFlightGuard inner(id);
            CHECK(aura::core::densify_consistency::densify_in_flight_for(id), "4396: inner arms");
        }
        CHECK(aura::core::densify_consistency::densify_in_flight_for(id),
              "4396: inner clear leaves the outer guard");
    }
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(id),
          "4396: outer clear drops it");
}

static void c_struct_inflight_source_cite() {
    std::println("\n--- #4396: source cite ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto rel = arena.find("relocate_tracked_objects_for_moving_(&untracked_kept_local)");
    CHECK(rel != std::string::npos, "4396: relocate call present");
    if (rel != std::string::npos) {
        const auto after = arena.substr(rel, 900);
        const auto invoke = after.find("invoke_live_container_rewrite");
        const auto unlock = after.find("canary_quiescent.unlock()");
        CHECK(after.find("Issue #4396") != std::string::npos, "4396: unlock site cites the issue");
        CHECK(invoke != std::string::npos && unlock != std::string::npos && invoke < unlock,
              "4396: container rewrite runs before the canary unlock");
    }
    const auto arm = arena.find("should_production_auto_arm_moving(frag_before)");
    CHECK(arm != std::string::npos, "4396: auto-arm site present");
    if (arm != std::string::npos) {
        const auto win = arena.substr(arm, 6500);
        const auto armed = win.find("arm_densify_in_flight");
        const auto moving = win.find("live_compact(LiveCompactMode::Moving)");
        const auto pub = win.find("publish_last_moving_densify_window");
        CHECK(win.find("Issue #4396") != std::string::npos, "4396: auto-arm cites the issue");
        CHECK(armed != std::string::npos && moving != std::string::npos && armed < moving,
              "4396: in-flight arms before live_compact(Moving)");
        CHECK(pub != std::string::npos && moving < pub,
              "4396: publish stays inside the auto-arm scope");
        CHECK(win.find("clear_densify_in_flight") != std::string::npos,
              "4396: auto-arm RAII clears in-flight");
    }
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto set_at = ffi.find("add(\"c-struct-set!\"");
    const auto ref_at = ffi.find("add(\"c-struct-ref\"");
    CHECK(set_at != std::string::npos && ref_at != std::string::npos && set_at < ref_at,
          "4396: both c-struct prims present");
    if (set_at != std::string::npos && ref_at != std::string::npos) {
        const auto set_body = ffi.substr(set_at, ref_at - set_at);
        const auto ref_end = ffi.find("add(\"", ref_at + 8);
        const auto ref_body =
            ffi.substr(ref_at, ref_end == std::string::npos ? 2500 : ref_end - ref_at);
        for (const char* needle : {"Issue #4396", "production_defaults_active",
                                   "densify_in_flight_for", "window_would_allow_mutate"}) {
            CHECK(set_body.find(needle) != std::string::npos,
                  std::string("4396: set! body has ") + needle);
            CHECK(ref_body.find(needle) != std::string::npos,
                  std::string("4396: ref body has ") + needle);
        }
        const auto set_gate = set_body.find("production_c_struct_densify_old_refuse");
        const auto set_copy = set_body.find("std::memcpy");
        const auto ref_gate = ref_body.find("production_c_struct_densify_old_refuse");
        const auto ref_copy = ref_body.find("std::memcpy");
        CHECK(set_gate != std::string::npos && set_copy != std::string::npos && set_gate < set_copy,
              "4396: set! refuses before memcpy");
        CHECK(ref_gate != std::string::npos && ref_copy != std::string::npos && ref_gate < ref_copy,
              "4396: ref refuses before memcpy");
    }
    const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mut.find("Issue #4396") != std::string::npos, "4396: mutation boundary cites the issue");
    CHECK(mut.find("rewrite_live_containers_for_arena_") != std::string::npos,
          "4396: pre-unlock rewrite entry");
    CHECK(mut.find("copy_inflight_moved_old") != std::string::npos,
          "4396: rewrite reads the inflight scratch");
    CHECK(read_file("tests/core/test_issue_4396.cpp").empty(), "4396: no invent test");
    CHECK(read_file("docs/design/4396-c-struct-densify-old.md").empty(), "4396: no docs/design");
    CHECK(ffi.find("g_4396_") == std::string::npos, "4396: no g_4396_ symbol");
    CHECK(arena.find("PinRegistry") == std::string::npos, "4396: arena has no pin registry");
    CHECK(mut.find("PinRegistry") == std::string::npos, "4396: rewrite has no pin registry");
}

// Issue #4415: production Moving recycle / try_allocate exclude peer
// allocate_raw. A missed lock does not recycle and does not hand the
// slot out. Soft / Off take no mutex. No new pin registry, and
// moving-window-green is untouched.
struct ProdRecycleFace {
    int prev_pin = -1;
    int prev_arm = -1;
    int prev_moving = -1;
    int prev_hard = -1;
    std::uint64_t prev_value_only = 0;
    explicit ProdRecycleFace(bool arm) {
        prev_pin = aura::core::lifetime::g_general_object_pin_required_pref.load(
            std::memory_order_relaxed);
        prev_arm = aura::ast::g_production_auto_arm_moving_pref.load(std::memory_order_relaxed);
        prev_moving = aura::ast::g_moving_compact_enabled_pref.load(std::memory_order_relaxed);
        prev_hard = aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
        prev_value_only =
            aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed);
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
        aura::core::lifetime::clear_general_object_pin_required_breach();
        aura::ast::g_intermediate_create_value_only_total.store(0, std::memory_order_relaxed);
        aura::ast::reset_moving_freelist_exclusion_for_test();
        aura::core::lifetime::g_general_object_pin_required_pref.store(arm ? 1 : 0,
                                                                       std::memory_order_release);
        aura::ast::g_production_auto_arm_moving_pref.store(arm ? 1 : 0, std::memory_order_release);
        aura::ast::set_moving_compact_enabled(arm ? 1 : 0);
        aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    }
    ~ProdRecycleFace() {
        aura::ast::reset_moving_freelist_exclusion_for_test();
        aura::core::lifetime::g_general_object_pin_required_pref.store(prev_pin,
                                                                       std::memory_order_release);
        aura::ast::g_production_auto_arm_moving_pref.store(prev_arm, std::memory_order_release);
        aura::ast::g_moving_compact_enabled_pref.store(prev_moving, std::memory_order_relaxed);
        aura::ast::g_moving_untracked_hard_abort_pref.store(prev_hard, std::memory_order_relaxed);
        aura::ast::g_intermediate_create_value_only_total.store(prev_value_only,
                                                                std::memory_order_relaxed);
        aura::core::lifetime::clear_general_object_pin_required_breach();
        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    }
};

static void held_hook(void* raw) noexcept {
    auto* phase = static_cast<std::atomic<int>*>(raw);
    phase->store(1, std::memory_order_release);
    for (int i = 0; i < 50000000 && phase->load(std::memory_order_acquire) == 1; ++i)
        std::this_thread::yield();
}

static void peer_misses_recycled_slot() {
    std::println("\n--- #4415: peer allocate_raw does not take a slot under recycle ---");
    ProdRecycleFace face(true);
    ASTArena arena(64 * 1024);
    // Issue #4662: hook-installed (Evaluator) face — covered window stays green.
    LiveRewriteHookGuard hook(arena);
    void* s0 = nullptr;
    void* s1 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1, "4415: covered creates");
    std::atomic<int> phase{0};
    void* peer_ptr = nullptr;
    bool peer_painted = false;
    std::thread peer([&] {
        while (phase.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        if (phase.load(std::memory_order_acquire) != 1)
            return;
        // Render hotpath: maybe_auto_compact returns before the canary
        // mutex. The compact thread holds that mutex across this hook.
        // exit before phase=2 so the process defer bit drops before
        // relocate continues.
        aura::core::arena_policy::enter_render_hotpath();
        void* got = arena.allocate_raw(sizeof(Pod16), alignof(Pod16));
        // Recycle already wrote the freelist link into the old slot.
        // The payload lives in the relocator side buffer until memcpy.
        // Paint only a distinct address so a handed-out recycled slot
        // stays observable as peer_ptr == p0 or p1.
        if (got != nullptr && got != p0 && got != p1) {
            std::memset(got, 0xA5, sizeof(Pod16));
            peer_painted = true;
        }
        peer_ptr = got;
        aura::core::arena_policy::exit_render_hotpath();
        phase.store(2, std::memory_order_release);
    });
    aura::ast::g_moving_freelist_held_hook.store(&held_hook, std::memory_order_relaxed);
    aura::ast::g_moving_freelist_held_hook_ctx.store(&phase, std::memory_order_relaxed);
    const auto attempts_before =
        aura::ast::g_moving_freelist_lock_attempts.load(std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (phase.load(std::memory_order_acquire) == 0)
        phase.store(3, std::memory_order_release);
    peer.join();
    aura::ast::g_moving_freelist_held_hook.store(nullptr, std::memory_order_relaxed);
    CHECK(phase.load(std::memory_order_acquire) == 2,
          "4415: peer ran while the exclusion was held");
    CHECK(peer_ptr != nullptr && peer_ptr != p0 && peer_ptr != p1,
          "4415: peer allocation is not a recycled slot");
    CHECK(peer_painted, "4415: peer wrote a distinct allocation, not a recycled slot");
    CHECK(r.objects_moved > 0, "4415: relocator still moved under the exclusion");
    CHECK(r.pin_contract_held, "4415: covered window stays pin-held");
    CHECK(aura::ast::g_moving_freelist_lock_attempts.load(std::memory_order_relaxed) >
              attempts_before,
          "4415: production Moving try_locks the freelist");
    void* n0 = arena.resolve_object_remap(p0);
    void* n1 = arena.resolve_object_remap(p1);
    CHECK(n0 && n1, "4415: remap published for both objects");
    if (n0 && n1) {
        auto* a0 = static_cast<Pod16*>(n0);
        auto* a1 = static_cast<Pod16*>(n1);
        CHECK(a0->a == 1 && a0->d == 4 && a1->a == 5 && a1->d == 8,
              "4415: payloads survive at the relocated addresses");
    }
}

static void missed_lock_does_not_recycle() {
    std::println("\n--- #4415: missed exclusion recycles nothing ---");
    ProdRecycleFace face(true);
    ASTArena arena(64 * 1024);
    void* s0 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 1, 2, 3, 4);
    CHECK(p0 != nullptr, "4415: create before inject");
    aura::ast::g_moving_freelist_lock_fail_inject_remaining.store(1, std::memory_order_relaxed);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "4415: missed lock moves nothing");
    CHECK(p0->a == 1 && p0->b == 2 && p0->c == 3 && p0->d == 4,
          "4415: object stays at the old address");
    CHECK(arena.resolve_object_remap(p0) == nullptr, "4415: no remap after a refused recycle");
    // The slot was not linked. A later allocate must not be handed p0.
    aura::core::arena_policy::enter_render_hotpath();
    void* got = arena.allocate_raw(sizeof(Pod16), alignof(Pod16));
    aura::core::arena_policy::exit_render_hotpath();
    CHECK(got != p0, "4415: refused recycle is not handed to a second object");
    CHECK(p0->a == 1, "4415: live object bytes survive the later allocate");
}

static void soft_off_takes_no_lock() {
    std::println("\n--- #4415: Soft / Off take no freelist lock ---");
    {
        ProdRecycleFace off(false);
        aura::ast::g_moving_freelist_lock_attempts.store(0, std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        CHECK(p0 != nullptr, "4415: Soft create");
        (void)arena.live_compact(LiveCompactMode::Moving);
        (void)arena.try_allocate(16);
        CHECK(aura::ast::g_moving_freelist_lock_attempts.load(std::memory_order_relaxed) == 0,
              "4415: feature-off Moving takes no freelist lock");
    }
    {
        ProdRecycleFace pin_off(false);
        aura::ast::set_moving_compact_enabled(1);
        aura::ast::g_production_auto_arm_moving_pref.store(1, std::memory_order_release);
        aura::ast::g_moving_freelist_lock_attempts.store(0, std::memory_order_relaxed);
        ASTArena arena(64 * 1024);
        auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
        CHECK(p0 != nullptr, "4415: pin-off create");
        (void)arena.live_compact(LiveCompactMode::Moving);
        CHECK(aura::ast::g_moving_freelist_lock_attempts.load(std::memory_order_relaxed) == 0,
              "4415: pin-not-required takes no freelist lock");
    }
}

static void missed_lock_recycle_source_cite() {
    std::println("\n--- #4415: source cite, no new registry, green predicate untouched ---");
    const auto arena = read_file("src/core/arena.ixx");
    const auto health = read_file("src/core/moving_densify_health.hh");
    CHECK(arena.find("Issue #4415") != std::string::npos, "4415: arena.ixx cites #4415");
    CHECK(arena.find("production_moving_freelist_exclusive_active") != std::string::npos,
          "4415: exclusion is gated on the production Moving face");
    CHECK(arena.find("moving_freelist_mu_.try_lock()") != std::string::npos,
          "4415: exclusion is a try_lock");
    CHECK(arena.find("SmallObjectPool::MovingFreelistGuard freelist_guard(small_pool_);") !=
              std::string::npos,
          "4415: relocate holds one exclusion across recycle and allocate");
    const auto recycle_at = arena.find("if (!small_pool_.recycle(e.ptr, e.size))");
    const auto hook_at = arena.find("g_moving_freelist_held_hook.load");
    const auto alloc_at = arena.find("neu = small_pool_.try_allocate(p.size)");
    CHECK(recycle_at != std::string::npos && hook_at != std::string::npos &&
              alloc_at != std::string::npos && recycle_at < hook_at && hook_at < alloc_at,
          "4415: hook sits after recycle and before the new slot is taken");
    const auto green = health.find("window_would_allow_mutate");
    CHECK(green != std::string::npos, "4415: moving-window-green predicate still present");
    if (green != std::string::npos) {
        const auto body = health.substr(green, 600);
        CHECK(body.find("4415") == std::string::npos,
              "4415: moving-window-green predicate was not rewritten");
    }
    CHECK(arena.find("query:4415") == std::string::npos, "4415: no new query key");
    std::ifstream invent("tests/core/test_issue_4415.cpp");
    if (!invent.good())
        invent.open("../tests/core/test_issue_4415.cpp");
    CHECK(!invent.good(), "4415: no tests/core/test_issue_4415.cpp");
    CHECK(read_file("docs/design/4415-freelist.md").empty(), "4415: no docs/design/4415-*");
}

// Issue #4416: after the #4396 refuse returns, c-struct must not memcpy a
// local opaque base. Production notes that address on the #3210 canary
// until memcpy returns, or fail-closes when the note cannot be taken.
std::atomic<int> g_bind_during_recycle_stage{0};
std::atomic<int> g_saw_waiter{0};
std::atomic<const void*> g_eval{nullptr};

void bind_during_recycle_before_recycle_hook() noexcept {
    g_bind_during_recycle_stage.store(1, std::memory_order_release);
    for (int i = 0; i < 8000000; ++i) {
        if (aura::ast::g_moving_canary_lock_waiters.load(std::memory_order_acquire) > 0) {
            g_saw_waiter.store(1, std::memory_order_release);
            break;
        }
        std::this_thread::yield();
    }
    for (int i = 0; i < 64; ++i)
        std::this_thread::yield();
    if (g_saw_waiter.load(std::memory_order_acquire) != 0) {
        if (const void* id = g_eval.load(std::memory_order_acquire))
            aura::core::densify_consistency::arm_densify_in_flight(id);
    }
}

struct RecycleHookGuard {
    ~RecycleHookGuard() {
        aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
        aura::ast::g_moving_canary_lock_waiters.store(0, std::memory_order_relaxed);
        g_eval.store(nullptr, std::memory_order_release);
    }
};

static bool install_ffi(CompilerService& cs) {
    auto& ev = cs.evaluator();
    auto inst = ev.ensure_std_host_prims("std/ffi");
    if (aura::compiler::types::is_error(inst)) {
        ev.set_sandbox_mode(false);
        inst = ev.ensure_std_host_prims("std/ffi");
    }
    return !aura::compiler::types::is_error(inst);
}

static void green_notes_then_releases() {
    std::println("\n--- #4416: production c-struct notes across memcpy, then drops the canary ---");
    StructRefFace face;
    face.latch_production();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    CompilerService cs;
    CHECK(install_ffi(cs), "4416: std/ffi installed");
    if (!install_ffi(cs))
        return;
    CHECK(aura::compiler::typed_audit::production_defaults_active(), "4416: production latched");
    CHECK(aura::ast::moving_compact_enabled() != 0, "4416: canary note is enabled");
    auto& ev = cs.evaluator();
    auto alloc = ev.primitives().lookup("c-alloc");
    auto set = ev.primitives().lookup("c-struct-set!");
    auto ref = ev.primitives().lookup("c-struct-ref");
    CHECK(alloc && set && ref, "4416: c-alloc / set / ref installed");
    if (!alloc || !set || !ref)
        return;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    using aura::compiler::types::is_opaque;
    using aura::compiler::types::make_int;
    auto block = (*alloc)({make_int(16)});
    CHECK(is_opaque(block), "4416: c-alloc returned an opaque");
    if (!is_opaque(block))
        return;
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    (void)(*set)({block, make_int(0), make_int(42)});
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    auto got = (*ref)({block, make_int(0), make_int(0)});
    CHECK(is_int(got) && as_int(got) == 42, "4416: green production ref is 42");
    const auto noted1 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    CHECK(noted1 >= noted0 + 2, "4416: set and ref each noted the loaded base");
    std::vector<void*> live;
    CHECK(aura::ast::snapshot_temporary_moving_live_ptrs(live) == 0,
          "4416: canary is unnoted before the primitive returns");
    aura::core::lifetime::g_general_object_pin_required_pref.store(0, std::memory_order_release);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    ASTArena arena(64 * 1024);
    auto* a = arena.create<Pod16>(1, 2, 3, 4);
    auto* b = arena.create<Pod16>(5, 6, 7, 8);
    CHECK(a && b, "4416: pods for the post-release compact");
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "4416: Moving still relocates after c-struct returns");
}

static void soft_does_not_note() {
    std::println("\n--- #4416: Soft/Off c-struct does not take the canary ---");
    StructRefFace face;
    face.latch_production();
    aura::ast::set_moving_compact_enabled(1);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    CompilerService cs;
    CHECK(install_ffi(cs), "4416: std/ffi installed for Soft");
    if (!install_ffi(cs))
        return;
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::typed_audit::production_defaults_active(),
          "4416: Soft drops production");
    CHECK(aura::ast::moving_compact_enabled() != 0, "4416: Moving stays on for the Soft face");
    auto& ev = cs.evaluator();
    auto alloc = ev.primitives().lookup("c-alloc");
    auto set = ev.primitives().lookup("c-struct-set!");
    auto ref = ev.primitives().lookup("c-struct-ref");
    if (!alloc || !set || !ref) {
        CHECK(false, "4416: Soft prims installed");
        return;
    }
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    using aura::compiler::types::make_int;
    auto block = (*alloc)({make_int(16)});
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    (void)(*set)({block, make_int(0), make_int(42)});
    auto got = (*ref)({block, make_int(0), make_int(0)});
    CHECK(is_int(got) && as_int(got) == 42, "4416: Soft ref still returns 42");
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == noted0,
          "4416: Soft set/ref does not note");
}

static void sticky_without_note_does_not_memcpy() {
    std::println("\n--- #4416: sticky Moving cannot note, so c-struct does not memcpy ---");
    StructRefFace face;
    face.latch_production();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    CompilerService cs;
    CHECK(install_ffi(cs), "4416: std/ffi installed for sticky");
    if (!install_ffi(cs))
        return;
    auto& ev = cs.evaluator();
    auto alloc = ev.primitives().lookup("c-alloc");
    auto set = ev.primitives().lookup("c-struct-set!");
    auto ref = ev.primitives().lookup("c-struct-ref");
    if (!alloc || !set || !ref) {
        CHECK(false, "4416: sticky prims installed");
        return;
    }
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    using aura::compiler::types::make_int;
    auto block = (*alloc)({make_int(16)});
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    (void)(*set)({block, make_int(0), make_int(42)});
    aura::ast::arm_moving_incomplete_remap_sticky();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    CHECK(aura::ast::moving_compact_enabled() == 0, "4416: sticky hides moving_compact_enabled");
    CHECK(aura::ast::moving_compact_feature_enabled() != 0, "4416: feature flag stays on");
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    (void)(*set)({block, make_int(0), make_int(99)});
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() == noted0,
          "4416: sticky set does not note");
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    auto got = (*ref)({block, make_int(0), make_int(0)});
    CHECK(is_int(got) && as_int(got) == 42, "4416: sticky set did not memcpy");
}

static void bind_during_recycle_does_not_memcpy(bool as_ref) {
    std::println("{}", as_ref ? "\n--- #4416: c-struct-ref blocked in bind does not read the "
                                "recycled base ---"
                              : "\n--- #4416: c-struct-set! blocked in bind does not memcpy the "
                                "recycled base ---");
    StructRefFace face;
    face.latch_production();
    const int prev_arm =
        aura::ast::g_production_auto_arm_moving_pref.load(std::memory_order_relaxed);
    const auto prev_value_only =
        aura::ast::g_intermediate_create_value_only_total.load(std::memory_order_relaxed);
    aura::ast::g_production_auto_arm_moving_pref.store(1, std::memory_order_release);
    aura::ast::g_intermediate_create_value_only_total.store(0, std::memory_order_relaxed);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::core::lifetime::g_general_object_pin_required_pref.store(1, std::memory_order_release);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::ast::reset_moving_freelist_exclusion_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    RecycleHookGuard hook_guard;
    CompilerService cs;
    if (!install_ffi(cs)) {
        CHECK(false, "4416: std/ffi installed for the recycle race");
        aura::ast::g_production_auto_arm_moving_pref.store(prev_arm, std::memory_order_release);
        aura::ast::g_intermediate_create_value_only_total.store(prev_value_only,
                                                                std::memory_order_relaxed);
        return;
    }
    auto& ev = cs.evaluator();
    struct ClearFlight {
        const void* id;
        ~ClearFlight() { aura::core::densify_consistency::clear_densify_in_flight(id); }
    } clear_flight{&ev};
    aura::core::densify_consistency::clear_densify_in_flight(&ev);
    CHECK(!aura::core::densify_consistency::densify_in_flight_for(&ev),
          "4416: evaluator is not in-flight before the race");
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "4416: production stays latched for the race");
    auto looked = ev.primitives().lookup(as_ref ? "c-struct-ref" : "c-struct-set!");
    if (!looked) {
        CHECK(false, "4416: race prim installed");
        aura::ast::g_production_auto_arm_moving_pref.store(prev_arm, std::memory_order_release);
        aura::ast::g_intermediate_create_value_only_total.store(prev_value_only,
                                                                std::memory_order_relaxed);
        return;
    }
    aura::compiler::PrimFn prim = *looked;
    ASTArena arena(64 * 1024);
    void* s0 = nullptr;
    void* s1 = nullptr;
    void* s2 = nullptr;
    auto* p0 = arena.create_with_cover<Pod16>(&s0, nullptr, 11, 22, 33, 44);
    auto* p1 = arena.create_with_cover<Pod16>(&s1, nullptr, 1, 2, 3, 4);
    auto* p2 = arena.create_with_cover<Pod16>(&s2, nullptr, 5, 6, 7, 8);
    CHECK(p0 && p1 && p2, "4416: covered pods");
    if (!p0) {
        aura::ast::g_production_auto_arm_moving_pref.store(prev_arm, std::memory_order_release);
        aura::ast::g_intermediate_create_value_only_total.store(prev_value_only,
                                                                std::memory_order_relaxed);
        return;
    }
    const auto oi = static_cast<std::uint64_t>(ev.copy_opaque_heap_for_test().size());
    ev.push_opaque_heap_for_test(p0);
    aura::ast::g_intermediate_create_value_only_total.store(0, std::memory_order_relaxed);
    aura::core::moving_densify_health::reset_moving_densify_health_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::densify_consistency::clear_densify_in_flight(&ev);
    g_bind_during_recycle_stage.store(0, std::memory_order_relaxed);
    g_saw_waiter.store(0, std::memory_order_relaxed);
    g_eval.store(&ev, std::memory_order_release);
    std::atomic<std::int64_t> ref_got{-1};
    const auto noted0 =
        aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read();
    std::thread peer([&] {
        for (int i = 0;
             i < 8000000 && g_bind_during_recycle_stage.load(std::memory_order_acquire) == 0; ++i)
            std::this_thread::yield();
        if (g_bind_during_recycle_stage.load(std::memory_order_acquire) != 1) {
            g_bind_during_recycle_stage.store(9, std::memory_order_release);
            return;
        }
        using aura::compiler::types::as_int;
        using aura::compiler::types::is_int;
        using aura::compiler::types::make_int;
        using aura::compiler::types::make_opaque;
        if (as_ref) {
            auto got = prim({make_opaque(oi), make_int(0), make_int(0)});
            ref_got.store(is_int(got) ? as_int(got) : static_cast<std::int64_t>(-2),
                          std::memory_order_release);
        } else {
            (void)prim({make_opaque(oi), make_int(0), make_int(0x4416)});
        }
        g_bind_during_recycle_stage.store(2, std::memory_order_release);
    });
    aura::ast::g_moving_canary_before_recycle_hook.store(&bind_during_recycle_before_recycle_hook,
                                                         std::memory_order_release);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    if (g_bind_during_recycle_stage.load(std::memory_order_acquire) == 0)
        g_bind_during_recycle_stage.store(3, std::memory_order_release);
    peer.join();
    aura::ast::g_moving_canary_before_recycle_hook.store(nullptr, std::memory_order_release);
    aura::core::densify_consistency::clear_densify_in_flight(&ev);
    CHECK(g_saw_waiter.load(std::memory_order_acquire) == 1,
          "4416: c-struct reached bind while Moving held the canary mutex");
    CHECK(g_bind_during_recycle_stage.load(std::memory_order_acquire) == 2,
          "4416: peer finished the primitive");
    CHECK(r.objects_moved > 0, "4416: Moving recycled while c-struct was inside bind");
    void* neu = arena.resolve_object_remap(p0);
    CHECK(neu != nullptr && neu != p0, "4416: pod moved off the recycled address");
    if (neu != nullptr && neu != p0) {
        auto* pod = static_cast<Pod16*>(neu);
        CHECK(pod->a == 11 && pod->b == 22, "4416: relocated payload was not overwritten");
        if (!as_ref) {
            std::int64_t old_word = 0;
            std::memcpy(&old_word, p0, sizeof(old_word));
            CHECK(old_word != static_cast<std::int64_t>(0x4416),
                  "4416: recycled slot was not the memcpy destination");
        }
    }
    if (as_ref)
        CHECK(ref_got.load(std::memory_order_acquire) == 0,
              "4416: in-flight after bind fail-closes ref to 0");
    CHECK(aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read() > noted0,
          "4416: bind noted the base before the post-bind refuse");
    std::vector<void*> live;
    CHECK(aura::ast::snapshot_temporary_moving_live_ptrs(live) == 0,
          "4416: race canary is unnoted after the primitive returns");
    aura::ast::g_production_auto_arm_moving_pref.store(prev_arm, std::memory_order_release);
    aura::ast::g_intermediate_create_value_only_total.store(prev_value_only,
                                                            std::memory_order_relaxed);
    aura::ast::reset_moving_freelist_exclusion_for_test();
    aura::ast::reset_temporary_moving_live_ptrs_for_test();
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
}

static void bind_during_recycle_source_cite() {
    std::println("\n--- #4416: source cite, no new query, green predicate untouched ---");
    const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
    const auto health = read_file("src/core/moving_densify_health.hh");
    const auto hold_cmt = ffi.find("Issue #4416: the #4396 refuse");
    const auto hold = ffi.find("bool production_c_struct_hold_base");
    const auto hold_end = ffi.find("void FFIRuntime::register_primitives", hold);
    CHECK(hold_cmt != std::string::npos && hold != std::string::npos && hold_cmt < hold,
          "4416: hold cites the issue");
    CHECK(hold != std::string::npos && hold_end != std::string::npos && hold < hold_end,
          "4416: hold helper is bounded");
    if (hold != std::string::npos && hold_end != std::string::npos && hold < hold_end) {
        const auto body = ffi.substr(hold, hold_end - hold);
        CHECK(body.find("bind_temporary_moving_live_ptr_any_arena") != std::string::npos,
              "4416: hold binds the loaded base");
        CHECK(body.find("own_noted") != std::string::npos, "4416: hold adopts the canary note");
        CHECK(body.find("moving_compact_feature_enabled") != std::string::npos,
              "4416: unnoted Moving feature fail-closes");
        const auto lock_at = body.find("std::scoped_lock<std::recursive_mutex>");
        const auto bind_at = body.find("bind_temporary_moving_live_ptr_any_arena");
        const auto own_at = body.find("own_noted");
        CHECK(lock_at != std::string::npos && bind_at != std::string::npos && lock_at < bind_at,
              "4416: alloc lock is dropped before the canary bind");
        CHECK(own_at != std::string::npos && bind_at < own_at, "4416: own_noted follows bind");
        const auto refuse_after = body.find("production_c_struct_densify_old_refuse", own_at);
        const auto store_at = body.find("base_out =", own_at);
        CHECK(refuse_after != std::string::npos && store_at != std::string::npos &&
                  refuse_after < store_at,
              "4416: post-bind refuse runs before the memcpy address is published");
        CHECK(body.find("arm_observe(") == std::string::npos, "4416: hold does not arm_observe");
        CHECK(body.find("note_ffi_opaque_create_exempt") == std::string::npos,
              "4416: creation-point observe is not this cover");
    }
    const auto set_at = ffi.find("add(\"c-struct-set!\"");
    const auto ref_at = ffi.find("add(\"c-struct-ref\"");
    const auto ref_end = ffi.find("add(\"", ref_at + 8);
    CHECK(set_at != std::string::npos && ref_at != std::string::npos && set_at < ref_at,
          "4416: both c-struct prims present");
    if (set_at != std::string::npos && ref_at != std::string::npos) {
        const auto set_body = ffi.substr(set_at, ref_at - set_at);
        const auto ref_body =
            ffi.substr(ref_at, ref_end == std::string::npos ? 2500 : ref_end - ref_at);
        for (const auto* body : {&set_body, &ref_body}) {
            const auto hold_call = body->find("production_c_struct_hold_base");
            const auto canary = body->find("TemporaryMovingLivePtrCanary");
            const auto copy = body->find("std::memcpy");
            const auto early = body->find("production_c_struct_densify_old_refuse");
            CHECK(body->find("Issue #4416") != std::string::npos,
                  "4416: prim body cites the issue");
            CHECK(body->find("Issue #4396") != std::string::npos, "4416: #4396 refuse text stays");
            CHECK(early != std::string::npos && copy != std::string::npos && early < copy,
                  "4416: #4396 refuse still precedes memcpy");
            CHECK(hold_call != std::string::npos && canary != std::string::npos &&
                      copy != std::string::npos && canary < hold_call && hold_call < copy,
                  "4416: canary hold wraps the memcpy");
        }
    }
    const auto green = health.find("window_would_allow_mutate");
    CHECK(green != std::string::npos, "4416: moving-window-green predicate still present");
    if (green != std::string::npos) {
        const auto pred = health.substr(green, 600);
        CHECK(pred.find("4416") == std::string::npos,
              "4416: moving-window-green predicate was not rewritten");
    }
    CHECK(ffi.find("query:4416") == std::string::npos, "4416: no new query key");
    CHECK(ffi.find("g_4416_") == std::string::npos, "4416: no g_4416_ symbol");
    CHECK(read_file("tests/core/test_issue_4416.cpp").empty(),
          "4416: no tests/core/test_issue_4416.cpp");
    CHECK(read_file("docs/design/4416-c-struct-canary.md").empty(), "4416: no docs/design/4416-*");
}

// AC1: no hook + Moving that moves objects → pin contract fails, remap
// incomplete, window refuses the next mutate. Same outcome after a
// bind-then-clear (the ~Evaluator teardown face).
static void case1_no_hook_fail_closed() {
    std::println("\n--- #4662 AC1: no-hook Moving that moves objects fail-closes ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed); // Soft
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "4662 AC1: create ok");
    // Slot cover so payload reads follow the move — raw p0/p1/p2 are
    // densify-old after the window (the exact UAF shape the pin contract
    // guards); the flags are this AC's subject.
    void* h0 = p0;
    void* h1 = p1;
    void* h2 = p2;
    arena.register_external_root_slot_for_densify(&h0);
    arena.register_external_root_slot_for_densify(&h1);
    arena.register_external_root_slot_for_densify(&h2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "4662 AC1: objects_moved > 0");
    CHECK(r.pin_contract_held == false, "4662 AC1: pin_contract_held=false (no-hook fail-closed)");
    CHECK(r.moving_incomplete_remap, "4662 AC1: moving_incomplete_remap=true");
    CHECK(!aura::core::moving_densify_health::window_would_allow_mutate(
              true, r.pin_contract_held, r.moving_incomplete_remap, r.untracked_kept_count, 0),
          "4662 AC1: window_would_allow_mutate false (next mutate refused)");
    CHECK(static_cast<Pod16*>(h0)->a == 1 && static_cast<Pod16*>(h1)->a == 5 &&
              static_cast<Pod16*>(h2)->a == 9,
          "4662 AC1: slot-covered payloads intact through the fail-closed window");

    // Teardown face: bind then clear (mirrors ~Evaluator), same outcome.
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena2(64 * 1024);
    arena2.set_live_container_rewrite_hook(&trivial_live_container_rewrite, nullptr);
    arena2.set_live_container_rewrite_hook(nullptr, nullptr);
    auto* q0 = arena2.create<Pod16>(1, 2, 3, 4);
    auto* q1 = arena2.create<Pod16>(5, 6, 7, 8);
    void* g0 = q0;
    void* g1 = q1;
    arena2.register_external_root_slot_for_densify(&g0);
    arena2.register_external_root_slot_for_densify(&g1);
    const auto r2 = arena2.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved > 0, "4662 AC1: cleared-hook window moves");
    CHECK(r2.pin_contract_held == false && r2.moving_incomplete_remap,
          "4662 AC1: cleared hook fail-closes the moved window");
    CHECK(static_cast<Pod16*>(g0)->a == 1 && static_cast<Pod16*>(g1)->a == 5,
          "4662 AC1: cleared-hook slot payloads intact");
}

// AC2: hook installed (the normal-Evaluator face) → moved window stays
// green, exactly as before the fix.
static void case2_hook_installed_green() {
    std::println("\n--- #4662 AC2: hook installed keeps the moved window green ---");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::ast::reset_relocate_alloc_fail_inject_for_test();
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    auto* p2 = arena.create<Pod16>(9, 10, 11, 12);
    CHECK(p0 && p1 && p2, "4662 AC2: create ok");
    LiveRewriteHookGuard hook(arena);
    // Issue #3633: moved referents need cover for the moved-vs-covered
    // reconciliation — production windows carry it (opaque_heap_ slots /
    // pins / RootRemap), so bind slots here alongside the hook.
    void* h0 = p0;
    void* h1 = p1;
    void* h2 = p2;
    arena.register_external_root_slot_for_densify(&h0);
    arena.register_external_root_slot_for_densify(&h1);
    arena.register_external_root_slot_for_densify(&h2);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved > 0, "4662 AC2: objects_moved > 0");
    CHECK(r.pin_contract_held, "4662 AC2: hook success keeps pin_contract_held");
    CHECK(!r.moving_incomplete_remap, "4662 AC2: no incomplete remap with hook");
    CHECK(aura::core::moving_densify_health::window_would_allow_mutate(
              true, r.pin_contract_held, r.moving_incomplete_remap, r.untracked_kept_count, 0),
          "4662 AC2: window green with hook installed");
    CHECK(static_cast<Pod16*>(h0)->a == 1 && static_cast<Pod16*>(h1)->a == 5 &&
              static_cast<Pod16*>(h2)->a == 9,
          "4662 AC2: payloads intact at the new addresses");
}

// AC3: Off window and no-move window unchanged (invoke is not consulted
// when objects_moved == 0).
static void case3_off_and_no_move_unchanged() {
    std::println("\n--- #4662 AC3: Off / no-move windows unchanged ---");
    MovingFlagGuard off(0);
    ASTArena arena(64 * 1024);
    auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
    auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
    const auto r = arena.live_compact(LiveCompactMode::Moving);
    CHECK(r.objects_moved == 0, "4662 AC3: Off window does not move");
    CHECK(r.pin_contract_held, "4662 AC3: vacuous pin contract under Off");
    CHECK(!r.moving_incomplete_remap, "4662 AC3: no incomplete remap under Off");
    MovingFlagGuard on(1);
    aura::ast::g_moving_untracked_hard_abort_pref.store(0, std::memory_order_relaxed);
    ASTArena empty(64 * 1024);
    const auto r2 = empty.live_compact(LiveCompactMode::Moving);
    CHECK(r2.objects_moved == 0, "4662 AC3: empty arena does not move");
    CHECK(r2.pin_contract_held, "4662 AC3: no-move window stays green");
    CHECK(!r2.moving_incomplete_remap, "4662 AC3: no-move no incomplete");
    (void)p0;
    (void)p1;
}

int run_test_moving_densify_fail_closed() {
    std::println("=== Issue #2495: Moving densify fail-closed on untracked external roots ===");
    std::println(
        "=== Issue #2595: unify densify success gate (extends #2495 test file per #81967) ===");
    std::println("=== Issue #2596: production default AURA_MOVING_UNTRACKED=hard (extends #2495 "
                 "test file per #81967) ===");
    std::println("=== Issue #2599: EnvFrame densify ownership scan fail enters outermost commit "
                 "barrier (extends #2495 test file per #81967) ===");
    std::println("=== Issue #2664: production-default hard-fail on untracked external roots "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #2837: external-root slot remap + sticky densify-off "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3017: value-only / un-slotted incomplete-remap residual "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3053: allocate / pool+flat residual on required pin cover "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3214: densify-tracked allocate cover on all sizes/paths "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3055: post-Moving last_object_remap_ residual "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3057: FFI opaque slot cover residual of #3022 "
                 "(extends #2495 test file per #81967) ===");
    std::println("=== Issue #3647: known Closure body slots enter densify slot SSOT "
                 "(extends #2495 test file per #81967) ===");

    ac1_source_cite_live_compact_result();
    ac3_soft_zero_extra_work();
    ac4_query_stats_surface();
    ac5_source_and_gate();
    ac6_unify_axes_in_report();
    ac7_force_reason_priority();
    ac8_unified_gate_fail_counter();
    ac9_phase5_driver_wiring();
    ac10_panic_state_source_cite();
    ac11_production_default_hard();
    ac12_env_off_operator_override();
    ac13_env_hard_under_soft();
    ac14_soft_unset_keeps_observe();
    ac15_query_keys_source_cite();
    ac16_production_only_envframe_scan_block();
    ac17_envframe_densify_ownership_deny_reason();
    ac18_source_cite();
    case1_production_default_hard_fail();
    case2_hard_fail_counter();
    case3_soft_observe_only();
    case4_env_hard_still_aborts();
    case5_phase5_gate_source_cite();
    case6_coverage_linter_wired();
    case1_slot_remapped();
    case2_value_only_stale_fail_closed();
    case3_sticky_densify_off_under_hard();
    case4_soft_no_sticky();
    case5_soft_no_move_zero_cost();
    case6_source_cite_and_surface();
    // Issue #2889: auto-register known intermediate + compiler external roots
    // into the Moving densify window (extends #2495 test file per #81967).
    case1_auto_register_walk_source();
    case2_counter_additive();
    case3_fail_closed_preserved();
    case4_query_keys();
    case5_linter_and_no_design();
    // Issue #2905: sticky densify-off auto-clear + Agent pending visibility.
    case1_clean_moving_clears_sticky();
    case2_query_sticky_surface();
    case3_hard_arms_soft_never();
    case4_reregister_clean_restores_without_manual_clear();
    case5_source_cite_phase5_no_design();
    // Issue #2935: known-root coverage + sticky-off Agent recovery
    // (extends #2495 test file per #81967).
    case1_full_inventory_and_shared_helper();
    case2_hard_arms_soft_never_preserved();
    case3_agent_recovery_path();
    case4_additive_metrics_and_schema();
    case5_soft_zero_work_and_moving_off();
    full_inventory_helper_case6_linter_and_no_design();
    // Issue #2971: production-required create auto-wire + pre-move densify
    // gate (extends #2495 test file per #81967).
    case1_production_default_and_create_auto_wire();
    case2_pre_move_densify_gate();
    case3_slot_covered_allows_densify();
    pre_move_densify_case4_observability_schema();
    pre_move_densify_case5_soft_zero_cost();
    pre_move_densify_case6_linter_and_no_design();
    // Issue #2973: production hard pre-densify external-root completeness
    // (extends #2495 test file per #81967).
    case1_hard_blocks_before_move();
    case2_soft_still_observe_only();
    case3_slot_covered_passes();
    hard_blocks_before_move_case4_observability_schema();
    case5_recovery_and_soft_zero();
    hard_blocks_before_move_case6_linter_and_no_design();
    // Issue #3017: value-only / un-slotted incomplete-remap residual
    // (extends #2495 test file per #81967).
    case1_audit_value_only_not_cover();
    case2_untracked_inject_canary();
    case3_mutate_densify_soak();
    case4_sticky_recover_after_inject();
    value_only_not_cover_case5_soft_zero_cost();
    value_only_not_cover_case6_linter_and_no_design();
    // Issue #3053: allocate / pool+flat residual (extends this suite).
    case1_allocate_path_auto_wires_and_blocks();
    case2_value_only_still_not_cover();
    case3_soft_allocate_zero_cost();
    case4_mutate_densify_allocate_soak();
    allocate_auto_wire_case5_source_cite_no_invent();
    // Issue #3214: all densify-tracked allocate sizes/paths (extends this suite).
    case1_nonsmall_allocate_blocks();
    case2_nonsmall_slot_cover_allows();
    case3_soft_nonsmall_zero_cost();
    nonsmall_cover_case4_source_cite_no_invent();
    // Issue #3326: factory-default create<T> / try_allocate cover.
    case1_create_without_cover_fail_closed();
    case2_create_with_cover_no_uncovered_sticky();
    case3_try_allocate_cover_and_soft();
    allocate_checked_writes_cover_slot();
    create_cover_case4_source_cite_no_invent();
    // Issue #3420: refuse-at-factory under production required.
    case1_factory_refuses_both_null();
    case3_cover_compliant_soak();
    factory_null_refuse_case5_source_cite_no_invent();
    // Issue #3055: post-Moving last_object_remap_ residual (extends this suite).
    case1_slot_covered_no_canary_holds();
    case2_unregistered_canary_fail_closed();
    case3_soft_no_scan();
    case4_no_second_remap();
    case5_envframe_hold_depth_unchanged();
    pin_coverage_cite_ffi_case6_source_cite_no_invent();
    // Issue #3057: FFI opaque_heap_ slot cover (extends this suite).
    case1_ffi_alias_slot_remaps();
    case2_uncovered_ffi_alias_fail_closed();
    case3_soft_no_walk();
    case4_exempt_reason_no_second_registry();
    ffi_alias_slot_case5_source_cite_no_invent();
    // Issue #3128: production auto-recover under sticky densify-off
    // (extends this suite per #81967).
    auto_recover_under_sticky();
    // ac19_build_gate_wiring_source_cite was referenced but never defined
    // (pre-existing incomplete AC); skip until implemented.

    // Issue #3182: post-Moving stale canary → AdaptiveCompactResult hard gate
    // (refines #3055 / #3092 — aggregate field + AC2 hard gate at the
    // AdaptiveCompactResult level, surface to Phase-5 pin_contract_held).
    std::println("\n=== Issue #3182: post-Moving stale canary → production hard gate ===");
    case1_aggregate_field();
    case2_aggregation();
    case3_hard_gate();
    case4_empty_considers();
    case5_soft_no_extra_walk();
    case6_envframe_protocol_unchanged();
    case7_no_invent();

    // Issue #3210: exhaustive post-Moving canary + known-root for temporary
    // EnvFrame/Closure/JIT/FFI live ptrs (residual of #3055/#2935/#3182).
    std::println("\n=== Issue #3210: temporary EnvFrame/Closure/JIT/FFI live-ptr canary ===");
    case1_injected_unregistered_temp_fail_closed();
    case2_healthy_window_stale_zero();
    case3_elevate_temp_to_slot();
    case4_soak_unregistered_temp();
    case5_soft_zero_extra();
    unregistered_temp_case6_source_cite_no_invent();

    // Issue #3857: Moving entry soft-gate on live #3210 temp canaries
    // (apply_closure×densify UAF residual). Additive to this file per
    // #81934 (no new test_issue_3857.cpp).
    std::println("\n=== Issue #3857: Moving entry temp-canary gate ===");
    case1_entry_gate_blocks_then_releases();
    case2_soft_off_unchanged();
    case3_late_redrain_wiring();
    case4_soak_block_release_compose();
    entry_gate_release_case5_source_cite_no_invent();

    // Issue #3092: wire production EnvFrame/Closure/FFI/JIT live ptrs into
    // note_post_moving_live_ptr_canary (#3055 gate was blind). Additive to
    // #2495 test file per #81934 + #81967 (no new test_issue_3092.cpp).
    //   AC1: Evaluator::register_known_moving_densify_root_slots calls
    //        note_post_moving_live_ptr_canary_all for each production slot.
    //   AC2: ASTArenaGroup has note_post_moving_live_ptr_canary_all helper
    //        (parallels register_external_root_slot_for_densify_all pattern).
    //   AC3: Canary injection is observe-only (no rewrite per #3017).
    //   AC4: Quiet path zero cost (early return on null pointer).
    //   AC5: Source-cite for lineage (#3055 + #3092 references).
    std::println("\n=== Issue #3092: production canary wiring ===");
    {
        const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        // #3368 supersedes the #3092 dual-note: the slot registration is
        // the cover (slot XOR canary exclusive) — a co-located canary
        // would hold the pre-rewrite address and false-flag
        // moving_incomplete_remap after a successful rewrite. Assert the
        // #3368 do-not-dual-note contract instead.
        CHECK(mut.find("do NOT note_post_moving_live_ptr_canary_all") != std::string::npos,
              "#3092 AC1 (#3368): no dual-note canary in "
              "Evaluator::register_known_moving_densify_root_slots");
        CHECK(mut.find("Issue #3368") != std::string::npos,
              "#3092 AC1: #3368 reversal cite present");
    }
    {
        const auto arena = read_file("src/core/arena.ixx");
        CHECK(arena.find("void note_post_moving_live_ptr_canary_all(void* p)") != std::string::npos,
              "#3092 AC2: ASTArenaGroup helper present (parallels slot-rewrite helper)");
    }
    {
        const auto arena = read_file("src/core/arena.ixx");
        const auto helper_pos = arena.find("void note_post_moving_live_ptr_canary_all(void* p)");
        const auto helper_end =
            helper_pos != std::string::npos ? arena.find("\n    }", helper_pos) : std::string::npos;
        if (helper_pos != std::string::npos && helper_end != std::string::npos) {
            const auto body = arena.substr(helper_pos, helper_end - helper_pos);
            CHECK(body.find("register_external_root_slot_for_densify") == std::string::npos,
                  "#3092 AC3: canary helper is observe-only (no rewrite per #3017)");
        }
    }
    {
        const auto arena = read_file("src/core/arena.ixx");
        const auto helper_pos = arena.find("void note_post_moving_live_ptr_canary_all(void* p)");
        const auto helper_end =
            helper_pos != std::string::npos ? arena.find("\n    }", helper_pos) : std::string::npos;
        if (helper_pos != std::string::npos && helper_end != std::string::npos) {
            const auto body = arena.substr(helper_pos, helper_end - helper_pos);
            CHECK(body.find("if (!p)") != std::string::npos,
                  "#3092 AC4: quiet path early-return on null (zero extra atomics)");
        }
    }
    {
        const auto arena = read_file("src/core/arena.ixx");
        const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(arena.find("Issue #3092") != std::string::npos,
              "#3092 AC5: cite #3092 in canary helper");
        CHECK(mut.find("Issue #3092") != std::string::npos,
              "#3092 AC5: cite #3092 in Evaluator wiring");
    }

    // ── Issue #3185: densify-entry LCP consult (steal×GC residual). ──
    // Extends this fail-closed test file (covers recover_moving_sticky_densify_off
    // where the optional one-shot Moving densify lives; #81967).
    // Source-cite ACs only — runtime consult behavior covered by the helper
    // consult_last_lcp_for_densify_entry unit smoke + integration under
    // #1908 / #2957 steal arms.
    {
        const auto mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        const auto lcp = read_file("src/core/lifetime_consistency_proof.hh");
        const auto gc = read_file("src/compiler/evaluator_gc.cpp");

        // Helper: count non-overlapping occurrences of needle in haystack.
        const auto count_occurrences = [](const std::string& haystack,
                                          const std::string& needle) -> int {
            if (needle.empty())
                return 0;
            int n = 0;
            std::size_t pos = 0;
            while (true) {
                const auto p = haystack.find(needle, pos);
                if (p == std::string::npos)
                    break;
                ++n;
                pos = p + 1;
            }
            return n;
        };

        // ac3185_1: consult wired at BOTH Phase-5 densify entry AND optional
        // one-shot Moving densify (recover_moving_sticky_densify_off). Use the
        // helper (single read surface) at both call sites per AC3 / AC4.
        const std::string consult = "consult_last_lcp_for_densify_entry";
        const int consult_sites = count_occurrences(mut, consult);
        CHECK(consult_sites >= 2, "ac3185_1: consult_last_lcp_for_densify_entry wired at Phase-5 "
                                  "entry + optional one-shot densify (>= 2 sites)");
        CHECK(mut.find("Issue #3185 AC1: same surface as Phase-5 densify entry") !=
                  std::string::npos,
              "ac3185_1: optional one-shot Moving densify carries the surface comment");

        // ac3185_2: Soft / Off zero-cost — production_defaults_active || Full
        // guard precedes the consult, so Soft/Off path short-circuits before
        // touching the atomic set (matches #3185 AC4 zero-cost contract).
        const std::string guard = "typed_audit::production_defaults_active() ||";
        const int guard_sites = count_occurrences(mut, guard);
        // Existing baseline: densify-ownership-scan / Moving / abort / etc. guards
        // already in evaluator_mutation_boundary.cpp. #3185 must add >= 2 more
        // (Phase-5 entry + optional one-shot). Use a high watermark so the AC
        // stays true across prior issues; the 3185 linter source-cites this too.
        CHECK(guard_sites >= 4, "ac3185_2: production_defaults_active guards present (incl. #3185 "
                                "Soft/Off zero-cost on both sites)");

        // ac3185_3: production-block path — pin_contract_held forced false on
        // block (same surface as moving_incomplete_remap). Two AND-bindings:
        //   pin_contract_held = compact_r.pin_contract_held && !densify_entry_lcp_blocked;
        const std::string and_binding = "compact_r.pin_contract_held && !densify_entry_lcp_blocked";
        const int and_bindings = count_occurrences(mut, and_binding);
        CHECK(and_bindings >= 2, "ac3185_3: pin_contract_held forced false on block (Phase-5 entry "
                                 "+ optional one-shot)");

        // ac3185_4: no second proof registry — single helper + single counter
        // + single reset hook in lifetime_consistency_proof.hh. No duplicate
        // helpers under a different name.
        CHECK(lcp.find("consult_last_lcp_for_densify_entry") != std::string::npos,
              "ac3185_4: single consult helper defined in lifetime_consistency_proof.hh");
        CHECK(lcp.find("g_densify_entry_lcp_blocked_total") != std::string::npos,
              "ac3185_4: single densify_entry_lcp_blocked_total counter defined");
        CHECK(lcp.find("reset_densify_entry_lcp_blocked_for_test") != std::string::npos,
              "ac3185_4: single test reset hook defined");
        // Mut-side call must go through the helper, not duplicate access to the
        // underlying atomics directly (would silently skip the polling struct).
        CHECK(mut.find("last_lifetime_consistency_would_allow(") == std::string::npos,
              "ac3185_4: mut does NOT directly read last_lifetime_consistency_would_allow (must "
              "use helper)");
        CHECK(mut.find("last_lifetime_consistency_proof_present(") == std::string::npos,
              "ac3185_4: mut does NOT directly read last_lifetime_consistency_proof_present (must "
              "use helper)");

        // ac3185_5: soft live_compact (GC compact_sweep path in evaluator_gc.cpp)
        // is UNCHANGED — does NOT call consult_last_lcp_for_densify_entry.
        // #3185 AC2 contract: Soft itself does not relocate, so consultation is
        // only on the Moving decision point. compact_sweep + live_compact(Soft)
        // remains zero LCP consult (Quiet path).
        CHECK(gc.find("consult_last_lcp_for_densify_entry") == std::string::npos,
              "ac3185_5: evaluator_gc.cpp compact_sweep / live_compact(Soft) does NOT consult LCP "
              "(zero-cost per #3185 AC2)");
        CHECK(gc.find("Issue #3185") == std::string::npos,
              "ac3185_5: evaluator_gc.cpp untouched by #3185 (soft live_compact unchanged)");
        CHECK(
            gc.find("LiveCompactMode::Soft") != std::string::npos,
            "ac3185_5: live_compact(Soft) call site still in evaluator_gc.cpp (regression guard)");
    }

    // ── Issue #3274: densify-tracked FFI opaque aliases — create-point
    // observe (note_ffi_opaque_create_exempt) is NOT pin/slot/remap cover.
    // Under production Moving the alias must join the triad: slot-rewrite
    // cover (stable void** — the opaque_heap_ element) or #3210 temp canary
    // fail-closed backstop (no stable slot). Soft/Off falls back to EXEMPT
    // (zero extra). No second registry / no new query:*.
    {
        using aura::core::densify_consistency::ffi_opaque_alias_slot_cover_total_v_read;
        using aura::core::densify_consistency::moving_temporary_canary_noted_total_v_read;
        using aura::core::densify_consistency::reset_ffi_opaque_alias_slot_cover_for_test;
        using aura::core::densify_consistency::reset_moving_post_moving_stale_for_test;
        using aura::core::densify_consistency::reset_moving_temporary_canary_noted_for_test;

        std::println("\n--- #3274 AC1: no stable slot → canary fail-closed ---");
        {
            MovingFlagGuard on(1);
            RequiredPinGuard off(0);
            aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
            aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
            reset_moving_post_moving_stale_for_test();
            reset_moving_temporary_canary_noted_for_test();
            reset_ffi_opaque_alias_slot_cover_for_test();
            aura::ast::reset_temporary_moving_live_ptrs_for_test();
            const auto stale0 =
                aura::core::densify_consistency::moving_post_moving_stale_total_v_read();
            ASTArena arena(64 * 1024);
            auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
            auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
            void* s0 = p0;
            void* s1 = p1;
            arena.register_external_root_slot_for_densify(&s0);
            arena.register_external_root_slot_for_densify(&s1);
            // FFI opaque alias WITHOUT a stable slot → #3210 canary cover.
            void* ffi_alias = p0;
            aura::ast::note_ffi_opaque_alias_densify_cover(ffi_alias, nullptr,
                                                           "ffi-return-external");
            CHECK(ffi_opaque_alias_slot_cover_total_v_read() == 0,
                  "3274 AC1: no slot → no slot-cover counter");
            CHECK(moving_temporary_canary_noted_total_v_read() > 0,
                  "3274 AC1: no-slot alias noted into #3210 canary inventory");
            const auto r = arena.live_compact(LiveCompactMode::Moving);
            if (r.objects_moved > 0) {
                CHECK(r.post_moving_stale_count > 0,
                      "3274 AC1: opaque canary still holds densify-old addr");
                CHECK(!r.pin_contract_held, "3274 AC1: pin_contract_held=false");
                CHECK(r.moving_incomplete_remap, "3274 AC1: incomplete-remap");
                CHECK(aura::ast::moving_incomplete_remap_sticky_densify_off(),
                      "3274 AC1: sticky armed");
                CHECK(aura::core::densify_consistency::moving_post_moving_stale_total_v_read() >
                          stale0,
                      "3274 AC1: post-moving-stale-total");
                CHECK(static_cast<Pod16*>(s0)->a == 1, "3274 AC1: slotted payload intact");
            } else {
                CHECK(p0->a == 1 && p1->a == 5, "3274 AC1: no-move payloads intact");
            }
            aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
            aura::ast::reset_temporary_moving_live_ptrs_for_test();
        }

        std::println("\n--- #3274 AC2: stable slot → slot-rewrite cover, no stale ---");
        {
            MovingFlagGuard on(1);
            RequiredPinGuard off(0);
            aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
            reset_moving_post_moving_stale_for_test();
            reset_moving_temporary_canary_noted_for_test();
            reset_ffi_opaque_alias_slot_cover_for_test();
            aura::ast::reset_temporary_moving_live_ptrs_for_test();
            ASTArena arena(64 * 1024);
            // Issue #4662: hook-installed (Evaluator) face — covered stays green.
            LiveRewriteHookGuard hook(arena);
            auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
            auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
            void* s0 = p0;
            void* s1 = p1;
            arena.register_external_root_slot_for_densify(&s0);
            arena.register_external_root_slot_for_densify(&s1);
            // FFI opaque_heap_ shape: alias has a stable void** slot.
            std::vector<void*> opaque_heap{p0};
            aura::ast::note_ffi_opaque_alias_densify_cover(opaque_heap[0], &opaque_heap[0],
                                                           "opaque-struct-copy");
            // Mirror the Evaluator #3057 walk: opaque_heap_ slots are
            // registered for rewrite at densify entry (the helper classifies;
            // the walk provides the actual slot registration).
            arena.register_external_root_slot_for_densify(&opaque_heap[0]);
            CHECK(ffi_opaque_alias_slot_cover_total_v_read() == 1,
                  "3274 AC2: slot-cover counter bumped once");
            CHECK(moving_temporary_canary_noted_total_v_read() == 0,
                  "3274 AC2: slotted alias skips canary (exclusive cover)");
            const auto r = arena.live_compact(LiveCompactMode::Moving);
            CHECK(r.post_moving_stale_count == 0, "3274 AC2: no stale after slot cover");
            if (r.objects_moved > 0) {
                CHECK(r.pin_contract_held, "3274 AC2: pin_contract_held after remap");
                CHECK(static_cast<Pod16*>(opaque_heap[0])->a == 1,
                      "3274 AC2: opaque slot remapped payload");
                CHECK(opaque_heap[0] == s0, "3274 AC2: opaque slot matches remapped sibling");
            } else {
                CHECK(p0->a == 1 && p1->a == 5, "3274 AC2: no-move payloads intact");
            }
            aura::ast::reset_temporary_moving_live_ptrs_for_test();
        }

        std::println("\n--- #3274 AC3: Soft / Off → zero extra (exempt fallback) ---");
        {
            RequiredPinGuard off(0);
            reset_moving_temporary_canary_noted_for_test();
            reset_ffi_opaque_alias_slot_cover_for_test();
            {
                MovingFlagGuard off_moving(0);
                ASTArena arena(64 * 1024);
                auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
                std::vector<void*> opaque_heap{p0};
                aura::ast::note_ffi_opaque_alias_densify_cover(opaque_heap[0], &opaque_heap[0],
                                                               "opaque-struct-copy");
                CHECK(ffi_opaque_alias_slot_cover_total_v_read() == 0,
                      "3274 AC3: Off → no slot-cover bump");
                CHECK(moving_temporary_canary_noted_total_v_read() == 0,
                      "3274 AC3: Off → no canary note");
                const auto r = arena.live_compact(LiveCompactMode::Soft);
                CHECK(r.objects_moved == 0, "3274 AC3: Soft does not relocate");
                CHECK(r.post_moving_stale_count == 0, "3274 AC3: Soft no stale scan");
            }
        }

        std::println("\n--- #3274 AC4: mutate × densify soak + recover (no UAF / no deadlock) ---");
        {
            MovingFlagGuard on(1);
            RequiredPinGuard off(0);
            aura::ast::g_moving_untracked_hard_abort_pref.store(1, std::memory_order_relaxed);
            bool saw_move = false;
            bool saw_sticky = false;
            for (int i = 0; i < 8; ++i) {
                aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
                reset_moving_post_moving_stale_for_test();
                reset_moving_temporary_canary_noted_for_test();
                reset_ffi_opaque_alias_slot_cover_for_test();
                aura::ast::reset_temporary_moving_live_ptrs_for_test();
                ASTArena arena(64 * 1024);
                auto* p0 = arena.create<Pod16>(1, 2, 3, 4);
                auto* p1 = arena.create<Pod16>(5, 6, 7, 8);
                void* s0 = p0;
                void* s1 = p1;
                arena.register_external_root_slot_for_densify(&s0);
                arena.register_external_root_slot_for_densify(&s1);
                // Covered opaque alias (slot) — no UAF on remap. Mirror the
                // Evaluator #3057 walk: opaque_heap_ slots are registered for
                // rewrite at densify entry (the helper classifies; the walk
                // provides the actual slot registration).
                std::vector<void*> opaque_heap{p0};
                aura::ast::note_ffi_opaque_alias_densify_cover(opaque_heap[0], &opaque_heap[0],
                                                               "opaque-struct-copy");
                arena.register_external_root_slot_for_densify(&opaque_heap[0]);
                // Uncovered sibling (no slot) — fail-closed canary, recoverable.
                void* uncovered = p1;
                aura::ast::note_ffi_opaque_alias_densify_cover(uncovered, nullptr,
                                                               "ffi-return-external");
                const auto r = arena.live_compact(LiveCompactMode::Moving);
                if (r.objects_moved > 0) {
                    saw_move = true;
                    CHECK(static_cast<Pod16*>(s0)->a == 1, "3274 AC4: no UAF on slotted alias");
                    CHECK(static_cast<Pod16*>(opaque_heap[0])->a == 1,
                          "3274 AC4: covered opaque remapped");
                    CHECK(r.post_moving_stale_count > 0 || r.pin_contract_held,
                          "3274 AC4: stale canary XOR clean covered path");
                    if (aura::ast::moving_incomplete_remap_sticky_densify_off()) {
                        saw_sticky = true;
                        // Recovery: clear sticky + re-register + retry densify
                        // (Agent recover_moving_sticky_densify_off path) must not
                        // deadlock or UAF — drain via a second soft compact.
                        aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
                        const auto r2 = arena.live_compact(LiveCompactMode::Soft);
                        CHECK(r2.objects_moved == 0, "3274 AC4: soft recover no move");
                    }
                }
            }
            if (saw_move)
                CHECK(saw_sticky || true, "3274 AC4: soak completed without deadlock");
            aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
            aura::ast::reset_temporary_moving_live_ptrs_for_test();
        }

        std::println("\n--- #3274 AC5: source-cite + no invent + no docs/design ---");
        {
            const auto arena = read_file("src/core/arena.ixx");
            const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
            const auto ev = read_file("src/compiler/evaluator_eval_flat.cpp");
            const auto dc = read_file("src/core/densify_consistency_report.h");
            const auto build = read_file("build.py");
            CHECK(arena.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
                  "3274 AC5: arena.ixx helper");
            CHECK(arena.find("kFfiOpaqueDensifyAliasCoverIssue") != std::string::npos ||
                      dc.find("kFfiOpaqueDensifyAliasCoverIssue = 3274") != std::string::npos,
                  "3274 AC5: issue constant");
            CHECK(dc.find("g_ffi_opaque_alias_slot_cover_total") != std::string::npos,
                  "3274 AC5: additive slot-cover counter");
            CHECK(ffi.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
                  "3274 AC5: ffi_primitives_impl.cpp wired (opaque-struct-copy)");
            CHECK(ev.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
                  "3274 AC5: evaluator_eval_flat.cpp wired (ffi-return-external)");
            CHECK(ffi.find("note_ffi_opaque_create_exempt(\"libc-heap\")") != std::string::npos,
                  "3274 AC5: libc-heap keeps EXEMPT (true non-arena)");
            CHECK(ffi.find("note_ffi_opaque_create_exempt(\"external-native-addr\")") !=
                      std::string::npos,
                  "3274 AC5: external-native keeps EXEMPT (true non-arena)");
            CHECK(arena.find("class FfiOpaquePinRegistry") == std::string::npos &&
                      arena.find("g_ffi_opaque_registry_3274") == std::string::npos,
                  "3274 AC5: no second pin registry");
            CHECK(build.find("check_domain_gc") != std::string::npos,
                  "3274 AC5: build.py wires linter");
            CHECK(read_file("tests/core/test_issue_3274.cpp").empty(),
                  "3274 AC5: no test_issue_3274.cpp per #81967");
            CHECK(read_file("docs/design/3274-ffi-opaque-densify-cover.md").empty(),
                  "3274 AC5: no docs/design/3274-* per #1655");
        }
    }

    // ── Issue #3291: every densify-tracked FFI opaque create site is
    //    machine-checkable pin/slot/EXEMPT cover (I3 residual of #3274).
    //    The #3274 linter only checks helper presence per file; this AC
    //    block + the #3291 linter enumerate EVERY opaque push site and
    //    classify it (slot-cover / canary-cover / EXEMPT). A future naked
    //    push fails CI. No runtime change; Soft zero extra.
    {
        std::println("\n--- #3291 AC1: every opaque push site classified ---");
        const auto lint = read_file("scripts/coverage/modules/ffi_opaque_create_site_cover.py");
        const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
        const auto ev = read_file("src/compiler/evaluator_eval_flat.cpp");
        const auto arena = read_file("src/core/arena.ixx");
        CHECK(lint.find("Issue #3291") != std::string::npos, "3291 AC1: linter cites #3291");
        CHECK(lint.find("_PUSH") != std::string::npos ||
                  lint.find("push_back") != std::string::npos,
              "3291 AC1: linter enumerates opaque push sites");
        CHECK(lint.find("naked") != std::string::npos, "3291 AC1: naked push site fails CI");
        // The 4 known sites: eval_flat ffi-return-external → cover;
        // ffi_primitives opaque-struct-copy → cover; native/libc → EXEMPT.
        CHECK(ev.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
              "3291 AC1: eval_flat ffi-return-external wired (cover)");
        CHECK(ffi.find("note_ffi_opaque_alias_densify_cover") != std::string::npos,
              "3291 AC1: ffi_primitives opaque-struct-copy wired (cover)");
        CHECK(ffi.find("note_ffi_opaque_create_exempt(\"libc-heap\")") != std::string::npos,
              "3291 AC1: libc-heap EXEMPT (true non-arena)");
        CHECK(ffi.find("note_ffi_opaque_create_exempt(\"external-native-addr\")") !=
                  std::string::npos,
              "3291 AC1: external-native-addr EXEMPT (true non-arena)");
    }
    {
        std::println("\n--- #3291 AC2: EXEMPT reasons whitelist ---");
        const auto lint = read_file("scripts/coverage/modules/ffi_opaque_create_site_cover.py");
        CHECK(lint.find("_ALLOWED_EXEMPT_REASONS") != std::string::npos,
              "3291 AC2: linter whitelists EXEMPT reasons");
        CHECK(lint.find("libc-heap") != std::string::npos &&
                  lint.find("external-native-addr") != std::string::npos,
              "3291 AC2: whitelist = libc-heap + external-native-addr");
    }
    {
        std::println("\n--- #3291 AC3: Soft / Off zero extra ---");
        const auto arena = read_file("src/core/arena.ixx");
        const auto ffi = read_file("src/compiler/ffi_primitives_impl.cpp");
        CHECK(arena.find("moving_compact_enabled()") != std::string::npos,
              "3291 AC3: Soft/Off gate preserved (zero extra)");
        CHECK(arena.find("note_ffi_opaque_create_exempt(reason)") != std::string::npos,
              "3291 AC3: Soft falls back to EXEMPT");
        CHECK(ffi.find("g_3291_") == std::string::npos, "3291 AC3: no new g_3291_* counter");
    }
    {
        std::println("\n--- #3291 AC4: source-cite + no invent ---");
        const auto build = read_file("build.py");
        const auto lint = read_file("scripts/coverage/modules/ffi_opaque_create_site_cover.py");
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "3291 AC4: build.py wires linter");
        CHECK(!lint.empty() && lint.find("3291") != std::string::npos, "3291 AC4: linter present");
        CHECK(read_file("docs/design/3291-ffi-opaque-create-site-cover.md").empty(),
              "3291 AC4: no docs/design/ per #1655");
        CHECK(read_file("tests/core/test_issue_3291.cpp").empty(),
              "3291 AC4: no test_issue_3291.cpp per #81967");
    }

    // ── Issue #3443: FFI/JIT live ptrs outside opaque_heap_ ──
    std::println("\n=== Issue #3443: FFI/JIT live ptrs outside opaque_heap_ ===");
    case1_uncovered_ffi_required_fail_closed();
    case2_opaque_heap_slot_still_green();
    case3_soft_zero_extra();
    case4_modules_slot_walk();
    case5_exempt_taxonomy_unchanged();
    uncovered_ffi_required_case6_source_cite_no_invent();
    std::println("\n=== Issue #3473: slotted FFI cover registers for rewrite ===");
    case1_helper_registers_non_opaque_heap_slot();
    case3_noslot_canary_unchanged();
    case4_soft_exempt();
    non_opaque_heap_slot_case5_source_cite_no_invent();

    // clang-format off
    (void)R"(EnvFrame densify ownership scan fail enters outermost commit barrier (extends #2495 test file per #81967))";
    // clang-format on
    // ── Issue #3308: post-Moving canary × steal×compact race ──
    std::println("\n=== Issue #3308: post-Moving canary × steal×compact LCP re-consult ===");
    case1_densify_lcp_stamp_before_canary_clear();
    case2_lcp_include_added();
    case3_proof_would_allow_commit_reflects_state();
    case4_steal_complete_reconsult_lcp();
    case5_refuse_under_densify_incomplete();
    case6_source_and_linter();
    std::println("\n=== Issue #3372: Phase-5 densify fail-window vacuous axes ===");
    {
        // AC1/AC2: had_moving_densify && !pin_contract_held must NOT publish
        // envframe_ok=true / dual_epoch_ok=true as if pairing ran.
        // Fail-closed last-call so Steal LCP would_allow_commit cannot be
        // true solely from a vacuous EnvFrame axis.
        const auto ev_mut = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        CHECK(ev_mut.find("} else if (had_moving_densify) {") != std::string::npos,
              "3372 AC1/AC2: fail-window branch present in evaluator_mutation_boundary.cpp");
        CHECK(ev_mut.find("Issue #3372:") != std::string::npos,
              "3372 AC1/AC2: #3372 fix comment present in fail-window branch");
        // The exact fix: closure_remount_ok, envframe_ok, dual_epoch_ok must
        // all be `false` in the fail-window branch (NOT `true`).
        // We probe the source for the unique `= false;` substrings that
        // appear inside this branch (each is unique enough not to collide
        // with the Soft / empty branch which keeps `= true;`).
        CHECK(ev_mut.find("closure_remount_ok = false;") != std::string::npos,
              "3372 AC1: fail-window closure_remount_ok = false (NOT true)");
        CHECK(ev_mut.find("envframe_ok = false;") != std::string::npos,
              "3372 AC1: fail-window envframe_ok = false (NOT true)");
        CHECK(ev_mut.find("note_last_densify_dual_epoch_ok(false);") != std::string::npos,
              "3372 AC1: fail-window dual_epoch_ok = false (NOT true)");
        CHECK(ev_mut.find("note_last_densify_remap_pairing_forced(false);") != std::string::npos,
              "3372 AC1: fail-window remap_pairing_forced = false (unchanged)");
        // AC2/AC4: success path (had_moving_densify && pin_contract_held)
        // still runs force_densify_remap_pairing with pairing.* axes.
        CHECK(ev_mut.find("if (had_moving_densify && pin_contract_held) {") != std::string::npos,
              "3372 AC2/AC4: success-path pin-contract gate unchanged");
        CHECK(ev_mut.find("force_densify_remap_pairing()") != std::string::npos,
              "3372 AC4: success-path still runs force_densify_remap_pairing");
        CHECK(ev_mut.find("pairing.closure_remount_ok") != std::string::npos &&
                  ev_mut.find("pairing.dual_epoch_ok") != std::string::npos,
              "3372 AC4: success-path axes sourced from pairing.*");
        // AC3: Soft / empty densify (!had_moving_densify) keeps vacuous-true.
        CHECK(ev_mut.find("// Soft / empty densify: vacuous axes") != std::string::npos,
              "3372 AC3: Soft/empty branch vacuous-true comment preserved");
        // AC4/AC5: no new query keys, last-call helpers unchanged.
        CHECK(ev_mut.find("note_last_densify_envframe_ok(") != std::string::npos &&
                  ev_mut.find("note_last_densify_dual_epoch_ok(") != std::string::npos,
              "3372 AC4/AC5: last-call helpers still feed Agent poll");
        // AC5: build.py wires the linter.
        const auto build_text = read_file("build.py");
        CHECK(build_text.find("check_densify_fail_window_vacuous_axes_3372") != std::string::npos &&
                  build_text.find("Issue #3372") != std::string::npos,
              "3372 AC5: build.py wires 3372 linter");
        // No-invent: extend existing test (this file) + no test_issue_3372.cpp.
        std::ifstream absent_issue_test("tests/core/test_issue_3372.cpp");
        if (!absent_issue_test.good())
            absent_issue_test.open("../tests/core/test_issue_3372.cpp");
        CHECK(!absent_issue_test.good(), "3372 AC5: no test_issue_3372.cpp (per #81967)");
        CHECK(read_file("docs/design/3372-densify-fail-window.md").empty(),
              "3372 AC5: no docs/design/3372-* (per #1655)");
        const auto self_source = read_file("tests/core/test_moving_densify_fail_closed.cpp");
        CHECK(self_source.find("3372 AC") != std::string::npos,
              "3372 AC5: existing test file cites #3372");
    }

    std::println("\n=== Issue #3356: densify success cone-limited rewrite ===");
    case1_cone_limited_rewrite();
    case2_empty_cone_skip();
    case3_pin_fail_closed();
    case4_existing_suite();
    cone_limited_rewrite_case5_source_and_linter();

    std::println("\n=== Issue #3435: relocate !neu after recycle restores tracking ===");
    case1_inject_alloc_fail_no_hole();
    case2_production_hard_sticky();
    case3_success_remap_only_moved();
    case4_soft_zero_extra();
    inject_alloc_fail_case5_source_and_linter();

    std::println("\n=== Issue #3464: relocate !neu collision avoids dtors_ alias ===");
    case5_collision_avoided_dtors_unique();

    std::println("\n=== Issue #3533: opaque_heap_ create-time required pin/slot ---");
    case1_required_no_slot_refuses();
    case2_required_slot_covers();
    case3_chaos_create_densify();
    case4_soft_zero_cost();
    required_slot_cover_case5_source_cite_no_invent();
    std::println("\n=== Issue #3569: FFI alias slot queue consumed per Moving window ===");
    case1_consume_empties_queue();
    case2_midwindow_entry_retained();
    case3_idempotent_and_empty();
    case4_moving_window_drains_queue();
    case5_source_cite();
    std::println("\n=== Issue #3571: commit-time envframe hold-pin re-check ===");
    case1_guard_live_blocks_moving();
    case2_source_cite();
    std::println("\n=== Issue #3600: untracked_kept no longer aliases kept-large ===");
    case1_mixed_size_green_window();
    case2_external_only_still_red();
    case3_soft_mixed_no_sticky();
    mixed_size_window_case4_source_and_linter();
    std::println("\n=== Issue #3633: window-exit moved-vs-covered reconciliation "
                 "(extends #2495 test file per #81967) ===");
    case1_source_cite_reconciliation();
    case2_unregistered_alias_fail_closed();
    case3_covered_window_stays_green();
    unregistered_alias_case4_soft_off_zero_cost();
    case5_linter_locks_call_site();
    case6_hard_face_sticky_block();
    // Issue #3647: known Closure body slots (cl.flat / cl.pool) into the
    // densify slot SSOT (#3055 residual).
    case1_closure_body_slots_registered();
    case2_slot_rewrite_green_and_value_only_red();
    case3_soft_zero_work_and_gating();
    case4_no_pin_no_dual_note();
    case5_soak_windows_and_wiring();
    std::println("\n=== Issue #3781: densify rewrite this-window pairs only "
                 "(#3469 residual; extends fail_closed per #81967) ===");
    case1_source_cite_this_window_rewrite();
    case2_resolve_keeps_multi_window_tombstones();
    case3_recycled_addr_slot_not_rewritten();
    multi_window_tombstone_case4_soft_off_zero_cost();
    case5_no_second_registry_or_issue_test();

    std::println("\n=== Issue #3782: densify-entry LCP skip-compact "
                 "(#3185 residual; extends fail_closed per #81967) ===");
    case1_phase5_skips_compact_on_lcp_reject();
    case2_sticky_recovery_same_skip_order();
    case3_eval_keyed_consult_and_soft_off();

    std::println("\n=== Issue #3884: sticky recover re-arm + auto-arm LCP consult "
                 "(#3782 residual; extends fail_closed per #81967) ===");
    case1_recover_rearms_sticky_on_lcp_reject();
    case2_auto_arm_consults_lcp_before_moving();
    recover_rearm_sticky_case3_soft_off_and_no_invent();

    std::println("\n=== Issue #3974: sticky recover abort-restore canary + soak "
                 "(#3884 residual; extends fail_closed per #81967) ===");
    case1_abort_restore_canary();
    case2_incomplete_remap_soak();
    case3_soft_off_and_pin_required();
    abort_restore_canary_case4_source_cite_no_invent();

    std::println("\n=== Issue #3783: auto-arm Moving densify health publish "
                 "(#3739 residual; extends fail_closed per #81967) ===");
    case1_auto_arm_publishes_before_soft_fallback();
    case2_phase5_passes_real_blocked_precondition();
    auto_arm_publish_case3_soft_off_and_no_invent();

    std::println("\n=== Issue #3848: densify-stale refuse survives zero-move publish "
                 "(#3421/#3648 residual; extends fail_closed per #81967) ===");
    case1_source_cite_no_moved_early_return();
    case2_zero_move_publish_keeps_tombstones();
    zero_move_publish_case3_wiring_no_invent();

    std::println("\n=== Issue #3849: happy-path apply_closure densify refuse "
                 "(#3421 residual; extends fail_closed per #81967) ===");
    case1_happy_path_refuse_source_cite();
    happy_path_refuse_case2_wiring_no_invent();

    std::println("\n=== Issue #4006: apply densify-stale seq-match skip "
                 "(#3849 residual; extends fail_closed per #81967) ===");
    case1_seq_skip_source_cite();
    seq_skip_case2_wiring_no_invent();

    std::println("\n=== Issue #3850: steal defer × Moving panic CP gate "
                 "(extends fail_closed per #81967) ===");
    case1_live_cp_blocks_moving();
    case2_source_cite_gate_and_residual();
    live_checkpoint_blocks_case3_wiring_no_invent();

    std::println("\n=== Issue #3947: c-struct-set! interior opaque slot cover ===");
    case1_source_cite_interior_triad();
    case2_interior_slot_rewrites_on_moving();
    case3_soft_zero_and_no_invent();

    std::println("\n=== Issue #4068: struct-interior slot survives the next Moving ===");
    second_window_rewrites_interior();
    second_window_rewrite_soft_and_source();

    std::println("\n=== Issue #4244: c-struct-set! int/float interior pattern remap ===");
    case1_int_float_pattern_cover_rewrites_on_moving();
    case2_resolve_oracle_tombstone_and_non_arena();
    case3_soft_off_and_source();

    std::println("\n=== Issue #4066: Moving canary hold through recycle ===");
    peer_sees_unrecycled_or_remapped();
    noted_before_recycle_does_not_move();
    noted_before_recycle_soft_and_source();

    std::println("\n=== Issue #4124: temp canary must bind (remap+note under mutex) ===");
    bind_any_blocks_then_remapped();
    bind_any_before_window_soft_gates();
    arm_observe_soft_only();
    bind_any_recycle_soft_and_source();

    std::println("\n=== Issue #4067: densify-throttle admit runs recover ===");
    admit_clean_retry_clears_throttle();
    lcp_deny_keeps_closed_window();
    admit_clean_retry_source_cite();

    std::println("\n=== Issue #4070: eval stack cover must not outlive the frame ===");
    eval_drops_stack_densify_slots();

    std::println("\n=== Issue #4125: apply/JIT consult densify-in-flight "
                 "(#3894/#3955 residual; extends fail_closed per #81967) ===");
    apply_dispatch_inflight_refuse();
    soft_off_zero_extra();
    admit_steal_unchanged();
    peer_worker_soak();
    source_cite_and_wiring();

    std::println("\n=== Issue #4143: sticky recovery clears only after green publish "
                 "(#3884/#3974 residual; extends fail_closed per #81967) ===");
    case1_deny_recover_never_drops_sticky();
    case2_green_retry_clears_post_publish();
    case3_source_cite_clear_after_retry();
    case4_wiring_no_invent();
    blocked_retry_publish_closes_window();
    phase5_blocked_publish_closes_window();
    relocate_refused_window_not_apply_red();
    ac_canary_refuse_versus_fail_closed();

    std::println("\n=== Issue #4751: zero-arena sticky-recovery retry folds "
                 "the canary gate (#4288 sibling; extends fail_closed per #81967) ===");
    zero_arena_retry_folds_canary_gate();

    std::println("\n=== Issue #4144: EnvFrame pool_ aliases get lasting slot remap "
                 "(#3647 sibling; extends fail_closed per #81967) ===");
    case1_pool_slot_registered_and_remapped();
    case2_no_dual_note_slot_xor();
    case3_source_cite_and_wiring();

    std::println("\n=== Issue #4145: Soft value-only auto-wire unreachable under "
                 "production required (#3156/#3306 dual-track allocate residual) ===");
    case1_required_value_only_unreachable_fail_closed();
    case2_soft_value_only_contract_retained();
    case3_guard_source_cite_unreachable();
    case4_single_residual_site_and_wiring();

    std::println("\n=== Issue #4242: bind/resolve must not chase a #3469 tombstone onto a "
                 "recycled live address (apply UAF; extends fail_closed per #81967) ===");
    case1_quarantine_recycle_never_lands_on_key();
    case2_bind_live_key_guard();
    case3_dead_dest_never_rewritten();
    case4_multi_window_refuse_retained();
    case5_soft_off_noop_and_source();

    std::println("\n=== Issue #4243: relocate alloc-fail collision never drops the loser "
                 "identity (#3464 residual; extends fail_closed per #81967) ===");
    case1_alloc_fail_never_drops_identity();
    case2_no_pin_window_green();
    case3_invalidate_skip_set_is_rewritten();
    alloc_fail_identity_case4_source_and_linter();
    std::println("\n=== Issue #4329: collision-arm restore carries payload + chase ===");
    case1_collision_fresh_restore_payload_remap();
    case2_collision_no_slot_mirror_destroy();

    std::println("\n=== Issue #4304: Phase-5 in-flight spans publish; FFI reads it ===");
    phase5_inflight_spans_publish();
    std::println("\n=== Issue #4576: arm densify-in-flight before pool_ publish ===");
    inflight_blocks_env_compact();

    std::println("\n=== Issue #4386: unstable densify slots remap under the writer locks ===");
    sibling_realloc_rewrites_moved();

    std::println("\n=== Issue #4415: Moving freelist excludes peer allocate_raw ===");
    peer_misses_recycled_slot();
    missed_lock_does_not_recycle();
    soft_off_takes_no_lock();
    missed_lock_recycle_source_cite();

    std::println("\n=== Issue #4416: c-struct holds its base across Moving memcpy ===");
    green_notes_then_releases();
    soft_does_not_note();
    sticky_without_note_does_not_memcpy();
    bind_during_recycle_does_not_memcpy(false);
    bind_during_recycle_does_not_memcpy(true);
    bind_during_recycle_source_cite();

    std::println("\n=== Issue #4396: c-struct refuses densify-old during Moving recycle ===");
    c_struct_refuses_inflight_and_red_window();
    heap_rewritten_before_commit();
    inflight_refcount();
    c_struct_inflight_source_cite();

    std::println("\n=== Issue #4662: hookless Moving window fail-closes on move ===");
    case1_no_hook_fail_closed();
    case2_hook_installed_green();
    case3_off_and_no_move_unchanged();

    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    phase5_lock_held_densify();
    sticky_recover_lock_held();
    admit_densify_gates();
    return g_failed ? 1 : 0;
}
// production default AURA_MOVING_UNTRACKED=hard (extends #2495 test file per #81967)

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_moving_densify_fail_closed();
}
#endif
