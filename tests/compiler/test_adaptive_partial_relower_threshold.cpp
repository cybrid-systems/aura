// @category: unit
// @reason: Issue #2112 — adaptive partial/full relower threshold
// (replace hard-coded ≥8).
//
//   AC1: Cold-start stays at default 8 until enough samples
//   AC2: After samples, threshold moves within [4, 32] by cost ratio
//   AC3: query surfaces threshold + samples + win ratio
//   AC4: test hook forces threshold; decision changes at boundary
//   AC5: no regression on pure overloads / default suites

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "../support/service_module_source.hh"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.ir_cache_pure;
import aura.compiler.value;

extern "C" void aura_clear_partial_relower_threshold_force(void);
extern "C" std::uint8_t aura_hot_update_current_storm_level(void);
extern "C" void aura_hot_update_note_deopt(void);
extern "C" void aura_hot_update_set_deopt_storm_threshold(std::uint64_t, std::uint64_t);
extern "C" void aura_hot_update_reset_deopt_storm_state_for_test(void);
extern "C" void aura_hot_update_clear_global_throttle_keep_hysteresis_for_test(void);
extern "C" void aura_hot_update_set_shape_storm_active(int);

namespace {

using aura::compiler::apply_partial_relower_storm_gate;
using aura::compiler::avg_full_relower_cost_ns;
using aura::compiler::avg_partial_relower_cost_ns;
using aura::compiler::CompilerService;
using aura::compiler::estimate_relower_blocks;
using aura::compiler::full_relower_cost_samples_atomic;
using aura::compiler::get_partial_relower_threshold;
using aura::compiler::inject_adaptive_relower_cost_samples_for_test;
using aura::compiler::kAdaptivePartialRelowerMax;
using aura::compiler::kAdaptivePartialRelowerMin;
using aura::compiler::kAdaptiveRelowerMinSamples;
using aura::compiler::kDefaultPartialRelowerThreshold;
using aura::compiler::kStormLevelGlobal;
using aura::compiler::kStormLevelShape;
using aura::compiler::partial_relower_cost_samples_atomic;
using aura::compiler::partial_relower_threshold_is_forced;
using aura::compiler::partial_vs_full_win_ratio_bp;
using aura::compiler::reset_partial_relower_threshold_for_test;
using aura::compiler::set_partial_relower_threshold;
using aura::compiler::should_partial_relower;
using aura::compiler::should_partial_relower_storm_aware;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view q, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", q, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void ac1_cold_start() {
    std::println("\n--- AC1: cold-start stays at default 8 ---");
    reset_partial_relower_threshold_for_test();
    CHECK(get_partial_relower_threshold() == kDefaultPartialRelowerThreshold, "default 8");
    CHECK(!partial_relower_threshold_is_forced(), "not forced");
    CHECK(partial_relower_cost_samples_atomic().load() == 0, "no partial samples");
    CHECK(full_relower_cost_samples_atomic().load() == 0, "no full samples");
    // Few samples must not move threshold off 8
    inject_adaptive_relower_cost_samples_for_test(/*partial*/ 100, /*full*/ 10000,
                                                  /*n*/ kAdaptiveRelowerMinSamples - 1);
    CHECK(get_partial_relower_threshold() == kDefaultPartialRelowerThreshold,
          "still 8 before min samples on both sides");
    CHECK(should_partial_relower(7), "7 → partial at 8");
    CHECK(!should_partial_relower(8), "8 → full at 8");
}

