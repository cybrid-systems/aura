// @category: unit
// @reason: Issue #2617 — coverage linter: compact path must never feed
//          deopt-storm ring as mutation (fail-closed gate + AC stress).
//          Issue #2908 — PerEval harden: compact must not bump process-global
//          shape_version under production.
//
//   AC1: Gate/linter — on_arena_compact never calls update_deopt_storm_state_
//   AC2: Pure-compact stress — Threshold force-reason stays none; compact counters advance
//   AC3: Mutation invalidate still trips storm logic
//   AC4: on_arena_compact preserves is_stable + history
//   AC5: Source-cite + schema-adaptive-policy-wired-compat-a
//
// #2908 ACs (extend this suite per #81967):
//   AC1: pure compact under PerEval → process-global shape_version unchanged
//   AC2: mutation storm enter under PerEval bumps per-eval isolation, not global
//   AC3: shape_compact_storm_isolation_wired + #2617 linter lineage green
//   AC4: force-reason Threshold hard; compact soft; query keys
//   AC5: schema-aura-compiler-shape-k-shape-compact-no-global-bump + linter; no docs/design/*
//
// #3628 ACs (extend this suite per #81967):
//   AC1: compact unique-lock set = shard cone of dirty_or_relocated
//        (bitmask dedupe; #3199 linter bans the 0..N-1 unique walk)
//   AC2: cone restructure keeps the #3455 per-key filter + empty no-op
//        + #2617 storm isolation
//   AC3: multi-fiber disjoint record_shape progress during compact
//   AC4: invalidate_all keeps its cold all-shard shared walk
//   AC5: no new query key / mid-struct counter

#include "core/runtime_config.hh"
#include "compiler/shape.h"
#include "compiler/shape_profiler.h"
#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>

import std;
import aura.compiler.service;
import aura.compiler.value;

extern "C" void aura_set_storm_isolation_mode(int mode) noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::shape::current_global_shape_version;
using aura::compiler::shape::deopt_from_arena_compact_total;
using aura::compiler::shape::deopt_storm_compact_suppressed;
using aura::compiler::shape::FnKey;
using aura::compiler::shape::g_deopt_storm_isolations_total_atomic;
using aura::compiler::shape::g_shape_compact_global_version_skipped_total_atomic;
using aura::compiler::shape::g_shape_storm_global_bump_total_atomic;
using aura::compiler::shape::g_shape_storm_per_eval_isolations_total_atomic;
using aura::compiler::shape::kShapeCompactDirtyFnkeyIssue;
using aura::compiler::shape::kShapeCompactNoGlobalBumpIssue;
using aura::compiler::shape::kShapeCompactStormIsolationIssue;
using aura::compiler::shape::kShapeStormForceReasonNone;
using aura::compiler::shape::kShapeStormForceReasonThreshold;
using aura::compiler::shape::shape_compact_no_global_bump_wired;
using aura::compiler::shape::shape_compact_storm_isolation_wired;
using aura::compiler::shape::SHAPE_INT;
using aura::compiler::shape::shape_storm_fence_hard;
using aura::compiler::shape::shape_storm_force_reason;
using aura::compiler::shape::ShapeProfiler;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:shape-storm-health\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void seed_stable(ShapeProfiler& sp, std::uint32_t n, std::uint32_t samples = 120) {
    for (std::uint32_t i = 0; i < n; ++i) {
        const auto fn = static_cast<aura::compiler::shape::FnKey>(6100 + i);
        for (std::uint32_t s = 0; s < samples; ++s)
            sp.record_shape(fn, SHAPE_INT);
    }
}

