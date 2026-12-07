#pragma once

// Issue #5740: Work Packet abstraction (OOPSLA'25 Work Packets / Green Tea
// chunked marking) shared across parallel mark workers and incremental assist.
//
// Each packet holds up to 256 tagged EvalValue work items with a kernel tag
// and scheduling constraint bitmask so mark work can be distributed across
// bounded worker threads on large heaps (>= 64K live roots/edges) while
// staying zero-overhead on small heaps.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace aura::compiler::gc_packets {

enum class Kernel : std::uint8_t {
    MarkSpan = 0,
    DrainSatb = 1,
    SweepChunk = 2,
    ReclaimArena = 3,
};

enum class Constraint : std::uint8_t {
    AnyWorker = 0,
    StwOnly = 1,
    MutatorAssist = 2,
};

struct WorkPacket {
    static constexpr std::size_t kCapacity = 256;

    std::array<std::int64_t, kCapacity> items{};
    std::uint16_t count = 0;
    Kernel kernel = Kernel::MarkSpan;
    Constraint constraint = Constraint::AnyWorker;

    [[nodiscard]] bool empty() const noexcept { return count == 0; }
    [[nodiscard]] bool full() const noexcept { return count >= kCapacity; }
    void push(std::int64_t raw_word) noexcept { items[count++] = raw_word; }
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
