#include "core/scale_constants.hh"
// Issue #6091 (G7): SLO-driven adaptive GC pacing controller with hysteresis.
//
// Adjusts the GC trigger window multiplier and incremental slice budget once
// per GC cycle based on allocation rate, survival ratio, STW P50/P95 and STW
// ratio (from G2 gc_pause_trace), RSS/heap-budget utilization, memory or
// closure pressure, and locality proxies (#6291): card_dirty_bps /
// promote_ratio_bps (ISMM'26 feedback-control locality axis).
//
// Design invariants:
// - Zero hot-path overhead: runs only at GC cycle completion (~1 us).
// - Hysteresis + minimum dwell (kMinDwellCycles = 2) prevents oscillation.
// - Safety boundaries: memory/RSS/closure pressure bypasses dwell immediately
//   and snaps window_mult_pct to 75% so urgent reclamation is never delayed;
//   final trigger remains clamped by reclaim_trigger_ceiling_for().
// - Default ON (#5965); AURA_GC_SLO_PACE=0/off/false falls back to #6080
//   static thresholds for A/B comparison.

#ifndef AURA_CORE_GC_SLO_PACER_HH
#define AURA_CORE_GC_SLO_PACER_HH

#include "core/runtime_config.hh"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string_view>

namespace aura::gc_slo {

enum class SloRegime : std::uint8_t {
    Steady = 0,
    Burst = 1,
    PauseTighten = 2,
    MemPressure = 3,
};

struct SloPacerInput {
    std::uint64_t live_objects = 0;
    std::uint64_t dead_objects = 0;
    std::uint64_t mints_since_mark = 0;
    std::uint64_t elapsed_us = 0;
    std::uint64_t stw_p50_us = 0;
    std::uint64_t stw_p95_us = 0;
    std::uint64_t stw_ratio_bp = 0;
    std::uint64_t base_slice_us = 8000;
    std::uint64_t rss_utilization_pct = 0;
    bool mem_pressure = false;
    bool closure_churn = false;
    // Locality proxies (basis points, 0 = unset / ignore):
    // card_dirty_bps = dirty_cards * 10000 / total_cards
    // promote_ratio_bps = promoted_objs * 10000 / arena_alloc_objs
    std::uint64_t card_dirty_bps = 0;
    std::uint64_t promote_ratio_bps = 0;
};

struct SloPacerOutput {
    std::uint32_t window_mult_pct = ::aura::scale::kHundred;
    std::uint64_t slice_budget_us = 8000;
    SloRegime regime = SloRegime::Steady;
};

struct SloPacerSnapshot {
    bool enabled = true;
    std::uint64_t steps = 0;
    std::uint32_t window_mult_pct = ::aura::scale::kHundred;
    std::uint64_t slice_budget_us = 8000;
    SloRegime regime = SloRegime::Steady;
    std::uint64_t pressure_events = 0;
    std::uint64_t burst_events = 0;
    std::uint64_t tighten_events = 0;
    std::uint64_t locality_tighten_events = 0;
};

[[nodiscard]] inline bool slo_pace_enabled() noexcept {
    static const bool armed = []() -> bool {
        const char* raw_val = ::aura::config::raw(::aura::config::Key::AURA_GC_SLO_PACE);
        if (raw_val == nullptr || raw_val[0] == '\0')
            return true;
        const std::string_view setting(raw_val);
        return setting != "0" && setting != "off" && setting != "OFF" && setting != "false" &&
               setting != "FALSE";
    }();
    return armed;
}

class SloAdaptivePacer {
public:
    static constexpr std::uint32_t kMinWindowMultPct = 75;
    static constexpr std::uint32_t kBaseWindowMultPct = 100;
    static constexpr std::uint32_t kMaxWindowMultPct = 175;
    static constexpr std::uint32_t kStepWindowPct = 25;
    static constexpr std::uint64_t kMinSliceUs = 1000;
    static constexpr std::uint64_t kStepSliceUs = 500;
    static constexpr std::uint64_t kTargetP95Us = 2500;
    static constexpr std::uint64_t kHighP95Us = 3500;
    static constexpr std::uint64_t kLowP95Us = 1800;
    static constexpr std::uint64_t kHighStwRatioBp = 300; // 3.0%
    static constexpr std::uint64_t kLowStwRatioBp = 150;  // 1.5%
    static constexpr std::uint64_t kHighRssPct = 85;      // >=85% heap budget -> MemPressure
    static constexpr std::uint64_t kBurstRssCapPct = 75;  // do not expand window above 75% RSS
    static constexpr std::uint64_t kBurstAllocRatePerMs = 20;
    static constexpr std::uint64_t kHighCardDirtyBps = 2500;    // 25% dirty cards
    static constexpr std::uint64_t kHighPromoteRatioBps = 2000; // 20% arena promote
    static constexpr std::uint32_t kMinDwellCycles = 2;