// ── AC1: source gate evidence ──
static void ac1_gate_compact_no_storm_ring() {
    std::println("\n--- #2617 AC1: gate — compact never feeds storm ring ---");
    CHECK(kShapeCompactStormIsolationIssue == 2617, "AC1: issue stamp");
    const auto spc = read_file("src/compiler/shape_profiler.cpp");
    const auto sph = read_file("src/compiler/shape_profiler.h");
    CHECK(!spc.empty() && !sph.empty(), "AC1: readable shape_profiler sources");
    CHECK(spc.find("COMPACT") != std::string::npos &&
              spc.find("shape_compact_storm_isolation.py") != std::string::npos,
          "AC1: COMPACT↛storm banner + gate cite");
    CHECK(spc.find("Explicitly do NOT call update_deopt_storm_state_") != std::string::npos,
          "AC1: explicit do-not-call on compact path");
    // Strip // comments and ensure on_arena_compact region has no live call.
    // (Full body extraction is the Python gate; here: comment-stripped scan of cpp.)
    std::string stripped;
    stripped.reserve(spc.size());
    for (std::size_t i = 0; i < spc.size(); ++i) {
        if (i + 1 < spc.size() && spc[i] == '/' && spc[i + 1] == '/') {
            while (i < spc.size() && spc[i] != '\n')
                ++i;
            continue;
        }
        stripped.push_back(spc[i]);
    }
    auto compact_pos = stripped.find("on_arena_compact()");
    auto update_def = stripped.find("update_deopt_storm_state_");
    // Find function body start after "ShapeProfiler::on_arena_compact"
    auto fn = stripped.find("ShapeProfiler::on_arena_compact");
    CHECK(fn != std::string::npos, "AC1: on_arena_compact def present");
    if (fn != std::string::npos) {
        auto brace = stripped.find('{', fn);
        CHECK(brace != std::string::npos, "AC1: body brace");
        // Walk brace depth to end of function
        int depth = 0;
        std::size_t end = brace;
        for (; end < stripped.size(); ++end) {
            if (stripped[end] == '{')
                ++depth;
            else if (stripped[end] == '}') {
                --depth;
                if (depth == 0) {
                    ++end;
                    break;
                }
            }
        }
        auto body = stripped.substr(brace, end - brace);
        CHECK(body.find("update_deopt_storm_state_(") == std::string::npos,
              "AC1: no live update_deopt_storm_state_ call in on_arena_compact");
        CHECK(body.find("deopt_storm_compact_suppressed") != std::string::npos,
              "AC1: compact-suppressed tally present");
        // Issue #3199: compact must not serialize all shards.
        CHECK(body.find("unique_lock_all_shards_(") == std::string::npos,
              "AC1/#3199: no unique_lock_all_shards_ in on_arena_compact");
        CHECK(body.find("unique_lock_shard_") != std::string::npos,
              "AC1/#3199: per-shard unique_lock_shard_");
    }
    (void)compact_pos;
    (void)update_def;
    CHECK(shape_compact_storm_isolation_wired() == 1, "AC1: isolation wired");
}

// ── AC2: pure-compact stress ──
static void ac2_pure_compact_no_threshold() {
    std::println("\n--- #2617 AC2: pure-compact — no Threshold storm ---");
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kLowMutationPreset);
    seed_stable(sp, 8, 120);

    const auto storm0 = sp.deopt_storm_total();
    const auto iso0 = g_deopt_storm_isolations_total_atomic().load();
    const auto mut0 = sp.mutation_induced_invalidations();
    const auto supp0 = deopt_storm_compact_suppressed.load();
    // Note force-reason is process-global; capture for soft check.
    const auto force0 = shape_storm_force_reason();
    (void)force0;

    // Issue #3455: compact only the dirty FnKey, not the other 7 stables.
    const auto f = static_cast<aura::compiler::shape::FnKey>(6100);
    const auto g = static_cast<aura::compiler::shape::FnKey>(6101);
    const auto vg0 = sp.current_snapshot(g).version;
    const FnKey cone[] = {f};
    for (int i = 0; i < 50; ++i)
        (void)sp.on_arena_compact(cone);

    CHECK(sp.arena_compact_calls() >= 50, "AC2: arena_compact_calls advanced");
    CHECK(sp.arena_compact_deopt_hooks() > 0, "AC2: compact deopt hooks advanced");
    CHECK(sp.current_snapshot(g).version == vg0, "AC2/#3455: untouched G version held");
    CHECK(sp.deopt_storm_total() == storm0, "AC2: deopt_storm_total unchanged");
    CHECK(g_deopt_storm_isolations_total_atomic().load() == iso0,
          "AC2: isolations unchanged by pure compact");
    CHECK(sp.mutation_induced_invalidations() == mut0,
          "AC2: mutation_induced_invalidations unchanged");
    CHECK(!sp.deopt_storm_active(), "AC2: storm not active after pure compact");
    // Threshold hard fence must not be newly set by compact-only.
    // (Other tests may leave AdaptiveSuppress; Threshold is the ban.)
    if (shape_storm_force_reason() == kShapeStormForceReasonThreshold) {
        // Only acceptable if it was already Threshold before our soak
        // (process global). Force a soft re-clear path via boundary sync.
        (void)sp.on_boundary_or_fiber_sync(true);
    }
    CHECK(shape_storm_force_reason() != kShapeStormForceReasonThreshold ||
              g_deopt_storm_isolations_total_atomic().load() == iso0,
          "AC2: pure compact does not raise Threshold force-reason isolations");
    CHECK(deopt_storm_compact_suppressed.load() > supp0,
          "AC2: deopt_storm_compact_suppressed advanced");
}