static void ac2_adaptive_moves() {
    std::println("\n--- AC2: threshold adapts within [4,32] ---");
    reset_partial_relower_threshold_for_test();
    // Full much more expensive → raise threshold (prefer partial longer)
    inject_adaptive_relower_cost_samples_for_test(/*partial*/ 100, /*full*/ 10000,
                                                  /*n*/ kAdaptiveRelowerMinSamples + 4);
    const auto thr_hi = get_partial_relower_threshold();
    CHECK(thr_hi >= kDefaultPartialRelowerThreshold, "thr raised or stayed ≥8");
    CHECK(thr_hi <= kAdaptivePartialRelowerMax, "thr ≤ 32");
    CHECK(avg_partial_relower_cost_ns() > 0, "avg partial");
    CHECK(avg_full_relower_cost_ns() > 0, "avg full");
    CHECK(partial_vs_full_win_ratio_bp() > 10000, "full costlier → ratio > 10000");

    // Force full cheaper path: reset then inject full cheaper
    reset_partial_relower_threshold_for_test();
    // Start thr at 8; full cheaper relative → thr may drop
    inject_adaptive_relower_cost_samples_for_test(/*partial*/ 5000, /*full*/ 1000,
                                                  /*n*/ kAdaptiveRelowerMinSamples + 8);
    const auto thr_lo = get_partial_relower_threshold();
    CHECK(thr_lo >= kAdaptivePartialRelowerMin, "thr ≥ 4");
    CHECK(thr_lo <= kAdaptivePartialRelowerMax, "thr ≤ 32");
    // Decision boundary moves with thr
    CHECK(should_partial_relower(thr_lo - 1), "below thr → partial");
    CHECK(!should_partial_relower(thr_lo), "at thr → full");
}

static void ac3_query_surface() {
    std::println("\n--- AC3: query surfaces ---");
    reset_partial_relower_threshold_for_test();
    inject_adaptive_relower_cost_samples_for_test(200, 2000, kAdaptiveRelowerMinSamples);
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "eval");
    // Dedicated policy query
    CHECK(href(cs, "query:incremental-relower-policy-stats",
               "schema-adaptive-partial-relower-wired-compat") == 2112,
          "policy schema-adaptive-partial-relower-wired-compat");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "adaptive-partial-relower-wired") == 1,
          "policy wired");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "partial-relower-threshold") >= 4,
          "policy thr");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "partial-relower-cost-samples") >=
              static_cast<std::int64_t>(kAdaptiveRelowerMinSamples),
          "policy samples");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "partial-vs-full-win-ratio-bp") >= 0,
          "policy win ratio");
    // Also on incremental-relower-stats
    CHECK(href(cs, "query:incremental-relower-stats",
               "schema-adaptive-partial-relower-wired-compat") == 2112,
          "stats schema-adaptive-partial-relower-wired-compat");
    CHECK(href(cs, "query:incremental-relower-stats", "adaptive-partial-relower-wired") == 1,
          "stats wired");
}

static void ac4_force_threshold_hook() {
    std::println("\n--- AC4: force threshold via test hook ---");
    reset_partial_relower_threshold_for_test();
    set_partial_relower_threshold(4);
    CHECK(partial_relower_threshold_is_forced(), "forced");
    CHECK(get_partial_relower_threshold() == 4, "thr=4");
    CHECK(should_partial_relower(3), "3 partial at 4");
    CHECK(!should_partial_relower(4), "4 full at 4");
    // Adaptive must not override forced
    inject_adaptive_relower_cost_samples_for_test(10, 100000, kAdaptiveRelowerMinSamples + 5);
    CHECK(get_partial_relower_threshold() == 4, "forced thr sticky under samples");
    set_partial_relower_threshold(16);
    CHECK(should_partial_relower(8), "8 partial at 16");
    CHECK(!should_partial_relower(16), "16 full at 16");
    reset_partial_relower_threshold_for_test();
    CHECK(get_partial_relower_threshold() == 8, "reset default");
    CHECK(!partial_relower_threshold_is_forced(), "unforced");
}

