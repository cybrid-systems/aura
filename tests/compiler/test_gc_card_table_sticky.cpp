// @category: unit
// @reason: GC review R2 (2026-12-09) — sticky remembered-set drain must not
//          lose a card dirtied concurrently with the scan, and scan ranges
//          must come from the table's own card span.
//
//   AC1: mark -> drain round-trip returns the dirty cards, clears the set
//   AC2: two-level summary invariant holds after a mixed mark/drain churn
//   AC3: a card dirtied while a drain is running is returned by a later
//        drain (regression guard for the summary-first clear)
//   AC4: drain_dirty_ranges clamps to the heap limit using kCardSpan
//   AC5: out-of-range marks degrade to the conservative overflow flag

#include "test_harness.hpp"

#include <atomic>
#include <cstddef>
#include <print>
#include <thread>
#include <vector>

#include "compiler/gc_card_table.hh"

namespace {

using aura::compiler::StickyCardTable;
using aura::test::g_failed;
using aura::test::g_passed;

constexpr std::size_t kShift = 6;
using Table = StickyCardTable<kShift>;

static std::size_t card_of(std::size_t obj_index) {
    return obj_index >> kShift;
}

static void ac1_round_trip() {
    std::println("\n--- AC1: mark -> drain round-trip ---");
    Table t;
    CHECK(!t.has_dirty(), "fresh table has no dirty card");
    CHECK(t.mark_dirty(3), "first mark reports dirty transition");
    CHECK(!t.mark_dirty(3), "second mark on the same card is not a transition");
    CHECK(t.mark_dirty((std::size_t{5} << kShift) + 1), "second card marked");
    CHECK(t.count_dirty_cards() == 2, "two dirty cards");

    std::vector<std::size_t> cards;
    const std::size_t visited = t.drain_dirty_cards([&](std::size_t c) { cards.push_back(c); });
    CHECK(visited == 2, "drain visits both cards");
    CHECK(cards.size() == 2, "two callbacks");
    CHECK(cards[0] == 0, "ascending order: card 0");
    CHECK(cards[1] == 5, "ascending order: card 5");
    CHECK(!t.has_dirty(), "drained set is clean");
    CHECK(t.count_dirty_cards() == 0, "no dirty card after drain");
    t.verify_invariant();
}

static void ac2_summary_invariant_churn() {
    std::println("\n--- AC2: summary invariant after churn ---");
    Table t;
    for (std::size_t round = 0; round < 64; ++round) {
        // Two blocks, several words each, so both summary levels are used.
        t.mark_dirty((std::size_t{round & 7} << kShift) + round);
        t.mark_dirty((std::size_t{4096} << kShift) + (round * 97));
        if ((round & 1) == 0)
            t.drain_dirty_cards([](std::size_t) {});
        t.verify_invariant();
    }
    t.drain_dirty_cards([](std::size_t) {});
    t.verify_invariant();
    CHECK(!t.has_dirty(), "clean after final drain");
}

static void ac3_concurrent_mark_not_lost() {
    std::println("\n--- AC3: concurrent mark during drain is not lost ---");
    bool all_seen = true;
    for (int round = 0; round < 200; ++round) {
        Table t;
        const std::size_t card = 7;
        std::atomic<bool> go{false};
        std::thread writer([&] {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            t.mark_dirty((card << kShift) + 3);
        });
        go.store(true, std::memory_order_release);
        bool seen = false;
        for (int spin = 0; spin < 4000 && !seen; ++spin) {
            t.drain_dirty_cards([&](std::size_t c) {
                if (c == card)
                    seen = true;
            });
            std::this_thread::yield();
        }
        writer.join();
        // The writer is done, so a later drain must still return the card even
        // if an earlier drain raced with it.
        t.drain_dirty_cards([&](std::size_t c) {
            if (c == card)
                seen = true;
        });
        t.verify_invariant();
        if (!seen)
            all_seen = false;
    }
    CHECK(all_seen, "no dirty card lost across 200 concurrent rounds");
}

static void ac4_ranges_use_card_span() {
    std::println("\n--- AC4: drain ranges use kCardSpan ---");
    static_assert(Table::kCardSpan == (std::size_t{1} << kShift), "kCardSpan must match CardShift");
    Table t;
    t.mark_dirty((std::size_t{1} << kShift) + 1); // card 1
    std::size_t beg = 999;
    std::size_t end = 999;
    const std::size_t drained = t.drain_dirty_ranges(
        [&](std::size_t b, std::size_t e) {
            beg = b;
            end = e;
        },
        (std::size_t{1} << kShift) + 5);
    CHECK(drained == 1, "one dirty card drained");
    CHECK(beg == (std::size_t{1} << kShift), "range starts at the card base");
    CHECK(end == (std::size_t{1} << kShift) + 5, "range clamps to the heap limit");

    // A card entirely above the limit produces no range at all.
    std::size_t calls = 0;
    t.mark_dirty(std::size_t{9} << kShift);
    t.drain_dirty_ranges([&](std::size_t, std::size_t) { ++calls; }, (std::size_t{2} << kShift));
    CHECK(calls == 0, "card above the limit is not reported");
}

static void ac5_overflow_is_conservative() {
    std::println("\n--- AC5: out-of-range mark degrades to overflow ---");
    Table t;
    CHECK(!t.overflowed(), "fresh table not overflowed");
    // One card past the last tracked block (256 blocks x 4096 cards/block).
    const std::size_t past_end = (Table::kMaxBlocks * (std::size_t{1} << 12)) << kShift;
    t.mark_dirty(past_end);
    CHECK(t.overflowed(), "mark past the tracked range sets the overflow flag");
    CHECK(t.has_dirty(), "overflow is reported as dirty (conservative full scan)");
    CHECK(t.take_overflowed(), "overflow flag readable once");
    CHECK(!t.overflowed(), "overflow flag cleared by take_overflowed");
}

} // namespace

int run_test_gc_card_table_sticky() {
    std::println("=== GC review R2: sticky card table ===");
    ac1_round_trip();
    ac2_summary_invariant_churn();
    ac3_concurrent_mark_not_lost();
    ac4_ranges_use_card_span();
    ac5_overflow_is_conservative();
    std::println("\n=== R2 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_card_table_sticky();
}
#endif
