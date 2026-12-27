#pragma once

// Issue #5740 / #6290 / #6293: Work Packet abstraction (OOPSLA'25 Work Packets
// / Green Tea chunked marking) shared across parallel mark workers and
// incremental assist.
//
// Each packet holds up to 256 work items with a kernel tag so mark / root /
// sweep work can be distributed across bounded worker threads on large heaps
// (>= 64K live roots/edges) while staying zero-overhead on small heaps.
// MarkBlock (#6290) encodes a contiguous slab/block scan unit instead of a
// single object pointer, matching Green Tea's page-oriented queueing.

#include <array>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace aura::compiler::gc_packets {

enum class Kernel : std::uint8_t {
    MarkSpan = 0,
    DrainSatb = 1,
    SweepChunk = 2,
    ReclaimArena = 3,
    MarkBlock = 4, // #6290: scan one heap block / slab unit
    RootChunk = 5, // #6293: root-scan chunk (fiber range / provider slice)
};

// MarkBlock / SweepChunk item encoding: [63:56]=heap_family, [55:0]=block_index.
inline constexpr std::uint64_t kBlockFamilyShift = 56;
inline constexpr std::uint64_t kBlockIndexMask = (1ull << kBlockFamilyShift) - 1ull;
// Pair heap block granularity used by sticky young-block / minor sweep paths.
inline constexpr std::uint32_t kDefaultBlockShift = 6; // 64 slots per block
// Prefer MarkBlock packing once a root/edge batch reaches this size.
inline constexpr std::size_t kMarkBlockPreferThreshold = 4096;

[[nodiscard]] inline std::int64_t encode_block_item(std::uint8_t family,
                                                    std::uint64_t block_index) noexcept {
    contract_assert(block_index <= kBlockIndexMask);
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(family) << kBlockFamilyShift) |
                                     (block_index & kBlockIndexMask));
}

[[nodiscard]] inline std::uint8_t decode_block_family(std::int64_t item) noexcept {
    return static_cast<std::uint8_t>(static_cast<std::uint64_t>(item) >> kBlockFamilyShift);
}

[[nodiscard]] inline std::uint64_t decode_block_index(std::int64_t item) noexcept {
    return static_cast<std::uint64_t>(item) & kBlockIndexMask;
}

[[nodiscard]] inline std::uint64_t
slot_to_block(std::uint64_t slot_index, std::uint32_t block_shift = kDefaultBlockShift) noexcept {
    return slot_index >> block_shift;
}

[[nodiscard]] inline bool prefer_mark_block(std::size_t pending_items) noexcept {
    return pending_items >= kMarkBlockPreferThreshold;
}

// Review R3 (2026-12-09): the scheduling Constraint enum was never read —
// the collector decides STW vs mutator-assist before it enqueues, and a
// packet is never re-scheduled across that boundary. Dead safety metadata is
// worse than none (it reads like an enforced rule), so it is gone; the kernel
// tag stays because it is the one piece the worker checks.
struct WorkPacket {
    static constexpr std::size_t kCapacity = 256;

    std::array<std::int64_t, kCapacity> items{};
    std::uint16_t count = 0;
    Kernel kernel = Kernel::MarkSpan;

    [[nodiscard]] bool empty() const noexcept { return count == 0; }
    [[nodiscard]] bool full() const noexcept { return count >= kCapacity; }

    // Review R3: every call site used to push and then ask full(), so a
    // forgotten check wrote past items[] (and count is a uint16_t, so it
    // kept counting). The checked entry point returns false instead.
    [[nodiscard]] bool try_push(std::int64_t raw_word) noexcept {
        if (count >= kCapacity) [[unlikely]]
            return false;
        items[count++] = raw_word;
        return true;
    }

    // For callers that flush as soon as the packet fills: the contract is the
    // invariant, the branch keeps a no-contract build from writing past end.
    void push(std::int64_t raw_word) noexcept {
        contract_assert(count < kCapacity);
        if (count >= kCapacity) [[unlikely]]
            return;
        items[count++] = raw_word;
    }

    void clear() noexcept { count = 0; }
};

class WorkPacketQueue {
public:
    void push(WorkPacket&& pkt) {
        const std::scoped_lock lock(queue_mu_);
        packets_.push_back(std::move(pkt));
        approx_size_.store(packets_.size(), std::memory_order_release);
    }