static void ac3987_quiet_cap_storm_exit_stays() {
    std::println("\n--- #3987: storm-exit still clears force; Soft freeze unchanged ---");
    const auto irc = read_file("src/compiler/ir_cache_pure.ixx");
    const auto hur = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(irc.find("Issue #3987") != std::string::npos, "3987: quiet cap in decide");
    CHECK(irc.find("kQuietForcedThrCapIssue") != std::string::npos, "3987: stamp");
    CHECK(hur.find("aura_clear_partial_relower_threshold_force()") != std::string::npos,
          "3987 AC2: storm-exit still clears force");
    CHECK(irc.find("schema-3987") == std::string::npos, "3987: no new query key");
    reset_partial_relower_threshold_for_test();
    set_partial_relower_threshold(32);
    CHECK(partial_relower_threshold_is_forced(), "3987 AC4: set still forces");
    aura_clear_partial_relower_threshold_force();
    CHECK(!partial_relower_threshold_is_forced(), "3987 AC2: clear still unforces");
    CHECK(get_partial_relower_threshold() == 32, "3987 AC2: clear does not reset thr value");
    reset_partial_relower_threshold_for_test();
}

// ── Issue #3101: production-storm-exit must clear partial_relower_threshold_forced
// so the adaptive threshold can re-tighten from cost history (Option A +
// Option C defense). Otherwise the forced flag freezes the threshold at a
// storm-era value and the force-full exit window ending flips back to a
// now-stale partial → oscillation under high-freq self-mod. Explicit
// set_partial_relower_threshold for unit tests still freezes (AC3).
static void ac3101_storm_exit_clears_force() {
    std::println("\n--- #3101: storm-exit clear path + set compatibility ---");
    reset_partial_relower_threshold_for_test();
    // AC1 source-cite: aura_clear_partial_relower_threshold_force is the
    // Option C clear accessor (one cheap atomic_bool relaxed store).
    // Forward declared in ir_cache_pure.ixx (line ~57 just under
    // aura_hot_update_storm_exit_force_full_active).
    const auto irc = read_file("src/compiler/ir_cache_pure.ixx");
    const auto hur = read_file("src/compiler/hot_update_registry.cpp");
    CHECK(irc.find("aura_clear_partial_relower_threshold_force") != std::string::npos,
          "3101 AC1: C-linkage clear accessor declared in ir_cache_pure.ixx");
    CHECK(hur.find("aura_clear_partial_relower_threshold_force()") != std::string::npos,
          "3101 AC1: clear accessor defined in hot_update_registry.cpp");
    // AC1: storm_exit_force_full_active calls the clear under production
    // (ShouldHardRejectSoftSibling gate — Soft/Off stays zero-cost).
    CHECK(hur.find("aura_clear_partial_relower_threshold_force()") != std::string::npos &&
              hur.find("should_hard_reject_soft_sibling") != std::string::npos,
          "3101 AC1: storm_exit_force_full_active hook wired under production only");
    // AC3: set_partial_relower_threshold still freezes for unit tests (no regression).
    set_partial_relower_threshold(4);
    CHECK(partial_relower_threshold_is_forced(), "3101 AC3: set still forces");
    CHECK(get_partial_relower_threshold() == 4, "3101 AC3: thr=4 from set");
    // AC1: clear accessor resets forced to false (Option C defense).
    aura_clear_partial_relower_threshold_force();
    CHECK(!partial_relower_threshold_is_forced(), "3101 AC1: clear accessor unforceded");
    CHECK(get_partial_relower_threshold() == 4,
          "3101 AC1: clear does NOT reset thr value (preserves explicit override)");
    // After clear, adaptive may re-tighten (default reset removes forced + restores default thr).
    reset_partial_relower_threshold_for_test();
    CHECK(!partial_relower_threshold_is_forced(), "3101 AC1: reset clears forced");
    // AC2: Soft / Off stays zero-cost — the storm_exit_force_full_active hook
    // is gated on should_hard_reject_soft_sibling (production_only).
    CHECK(hur.find("if (aura::compiler::typed_audit::should_hard_reject_soft_sibling())") !=
              std::string::npos,
          "3101 AC2: clear hook gated on production/Full (Soft/Off zero-cost)");
    // AC5: existing metrics distinguish correct full vs thrashing — reuse
    // partial_relower_storm_forced_full_total + storm_exit_force_full_active
    // (no new middle counter).
    CHECK(irc.find("partial_relower_storm_forced_full_total_atomic") != std::string::npos,
          "3101 AC5: existing storm_forced_full_total counter reused");
    // AC6: no docs/design/* + no invent test_issue_3101.cpp.
    CHECK(read_file("docs/design/3101-partial-relower-threshold-storm-exit.md").empty(),
          "3101 AC6: no docs/design/");
    CHECK(read_file("tests/compiler/test_issue_3101.cpp").empty(),
          "3101 AC6: no invent test_issue_3101 (extend #2127 lineage)");
}