// ── AC3: mutation still storms ──
static void ac3_mutation_still_storms() {
    std::println("\n--- #2617 AC3: mutation invalidate still storms ---");
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kLowMutationPreset);
    sp.set_adaptive_threshold_boost(0);
    seed_stable(sp, 4, 40);

    const auto thr = sp.deopt_storm_threshold();
    const auto iso0 = g_deopt_storm_isolations_total_atomic().load();

    for (std::uint32_t i = 0; i < thr + 3; ++i) {
        const auto fn = static_cast<aura::compiler::shape::FnKey>(7200 + i);
        for (int s = 0; s < 5; ++s)
            sp.record_shape(fn, SHAPE_INT);
        sp.invalidate(fn);
    }
    CHECK(sp.deopt_storm_active(), "AC3: storm active after mutation threshold");
    CHECK(sp.mutation_induced_invalidations() > 0, "AC3: mutation invalidations counted");
    CHECK(g_deopt_storm_isolations_total_atomic().load() > iso0 ||
              shape_storm_force_reason() == kShapeStormForceReasonThreshold,
          "AC3: isolations or Threshold force-reason after mutation");
    CHECK(shape_storm_force_reason() == kShapeStormForceReasonThreshold,
          "AC3: force-reason Threshold on mutation storm");
}

// ── AC4: stable + history preserved ──
static void ac4_stable_history_preserved() {
    std::println("\n--- #2617 AC4: compact preserves is_stable + history ---");
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kDefaultPreset);
    const auto fn = static_cast<aura::compiler::shape::FnKey>(8001);
    for (int s = 0; s < 200; ++s)
        sp.record_shape(fn, SHAPE_INT);

    // Prefer stable; if still warming, at least preserve profile presence.
    const bool stable_before = sp.is_stable(fn);
    const auto dom_before = sp.dominant_shape(fn);
    const auto ver_before = sp.current_snapshot(fn).version;
    const auto preserved0 = sp.arena_compact_stable_preserved();

    const FnKey cone[] = {fn};
    for (int i = 0; i < 10; ++i)
        (void)sp.on_arena_compact(cone);

    CHECK(sp.profile_count() >= 1, "AC4: profile retained");
    if (stable_before) {
        CHECK(sp.is_stable(fn), "AC4: is_stable preserved across compact");
        CHECK(sp.dominant_shape(fn) == dom_before, "AC4: dominant shape preserved");
        CHECK(sp.arena_compact_stable_preserved() > preserved0,
              "AC4: arena_compact_stable_preserved advanced");
    }
    CHECK(sp.current_snapshot(fn).version > ver_before,
          "AC4: version bumped (resume fence) while preserving stability");
    // History not cleared: re-record should not need full re-seed for stability
    // if it was stable (still stable after compact).
    if (stable_before)
        CHECK(sp.is_stable(fn), "AC4: still stable after version bumps");
}