    bool try_pop(WorkPacket& out_pkt) {
        if (approx_size_.load(std::memory_order_acquire) == 0)
            return false;
        const std::scoped_lock lock(queue_mu_);
        if (packets_.empty()) {
            approx_size_.store(0, std::memory_order_release);
            return false;
        }
        out_pkt = std::move(packets_.back());
        packets_.pop_back();
        approx_size_.store(packets_.size(), std::memory_order_release);
        return true;
    }

    [[nodiscard]] std::size_t approx_size() const noexcept {
        return approx_size_.load(std::memory_order_acquire);
    }

private:
    std::mutex queue_mu_;
    std::vector<WorkPacket> packets_;
    std::atomic<std::size_t> approx_size_{0};
};

// Fold sorted unique slot indices into MarkBlock packets (one item per distinct
// block). Returns number of distinct blocks enqueued. Small inputs leave the
// queue untouched and return 0 so callers keep MarkSpan (#6290).
template <typename SlotRange>
std::size_t enqueue_mark_blocks_from_slots(WorkPacketQueue& queue, SlotRange&& sorted_slots,
                                           std::uint8_t family,
                                           std::uint32_t block_shift = kDefaultBlockShift) {
    std::size_t count = 0;
    for (const auto slot : sorted_slots)
        ++count;
    if (!prefer_mark_block(count))
        return 0;

    WorkPacket pkt;
    pkt.kernel = Kernel::MarkBlock;
    std::uint64_t prev_block = ~0ull;
    std::size_t blocks = 0;
    for (const auto slot : sorted_slots) {
        const std::uint64_t block = slot_to_block(static_cast<std::uint64_t>(slot), block_shift);
        if (block == prev_block)
            continue;
        prev_block = block;
        if (pkt.full()) {
            queue.push(WorkPacket(pkt));
            pkt.clear();
            pkt.kernel = Kernel::MarkBlock;
        }
        (void)pkt.try_push(encode_block_item(family, block));
        ++blocks;
    }
    if (!pkt.empty())
        queue.push(WorkPacket(pkt));
    return blocks;
}

// #6290 metrics: MarkBlock batches built / grey pair slots folded into them,
// and grey slots handed back to the serial work list on a slice deadline.
inline std::atomic<std::uint64_t>& mark_block_packets_counter() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}
inline std::atomic<std::uint64_t>& mark_block_slots_counter() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}
inline std::atomic<std::uint64_t>& mark_block_spill_slots_counter() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

// Pair raw word for a slot index (RefPair == 0, ref low tag 1).
inline constexpr std::int64_t kPairRawTag = 1;

[[nodiscard]] inline std::int64_t pair_slot_raw_word(std::uint64_t slot) noexcept {
    return static_cast<std::int64_t>((slot << 6) | static_cast<std::uint64_t>(kPairRawTag));
}

// Fold grey pair slot indices into MarkBlock packets, flushing every
// `blocks_per_packet` distinct blocks so several workers can share the batch.
// `sorted_slots` must be sorted ascending. Returns distinct blocks enqueued;
// small inputs leave the queue untouched and return 0 (caller keeps MarkSpan).
inline std::size_t enqueue_mark_blocks_chunked(WorkPacketQueue& queue,
                                               std::span<const std::uint64_t> sorted_slots,
                                               std::uint8_t family, std::size_t blocks_per_packet,
                                               std::uint32_t block_shift = kDefaultBlockShift) {
    if (!prefer_mark_block(sorted_slots.size()))
        return 0;
    const std::size_t per_pkt =
        std::clamp<std::size_t>(blocks_per_packet, 1, WorkPacket::kCapacity);
    WorkPacket pkt;
    pkt.kernel = Kernel::MarkBlock;
    std::uint64_t prev_block = ~0ull;
    std::size_t blocks = 0;
    std::size_t grey_slots = 0;
    for (const auto slot : sorted_slots) {
        ++grey_slots;
        const std::uint64_t block = slot_to_block(slot, block_shift);
        if (block == prev_block)
            continue;
        prev_block = block;
        if (pkt.count >= per_pkt) {
            queue.push(WorkPacket(pkt));
            pkt.clear();
            pkt.kernel = Kernel::MarkBlock;
        }
        (void)pkt.try_push(encode_block_item(family, block));
        ++blocks;
    }
    if (!pkt.empty())
        queue.push(WorkPacket(pkt));
    mark_block_packets_counter().fetch_add(blocks == 0 ? 0 : 1, std::memory_order_relaxed);
    mark_block_slots_counter().fetch_add(grey_slots, std::memory_order_relaxed);
    return blocks;
}