static void ac5_regression_pure() {
    std::println("\n--- AC5: pure overloads + source wiring ---");
    CHECK(should_partial_relower(3, 4), "pure thr4");
    CHECK(!should_partial_relower(4, 4), "pure thr4 full");
    CHECK(estimate_relower_blocks(5, 8) == 5, "est 5");
    CHECK(estimate_relower_blocks(8, 8) == static_cast<std::size_t>(-1), "est full");
    auto pure = read_file("src/compiler/ir_cache_pure.ixx");
    auto svc = aura_test::service_module_source();
    auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(pure.find("Issue #2112") != std::string::npos || pure.find("#2112") != std::string::npos,
          "pure cites #2112");
    CHECK(pure.find("note_partial_relower_cost_ns") != std::string::npos, "note partial");
    CHECK(pure.find("maybe_adapt_partial_relower_threshold") != std::string::npos, "adapt");
    CHECK(svc.find("note_partial_relower_cost_ns") != std::string::npos, "service partial sample");
    CHECK(svc.find("note_full_relower_cost_ns") != std::string::npos, "service full sample");
    CHECK(q.find("query:incremental-relower-policy-stats") != std::string::npos, "policy query");
    CHECK(q.find("schema-adaptive-partial-relower-wired-compat") != std::string::npos,
          "schema-adaptive-partial-relower-wired-compat");
}

