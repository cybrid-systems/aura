// @category: unit
// @reason: Issue #6025 — unified hotness counter table (saturation, lazy
// decay, bounded LRU eviction, and multi-thread atomics).

#include "test_harness.hpp"

#include "compiler/hotness.hh"

#include <cstdint>
#include <limits>
#include <print>
#include <thread>
#include <vector>

namespace {

using aura::compiler::hotness::HotnessTable;
using aura::compiler::hotness::UnitKey;
using aura::test::g_failed;
using aura::test::g_passed;

} // namespace

int main() {
    HotnessTable& table = aura::compiler::hotness::table();
    table.reset_for_test();
    table.set_cap_for_test(8192);

    // 1. Exact single-thread call counting.
    const UnitKey f_key{7, 11, 13, 17};
    for (int i = 0; i < 1000; ++i)
        table.record_call(f_key);
    CHECK(table.calls_for(f_key) == 1000, "single-thread 1000 calls count exactly");

    // 2. Saturating counters never wrap.
    const UnitKey sat_key{7, 11, 13, 18};
    const std::uint32_t near_max = std::numeric_limits<std::uint32_t>::max() - 1;
    CHECK(table.record_call(sat_key, near_max) == near_max, "large delta records");
    CHECK(table.record_call(sat_key, 10) == std::numeric_limits<std::uint32_t>::max(),
          "overflow saturates at UINT32_MAX");
    CHECK(table.record_call(sat_key) == std::numeric_limits<std::uint32_t>::max(),
          "saturated counter stays at UINT32_MAX");

    // 3. Lazy decay: one right shift per global tick; no scan needed.
    CHECK(table.calls_for(f_key) == 1000, "pre-decay count is 1000");
    table.advance_tick(6);
    const std::uint32_t decayed = table.calls_for(f_key);
    CHECK(decayed == (1000u >> 6), "six ticks shift 1000 -> 15");
    CHECK(decayed < 16, "decayed count falls below the default tier threshold");
    const auto decay_stats = table.snapshot();
    CHECK(decay_stats.decays >= 1, "decay counter records the lazy shift");
    CHECK(decay_stats.tick == 6, "global decay tick advanced to 6");
    table.advance_tick(4);
    CHECK(table.calls_for(f_key) == 0, "ten total ticks decay 1000 to zero");

    // 4. Back-edge counter and decay share the same epoch.
    const UnitKey edge_key{7, 11, 13, 19};
    for (int i = 0; i < 8; ++i)
        table.record_backedge(edge_key);
    CHECK(table.backedges_for(edge_key) == 8, "8 backedges recorded");
    table.advance_tick(1);
    CHECK(table.backedges_for(edge_key) == 4, "backedges decay with the global tick");

    // 5. Bounded LRU: cold entries are evicted and counted.
    table.reset_for_test();
    table.set_cap_for_test(3);
    for (std::uint32_t i = 0; i < 4; ++i) {
        const UnitKey key{100 + i, 1, 2, 3};
        table.record_call(key);
    }
    const auto evict_stats = table.snapshot();
    CHECK(evict_stats.table_size <= 3, "table size stays within the cap");
    CHECK(evict_stats.evictions >= 1, "eviction counter records cold eviction");
    CHECK(table.calls_for(UnitKey{100, 1, 2, 3}) == 0, "oldest cold entry was evicted");

    // 6. Multi-fiber style contention: 8 threads x 100k calls, no loss > 1%.
    table.reset_for_test();
    table.set_cap_for_test(8192);
    const UnitKey shared_key{77, 5, 6, 7};
    constexpr int kThreads = 8;
    constexpr int kPerThread = 100000;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
        workers.emplace_back([&]() {
            for (int i = 0; i < kPerThread; ++i)
                table.record_call(shared_key);
        });
    }
    for (auto& worker : workers)
        worker.join();
    const std::uint32_t got = table.calls_for(shared_key);
    const auto want = static_cast<std::uint32_t>(kThreads * kPerThread);
    const std::uint32_t lost = want > got ? want - got : 0;
    CHECK(lost * 100u <= want, "multi-thread counting loses at most 1%");
    CHECK(got == want, "uncontended-atomic protocol records every call");

    const auto final_stats = table.snapshot();
    CHECK(final_stats.table_size >= 1, "snapshot reports table size");
    CHECK(final_stats.table_cap == 8192, "snapshot reports table cap");
    CHECK(final_stats.total_calls >= got, "snapshot aggregates live counters");

    std::println("test_hotness_counters_6025: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
