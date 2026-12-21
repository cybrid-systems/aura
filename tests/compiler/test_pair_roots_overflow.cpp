// @category: unit
// @reason: Issue #6131 — JIT pair root stack overflow (>256 frames) visibility
//          counters, exact spill + conservative fallback, unwind recovery,
//          long-run bounded liveness, and AURA_GC_LIVENESS_VERIFY=1 parity.

#include "test_harness.hpp"

#include "compiler/runtime_shared.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" void aura_maybe_collect_pairs();
extern "C" std::uint64_t aura_pair_jit_base();
extern "C" std::uint64_t aura_pair_jit_high_water();

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

std::size_t count_live_jit_pairs() {
    const std::uint64_t base = aura_pair_jit_base();
    const std::uint64_t hi = aura_pair_jit_high_water();
    std::size_t live = 0;
    for (std::uint64_t id = base; id < hi; ++id) {
        if (g_pair_slots[static_cast<std::size_t>(id)] != nullptr)
            ++live;
    }
    return live;
}

std::int64_t pair_car_int(std::int64_t tagged_pair, bool* ok) {
    const std::size_t id = static_cast<std::size_t>(tagged_pair >> 6);
    PairSlot* slot = g_pair_slots[id];
    if (!slot) {
        *ok = false;
        return -1;
    }
    const EvalValue car{slot->car};
    if (!is_int(car)) {
        *ok = false;
        return -1;
    }
    *ok = true;
    return as_int(car);
}

std::int64_t query_gc_stat(CompilerService& cs, const char* key) {
    const std::string expr =
        std::string(R"((hash-ref (engine:metrics "query:gc-pause-stats") ")") + key + R"("))";
    auto res = cs.eval(expr);
    if (!res.has_value() || !is_int(*res))
        return -1;
    return as_int(*res);
}

// AC1 + AC2: >256 nested frames trigger overflow counters, keep all >256 live
// pairs alive across GC, and still reclaim unreachable JIT pairs (no sticky
// disable).
void ac1_and_ac2_overflow_spill_and_visibility() {
    std::println("\n--- #6131 AC1/AC2: >256 overflow visibility + spill + reclamation ---");
    CompilerService cs;

    constexpr std::uint32_t kDepth = 320;
    std::vector<std::int64_t> frame_slots(kDepth, make_void().val);

    const std::uint64_t before_overflow_total = aura_pair_roots_overflow_total();
    CHECK(aura_pair_roots_depth() == 0, "AC1: initial pair roots depth is 0");
    CHECK(aura_pair_roots_active_overflow() == 0, "AC1: initial active overflow is 0");
    CHECK(aura_pair_gc_armed() == 1, "AC1: pair GC is armed before overflow");

    for (std::uint32_t i = 0; i < kDepth; ++i) {
        aura_jit_frame_enter();
        aura_pair_roots_push(&frame_slots[i], 1);
        frame_slots[i] =
            aura_alloc_pair(make_int(static_cast<std::int64_t>(1000 + i)).val, make_void().val);
    }

    CHECK(aura_pair_roots_depth() == kDepth, "AC1: depth tracks full 320 frames");
    CHECK(aura_pair_roots_active_overflow() == 1, "AC1: active overflow flag set at depth 320");
    CHECK(aura_pair_roots_overflow_total() >= before_overflow_total + (kDepth - 256),
          "AC1: overflow_total incremented for every frame past 256");
    CHECK(aura_pair_roots_last_overflow_depth() == kDepth, "AC1: last_overflow_depth equals 320");
    CHECK(aura_pair_roots_max_overflow_depth() >= kDepth, "AC1: max_overflow_depth >= 320");

    // Verify query:gc-pause-stats exposes all #6131 counters.
    CHECK(query_gc_stat(cs, "gc-pair-roots-overflow-total") >=
              static_cast<std::int64_t>(before_overflow_total + (kDepth - 256)),
          "AC1: gc-pause-stats exposes gc-pair-roots-overflow-total");
    CHECK(query_gc_stat(cs, "gc-pair-roots-last-overflow-depth") ==
              static_cast<std::int64_t>(kDepth),
          "AC1: gc-pause-stats exposes gc-pair-roots-last-overflow-depth");
    CHECK(query_gc_stat(cs, "gc-pair-roots-max-overflow-depth") >=
              static_cast<std::int64_t>(kDepth),
          "AC1: gc-pause-stats exposes gc-pair-roots-max-overflow-depth");
    CHECK(query_gc_stat(cs, "gc-pair-roots-active-overflow") == 1,
          "AC1: gc-pause-stats exposes gc-pair-roots-active-overflow == 1");

    // Mint unreachable JIT pairs while still >256 frames deep.
    constexpr std::size_t kDeadPairs = 512;
    std::vector<std::size_t> dead_ids;
    dead_ids.reserve(kDeadPairs);
    for (std::size_t i = 0; i < kDeadPairs; ++i) {
        const std::int64_t p =
            aura_alloc_pair(make_int(static_cast<std::int64_t>(90000 + i)).val, make_void().val);
        dead_ids.push_back(static_cast<std::size_t>(p >> 6));
    }

    aura_maybe_collect_pairs();

    // Every rooted pair across all 320 frames (including 256..319) must survive intact.
    bool all_live_intact = true;
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        bool ok = false;
        const std::int64_t v = pair_car_int(frame_slots[i], &ok);
        if (!ok || v != static_cast<std::int64_t>(1000 + i)) {
            all_live_intact = false;
            break;
        }
    }
    CHECK(all_live_intact, "AC2: all 320 rooted JIT pairs (including >256) survive GC intact");

    // Unreachable JIT pairs must be reclaimed even while >256 deep.
    std::size_t dead_reclaimed = 0;
    for (const std::size_t id : dead_ids) {
        if (g_pair_slots[id] == nullptr)
            ++dead_reclaimed;
    }
    CHECK(dead_reclaimed == kDeadPairs,
          "AC2: all 512 unreachable JIT pairs reclaimed during >256 overflow");

    // Unwind all 320 frames.
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        aura_pair_roots_pop();
        aura_jit_frame_leave();
    }
    CHECK(aura_pair_roots_depth() == 0, "AC2: depth returns to 0 after unwind");
    CHECK(aura_pair_roots_active_overflow() == 0, "AC2: active overflow clears after unwind");
    CHECK(aura_pair_gc_armed() == 1, "AC2: pair GC remains armed after unwind");

    // After unwind, the previously rooted pairs are now unreachable and must be reclaimed.
    aura_maybe_collect_pairs();
    std::size_t unwound_reclaimed = 0;
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        const std::size_t id = static_cast<std::size_t>(frame_slots[i] >> 6);
        if (g_pair_slots[id] == nullptr)
            ++unwound_reclaimed;
    }
    CHECK(unwound_reclaimed == kDepth,
          "AC2: all 320 previously rooted JIT pairs reclaimed after unwind");
}