// AC (Issue #2248, polarity superseded by #4156): Agent-driven adaptive
// relower threshold from fallback-reason telemetry. AC1 (bad reasons
// LOWER thr — prefer full sooner), AC2 (clean window recovers toward
// base), AC3 (env override freezes).
void ac2248_agent_driven_adaptive_thr() {
    std::println("\n--- AC #2248: Agent-driven adaptive thr ---");
    auto pure = read_file("src/compiler/ir_cache_pure.ixx");
    auto met = read_file("src/compiler/observability_metrics.h");
    auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    // Policy + helpers in ir_cache_pure.ixx
    CHECK(pure.find("AdaptiveThrPolicy") != std::string::npos, "AdaptiveThrPolicy struct");
    CHECK(pure.find("current_adaptive_partial_thr") != std::string::npos,
          "current_adaptive_partial_thr getter");
    CHECK(pure.find("note_relower_fallback_for_adaptive") != std::string::npos,
          "note_relower_fallback_for_adaptive helper");
    CHECK(pure.find("adaptive_thr_frozen") != std::string::npos,
          "adaptive_thr_frozen env override");
    CHECK(pure.find("AURA_ADAPTIVE_THR") != std::string::npos, "env override AURA_ADAPTIVE_THR");
    CHECK(pure.find("MapInconsistent") != std::string::npos &&
              pure.find("DesyncForceFull") != std::string::npos,
          "correctness-risk reasons referenced");
    // 5 atomic counters in observability_metrics.h
    CHECK(met.find("adaptive_thr_current{800}") != std::string::npos, "adaptive_thr_current field");
    CHECK(met.find("adaptive_thr_raises_total{0}") != std::string::npos, "raises counter field");
    CHECK(met.find("adaptive_thr_decays_total{0}") != std::string::npos, "decays counter field");
    CHECK(met.find("adaptive_thr_bad_window_count{0}") != std::string::npos,
          "bad window count field");
    CHECK(met.find("adaptive_thr_frozen{0}") != std::string::npos, "frozen field");
    CHECK(met.find("note_relower_fallback_for_adaptive") != std::string::npos,
          "note_relower_fallback feeds adaptive policy");
    // Query surface (4 new keys + schema-adaptive-thr-wired-compat-b)
    CHECK(q.find("adaptive-thr-current") != std::string::npos, "adaptive-thr-current key");
    CHECK(q.find("adaptive-thr-raises-total") != std::string::npos,
          "adaptive-thr-raises-total key");
    CHECK(q.find("adaptive-thr-decays-total") != std::string::npos,
          "adaptive-thr-decays-total key");
    CHECK(q.find("adaptive-thr-bad-window-count") != std::string::npos,
          "adaptive-thr-bad-window-count key");
    CHECK(q.find("adaptive-thr-frozen") != std::string::npos, "adaptive-thr-frozen key");
    CHECK(q.find("adaptive-thr-wired") != std::string::npos, "wired sentinel");
    CHECK(q.find("schema-adaptive-thr-wired-compat-b") != std::string::npos,
          "schema-adaptive-thr-wired-compat-b lineage");
    CHECK(q.find("signature-adaptive-thr-wired-compat-b") != std::string::npos,
          "signature-adaptive-thr-wired-compat-b lineage");
    // Runtime smoke (AC1, #4156 inverted polarity): reset, inject 20
    // MapInconsistent, thr must LOWER (peel prefers full sooner).
    aura::compiler::reset_adaptive_thr_for_test();
    const auto base_thr = aura::compiler::current_adaptive_partial_thr();
    aura::compiler::inject_adaptive_thr_bad_for_test(20);
    const auto narrowed_thr = aura::compiler::current_adaptive_partial_thr();
    CHECK(narrowed_thr < base_thr, "AC1: narrowed_thr < base after 20 bad events (#4156)");
    CHECK(narrowed_thr >= (base_thr * 25) / 100, "AC1: narrowed_thr >= 0.25x base (floor)");
    // AC2: clean window recovers toward base (no permanent narrowing,
    // never above base — Agents cannot widen partial via this face).
    const auto floor_thr = narrowed_thr;
    for (int i = 0; i < 30; ++i) {
        // Ok=0 per RelowerFallbackReason ABI (avoid observability_metrics.h dep).
        aura::compiler::note_relower_fallback_for_adaptive(/*Ok*/ 0);
    }
    const auto recovered_thr = aura::compiler::current_adaptive_partial_thr();
    CHECK(recovered_thr > floor_thr, "AC2: recovered_thr > floor after clean window");
    CHECK(recovered_thr <= base_thr, "AC2: recovered_thr <= base (no ratchet above base)");
    // Restore for downstream tests.
    aura::compiler::reset_adaptive_thr_for_test();
}