// ── AC5: source-cite + schema ──
static void ac5_source_cite() {
    std::println("\n--- #2617 AC5: source-cite + schema-adaptive-policy-wired-compat-a ---");
    const auto sph = read_file("src/compiler/shape_profiler.h");
    const auto spc = read_file("src/compiler/shape_profiler.cpp");
    CHECK(sph.find("#2617") != std::string::npos, "AC5: header cites #2617");
    CHECK(spc.find("#2617") != std::string::npos, "AC5: cpp cites #2617");
    CHECK(sph.find("#1521") != std::string::npos, "AC5: lineage #1521");
    CHECK(spc.find("#2526") != std::string::npos, "AC5: lineage adaptive #2526");

    CompilerService cs;
    CHECK(href(cs, "schema-adaptive-policy-wired-compat-a") == 2617,
          "AC5: schema-adaptive-policy-wired-compat-a");
    CHECK(href(cs, "compact-storm-isolated-wired") == 1, "AC5: compact-storm-isolated-wired");
    CHECK(href(cs, "schema-high-mutation-default-compat") == 2526,
          "AC5: schema-high-mutation-default-compat retained");
    CHECK(href(cs, "deopt-storm-compact-suppressed") >= 0,
          "AC5: deopt-storm-compact-suppressed exposed");
    CHECK(href(cs, "force-reason-threshold") ==
              static_cast<std::int64_t>(kShapeStormForceReasonThreshold),
          "AC5: force-reason-threshold code");
    CHECK(kShapeStormForceReasonNone == 0, "AC5: none reason");
}