// AC2b: conservative fallback mode (spill unavailable) retains all live pairs
// without false reclamation, and restores exact reclamation once unwound.
void ac2b_conservative_fallback_and_recovery() {
    std::println("\n--- #6131 AC2b: conservative fallback + recovery on unwind ---");
    CompilerService cs;

    constexpr std::uint32_t kDepth = 300;
    std::vector<std::int64_t> frame_slots(kDepth, make_void().val);
    const std::uint64_t before_fb = aura_pair_roots_conservative_fallbacks_total();

    const std::uint32_t prev_mode = aura_pair_roots_set_force_conservative_for_test(1);
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        aura_jit_frame_enter();
        aura_pair_roots_push(&frame_slots[i], 1);
        frame_slots[i] =
            aura_alloc_pair(make_int(static_cast<std::int64_t>(2000 + i)).val, make_void().val);
    }

    CHECK(aura_pair_roots_overflowed() == 1,
          "AC2b: overflowed() == 1 during conservative fallback");
    CHECK(aura_pair_roots_conservative_fallbacks_total() >= before_fb + (kDepth - 256),
          "AC2b: conservative_fallbacks_total incremented");
    CHECK(query_gc_stat(cs, "gc-pair-roots-conservative-fallbacks") >=
              static_cast<std::int64_t>(before_fb + (kDepth - 256)),
          "AC2b: gc-pause-stats exposes gc-pair-roots-conservative-fallbacks");

    // Trigger GC while in conservative fallback: every live pair must survive!
    aura_maybe_collect_pairs();
    bool all_live_intact = true;
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        bool ok = false;
        const std::int64_t v = pair_car_int(frame_slots[i], &ok);
        if (!ok || v != static_cast<std::int64_t>(2000 + i)) {
            all_live_intact = false;
            break;
        }
    }
    CHECK(all_live_intact, "AC2b: all 300 live pairs preserved under conservative fallback");

    // Unwind all 300 frames and restore test hook.
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        aura_pair_roots_pop();
        aura_jit_frame_leave();
    }
    aura_pair_roots_set_force_conservative_for_test(prev_mode);

    CHECK(aura_pair_roots_depth() == 0, "AC2b: depth back to 0");
    CHECK(aura_pair_roots_overflowed() == 0, "AC2b: overflowed() cleared after unwind");
    CHECK(aura_pair_gc_armed() == 1, "AC2b: pair GC re-armed after unwind (no permanent disable)");

    // Next GC cycle must reclaim all 300 now-dead pairs.
    aura_maybe_collect_pairs();
    std::size_t reclaimed = 0;
    for (std::uint32_t i = 0; i < kDepth; ++i) {
        const std::size_t id = static_cast<std::size_t>(frame_slots[i] >> 6);
        if (g_pair_slots[id] == nullptr)
            ++reclaimed;
    }
    CHECK(reclaimed == kDepth, "AC2b: exact reclamation resumes on next cycle after unwind");
}