// AC (Issue #4156): close the #2248 dual-track. The adaptive face feeds
// the peel decision core with inverted polarity: correctness-risk
// fallbacks (MapInconsistent / DesyncForceFull) LOWER the effective
// partial thr (prefer full sooner); the neutral state and the
// AURA_ADAPTIVE_THR=0 freeze keep decisions unchanged; inverted polarity
// never raises the face above base, so Agents following
// adaptive-thr-current cannot widen partial.
void ac4156_adaptive_thr_feeds_peel_inverted() {
    std::println("\n--- #4156 AC: adaptive thr feeds peel (inverted polarity) ---");
    // Source-cite: decision core consults the face; reason bit + floor
    // constant exist; consult documents the inherited clamp.
    const auto irc = read_file("src/compiler/ir_cache_pure.ixx");
    const auto svc = aura_test::service_module_source();
    CHECK(irc.find("Issue #4156") != std::string::npos, "4156: cite in ir_cache_pure.ixx");
    CHECK(irc.find("kAdaptiveReasonAdaptiveThrRisk") != std::string::npos, "4156: risk reason bit");
    CHECK(irc.find("kMinRatioBp") != std::string::npos, "4156: floor constant");
    CHECK(svc.find("Issue #4156") != std::string::npos, "4156: consult cites inherited clamp");
    CHECK(!std::ifstream("tests/compiler/test_issue_4156.cpp").good(),
          "4156: no test_issue_4156.cpp");
    CHECK(!std::ifstream("docs/design/4156-adaptive-thr-dual-track.md").good(),
          "4156: no docs/design/");

    // AC1: neutral state unchanged (#2112/#2127/#3987 faces), risk narrows.
    aura::compiler::reset_adaptive_thr_for_test();
    reset_partial_relower_threshold_for_test();
    const auto base_thr = aura::compiler::current_adaptive_partial_thr();
    const auto neutral = aura::compiler::decide_workload_adaptive_partial_relower(5, 64);
    CHECK(neutral.want_partial, "4156 AC1: 5/64 dirty partial at neutral state");
    CHECK((neutral.reason_bits & aura::compiler::kAdaptiveReasonAdaptiveThrRisk) == 0,
          "4156 AC1: neutral decision carries no risk bit");
    aura::compiler::inject_adaptive_thr_bad_for_test(3);
    const auto narrowed = aura::compiler::current_adaptive_partial_thr();
    CHECK(narrowed < base_thr, "4156 AC1: face narrowed below base after risk");
    const auto risk = aura::compiler::decide_workload_adaptive_partial_relower(5, 64);
    CHECK(risk.effective_threshold < neutral.effective_threshold,
          "4156 AC1: risk narrows effective thr");
    CHECK(!risk.want_partial, "4156 AC1: peel prefers full under correctness risk");
    CHECK((risk.reason_bits & aura::compiler::kAdaptiveReasonAdaptiveThrRisk) != 0,
          "4156 AC1: risk reason bit set");
    // AC2: clean window recovers the decision (no permanent narrowing).
    for (int i = 0; i < 30; ++i) {
        aura::compiler::note_relower_fallback_for_adaptive(/*Ok*/ 0);
    }
    CHECK(aura::compiler::current_adaptive_partial_thr() == base_thr,
          "4156 AC2: clean window recovers face to base");
    const auto healed = aura::compiler::decide_workload_adaptive_partial_relower(5, 64);
    CHECK(healed.want_partial && healed.effective_threshold == neutral.effective_threshold,
          "4156 AC2: decision restored after recovery");
    // AC3: Ok-only flood never raises the face above base (an Agent
    // following adaptive-thr-current cannot widen partial).
    aura::compiler::reset_adaptive_thr_for_test();
    for (int i = 0; i < 100; ++i) {
        aura::compiler::note_relower_fallback_for_adaptive(/*Ok*/ 0);
    }
    CHECK(aura::compiler::current_adaptive_partial_thr() == base_thr,
          "4156 AC3: face never exceeds base");
    const auto calm = aura::compiler::decide_workload_adaptive_partial_relower(5, 64);
    CHECK(calm.want_partial && calm.effective_threshold == neutral.effective_threshold,
          "4156 AC3: clean-only face leaves peel window unchanged");
    // AC4: AURA_ADAPTIVE_THR=0 freeze keeps the decision unchanged
    // (zero-cost Soft/Off: note early-returns, clamp skipped).
    aura::compiler::reset_adaptive_thr_for_test();
    aura::compiler::inject_adaptive_thr_bad_for_test(3);
    CHECK(aura::compiler::current_adaptive_partial_thr() < base_thr,
          "4156 AC4: face narrowed before freeze");
    ::aura::config::test_setenv("AURA_ADAPTIVE_THR", "0", /*overwrite*/ 1);
    aura::compiler::note_relower_fallback_for_adaptive(/*Ok*/ 0);
    const auto frozen = aura::compiler::decide_workload_adaptive_partial_relower(5, 64);
    ::aura::config::test_unsetenv("AURA_ADAPTIVE_THR");
    CHECK(frozen.want_partial && frozen.effective_threshold == neutral.effective_threshold,
          "4156 AC4: frozen env keeps the neutral peel window");
    // Restore for downstream tests.
    aura::compiler::reset_adaptive_thr_for_test();
    reset_partial_relower_threshold_for_test();
}