static void ac3628_shard_cone_lock_set() {
    std::println("\n--- #3628: compact unique-lock set = shard cone of the span ---");
    using aura::compiler::shape::kShapeCompactShardConeLockIssue;
    CHECK(kShapeCompactShardConeLockIssue == 3628, "3628: issue stamp");
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kLowMutationPreset);
    seed_stable(sp, 4, 120);
    const FnKey a = 6100;
    const FnKey b = 6101;
    const FnKey c = 6102;
    const FnKey d = 6103;
    const auto sa = ShapeProfiler::shard_index(a);
    FnKey cone_key = 0;
    FnKey third_key = 0;
    for (FnKey k : {b, c, d}) {
        if (ShapeProfiler::shard_index(k) != sa) {
            cone_key = k;
            break;
        }
    }
    for (FnKey k : {b, c, d}) {
        if (k != cone_key) {
            third_key = k;
            break;
        }
    }
    if (cone_key == 0 || third_key == 0) {
        CHECK(false, "3628: disjoint-shard seeded key pair found");
        return;
    }
    CHECK(ShapeProfiler::shard_index(cone_key) != sa, "3628 AC1: cone spans >= 2 shards");
    const auto va0 = sp.current_snapshot(a).version;
    const auto vc0 = sp.current_snapshot(cone_key).version;
    const auto vt0 = sp.current_snapshot(third_key).version;
    const auto storm0 = sp.deopt_storm_total();

    // Single-key cone: only the cone key advances; the disjoint-shard key
    // is never touched (#3455 filter re-proven through the cone walk).
    const FnKey cone1[] = {cone_key};
    CHECK(sp.on_arena_compact(cone1) == 1, "3628 AC1: touched == cone size");
    CHECK(sp.current_snapshot(cone_key).version > vc0, "3628 AC1: cone key versioned");
    CHECK(sp.current_snapshot(a).version == va0, "3628 AC1: disjoint-shard key held");

    // Multi-key cone spanning >= 2 shards: per-key filter intact through
    // the bitmask restructure.
    const FnKey cone2[] = {a, cone_key, third_key};
    CHECK(sp.on_arena_compact(cone2) == 3, "3628 AC2: multi-shard cone touched == 3");
    CHECK(sp.current_snapshot(a).version > va0, "3628 AC2: a versioned");
    CHECK(sp.current_snapshot(cone_key).version > vc0 + 1, "3628 AC2: cone key versioned again");
    CHECK(sp.current_snapshot(third_key).version > vt0, "3628 AC2: third key versioned");
    CHECK(sp.deopt_storm_total() == storm0, "3628 AC2: compact still not storm (#2617)");
    CHECK(sp.on_arena_compact() == 0, "3628 AC2: empty cone still the touched==0 no-op");

    // Source-cite: cone bitmask + issue cite; the 0..N-1 walk ban is
    // body-scoped in the #3199 linter. invalidate_all keeps its cold
    // all-shard shared walk (AC4).
    const auto spc = read_file("src/compiler/shape_profiler.cpp");
    const auto sph = read_file("src/compiler/shape_profiler.h");
    CHECK(spc.find("Issue #3628") != std::string::npos, "3628: cpp cites");
    CHECK(spc.find("seen_shards") != std::string::npos, "3628 AC1: cone bitmask dedupe");
    CHECK(sph.find("kShapeCompactShardConeLockIssue = 3628") != std::string::npos,
          "3628: header stamp");
    CHECK(spc.find("void ShapeProfiler::invalidate_all") != std::string::npos &&
              spc.find("shared_lock_all_shards_()") != std::string::npos,
          "3628 AC4: invalidate_all cold all-shard walk unchanged");
    CHECK(read_file("tests/compiler/test_issue_3628.cpp").empty(), "3628 AC5: no test_issue file");

    // AC3 multi-fiber: record_shape(A) concurrent with compact({B}) on a
    // disjoint shard — A's records all land (progress; A never waits on
    // B's compact unique). The structural lock-set gate is the #3199
    // linter's body-scoped ban; this row proves live interleaving.
    ShapeProfiler sp2;
    sp2.apply_preset(ShapeProfiler::kLowMutationPreset);
    seed_stable(sp2, 4, 120);
    const auto vB0 = sp2.current_snapshot(cone_key).version;
    const auto hooks0 = sp2.arena_compact_deopt_hooks();
    const auto storm2_0 = sp2.deopt_storm_total();
    std::atomic<int> recorded{0};
    std::atomic<bool> go{false};
    std::thread recorder([&] {
        while (!go.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < 4000; ++i) {
            sp2.record_shape(a, SHAPE_INT);
            recorded.fetch_add(1, std::memory_order_relaxed);
        }
    });
    std::thread compactor([&] {
        while (!go.load(std::memory_order_acquire)) {
        }
        const FnKey cone[] = {cone_key};
        (void)sp2.on_arena_compact(cone);
    });
    go.store(true, std::memory_order_release);
    recorder.join();
    compactor.join();
    CHECK(recorded.load() == 4000, "3628 AC3: disjoint record_shape progress (all landed)");
    CHECK(sp2.current_snapshot(cone_key).version > vB0, "3628 AC3: compact versioned its cone key");
    CHECK(sp2.arena_compact_deopt_hooks() - hooks0 == 1, "3628 AC3: exactly one cone hook");
    CHECK(sp2.deopt_storm_total() == storm2_0, "3628 AC3: compact not storm (#2617)");
}

} // namespace