// Timeout spill (#6290): append every grey slot in [from_slot, to_slot) back to
// `out` as pair raw words so the serial mark list finishes them. Returns the
// number of slots spilled.
inline std::size_t spill_grey_slots(std::span<const std::uint8_t> grey, std::uint64_t from_slot,
                                    std::uint64_t to_slot, std::vector<std::int64_t>& out) {
    const std::uint64_t end = std::min<std::uint64_t>(to_slot, grey.size());
    std::size_t spilled = 0;
    for (std::uint64_t slot = from_slot; slot < end; ++slot) {
        if (grey[slot] != 0) {
            out.push_back(pair_slot_raw_word(slot));
            ++spilled;
        }
    }
    mark_block_spill_slots_counter().fetch_add(spilled, std::memory_order_relaxed);
    return spilled;
}

// #6293: pack a large id list (fiber env frames / root providers) into
// RootChunk packets of up to WorkPacket::kCapacity ids. Small lists return 0
// packets and leave `out` untouched so the caller keeps its direct cursor.
inline std::size_t pack_root_chunks(std::span<const std::uint64_t> ids,
                                    std::vector<WorkPacket>& out) {
    if (ids.size() < kMarkBlockPreferThreshold)
        return 0;
    std::size_t packets = 0;
    WorkPacket pkt;
    pkt.kernel = Kernel::RootChunk;
    for (const auto id : ids) {
        (void)pkt.try_push(static_cast<std::int64_t>(id));
        if (pkt.full()) {
            out.push_back(pkt);
            ++packets;
            pkt.clear();
            pkt.kernel = Kernel::RootChunk;
        }
    }
    if (!pkt.empty()) {
        out.push_back(pkt);
        ++packets;
    }
    return packets;
}

// #6293: describe one sweep chunk [start, end) of `family` as a SweepChunk
// packet. Ranges below the packet threshold stay on the direct cursor and
// return false.
inline bool make_sweep_chunk_packet(std::uint8_t family, std::uint64_t start, std::uint64_t end,
                                    WorkPacket& out) noexcept {
    if (end <= start || end - start < kMarkBlockPreferThreshold)
        return false;
    out.clear();
    out.kernel = Kernel::SweepChunk;
    (void)out.try_push(encode_block_item(family, start));
    (void)out.try_push(encode_block_item(family, end));
    return true;
}

// Execute `worker_fn(WorkPacket&, WorkPacketQueue&)` across `num_workers`
// threads until all packets in `queue` and all newly spawned packets complete.
template <typename WorkerFn>
std::uint64_t run_parallel_packets(WorkPacketQueue& queue, std::size_t num_workers,
                                   WorkerFn&& worker_fn) {
    if (num_workers <= 1 || queue.approx_size() <= 1) {
        std::uint64_t processed = 0;
        WorkPacket pkt;
        while (queue.try_pop(pkt)) {
            worker_fn(pkt, queue);
            ++processed;
        }
        return processed;
    }
    const std::size_t capped_workers = std::min<std::size_t>(num_workers, 4);
    std::atomic<std::size_t> active_workers{0};
    std::atomic<std::uint64_t> processed_total{0};
    auto loop_body = [&]() {
        std::uint64_t local_done = 0;
        WorkPacket pkt;
        while (true) {
            if (queue.try_pop(pkt)) {
                active_workers.fetch_add(1, std::memory_order_acq_rel);
                worker_fn(pkt, queue);
                ++local_done;
                active_workers.fetch_sub(1, std::memory_order_acq_rel);
                continue;
            }
            if (active_workers.load(std::memory_order_acquire) == 0 && queue.approx_size() == 0)
                break;
            std::this_thread::yield();
        }
        processed_total.fetch_add(local_done, std::memory_order_relaxed);
    };
    std::vector<std::thread> helpers;
    helpers.reserve(capped_workers - 1);
    for (std::size_t worker_idx = 1; worker_idx < capped_workers; ++worker_idx)
        helpers.emplace_back(loop_body);
    loop_body();
    for (auto& helper : helpers) {
        if (helper.joinable())
            helper.join();
    }
    return processed_total.load(std::memory_order_relaxed);
}

} // namespace aura::compiler::gc_packets
