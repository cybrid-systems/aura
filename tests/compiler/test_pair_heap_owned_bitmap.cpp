// @category: unit
// @reason: Issue #6272 — incremental GC shading scanned PairHeap::for_each_owned
//          over every allocated slab on every sweep slice (O(blocks^2) with
//          high-water empty owner blocks). Track non-empty owner blocks with a
//          bitmap, shade arena-pair strings only in the active string sweep
//          stage, and keep #5790 arena-pair string retention intact.

#include "test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <print>
#include <string>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::PairHeap;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_string;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;
namespace types = aura::compiler::types;

constexpr std::size_t kHighWaterBlocks = 256;
constexpr std::uint64_t kHighWaterStaleOwner = 77;
constexpr std::uint64_t kOwnerSetTag = 11;
constexpr std::uint64_t kOwnerRawTag = 12;
constexpr std::uint64_t kOwnerRangeTag = 13;
constexpr int kWalkIterations = 8000;
constexpr std::int64_t kWalkBudgetMs = 3000;
constexpr std::size_t kLiveSpinePairs = 500'000;
constexpr std::size_t kActiveArenaPairs = 200'000;
constexpr std::size_t kStringPadding = 200'000;
constexpr int kMaxSweepSteps = 200'000;
constexpr std::uint64_t kSweepBudgetUs = 100;
constexpr std::int64_t kSweepBudgetLimitMs = 30000;
constexpr std::int64_t kArenaCdr = 42;

void make_live_spine(Evaluator& ev, std::size_t count, std::vector<EvalValue>& roots) {
    roots.clear();
    roots.push_back(make_void());
    for (std::size_t i = 0; i < count; ++i) {
        const auto id = ev.mint_pair(make_int(static_cast<std::int64_t>(i)), roots[0], false);
        roots[0] = make_pair(id);
    }
}