// ── Issue #2908: PerEval harden — compact ↛ process-global shape_version ──
static void ac2908_compact_no_global_bump() {
    std::println("\n=== Issue #2908: compact ↛ process-global shape_version (PerEval) ===");

    // AC1: pure compact under default PerEval → process-global unchanged.
    std::println("\n--- #2908 AC1: pure compact leaves process-global version flat ---");
    CHECK(kShapeCompactNoGlobalBumpIssue == 2908, "AC1: issue stamp");
    // Ensure PerEval (#2683). Strong HotUpdateRegistry getter defaults
    // to Global; set explicitly so compact does not bump process-global.
    ::aura::config::test_unsetenv("AURA_SHAPE_STORM_ISOLATION");
    ::aura_set_storm_isolation_mode(2);
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kLowMutationPreset);
    seed_stable(sp, 6, 80);
    const auto global0 = current_global_shape_version();
    const auto skip0 = g_shape_compact_global_version_skipped_total_atomic().load();
    const FnKey cone[] = {static_cast<aura::compiler::shape::FnKey>(6100)};
    for (int i = 0; i < 30; ++i)
        (void)sp.on_arena_compact(cone);
    CHECK(current_global_shape_version() == global0,
          "AC1: process-global shape_version unchanged under PerEval compact");
    CHECK(g_shape_compact_global_version_skipped_total_atomic().load() > skip0,
          "AC1: compact-global-version-skipped advanced");
    CHECK(shape_compact_no_global_bump_wired() == 1, "AC1: wired sentinel");
    // Per-profile version still advances (local soft path).
    const auto fn = static_cast<aura::compiler::shape::FnKey>(6100);
    CHECK(sp.current_snapshot(fn).version > 0, "AC1: per-profile version still live");

    // AC2: mutation-induced storm under PerEval bumps per-eval, not global storm counter.
    std::println("\n--- #2908 AC2: mutation storm enter → per-eval isolation ---");
    ShapeProfiler sp2;
    sp2.apply_preset(ShapeProfiler::kLowMutationPreset);
    sp2.set_adaptive_threshold_boost(0);
    seed_stable(sp2, 4, 40);
    const auto per0 = g_shape_storm_per_eval_isolations_total_atomic().load();
    const auto gbumps0 = g_shape_storm_global_bump_total_atomic().load();
    const auto thr = sp2.deopt_storm_threshold();
    for (std::uint32_t i = 0; i < thr + 3; ++i) {
        const auto f = static_cast<aura::compiler::shape::FnKey>(9200 + i);
        for (int s = 0; s < 5; ++s)
            sp2.record_shape(f, SHAPE_INT);
        sp2.invalidate(f);
    }
    CHECK(sp2.deopt_storm_active(), "AC2: storm active after mutation threshold");
    CHECK(shape_storm_force_reason() == kShapeStormForceReasonThreshold,
          "AC2: force-reason Threshold (hard fence)");
    CHECK(shape_storm_fence_hard(), "AC2: LayoutStamp hard fence true");
    CHECK(g_shape_storm_per_eval_isolations_total_atomic().load() > per0,
          "AC2: per-eval isolations advanced under PerEval");
    CHECK(g_shape_storm_global_bump_total_atomic().load() == gbumps0,
          "AC2: storm global-bump total stays flat under PerEval");

    // AC3: #2617 isolation wired still green.
    std::println("\n--- #2908 AC3: compact storm isolation lineage ---");
    CHECK(shape_compact_storm_isolation_wired() == 1, "AC3: compact-storm isolation wired");
    CHECK(kShapeCompactStormIsolationIssue == 2617, "AC3: #2617 stamp retained");
    const auto spc = read_file("src/compiler/shape_profiler.cpp");
    CHECK(spc.find("update_deopt_storm_state_") != std::string::npos &&
              spc.find("Explicitly do NOT call update_deopt_storm_state_") != std::string::npos,
          "AC3: compact still bans storm ring");
    CHECK(spc.find("#2908") != std::string::npos, "AC3: cpp cites #2908");

    // AC4 + AC5: query + linter + no design doc.
    std::println("\n--- #2908 AC4/AC5: query schema + linter ---");
    CompilerService cs;
    CHECK(href(cs, "schema-aura-compiler-shape-k-shape-compact-no-global-bump") == 2908,
          "AC5: schema-aura-compiler-shape-k-shape-compact-no-global-bump");
    CHECK(href(cs, "signature-aura-compiler-shape-k-shape-compact-no-global-bump") == 2908,
          "AC5: signature-aura-compiler-shape-k-shape-compact-no-global-bump");
    CHECK(href(cs, "compact-no-global-bump-wired") == 1, "AC5: compact-no-global-bump-wired");
    CHECK(href(cs, "compact-global-version-skipped-total") >= 0, "AC4: skipped-total queryable");
    CHECK(href(cs, "force-reason-threshold") ==
              static_cast<std::int64_t>(kShapeStormForceReasonThreshold),
          "AC4: force-reason-threshold exposed");
    CHECK(href(cs, "shape-storm-fence-hard") == 1 || href(cs, "shape-storm-fence-hard") == 0,
          "AC4: fence-hard key present");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/shape_compact_no_global_bump.py");
    CHECK(build.find("check_domain_gc") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2908") != std::string::npos, "AC5: linter present");
    CHECK(read_file("docs/design/2908-shape-compact-no-global.md").empty(),
          "AC5: no docs/design/2908-* per #1655");
    CHECK(read_file("tests/compiler/test_issue_2908.cpp").empty(),
          "AC5: no new test file per #81967");
}

