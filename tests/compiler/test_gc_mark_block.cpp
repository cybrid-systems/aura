// @category: unit
// @reason: Issue #6290 — Green Tea-style MarkBlock encoding and enqueue folding.

#include "test_harness.hpp"

#include "compiler/gc_work_packet.hh"

#include <cstdint>
#include <print>
#include <span>
#include <vector>

namespace {

using aura::compiler::gc_packets::decode_block_family;
using aura::compiler::gc_packets::decode_block_index;
using aura::compiler::gc_packets::encode_block_item;
using aura::compiler::gc_packets::enqueue_mark_blocks_from_slots;
using aura::compiler::gc_packets::kDefaultBlockShift;
using aura::compiler::gc_packets::Kernel;
using aura::compiler::gc_packets::kMarkBlockPreferThreshold;
using aura::compiler::gc_packets::prefer_mark_block;
using aura::compiler::gc_packets::slot_to_block;
using aura::compiler::gc_packets::WorkPacket;
using aura::compiler::gc_packets::WorkPacketQueue;
using aura::test::g_failed;
using aura::test::g_passed;

void ac_encode_decode() {
    std::println("\n--- encode/decode MarkBlock items ---");
    const auto item = encode_block_item(3, 0x12345);
    CHECK(decode_block_family(item) == 3, "family round-trips");
    CHECK(decode_block_index(item) == 0x12345, "block index round-trips");
    CHECK(slot_to_block(127, 6) == 1, "slot 127 -> block 1 with shift 6");
    CHECK(slot_to_block(64, 6) == 1, "slot 64 -> block 1");
    CHECK(slot_to_block(63, 6) == 0, "slot 63 -> block 0");
}

void ac_small_input_skips_mark_block() {
    std::println("\n--- small inputs keep MarkSpan path ---");
    CHECK(!prefer_mark_block(16), "16 < threshold");
    CHECK(prefer_mark_block(kMarkBlockPreferThreshold), "threshold prefers MarkBlock");
    WorkPacketQueue queue;
    std::vector<std::uint64_t> slots;
    for (std::uint64_t i = 0; i < 100; ++i)
        slots.push_back(i);
    const auto blocks = enqueue_mark_blocks_from_slots(queue, slots, /*family=*/0);
    CHECK(blocks == 0, "small batch returns 0 blocks");
    CHECK(queue.approx_size() == 0, "small batch does not enqueue");
}

void ac_large_input_folds_blocks() {
    std::println("\n--- large inputs fold into MarkBlock packets ---");
    WorkPacketQueue queue;
    std::vector<std::uint64_t> slots;
    slots.reserve(kMarkBlockPreferThreshold + 64);
    // 4096+ slots spanning consecutive blocks (shift 6 => 64 slots/block).
    for (std::uint64_t i = 0; i < kMarkBlockPreferThreshold + 64; ++i)
        slots.push_back(i);
    // Duplicate slots inside an already-seen block must collapse (keep sorted).
    slots.insert(slots.begin() + 10, 10);
    slots.insert(slots.begin() + 11, 11);

    const auto expected_blocks =
        slot_to_block(kMarkBlockPreferThreshold + 63, kDefaultBlockShift) + 1;
    const auto blocks = enqueue_mark_blocks_from_slots(queue, slots, /*family=*/1);
    CHECK(blocks == expected_blocks, "distinct block count matches");
    CHECK(queue.approx_size() >= 1, "at least one MarkBlock packet enqueued");

    WorkPacket pkt;
    CHECK(queue.try_pop(pkt), "pop first packet");
    CHECK(pkt.kernel == Kernel::MarkBlock, "kernel is MarkBlock");
    CHECK(pkt.count > 0, "packet non-empty");
    CHECK(decode_block_family(pkt.items[0]) == 1, "family preserved in packet");
    CHECK(decode_block_index(pkt.items[0]) == 0, "first block index is 0");
}

void ac_chunked_blocks_and_timeout_spill() {
    std::println("\n--- chunked MarkBlock packets + timeout spill (#6290) ---");
    aura::compiler::gc_packets::WorkPacketQueue queue;
    std::vector<std::uint64_t> slots;
    for (std::uint64_t i = 0; i < kMarkBlockPreferThreshold + 64; ++i)
        slots.push_back(i);
    const auto blocks = aura::compiler::gc_packets::enqueue_mark_blocks_chunked(
        queue, slots, /*family=*/0, /*blocks_per_packet=*/16);
    CHECK(blocks == slot_to_block(kMarkBlockPreferThreshold + 63, kDefaultBlockShift) + 1,
          "chunked fold keeps distinct block count");
    CHECK(queue.approx_size() >= 2, "chunked fold yields several packets for workers");
    WorkPacket pkt;
    CHECK(queue.try_pop(pkt) && pkt.kernel == Kernel::MarkBlock && pkt.count <= 16,
          "each chunked packet is MarkBlock within blocks_per_packet");

    aura::compiler::gc_packets::WorkPacketQueue small;
    std::vector<std::uint64_t> few(100, 0);
    CHECK(aura::compiler::gc_packets::enqueue_mark_blocks_chunked(small, few, 0, 16) == 0 &&
              small.approx_size() == 0,
          "small batch stays on MarkSpan");

    // Grey slots 2, 5, 70; a deadline spill of block 0 returns 2 and 5 only.
    std::vector<std::uint8_t> grey(128, 0);
    grey[2] = 1;
    grey[5] = 1;
    grey[70] = 1;
    std::vector<std::int64_t> spill;
    const auto n0 = aura::compiler::gc_packets::spill_grey_slots(grey, 0, 64, spill);
    CHECK(n0 == 2 && spill.size() == 2, "block 0 spill returns its two grey slots");
    CHECK(spill[0] == aura::compiler::gc_packets::pair_slot_raw_word(2) &&
              spill[1] == aura::compiler::gc_packets::pair_slot_raw_word(5),
          "spilled items are pair raw words");
    const auto n1 = aura::compiler::gc_packets::spill_grey_slots(grey, 3, 64, spill);
    CHECK(n1 == 1, "partial block spill resumes from the unfinished slot");
    const auto n2 = aura::compiler::gc_packets::spill_grey_slots(grey, 64, 4096, spill);
    CHECK(n2 == 1, "spill clamps to the grey bitmap size");
}

void ac_root_chunk_and_sweep_packets() {
    std::println("\n--- RootChunk packing / SweepChunk descriptor (#6293) ---");
    std::vector<std::uint64_t> small_ids(100);
    for (std::uint64_t i = 0; i < small_ids.size(); ++i)
        small_ids[i] = i;
    std::vector<WorkPacket> packets;
    CHECK(aura::compiler::gc_packets::pack_root_chunks(small_ids, packets) == 0 && packets.empty(),
          "small root set builds no packet");
    std::vector<std::uint64_t> ids(kMarkBlockPreferThreshold + 10);
    for (std::uint64_t i = 0; i < ids.size(); ++i)
        ids[i] = i + 1;
    const auto n = aura::compiler::gc_packets::pack_root_chunks(ids, packets);
    std::size_t total = 0;
    bool ordered = true;
    std::uint64_t expect = 1;
    for (const auto& rp : packets) {
        ordered = ordered && rp.kernel == Kernel::RootChunk;
        for (std::uint16_t i = 0; i < rp.count; ++i)
            ordered = ordered && static_cast<std::uint64_t>(rp.items[i]) == expect++;
        total += rp.count;
    }
    CHECK(n == packets.size() && n == (ids.size() + 255) / 256, "root chunks split at capacity");
    CHECK(total == ids.size() && ordered, "root chunk packets cover every id in order");

    WorkPacket sweep;
    CHECK(!aura::compiler::gc_packets::make_sweep_chunk_packet(0, 0, 512, sweep),
          "small sweep range stays on direct cursor");
    CHECK(aura::compiler::gc_packets::make_sweep_chunk_packet(0, 8192, 16384, sweep),
          "large sweep chunk becomes SweepChunk packet");
    CHECK(sweep.kernel == Kernel::SweepChunk && sweep.count == 2, "SweepChunk descriptor shape");
    CHECK(decode_block_index(sweep.items[0]) == 8192 && decode_block_index(sweep.items[1]) == 16384,
          "SweepChunk range round-trips");
}

void ac_root_chunk_and_sweep_kernel_tags() {
    std::println("\n--- RootChunk / SweepChunk kernel tags (#6293) ---");
    WorkPacket root;
    root.kernel = Kernel::RootChunk;
    CHECK(root.try_push(encode_block_item(0, 7)), "RootChunk accepts encoded range");
    WorkPacket sweep;
    sweep.kernel = Kernel::SweepChunk;
    CHECK(sweep.try_push(encode_block_item(2, 9)), "SweepChunk accepts encoded chunk");
    CHECK(root.kernel == Kernel::RootChunk, "RootChunk tag stable");
    CHECK(sweep.kernel == Kernel::SweepChunk, "SweepChunk tag stable");
}

} // namespace

int run_test_gc_mark_block() {
    std::println("=== Issue #6290/#6293: MarkBlock / work-packet kernels ===");
    ac_encode_decode();
    ac_small_input_skips_mark_block();
    ac_large_input_folds_blocks();
    ac_chunked_blocks_and_timeout_spill();
    ac_root_chunk_and_sweep_packets();
    ac_root_chunk_and_sweep_kernel_tags();
    std::println("=== Passed: {}, Failed: {} ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_mark_block();
}
#endif