    SloPacerOutput step(const SloPacerInput& in) noexcept {
        const std::uint64_t base_slice =
            std::max<std::uint64_t>(kMinSliceUs, in.base_slice_us > 0 ? in.base_slice_us : 8000);
        std::uint32_t cur_mult = window_mult_pct_.load(std::memory_order_relaxed);
        std::uint64_t cur_slice = slice_budget_us_.load(std::memory_order_relaxed);
        if (cur_slice == 0 || cur_slice > base_slice)
            cur_slice = base_slice;

        const std::uint64_t total_objs = in.live_objects + in.dead_objects;
        const std::uint64_t survival_pct =
            total_objs > 0 ? (in.live_objects * ::aura::scale::kHundred) / total_objs
                           : ::aura::scale::kHundred;
        const bool high_alloc_rate =
            in.elapsed_us == 0 || in.mints_since_mark >= (kBurstAllocRatePerMs * in.elapsed_us) /
                                                             ::aura::scale::kThousand;
        const bool burst_alloc = survival_pct <= ::aura::scale::kTwentyFive &&
                                 in.mints_since_mark >= ::aura::scale::kOneK && high_alloc_rate;
        const bool frequent_short_stw =
            in.stw_ratio_bp > kHighStwRatioBp && in.stw_p95_us <= kTargetP95Us;
        // #6291 locality axis: high card dirty / promote weakens the short-lived
        // assumption behind Burst, and high dirty with healthy P95 still wants
        // earlier reclamation (PauseTighten) so sticky minor does not spin on
        // saturated remembered sets.
        const bool high_card_dirty = in.card_dirty_bps >= kHighCardDirtyBps;
        const bool high_promote = in.promote_ratio_bps >= kHighPromoteRatioBps;
        const bool locality_blocks_burst = high_card_dirty || high_promote;

        // Classify desired regime with clear priority:
        // 1. Memory/RSS/closure pressure -> immediate snap (never defer urgent GC).
        // 2. Single-pause P95 overshoot OR high card dirty -> tighten slice / window.
        // 3. Burst or frequent-short-STW (healthy P95 <= 2.5 ms, RSS < 75% budget,
        //    locality proxies calm) -> expand trigger window.
        // 4. Steady -> smoothly relax toward baseline (100% window, base_slice).
        SloRegime desired = SloRegime::Steady;
        if (in.mem_pressure || in.closure_churn || in.rss_utilization_pct >= kHighRssPct) {
            desired = SloRegime::MemPressure;
        } else if (in.stw_p95_us > kHighP95Us || high_card_dirty) {
            desired = SloRegime::PauseTighten;
        } else if ((burst_alloc || frequent_short_stw) && in.stw_p95_us <= kTargetP95Us &&
                   in.rss_utilization_pct < kBurstRssCapPct && !locality_blocks_burst) {
            desired = SloRegime::Burst;
        }

        const auto prev_regime = static_cast<SloRegime>(regime_.load(std::memory_order_relaxed));
        std::uint32_t dwell = dwell_cycles_.load(std::memory_order_relaxed);

        if (desired == SloRegime::MemPressure) {
            // Emergency path bypasses dwell immediately.
            cur_mult = kMinWindowMultPct;
            cur_slice = base_slice;
            dwell = 0;
            regime_.store(static_cast<std::uint8_t>(SloRegime::MemPressure),
                          std::memory_order_relaxed);
            pressure_events_.fetch_add(1, std::memory_order_relaxed);
        } else if (desired == prev_regime) {
            ++dwell;
            if (dwell >= kMinDwellCycles) {
                if (desired == SloRegime::Burst) {
                    cur_mult =
                        std::min<std::uint32_t>(kMaxWindowMultPct, cur_mult + kStepWindowPct);
                    burst_events_.fetch_add(1, std::memory_order_relaxed);
                } else if (desired == SloRegime::PauseTighten) {
                    cur_mult = kBaseWindowMultPct;
                    cur_slice = (cur_slice > kMinSliceUs + kStepSliceUs)
                                    ? (cur_slice - kStepSliceUs)
                                    : kMinSliceUs;
                    tighten_events_.fetch_add(1, std::memory_order_relaxed);
                    if (high_card_dirty && in.stw_p95_us <= kHighP95Us)
                        locality_tighten_events_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    // Steady: relax smoothly back toward baseline without overshoot.
                    if (cur_mult > kBaseWindowMultPct) {
                        cur_mult =
                            std::max<std::uint32_t>(kBaseWindowMultPct, cur_mult - kStepWindowPct);
                    } else if (cur_mult < kBaseWindowMultPct) {
                        cur_mult =
                            std::min<std::uint32_t>(kBaseWindowMultPct, cur_mult + kStepWindowPct);
                    }
                    if (in.stw_p95_us <= kLowP95Us && in.stw_ratio_bp <= kLowStwRatioBp &&
                        cur_slice < base_slice) {
                        cur_slice = std::min<std::uint64_t>(base_slice, cur_slice + kStepSliceUs);
                    }
                }
                dwell = 0;
            }
        } else {
            // Regime transition: require kMinDwellCycles in the new regime before stepping.
            regime_.store(static_cast<std::uint8_t>(desired), std::memory_order_relaxed);
            dwell = 1;
        }

        dwell_cycles_.store(dwell, std::memory_order_relaxed);
        cur_mult = std::clamp<std::uint32_t>(cur_mult, kMinWindowMultPct, kMaxWindowMultPct);
        cur_slice = std::clamp<std::uint64_t>(cur_slice, kMinSliceUs, base_slice);
        window_mult_pct_.store(cur_mult, std::memory_order_relaxed);
        slice_budget_us_.store(cur_slice, std::memory_order_relaxed);
        steps_.fetch_add(1, std::memory_order_relaxed);

        SloPacerOutput out;
        out.window_mult_pct = cur_mult;
        out.slice_budget_us = cur_slice;
        out.regime = static_cast<SloRegime>(regime_.load(std::memory_order_relaxed));
        return out;
    }

