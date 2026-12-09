// @category: unit
// @reason: GC review R3/R4 (2026-12-09) — work-packet capacity is a checked
//          entry point, and the incremental collector's phase graph is an
//          explicit, testable table instead of the order of assignments.
//
//   AC1: try_push fills exactly kCapacity, then reports false (no overrun)
//   AC2: push() keeps the same count/items semantics below capacity
//   AC3: phase legality table (Idle/RootScan/Marking/Remark/Sweeping)
//   AC4: phase counters are exposed and no violation was observed
//   AC5: bounded-sweep stage table (forward-only, Pairs restarts a cycle)

#include "test_harness.hpp"

#include <cstddef>
#include <cstdint>
#include <print>

#include "compiler/gc_work_packet.hh"

extern "C" std::uint64_t aura_gc_phase_transitions_total() noexcept;
extern "C" std::uint64_t aura_gc_phase_violations_total() noexcept;
extern "C" bool aura_gc_phase_move_legal(std::uint8_t from, std::uint8_t to) noexcept;
extern "C" std::uint64_t aura_gc_sweep_stage_violations_total() noexcept;
extern "C" bool aura_gc_sweep_stage_move_legal(std::uint8_t from, std::uint8_t to) noexcept;

namespace {

using aura::compiler::gc_packets::Kernel;
using aura::compiler::gc_packets::WorkPacket;
using aura::test::g_failed;
using aura::test::g_passed;

static void ac1_try_push_capacity() {
    std::println("\n--- AC1: try_push stops exactly at kCapacity ---");
    WorkPacket pkt;
    CHECK(pkt.empty(), "fresh packet empty");
    CHECK(!pkt.full(), "fresh packet not full");
    for (std::size_t i = 0; i < WorkPacket::kCapacity; ++i) {
        CHECK(pkt.try_push(static_cast<std::int64_t>(i)), "push below capacity");
        CHECK(!pkt.full() || i + 1 == WorkPacket::kCapacity, "full only at the end");
    }
    CHECK(pkt.full(), "full at kCapacity");
    CHECK(pkt.count == WorkPacket::kCapacity, "count == kCapacity");
    CHECK(!pkt.try_push(12345), "push past capacity is rejected");
    CHECK(pkt.count == WorkPacket::kCapacity, "count did not overrun");
    CHECK(pkt.items[0] == 0, "first item intact");
    CHECK(pkt.items[WorkPacket::kCapacity - 1] ==
              static_cast<std::int64_t>(WorkPacket::kCapacity - 1),
          "last item intact");
    pkt.clear();
    CHECK(pkt.empty() && pkt.try_push(7) && pkt.items[0] == 7, "clear then reuse");
}

static void ac2_push_below_capacity() {
    std::println("\n--- AC2: push() below capacity ---");
    WorkPacket pkt;
    pkt.push(11);
    pkt.push(22);
    CHECK(pkt.count == 2, "two items");
    CHECK(pkt.items[0] == 11 && pkt.items[1] == 22, "items in order");
    CHECK(pkt.kernel == Kernel::MarkSpan, "default kernel is MarkSpan");
}

static void ac3_phase_table() {
    std::println("\n--- AC3: incremental GC phase table ---");
    // 0 Idle, 1 RootScan, 2 Marking, 3 Remark, 4 Sweeping.
    CHECK(aura_gc_phase_move_legal(0, 1), "Idle -> RootScan");
    CHECK(aura_gc_phase_move_legal(0, 2), "Idle -> Marking (unchunked roots)");
    CHECK(aura_gc_phase_move_legal(1, 2), "RootScan -> Marking");
    CHECK(aura_gc_phase_move_legal(2, 3), "Marking -> Remark");
    CHECK(aura_gc_phase_move_legal(3, 4), "Remark -> Sweeping");
    CHECK(aura_gc_phase_move_legal(4, 0), "Sweeping -> Idle");
    CHECK(aura_gc_phase_move_legal(2, 0), "Marking -> Idle (abort)");
    CHECK(aura_gc_phase_move_legal(0, 0), "Idle -> Idle (abort with no cycle running)");
    CHECK(aura_gc_phase_move_legal(4, 4), "Sweeping -> Sweeping (idempotent re-entry)");
    CHECK(!aura_gc_phase_move_legal(0, 4), "Idle -> Sweeping rejected");
    CHECK(!aura_gc_phase_move_legal(2, 4), "Marking -> Sweeping rejected");
    CHECK(!aura_gc_phase_move_legal(4, 2), "Sweeping -> Marking rejected");
    CHECK(!aura_gc_phase_move_legal(6, 0), "out-of-range from rejected");
    CHECK(!aura_gc_phase_move_legal(0, 9), "out-of-range to rejected");
}

// 0 Pairs, 1 Strings, 2 Vectors, 3 Cells, 4 Hashes, 5 Floats, 6 Finalize.
static void ac5_sweep_stage_table() {
    std::println("\n--- AC5: bounded-sweep stage table ---");
    CHECK(aura_gc_sweep_stage_move_legal(0, 1), "Pairs -> Strings");
    CHECK(aura_gc_sweep_stage_move_legal(1, 2), "Strings -> Vectors");
    CHECK(aura_gc_sweep_stage_move_legal(5, 6), "Floats -> Finalize");
    CHECK(aura_gc_sweep_stage_move_legal(4, 6), "skipping an empty stage is legal");
    CHECK(aura_gc_sweep_stage_move_legal(6, 0), "Finalize -> Pairs restarts a cycle");
    CHECK(aura_gc_sweep_stage_move_legal(3, 3), "Cells -> Cells (idempotent re-entry)");
    CHECK(!aura_gc_sweep_stage_move_legal(2, 1), "backwards stage rejected");
    CHECK(!aura_gc_sweep_stage_move_legal(6, 3), "restart to a middle stage rejected");
    CHECK(!aura_gc_sweep_stage_move_legal(0, 7), "out-of-range stage rejected");
    CHECK(aura_gc_sweep_stage_violations_total() == 0,
          "no sweep stage violation observed in this process");
}

static void ac4_phase_counters() {
    std::println("\n--- AC4: phase counters ---");
    const std::uint64_t transitions = aura_gc_phase_transitions_total();
    const std::uint64_t violations = aura_gc_phase_violations_total();
    std::println("  transitions={} violations={}", transitions, violations);
    CHECK(violations == 0, "no illegal phase transition observed in this process");
}

} // namespace

int run_test_gc_phase_contracts() {
    std::println("=== GC review R3/R4: packet capacity + phase graph ===");
    ac1_try_push_capacity();
    ac2_push_below_capacity();
    ac3_phase_table();
    ac5_sweep_stage_table();
    ac4_phase_counters();
    std::println("\n=== R3/R4 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_phase_contracts();
}
#endif
