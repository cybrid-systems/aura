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

    // 7. Lifecycle observation: default off allocates nothing; enabled rows,
    // rebind reset and LRU bound behave as documented.
    table.reset_for_test();
    table.set_cap_for_test(8192);
    table.set_lifecycle_enabled(false);
    const UnitKey life_key{91, 21, 22, 23};
    table.lifecycle_note_binding(91, 21, "f", 1);
    for (int i = 0; i < 10; ++i)
        table.record_call(life_key);
    CHECK(table.lifecycle_snapshot().empty(), "lifecycle table stays empty while disabled");

    table.reset_for_test();
    table.set_lifecycle_enabled(true);
    table.lifecycle_note_binding(91, 21, "f", 1);
    for (int i = 0; i < 10; ++i)
        table.record_call(life_key);
    auto rows = table.lifecycle_snapshot();
    CHECK(rows.size() == 1, "enabled lifecycle records one define row");
    if (rows.size() == 1) {
        CHECK(rows[0].name == "f", "lifecycle row carries define name");
        CHECK(rows[0].activations == 10, "lifecycle activation count matches calls");
        CHECK(rows[0].hits_since_bind == 10, "lifecycle hits-since-bind tracks calls");
        CHECK(rows[0].last_hit_tick == 0, "lifecycle last-hit-tick records hotness tick");
        CHECK(rows[0].last_hit_ms > 0, "lifecycle last-hit-ms records monotonic time");
        CHECK(rows[0].bound_epoch == 1, "lifecycle bound-epoch recorded at bind");
    }
    CHECK(table.lifecycle_snapshot("f").size() == 1, "lifecycle snapshot filters by name");
    CHECK(table.lifecycle_snapshot("missing").empty(), "lifecycle snapshot filters unknown name");

    table.lifecycle_note_rebind(91, 21, "f", 5);
    for (int i = 0; i < 3; ++i)
        table.record_call(life_key);
    rows = table.lifecycle_snapshot("f");
    CHECK(rows.size() == 1, "rebind keeps the same define row");
    if (rows.size() == 1) {
        CHECK(rows[0].activations == 13, "rebind preserves total activations");
        CHECK(rows[0].hits_since_bind == 3, "rebind resets hits-since-bind");
        CHECK(rows[0].bound_epoch == 5, "rebind records the new binding epoch");
    }

    // Bounded LRU: lifecycle rows share the hotness cap.
    table.reset_for_test();
    table.set_cap_for_test(2);
    table.set_lifecycle_enabled(true);
    for (std::uint32_t i = 0; i < 4; ++i) {
        table.lifecycle_note_binding(200 + i, 30 + i, "d" + std::to_string(i), i + 1);
        table.record_call(UnitKey{200 + i, 30 + i, 1, 2});
    }
    CHECK(table.lifecycle_snapshot().size() <= 2, "lifecycle table stays within cap");

    // Concurrent record_call + note_rebind + snapshot: atomics, no table race.
    table.reset_for_test();
    table.set_cap_for_test(128);
    table.set_lifecycle_enabled(true);
    table.lifecycle_note_binding(700, 7, "hot", 0);
    const UnitKey hot_key{700, 7, 1, 2};
    std::vector<std::thread> life_workers;
    for (int t = 0; t < 4; ++t) {
        life_workers.emplace_back([&]() {
            for (int i = 0; i < 2000; ++i)
                table.record_call(hot_key);
        });
    }
    life_workers.emplace_back([&]() {
        for (int i = 0; i < 200; ++i) {
            table.lifecycle_note_rebind(700, 7, "hot", static_cast<std::uint64_t>(i + 1));
            (void)table.lifecycle_snapshot();
        }
    });
    for (auto& worker : life_workers)
        worker.join();
    rows = table.lifecycle_snapshot("hot");
    CHECK(rows.size() == 1, "concurrent lifecycle updates keep one row");
    if (rows.size() == 1) {
        CHECK(rows[0].activations == 8000, "concurrent lifecycle hits count without loss");
        CHECK(rows[0].hits_since_bind <= rows[0].activations,
              "hits-since-bind never exceeds total activations");
    }
    table.set_lifecycle_enabled(false);

    std::println("test_hotness_counters_6025: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