static bool file_exists_cwd_f(const char* rel) {
    return std::ifstream(rel).good() || std::ifstream(std::string("../") + rel).good();
}

static void trip_global_storm_a() {
    aura_hot_update_set_deopt_storm_threshold(5, 1000);
    for (int i = 0; i < 10; ++i)
        aura_hot_update_note_deopt();
}

static void clear_storm_a() {
    aura_hot_update_reset_deopt_storm_state_for_test();
    aura_hot_update_set_shape_storm_active(0);
}

// ── Issue #3582: forced-freeze observability + storm-alternation monotonicity ──
// #3101 freezes adaptive on explicit set; only aura_clear / storm-exit
// unfreezes. Existing query:incremental-relower-policy-stats key
// "threshold-forced" is the freeze-state face (no new query key).
// #3070 storm-exit cooldown keeps force-full so Shape↔Global cannot
// oscillate partial↔full.

static void ac3582_1_forced_visible_on_existing_face() {
    std::println("\n--- #3582 AC1: forced freeze visible on existing threshold-forced ---");
    reset_partial_relower_threshold_for_test();
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3582 AC1: eval");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "threshold-forced") == 0,
          "3582 AC1: adaptive → threshold-forced==0");
    CHECK(!partial_relower_threshold_is_forced(), "3582 AC1: C++ helper unforced");
    set_partial_relower_threshold(12);
    CHECK(partial_relower_threshold_is_forced(), "3582 AC1: set freezes");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "threshold-forced") == 1,
          "3582 AC1: set → threshold-forced==1 (existing face)");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "partial-relower-threshold") == 12,
          "3582 AC1: thr=12");
    reset_partial_relower_threshold_for_test();
}

static void ac3582_2_clear_restores_adaptive() {
    std::println("\n--- #3582 AC2: clear restores adaptive ---");
    reset_partial_relower_threshold_for_test();
    set_partial_relower_threshold(4);
    CHECK(partial_relower_threshold_is_forced(), "3582 AC2: frozen at 4");
    aura_clear_partial_relower_threshold_force();
    CHECK(!partial_relower_threshold_is_forced(), "3582 AC2: clear unfreezes");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3582 AC2: eval");
    CHECK(href(cs, "query:incremental-relower-policy-stats", "threshold-forced") == 0,
          "3582 AC2: query forced==0 after clear");
    // Adaptive may re-tighten from cost history (thr value kept until adapt).
    inject_adaptive_relower_cost_samples_for_test(/*partial*/ 100, /*full*/ 10000,
                                                  /*n*/ kAdaptiveRelowerMinSamples + 4);
    const auto thr = get_partial_relower_threshold();
    CHECK(thr > 4, "3582 AC2: adaptive raised thr after clear (was frozen at 4)");
    CHECK(thr <= kAdaptivePartialRelowerMax, "3582 AC2: still in adaptive band");
    CHECK(!partial_relower_threshold_is_forced(), "3582 AC2: still unforced after samples");
    reset_partial_relower_threshold_for_test();
}