// AC3: repeated overflow rounds keep live JIT pairs strictly bounded.
void ac3_long_run_repeated_overflow_bounded() {
    std::println("\n--- #6131 AC3: repeated overflow rounds stay bounded ---");
    CompilerService cs;

    constexpr int kRounds = 20;
    constexpr std::uint32_t kDepth = 290;
    constexpr std::size_t kDeadPerRound = 256;
    std::vector<std::int64_t> frame_slots(kDepth, make_void().val);

    std::size_t max_live_after_round = 0;
    for (int round = 0; round < kRounds; ++round) {
        for (std::uint32_t i = 0; i < kDepth; ++i) {
            aura_jit_frame_enter();
            aura_pair_roots_push(&frame_slots[i], 1);
            frame_slots[i] = aura_alloc_pair(
                make_int(static_cast<std::int64_t>(round * 1000 + i)).val, make_void().val);
        }
        for (std::size_t d = 0; d < kDeadPerRound; ++d)
            (void)aura_alloc_pair(make_int(static_cast<std::int64_t>(d)).val, make_void().val);

        aura_maybe_collect_pairs();

        for (std::uint32_t i = 0; i < kDepth; ++i) {
            aura_pair_roots_pop();
            aura_jit_frame_leave();
        }
        aura_maybe_collect_pairs();
        max_live_after_round = std::max(max_live_after_round, count_live_jit_pairs());
    }

    CHECK(aura_pair_roots_depth() == 0, "AC3: depth == 0 after 20 overflow rounds");
    CHECK(max_live_after_round < 64,
          "AC3: live JIT pair count stays strictly bounded across 20 overflow rounds");
}

// AC5: hot path push/pop (<256) zero-overhead sanity benchmark.
void ac5_hot_path_zero_regression() {
    std::println("\n--- #6131 AC5: un-overflowed push/pop hot path timing ---");
    std::int64_t slot = make_int(42).val;
    constexpr int kIters = 200000;
    std::array<double, 3> samples{};
    for (int s = 0; s < 3; ++s) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            aura_pair_roots_push(&slot, 1);
            aura_pair_roots_pop();
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double ns =
            std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(kIters);
        samples[static_cast<std::size_t>(s)] = ns;
    }
    std::sort(samples.begin(), samples.end());
    std::println("  hot push+pop median: {:.2f} ns/op (samples: {:.2f}, {:.2f}, {:.2f})",
                 samples[1], samples[0], samples[1], samples[2]);
    CHECK(aura_pair_roots_depth() == 0, "AC5: depth == 0 after hot-path loop");
    CHECK(samples[1] < 50.0, "AC5: hot push+pop median < 50 ns/op");
}

} // namespace

int main() {
    ac1_and_ac2_overflow_spill_and_visibility();
    ac2b_conservative_fallback_and_recovery();
    ac3_long_run_repeated_overflow_bounded();
    ac5_hot_path_zero_regression();
    std::println("\n=== #6131 test_pair_roots_overflow: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
