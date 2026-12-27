// @category: unit
// @reason: Issue #6091 (G7) / #6291 — SLO-driven adaptive GC pacer controller
//          boundaries: pressure, idle/steady, burst hysteresis, pause tightening,
//          RSS guard, and locality proxies (card dirty / promote ratio).
//
//   AC1: Steady / idle keeps baseline window (100%) and relaxes smoothly without overshoot
//   AC2: Burst requires minimum dwell (hysteresis) and expands up to kMaxWindowMultPct (175%)
//   AC3: High RSS (>= kBurstRssCapPct) or low alloc rate prevents burst expansion
//   AC4: PauseTighten reduces slice budget down to kMinSliceUs and caps window <= 100%,
//        then relaxes smoothly once P95 and STW ratio drop below low thresholds
//   AC5: Memory pressure, closure churn, or RSS >= kHighRssPct bypasses dwell immediately
//        and snaps window to kMinWindowMultPct (75%)
//   AC6 (#6291): high card_dirty_bps enters PauseTighten; high promote_ratio_bps blocks Burst;
//        zero locality inputs preserve #6091 behavior

#include "test_harness.hpp"

#include "core/gc_slo_pacer.hh"

#include <cstdint>
#include <print>

namespace {

using aura::gc_slo::SloAdaptivePacer;
using aura::gc_slo::SloPacerInput;
using aura::gc_slo::SloRegime;
using aura::test::g_failed;
using aura::test::g_passed;

SloPacerInput make_steady() {
    SloPacerInput in;
    in.live_objects = 5000;
    in.dead_objects = 2000; // ~71% survival
    in.mints_since_mark = 2000;
    in.elapsed_us = 100'000;
    in.stw_p50_us = 600;
    in.stw_p95_us = 1200;
    in.stw_ratio_bp = 100;
    in.base_slice_us = 3000;
    in.rss_utilization_pct = 30;
    return in;
}

SloPacerInput make_burst() {
    SloPacerInput in = make_steady();
    in.live_objects = 1000;
    in.dead_objects = 9000; // 10% survival <= 25%
    in.mints_since_mark = 10000;
    in.elapsed_us = 100'000; // 100 obj/ms >= 20 obj/ms
    in.stw_p95_us = 1500;    // <= kTargetP95Us (2500)
    in.rss_utilization_pct = 40;
    return in;
}

SloPacerInput make_pause_overshoot() {
    SloPacerInput in = make_steady();
    in.stw_p95_us = 4500; // > kHighP95Us (3500)
    in.stw_ratio_bp = 350;
    return in;
}

void ac1_steady_and_relaxation() {
    std::println("\n--- AC1: steady idle stays at baseline ---");
    SloAdaptivePacer pacer;
    const auto steady = make_steady();
    for (int i = 0; i < 6; ++i) {
        const auto out = pacer.step(steady);
        CHECK(out.regime == SloRegime::Steady, "steady regime preserved");
        CHECK(out.window_mult_pct == SloAdaptivePacer::kBaseWindowMultPct,
              "steady window stays at 100%");
        CHECK(out.slice_budget_us == steady.base_slice_us, "steady slice stays at base");
    }
    const auto snap = pacer.snapshot();
    CHECK(snap.steps == 6, "6 steps recorded");
    CHECK(snap.burst_events == 0, "no burst events under steady load");
    CHECK(snap.pressure_events == 0, "no pressure events under steady load");
    CHECK(snap.tighten_events == 0, "no tighten events under steady load");
}

void ac2_burst_hysteresis_and_cap() {
    std::println("\n--- AC2: burst hysteresis and cap ---");
    SloAdaptivePacer pacer;
    const auto burst = make_burst();

    // First burst cycle transitions regime without immediate jump (hysteresis).
    const auto out1 = pacer.step(burst);
    CHECK(out1.regime == SloRegime::Burst, "transitioned to Burst regime");
    CHECK(out1.window_mult_pct == 100, "no immediate jump on first burst cycle");

    // Second burst cycle meets kMinDwellCycles=2 -> steps up to 125%.
    const auto out2 = pacer.step(burst);
    CHECK(out2.window_mult_pct == 125, "burst steps up to 125% after dwell");

    // Sustained burst climbs by +25% per dwell up to 175% cap and never exceeds it.
    for (int i = 0; i < 10; ++i)
        (void)pacer.step(burst);
    const auto out_cap = pacer.step(burst);
    CHECK(out_cap.window_mult_pct == SloAdaptivePacer::kMaxWindowMultPct,
          "burst window capped at 175%");
    CHECK(pacer.snapshot().burst_events > 0, "burst events counted");

    // Returning to steady relaxes smoothly back to 100%.
    const auto steady = make_steady();
    for (int i = 0; i < 10; ++i)
        (void)pacer.step(steady);
    const auto out_relaxed = pacer.step(steady);
    CHECK(out_relaxed.regime == SloRegime::Steady, "returned to Steady regime");
    CHECK(out_relaxed.window_mult_pct == 100, "relaxed back to 100%");
}

void ac3_burst_guards_rss_and_alloc_rate() {
    std::println("\n--- AC3: burst blocked by high RSS or low alloc rate ---");
    SloAdaptivePacer pacer;

    auto high_rss_burst = make_burst();
    high_rss_burst.rss_utilization_pct = SloAdaptivePacer::kBurstRssCapPct; // 75%
    for (int i = 0; i < 4; ++i) {
        const auto out = pacer.step(high_rss_burst);
        CHECK(out.window_mult_pct == 100, "RSS >= 75% prevents burst window expansion");
    }

    auto slow_burst = make_burst();
    slow_burst.mints_since_mark = 1500;
    slow_burst.elapsed_us = 500'000; // 3 obj/ms < 20 obj/ms
    for (int i = 0; i < 4; ++i) {
        const auto out = pacer.step(slow_burst);
        CHECK(out.window_mult_pct == 100, "low alloc rate prevents burst window expansion");
    }
}

void ac4_pause_tighten_and_recovery() {
    std::println("\n--- AC4: pause tighten and smooth recovery ---");
    SloAdaptivePacer pacer;
    const auto burst = make_burst();
    (void)pacer.step(burst);
    const auto expanded = pacer.step(burst);
    CHECK(expanded.window_mult_pct == 125, "precondition: window expanded to 125%");

    const auto overshoot = make_pause_overshoot();
    const auto t1 = pacer.step(overshoot);
    CHECK(t1.regime == SloRegime::PauseTighten, "transitioned to PauseTighten");
    const auto t2 = pacer.step(overshoot);
    CHECK(t2.window_mult_pct <= 100, "PauseTighten caps window <= 100%");
    CHECK(t2.slice_budget_us == 2500, "slice tightened by 500 us from 3000 -> 2500");

    // Repeated overshoot tightens down to kMinSliceUs (1000 us) floor.
    for (int i = 0; i < 12; ++i)
        (void)pacer.step(overshoot);
    const auto floored = pacer.step(overshoot);
    CHECK(floored.slice_budget_us == SloAdaptivePacer::kMinSliceUs,
          "slice budget floors at kMinSliceUs");
    CHECK(pacer.snapshot().tighten_events > 0, "tighten events counted");

    // Healthy steady recovers slice back toward base_slice_us.
    const auto steady = make_steady();
    for (int i = 0; i < 12; ++i)
        (void)pacer.step(steady);
    const auto recovered = pacer.step(steady);
    CHECK(recovered.slice_budget_us == steady.base_slice_us, "slice budget recovered to base");
}

void ac5_pressure_bypasses_dwell_immediately() {
    std::println("\n--- AC5: memory/closure/RSS pressure bypasses dwell immediately ---");
    SloAdaptivePacer pacer;
    const auto burst = make_burst();
    (void)pacer.step(burst);
    (void)pacer.step(burst);
    CHECK(pacer.snapshot().window_mult_pct == 125, "precondition: expanded in burst");

    // 1. Explicit mem_pressure
    auto p_mem = make_burst();
    p_mem.mem_pressure = true;
    const auto out_mem = pacer.step(p_mem);
    CHECK(out_mem.regime == SloRegime::MemPressure, "mem_pressure enters MemPressure immediately");
    CHECK(out_mem.window_mult_pct == SloAdaptivePacer::kMinWindowMultPct,
          "mem_pressure snaps window to 75% without dwell");

    // 2. Closure churn
    (void)pacer.step(burst);
    auto p_cl = make_burst();
    p_cl.closure_churn = true;
    const auto out_cl = pacer.step(p_cl);
    CHECK(out_cl.regime == SloRegime::MemPressure, "closure_churn enters MemPressure immediately");
    CHECK(out_cl.window_mult_pct == SloAdaptivePacer::kMinWindowMultPct,
          "closure_churn snaps window to 75%");

    // 3. RSS >= kHighRssPct (85%)
    auto p_rss = make_burst();
    p_rss.rss_utilization_pct = SloAdaptivePacer::kHighRssPct;
    const auto out_rss = pacer.step_with_clock(p_rss, 1'000'000);
    CHECK(out_rss.regime == SloRegime::MemPressure, "RSS >= 85% enters MemPressure immediately");
    CHECK(out_rss.window_mult_pct == SloAdaptivePacer::kMinWindowMultPct,
          "RSS >= 85% snaps window to 75%");
    CHECK(pacer.snapshot().pressure_events == 3, "3 pressure events counted");
}

void ac6_locality_axis_card_dirty_and_promote() {
    std::println("\n--- AC6 (#6291): locality axis card dirty / promote ratio ---");

    // High card dirty with healthy P95 -> PauseTighten (not Burst).
    {
        SloAdaptivePacer pacer;
        auto dirty = make_burst();
        dirty.card_dirty_bps = SloAdaptivePacer::kHighCardDirtyBps; // 2500
        dirty.stw_p95_us = 1500;
        const auto t1 = pacer.step(dirty);
        CHECK(t1.regime == SloRegime::PauseTighten, "high card dirty enters PauseTighten");
        CHECK(t1.window_mult_pct == 100, "first dirty cycle does not expand window");
        const auto t2 = pacer.step(dirty);
        CHECK(t2.regime == SloRegime::PauseTighten, "dirty dwell stays in PauseTighten");
        CHECK(t2.window_mult_pct <= 100, "dirty tighten keeps window <= 100%");
        CHECK(t2.slice_budget_us < dirty.base_slice_us, "dirty tighten reduces slice budget");
        CHECK(pacer.snapshot().locality_tighten_events > 0, "locality_tighten_events counted");
    }

    // High promote ratio blocks Burst even when alloc looks bursty.
    {
        SloAdaptivePacer pacer;
        auto promoted = make_burst();
        promoted.promote_ratio_bps = SloAdaptivePacer::kHighPromoteRatioBps; // 2000
        for (int i = 0; i < 4; ++i) {
            const auto out = pacer.step(promoted);
            CHECK(out.window_mult_pct == 100, "high promote ratio prevents burst expansion");
            CHECK(out.regime != SloRegime::Burst, "high promote does not enter Burst");
        }
        CHECK(pacer.snapshot().burst_events == 0, "no burst events under high promote");
    }

    // Zero locality inputs keep #6091 burst behavior.
    {
        SloAdaptivePacer pacer;
        const auto burst = make_burst();
        CHECK(burst.card_dirty_bps == 0, "precondition: card_dirty unset");
        CHECK(burst.promote_ratio_bps == 0, "precondition: promote unset");
        (void)pacer.step(burst);
        const auto out2 = pacer.step(burst);
        CHECK(out2.regime == SloRegime::Burst, "zero locality still allows Burst");
        CHECK(out2.window_mult_pct == 125, "zero locality burst steps to 125%");
    }
}

} // namespace

int run_test_gc_slo_pacer() {
    std::println("=== Issue #6091/#6291: SLO-driven adaptive GC pacer controller ===");
    ac1_steady_and_relaxation();
    ac2_burst_hysteresis_and_cap();
    ac3_burst_guards_rss_and_alloc_rate();
    ac4_pause_tighten_and_recovery();
    ac5_pressure_bypasses_dwell_immediately();
    ac6_locality_axis_card_dirty_and_promote();
    std::println("=== Passed: {}, Failed: {} ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_slo_pacer();
}
#endif