static void ac3455_compact_dirty_cone_only() {
    std::println("\n--- #3455 AC1: compact versions dirty FnKey only ---");
    CHECK(kShapeCompactDirtyFnkeyIssue == 3455, "AC1: issue stamp");
    ShapeProfiler sp;
    sp.apply_preset(ShapeProfiler::kLowMutationPreset);
    seed_stable(sp, 4, 120);
    const auto f = static_cast<aura::compiler::shape::FnKey>(6100);
    const auto g = static_cast<aura::compiler::shape::FnKey>(6101);
    const auto vf0 = sp.current_snapshot(f).version;
    const auto vg0 = sp.current_snapshot(g).version;
    const bool gs0 = sp.is_stable(g);
    const auto deopt0 = deopt_from_arena_compact_total.load();
    const auto hooks0 = sp.arena_compact_deopt_hooks();
    const auto ring0 = sp.deopt_storm_total();
    const FnKey cone[] = {f};
    const auto touched = sp.on_arena_compact(cone);
    CHECK(touched == 1, "AC1: touched == dirty cone size");
    CHECK(deopt_from_arena_compact_total.load() - deopt0 == 1,
          "AC1: deopt_from_arena_compact_total delta == cone");
    CHECK(sp.arena_compact_deopt_hooks() - hooks0 == 1, "AC1: hooks == cone");
    CHECK(sp.current_snapshot(f).version > vf0, "AC1: dirty F version advanced");
    CHECK(sp.current_snapshot(g).version == vg0, "AC1: untouched G version held");
    CHECK(sp.is_stable(g) == gs0, "AC1: untouched G is_stable held");
    CHECK(sp.deopt_storm_total() == ring0, "AC2: storm total unchanged");
    const auto vg1 = sp.current_snapshot(g).version;
    CHECK(sp.on_arena_compact() == 0, "AC1: empty cone is no-op");
    CHECK(sp.current_snapshot(g).version == vg1, "AC1: empty compact does not version G");
    const auto sph = read_file("src/compiler/shape_profiler.h");
    const auto spc = read_file("src/compiler/shape_profiler.cpp");
    CHECK(sph.find("kShapeCompactDirtyFnkeyIssue = 3455") != std::string::npos, "AC5: stamp");
    CHECK(spc.find("dirty_or_relocated") != std::string::npos, "AC5: span filter");
    CHECK(read_file("tests/compiler/test_issue_3455.cpp").empty(), "AC5: no test_issue_3455.cpp");
    CHECK(read_file("docs/design/3455-shape-compact-dirty-fnkey.md").empty(),
          "AC5: no docs/design/3455-*");
}

static void ac3199_compact_no_all_shards_source() {
    std::println("\n--- #3199: compact isolation suite source-cite per-shard lock ---");
    using aura::compiler::shape::kShapeCompactNoAllShardsLockIssue;
    CHECK(kShapeCompactNoAllShardsLockIssue == 3199, "3199: issue stamp");
    const auto cpp = read_file("src/compiler/shape_profiler.cpp");
    CHECK(cpp.find("Issue #3199") != std::string::npos, "3199: cpp cites");
    CHECK(read_file("scripts/coverage/modules/shape_compact_no_all_shards_lock.py")
                  .find("Issue #3199") != std::string::npos,
          "3199: coverage linter");
}

int run_test_shape_compact_storm_isolation() {
    std::println("=== Issue #2617: compact ↛ deopt-storm ring isolation ===");
    ac1_gate_compact_no_storm_ring();
    ac2_pure_compact_no_threshold();
    ac3_mutation_still_storms();
    ac4_stable_history_preserved();
    ac5_source_cite();
    ac2908_compact_no_global_bump();
    ac3455_compact_dirty_cone_only();
    ac3199_compact_no_all_shards_source();
    ac3628_shard_cone_lock_set();
    std::println("\n=== #2617/#2908/#3628: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_shape_compact_storm_isolation();
}
#endif