    SloPacerOutput step_with_clock(SloPacerInput in, std::uint64_t now_us) noexcept {
        const std::uint64_t prev_us = last_step_us_.exchange(now_us, std::memory_order_relaxed);
        if (in.elapsed_us == 0 && prev_us > 0 && now_us > prev_us)
            in.elapsed_us = now_us - prev_us;
        return step(in);
    }

    [[nodiscard]] std::uint64_t
    effective_slice_budget_us(std::uint64_t base_slice_us) const noexcept {
        if (!slo_pace_enabled())
            return base_slice_us;
        const std::uint64_t cur = slice_budget_us_.load(std::memory_order_relaxed);
        if (cur == 0)
            return base_slice_us;
        return std::clamp<std::uint64_t>(cur, kMinSliceUs, std::max(kMinSliceUs, base_slice_us));
    }

    [[nodiscard]] SloPacerSnapshot snapshot() const noexcept {
        SloPacerSnapshot s;
        s.enabled = slo_pace_enabled();
        s.steps = steps_.load(std::memory_order_relaxed);
        s.window_mult_pct = window_mult_pct_.load(std::memory_order_relaxed);
        s.slice_budget_us = slice_budget_us_.load(std::memory_order_relaxed);
        s.regime = static_cast<SloRegime>(regime_.load(std::memory_order_relaxed));
        s.pressure_events = pressure_events_.load(std::memory_order_relaxed);
        s.burst_events = burst_events_.load(std::memory_order_relaxed);
        s.tighten_events = tighten_events_.load(std::memory_order_relaxed);
        s.locality_tighten_events = locality_tighten_events_.load(std::memory_order_relaxed);
        return s;
    }

private:
    std::atomic<std::uint64_t> steps_{0};
    std::atomic<std::uint64_t> last_step_us_{0};
    std::atomic<std::uint32_t> window_mult_pct_{kBaseWindowMultPct};
    std::atomic<std::uint64_t> slice_budget_us_{0};
    std::atomic<std::uint32_t> dwell_cycles_{0};
    std::atomic<std::uint8_t> regime_{static_cast<std::uint8_t>(SloRegime::Steady)};
    std::atomic<std::uint64_t> pressure_events_{0};
    std::atomic<std::uint64_t> burst_events_{0};
    std::atomic<std::uint64_t> tighten_events_{0};
    std::atomic<std::uint64_t> locality_tighten_events_{0};
};

[[nodiscard]] inline SloAdaptivePacer& global_pacer() noexcept {
    static SloAdaptivePacer instance;
    return instance;
}

} // namespace aura::gc_slo

#endif // AURA_CORE_GC_SLO_PACER_HH
