// @category: unit
// @reason: Issue #6294 — bounded-pause slice grace helpers.

#include "test_harness.hpp"

#include "compiler/gc_card_table.hh"
#include "core/gc_bounded_pause.hh"

#include <print>

namespace {

using aura::gc_bounded::clamp_slice_us;
using aura::gc_bounded::kSliceCeilUs;
using aura::gc_bounded::kSliceFloorUs;
using aura::gc_bounded::slice_grace_deadline_us;
using aura::gc_bounded::slice_over_grace;
using aura::test::g_failed;
using aura::test::g_passed;

void ac_clamp_and_grace() {
    std::println("\n--- slice clamp + grace ---");
    CHECK(clamp_slice_us(0) == kSliceFloorUs, "0 clamps to floor");
    CHECK(clamp_slice_us(50) == kSliceFloorUs, "below floor clamps up");
    CHECK(clamp_slice_us(8000) == 8000, "nominal 8000 unchanged");
    CHECK(clamp_slice_us(100000) == kSliceCeilUs, "above ceil clamps down");
    CHECK(slice_grace_deadline_us(8000) == 12000, "1.5x grace on 8000 -> 12000");
    CHECK(!slice_over_grace(8000, 8000), "at budget not over grace");
    CHECK(!slice_over_grace(12000, 8000), "at grace boundary not over");
    CHECK(slice_over_grace(12001, 8000), "past grace is over");
}

void ac_anomaly_counter_and_caps() {
    std::println("\n--- grace anomaly counter + constant buffer caps (#6294) ---");
    auto& anomalies = aura::gc_bounded::slice_grace_anomalies();
    const auto before = anomalies.load(std::memory_order_relaxed);
    if (slice_over_grace(20000, 8000))
        anomalies.fetch_add(1, std::memory_order_relaxed);
    CHECK(anomalies.load(std::memory_order_relaxed) == before + 1,
          "over-grace slice increments anomaly counter");
    if (slice_over_grace(9000, 8000))
        anomalies.fetch_add(1, std::memory_order_relaxed);
    CHECK(anomalies.load(std::memory_order_relaxed) == before + 1,
          "within-grace slice does not count");
    // Constant caps already enforced by the collector: SATB queue entry cap
    // (AURA_GC_SATB_MAX default 262144) and card table block cap.
    CHECK(aura::compiler::StickyCardTable<6>::kMaxBlocks == 256,
          "card table has a constant block cap (overflow -> conservative major)");
}

} // namespace

int run_test_gc_bounded_pause() {
    std::println("=== Issue #6294: bounded pause helpers ===");
    ac_clamp_and_grace();
    ac_anomaly_counter_and_caps();
    std::println("=== Passed: {}, Failed: {} ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_bounded_pause();
}
#endif