// Unit: bitmap marks every nonzero-owner write path, clears stale high-water
// bits after an empty scan, and makes repeated for_each_owned calls cheap.
void test_owned_bitmap_tracks_blocks_and_skips_empty_scans() {
    std::println("\n--- #6272 AC1: PairHeap owner bitmap + empty-block scan clearing ---");
    PairHeap heap;
    const std::size_t high_total = kHighWaterBlocks * PairHeap::kBlockSize;
    heap.reserve(high_total);
    CHECK(heap.capacity() >= high_total, "6272: high-water pair blocks reserved");

    // Simulate request-arena exits that cleared owners through set_owner(0):
    // the owner bits are zero, but block bits may still be armed until a scan
    // proves the block empty.
    for (std::size_t block = 0; block < kHighWaterBlocks; ++block) {
        const auto slot = block * PairHeap::kBlockSize;
        heap.set_owner(slot, kHighWaterStaleOwner);
        heap.set_owner(slot, 0);
    }

    // Active owners: set_owner, set_range, and the TLAB raw write through
    // ensure_block_for (which must arm the block bit itself).
    heap.set_owner(0, kOwnerSetTag);
    const std::size_t raw_slot = (kHighWaterBlocks - 1) * PairHeap::kBlockSize + 3;
    auto* raw_owners = heap.ensure_block_for(raw_slot);
    CHECK(raw_owners != nullptr, "6272: ensure_block_for returns owner storage");
    if (raw_owners != nullptr)
        raw_owners[raw_slot & PairHeap::kBlockMask].store(kOwnerRawTag, std::memory_order_relaxed);
    const std::size_t range_start = (kHighWaterBlocks / 2) * PairHeap::kBlockSize + 5;
    heap.set_range(range_start, 3, kOwnerRangeTag);

    std::size_t seen = 0;
    bool saw_set = false;
    bool saw_raw = false;
    std::size_t saw_range = 0;
    heap.for_each_owned([&](std::size_t idx, std::uint64_t owner) {
        ++seen;
        if (idx == 0 && owner == kOwnerSetTag)
            saw_set = true;
        if (idx == raw_slot && owner == kOwnerRawTag)
            saw_raw = true;
        if (idx >= range_start && idx < range_start + 3 && owner == kOwnerRangeTag)
            ++saw_range;
    });
    CHECK(seen == 5, "6272: bitmap scan sees exactly active owners");
    CHECK(saw_set, "6272: set_owner path armed its block");
    CHECK(saw_raw, "6272: ensure_block_for raw TLAB owner path armed its block");
    CHECK(saw_range == 3, "6272: set_range armed its block");

    // The first scan above must have cleared the high-water empty blocks.
    // Repeated walks should only touch the three active blocks; without the
    // bitmap this loop would rescan every allocated slab every time.
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t calls = 0;
    for (int i = 0; i < kWalkIterations; ++i) {
        heap.for_each_owned([&](std::size_t, std::uint64_t) { ++calls; });
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(calls == static_cast<std::size_t>(kWalkIterations) * 5,
          "6272: repeated bitmap walks preserve all active owners");
    CHECK(elapsed_ms < kWalkBudgetMs, "6272: repeated walks skip cleared high-water blocks");

    // clear_owners_from clears bits for fully truncated tail blocks while
    // preserving owners below the keep boundary.
    heap.clear_owners_from(range_start);
    std::size_t remaining = 0;
    heap.for_each_owned([&](std::size_t idx, std::uint64_t owner) {
        if (idx < range_start && owner == kOwnerSetTag)
            ++remaining;
    });
    CHECK(remaining == 1, "6272: clear_owners_from keeps prefix owner and clears tail bits");

    heap.clear_owners();
    std::size_t after_clear = 0;
    heap.for_each_owned([&](std::size_t, std::uint64_t) { ++after_clear; });
    CHECK(after_clear == 0, "6272: clear_owners clears owners and bitmap bits");
}

// Integration: many active arena-owned pairs + an incremental Strings sweep
// spanning multiple slices. The first Strings slice shades the current owned
// set once; later slices must only walk newly owned pairs instead of
// rescanning every owned slot. Both a pre-existing arena-pair string and a
// string referenced by a pair minted after the first shade must survive (#5790).
void test_incremental_sweep_retains_arena_pair_string() {
    std::println("\n--- #6272 AC2: incremental Shading + active arena pairs ---");
    const auto start = std::chrono::steady_clock::now();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.inc_gc_abort();

    std::vector<EvalValue> roots;
    make_live_spine(ev, kLiveSpinePairs, roots);
    const Evaluator::TwVecPin pin(roots);
    // One unreachable slot freed during the Pairs sweep. The post-shade mint
    // below should reuse this old id (< cursor), exercising the reused-slot
    // pending list in addition to the fresh [cursor, size) range.
    (void)ev.mint_pair(make_int(1), make_int(2), false);

    // Padding strings keep the Strings stage split across many slices even
    // when the active owned-pair set is large.
    for (std::size_t i = 0; i < kStringPadding; ++i)
        (void)ev.push_string_heap(std::string("owned-bitmap-padding-") + std::to_string(i));
    const std::string kExpectedOld = "owned-bitmap-arena-shared-old";
    const std::string kExpectedNew = "owned-bitmap-arena-shared-new";
    const auto old_string_idx = static_cast<std::size_t>(ev.push_string_heap(kExpectedOld));
    const auto new_string_idx = static_cast<std::size_t>(ev.push_string_heap(kExpectedNew));
    CHECK(old_string_idx < ev.string_heap_mut().size(), "6272: old shared string minted");
    CHECK(new_string_idx < ev.string_heap_mut().size(), "6272: new shared string minted");
    CHECK(!ev.string_heap_mut().slot_is_free(old_string_idx), "6272: old string starts live");
    CHECK(!ev.string_heap_mut().slot_is_free(new_string_idx), "6272: new string starts live");

    // Many live arena-owned pairs are present before the cycle so every
    // Strings slice would be expensive under a full owned-pair rescan.
    auto* frame = ev.enter_request_arena();
    CHECK(frame != nullptr, "6272: request arena entered before cycle");
    std::size_t old_pid = 0;
    if (frame != nullptr) {
        for (std::size_t i = 0; i < kActiveArenaPairs; ++i)
            (void)ev.mint_pair(make_int(static_cast<std::int64_t>(i)), make_int(0), false);
        old_pid = ev.mint_pair(make_string(old_string_idx), make_int(kArenaCdr), false);
        CHECK(ev.arena_owner_for_pair(old_pid) == frame->id,
              "6272: old arena pair owned by active request frame");
    }

    const auto cycles_before = ev.inc_gc_cycles_total();
    const auto full_before = ev.arena_pair_full_shade_calls_for_test();
    bool first_shade_seen = false;
    for (int guard = 0; guard < kMaxSweepSteps; ++guard) {
        (void)ev.reclaim_tw_step_incremental(-1, kSweepBudgetUs);
        if (ev.arena_pair_full_shade_calls_for_test() > full_before) {
            first_shade_seen = true;
            break;
        }
        if (ev.inc_gc_cycles_total() != cycles_before)
            break;
    }
    CHECK(first_shade_seen, "6272: Strings sweep reached its first shade");
    CHECK(ev.inc_gc_active_probe(), "6272: cycle still active after first Strings shade");

    // Mint a new arena pair after the first Strings shade. It is in the new
    // pair range and its shared string is not arena-owned; the incremental
    // pass must shade it before the string sweep reaches its slot.
    std::size_t new_pid = 0;
    if (frame != nullptr && first_shade_seen && ev.inc_gc_active_probe()) {
        new_pid = ev.mint_pair(make_string(new_string_idx), make_int(kArenaCdr), false);
        CHECK(ev.arena_owner_for_pair(new_pid) == frame->id,
              "6272: new arena pair minted after first Strings shade");
        CHECK(new_pid < old_pid, "6272: post-shade mint reused an old swept pair slot");
    }

    if (first_shade_seen) {
        for (int guard = 0; guard < kMaxSweepSteps && ev.inc_gc_cycles_total() == cycles_before;
             ++guard)
            (void)ev.reclaim_tw_step_incremental(-1, kSweepBudgetUs);
        CHECK(ev.inc_gc_cycles_total() > cycles_before, "6272: incremental sweep completed");
        CHECK(ev.arena_pair_full_shade_calls_for_test() - full_before == 1,
              "6272: owned-pair shading ran once, not once per Strings slice");
        CHECK(!ev.string_heap_mut().slot_is_free(old_string_idx),
              "6272: pre-existing arena pair's shared string survived (#5790)");
        CHECK(ev.string_at(old_string_idx) == kExpectedOld, "6272: old shaded string intact");
        if (new_pid != 0) {
            CHECK(!ev.string_heap_mut().slot_is_free(new_string_idx),
                  "6272: post-shade arena pair's shared string survived (#5790)");
            CHECK(ev.string_at(new_string_idx) == kExpectedNew, "6272: new shaded string intact");
            CHECK(ev.arena_owner_for_pair(new_pid) == frame->id,
                  "6272: new arena pair retained across sweep");
        }
        if (old_pid != 0)
            CHECK(ev.arena_owner_for_pair(old_pid) == frame->id,
                  "6272: old arena pair retained across sweep");
    }

    if (frame != nullptr)
        (void)ev.exit_request_arena(frame, make_void());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    CHECK(elapsed_ms < kSweepBudgetLimitMs,
          "6272: incremental sweep with many owned pairs completed without hang");
}

} // namespace

int main() {
    test_owned_bitmap_tracks_blocks_and_skips_empty_scans();
    test_incremental_sweep_retains_arena_pair_string();
    std::println("\n=== #6272 test_pair_heap_owned_bitmap: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
