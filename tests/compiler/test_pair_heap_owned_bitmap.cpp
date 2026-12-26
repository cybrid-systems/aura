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
constexpr int kMaxSweepSteps = 200'000;
constexpr std::uint64_t kSweepBudgetUs = 200;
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

// Integration: high-water owner blocks + incremental sweep while an active
// request arena holds a pair naming a shared interned string. The string is
// only reachable through the arena pair (minted after mark), so shading the
// pair's car/cdr during the string sweep must retain it (#5790).
void test_incremental_sweep_retains_arena_pair_string() {
    std::println("\n--- #6272 AC2: incremental sweep retains arena-pair shared string ---");
    const auto start = std::chrono::steady_clock::now();
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.inc_gc_abort();

    std::vector<EvalValue> roots;
    make_live_spine(ev, kLiveSpinePairs, roots);
    const Evaluator::TwVecPin pin(roots);

    auto& pairs = ev.pairs();
    const std::size_t first_high_block =
        (pairs.capacity() + PairHeap::kBlockSize - 1) / PairHeap::kBlockSize;
    const std::size_t high_total = (first_high_block + kHighWaterBlocks) * PairHeap::kBlockSize;
    pairs.reserve(high_total);
    for (std::size_t block = 0; block < kHighWaterBlocks; ++block) {
        const std::size_t slot = (first_high_block + block) * PairHeap::kBlockSize;
        pairs.set_owner(slot, kHighWaterStaleOwner);
        pairs.set_owner(slot, 0);
    }

    const std::string kExpected = "owned-bitmap-arena-shared-string";
    const auto string_idx = static_cast<std::size_t>(ev.push_string_heap(kExpected));
    CHECK(string_idx < ev.string_heap_mut().size(), "6272: shared string minted before cycle");
    CHECK(!ev.string_heap_mut().slot_is_free(string_idx), "6272: shared string starts live");

    const auto cycles_before = ev.inc_gc_cycles_total();
    bool reached_sweeping = false;
    for (int guard = 0; guard < kMaxSweepSteps; ++guard) {
        (void)ev.reclaim_tw_step_incremental(-1, kSweepBudgetUs);
        if (ev.inc_gc_phase_probe() == 4u) { // Phase::Sweeping
            reached_sweeping = true;
            break;
        }
        if (ev.inc_gc_cycles_total() != cycles_before)
            break;
    }
    CHECK(reached_sweeping, "6272: incremental cycle reached Sweeping");

    // Mint the arena pair after root marking, while the sweep is active. Its
    // shared string is not arena-owned and is not in the marked root graph;
    // only shade_arena_pair_strings can keep it alive through the string sweep.
    auto* frame = ev.enter_request_arena();
    CHECK(frame != nullptr, "6272: request arena entered during sweep");
    EvalValue arena_pair = make_void();
    if (frame != nullptr) {
        const auto pid = ev.mint_pair(make_string(string_idx), make_int(kArenaCdr), false);
        arena_pair = make_pair(pid);
        CHECK(ev.arena_owner_for_pair(pid) == frame->id,
              "6272: arena pair minted under active request frame");
    }

    if (reached_sweeping) {
        for (int guard = 0; guard < kMaxSweepSteps && ev.inc_gc_cycles_total() == cycles_before;
             ++guard)
            (void)ev.reclaim_tw_step_incremental(-1, kSweepBudgetUs);
        CHECK(ev.inc_gc_cycles_total() > cycles_before, "6272: incremental sweep completed");
        CHECK(!ev.string_heap_mut().slot_is_free(string_idx),
              "6272: arena pair's shared string survived string sweep (#5790)");
        CHECK(ev.string_at(string_idx) == kExpected, "6272: shaded string contents intact");
        if (frame != nullptr) {
            const auto pid = static_cast<std::size_t>(types::as_pair_idx(arena_pair));
            CHECK(ev.arena_owner_for_pair(pid) == frame->id,
                  "6272: arena pair retained across sweep");
        }
    }

    if (frame != nullptr)
        (void)ev.exit_request_arena(frame, make_void());
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    CHECK(elapsed_ms < kSweepBudgetLimitMs,
          "6272: high-water incremental sweep completed without hang");
}

} // namespace

int main() {
    test_owned_bitmap_tracks_blocks_and_skips_empty_scans();
    test_incremental_sweep_retains_arena_pair_string();
    std::println("\n=== #6272 test_pair_heap_owned_bitmap: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