static void ac3582_3_storm_alternation_monotonic() {
    std::println("\n--- #3582 AC3: Shape↔deopt-storm alternation is monotonic ---");
    reset_partial_relower_threshold_for_test();
    clear_storm_a();
    CHECK(should_partial_relower_storm_aware(3), "3582 AC3: None+3 → partial");

    aura_hot_update_set_shape_storm_active(1);
    CHECK((aura_hot_update_current_storm_level() & kStormLevelShape) != 0, "3582 AC3: Shape bit");
    CHECK(should_partial_relower_storm_aware(3), "3582 AC3: Shape+3 still partial (#2212)");

    trip_global_storm_a();
    CHECK((aura_hot_update_current_storm_level() & kStormLevelGlobal) != 0,
          "3582 AC3: Global bit (Both)");
    CHECK(!should_partial_relower_storm_aware(3), "3582 AC3: Both+3 escalate to full");

    // Drop Global, keep Shape — #3070/#3515 cooldown must not fall back
    // to partial (escalate-only; no partial↔full oscillation).
    aura_hot_update_clear_global_throttle_keep_hysteresis_for_test();
    aura_hot_update_set_shape_storm_active(1);
    CHECK((aura_hot_update_current_storm_level() & kStormLevelGlobal) == 0, "3582 AC3: Global off");
    CHECK((aura_hot_update_current_storm_level() & kStormLevelShape) != 0,
          "3582 AC3: Shape remains");
    CHECK(!apply_partial_relower_storm_gate(true),
          "3582 AC3: #3070 cooldown keeps force-full (no drop to partial)");
    CHECK(!should_partial_relower_storm_aware(3),
          "3582 AC3: Shape after lost Global still full (monotonic)");
    CHECK(!should_partial_relower_storm_aware(3),
          "3582 AC3: second consult still full (no oscillation)");

    clear_storm_a();
    reset_partial_relower_threshold_for_test();
}

static void ac3582_4_source_cite_no_invent() {
    std::println("\n--- #3582 AC4: source-cite #3101/#3070 + no invent ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto irc = read_file("src/compiler/ir_cache_pure.ixx");
    const auto hur = read_file("src/compiler/hot_update_registry.cpp");
    const auto t = read_file("tests/compiler/test_adaptive_partial_relower_threshold.cpp");
    CHECK(q.find("threshold-forced") != std::string::npos, "3582 AC4: existing freeze face");
    CHECK(q.find("partial_relower_threshold_is_forced()") != std::string::npos,
          "3582 AC4: query reads forced helper");
    CHECK(irc.find("Issue #3101") != std::string::npos, "3582 AC4: #3101 cite");
    CHECK(irc.find("partial_relower_threshold_forced_atomic") != std::string::npos,
          "3582 AC4: forced atomic");
    CHECK(irc.find("Issue #3070") != std::string::npos, "3582 AC4: #3070 cite");
    CHECK(irc.find("storm_exit_force_full_active") != std::string::npos,
          "3582 AC4: #3070 cooldown consult");
    CHECK(hur.find("Issue #3070") != std::string::npos, "3582 AC4: registry #3070");
    CHECK(hur.find("kStormExitForceFullConsults") != std::string::npos,
          "3582 AC4: cooldown window");
    CHECK(t.find("ac3582_1_forced_visible_on_existing_face") != std::string::npos,
          "3582 AC4: AC1 present");
    CHECK(q.find("schema-3582") == std::string::npos &&
              irc.find("schema-3582") == std::string::npos,
          "3582 AC4: no schema-3582");
    CHECK(!file_exists_cwd_f("tests/compiler/test_issue_3582.cpp"),
          "3582 AC4: no test_issue_3582.cpp");
    CHECK(!file_exists_cwd_f("docs/design/3582-threshold-forced-storm.md"),
          "3582 AC4: no docs/design/");
    CHECK(!file_exists_cwd_f("scripts/coverage/checks/check_threshold_forced_3582.py"),
          "3582 AC4: no check_3582.py");
}

} // namespace

int run_test_adaptive_partial_relower_threshold() {
    std::println("=== Issue #2112: adaptive partial relower threshold ===");
    ac1_cold_start();
    ac2_adaptive_moves();
    ac3_query_surface();
    ac4_force_threshold_hook();
    ac5_regression_pure();
    ac3101_storm_exit_clears_force();
    ac3987_quiet_cap_storm_exit_stays();
    ac2248_agent_driven_adaptive_thr();
    ac4156_adaptive_thr_feeds_peel_inverted();
    ac3582_1_forced_visible_on_existing_face();
    ac3582_2_clear_restores_adaptive();
    ac3582_3_storm_alternation_monotonic();
    ac3582_4_source_cite_no_invent();
    reset_partial_relower_threshold_for_test();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_adaptive_partial_relower_threshold();
}
#endif
