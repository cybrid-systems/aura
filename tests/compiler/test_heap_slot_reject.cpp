// @category: unit
// @reason: Review 2026-12-10 — heap slot reject accounting. The typed slot
// surface is fail-closed: an out-of-range id or an unallocated block makes
// store_* return false and the read side return void. Correct, but every
// caller discards the result, so a rejected write was a silent lost update
// that only surfaced later as a wrong value. Counting now happens at the heap
// choke point (slot_index.hh) so the loss is observable at the query surface.
//
// PairHeap / CellHeap and the typed slot ids stay module-internal, so the
// branches are reached through the exported probes in evaluator.ixx.
//
//   AC1: a pair store to an out-of-range id is refused and counted
//   AC2: a pair store into an in-range but unallocated block is refused + counted
//   AC3: cell store_slot and Ref::operator= (cells_[i] = v) are refused + counted
//   AC4: read rejects are counted separately from writes
//   AC5: a live store bumps no counter and the value lands
//   AC6: query:type-incremental-fidelity-stats exposes both totals + wired flag
#include "test_harness.hpp"

#include <cstddef>
#include <cstdint>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::heap_slot_load_rejected_total;
using aura::compiler::heap_slot_probe_cell_read;
using aura::compiler::heap_slot_probe_cell_store;
using aura::compiler::heap_slot_probe_cell_write;
using aura::compiler::heap_slot_probe_pair_read;
using aura::compiler::heap_slot_probe_pair_store;
using aura::compiler::heap_slot_store_rejected_total;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

// pair_heap.hh: kMaxBlocks = 8192, kBlockShift = 12.
constexpr std::size_t kPairIdSpaceEnd = std::size_t{8192} * 4096;   // one past the last id
constexpr std::size_t kPairUnallocated = std::size_t{3} * 4096 + 7; // in range, no block
// cell_heap.hh: kMaxBlocks = 4096, kBlockShift = 12.
constexpr std::size_t kCellIdSpaceEnd = std::size_t{4096} * 4096;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

int run_test_heap_slot_reject() {
    // ── AC1: pair store, id past the end of the id space ──
    {
        const auto before = heap_slot_store_rejected_total();
        CHECK(!heap_slot_probe_pair_store(kPairIdSpaceEnd),
              "AC1: a pair store past the id space is refused");
        CHECK(heap_slot_store_rejected_total() == before + 1,
              std::format("AC1: the refusal is counted (got {} new)",
                          heap_slot_store_rejected_total() - before));
    }

    // ── AC2: pair store, in-range id whose block was never allocated ──
    {
        const auto before = heap_slot_store_rejected_total();
        CHECK(kPairUnallocated < kPairIdSpaceEnd, "AC2: the probe id is inside the id space");
        CHECK(!heap_slot_probe_pair_store(kPairUnallocated),
              "AC2: a pair store into an unallocated block is refused");
        CHECK(heap_slot_store_rejected_total() == before + 1,
              "AC2: the unallocated-block refusal is counted");
    }

    // ── AC3: cell faces — typed store_slot and Ref::operator= ──
    {
        const auto before = heap_slot_store_rejected_total();
        CHECK(!heap_slot_probe_cell_store(kCellIdSpaceEnd),
              "AC3: a cell store past the id space is refused");
        CHECK(!heap_slot_probe_cell_write(kCellIdSpaceEnd),
              "AC3: cells_[i] = v on a dead slot writes nothing");
        CHECK(heap_slot_store_rejected_total() == before + 2,
              std::format("AC3: both cell paths are counted (got {} new)",
                          heap_slot_store_rejected_total() - before));
    }

    // ── AC4: read rejects counted apart from writes ──
    {
        const auto load_before = heap_slot_load_rejected_total();
        const auto store_before = heap_slot_store_rejected_total();
        CHECK(!heap_slot_probe_pair_read(kPairIdSpaceEnd),
              "AC4: a rejected pair read yields void, not heap memory");
        CHECK(heap_slot_probe_cell_read(kCellIdSpaceEnd) == -1,
              "AC4: a rejected cell read yields void");
        CHECK(heap_slot_load_rejected_total() == load_before + 2,
              "AC4: both read refusals are counted");
        CHECK(heap_slot_store_rejected_total() == store_before,
              "AC4: read refusals do not touch the write counter");
    }

    // ── AC5: a live store is not counted, and lands ──
    {
        const auto before = heap_slot_store_rejected_total();
        CHECK(heap_slot_probe_pair_store(0), "AC5: the live pair slot accepts the store");
        CHECK(heap_slot_probe_cell_store(0), "AC5: the live cell accepts the store");
        CHECK(heap_slot_probe_cell_write(0), "AC5: cells_[0] = v lands");
        CHECK(heap_slot_store_rejected_total() == before,
              std::format("AC5: successful stores bump nothing (got {} new)",
                          heap_slot_store_rejected_total() - before));
    }

    // ── AC6: both totals reach the agent query surface ──
    {
        CompilerService cs;
        CHECK(cs.eval("(+ 1 1)").has_value(), "AC6: the engine evaluates");
        const auto store_key = href(cs, "heap-slot-store-rejected-total");
        const auto load_key = href(cs, "heap-slot-load-rejected-total");
        CHECK(store_key >= 0, "AC6: heap-slot-store-rejected-total is on the query store");
        CHECK(load_key >= 0, "AC6: heap-slot-load-rejected-total is on the query store");
        CHECK(static_cast<std::uint64_t>(store_key) == heap_slot_store_rejected_total(),
              std::format("AC6: the query value is the SSOT ({} vs {})", store_key,
                          heap_slot_store_rejected_total()));
        CHECK(static_cast<std::uint64_t>(load_key) == heap_slot_load_rejected_total(),
              "AC6: the load total is the same value the counters hold");
        CHECK(href(cs, "heap-slot-reject-wired") == 1, "AC6: the wired flag reads back");
    }

    std::println("\n=== heap slot reject accounting: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_heap_slot_reject();
}
#endif
