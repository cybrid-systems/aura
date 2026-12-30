// @category: unit
// @reason: Issue #6349 — node_occupancy_ring per-slot seqlock must serialize
// multi-writer stampers (CAS even->odd), fence the odd marker before payload
// writes and fence payload reads before the closing sequence check. Readers
// must never observe a mixed (node_id, tenant_id) pair or treat an unstable
// slot as an empty/foreign owner.
//
// Lives in tests/core/ per src/core parity.

#include "test_harness.hpp"

#include "core/provenance_tracker.hh"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <latch>
#include <mutex>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

namespace {

using aura::core::provenance::clear_last_stamped_node_for_test;
using aura::core::provenance::existing_stamp_for_node;
using aura::core::provenance::NodeOccupancyRead;
using aura::core::provenance::occupancy_read_state_for_node;
using aura::core::provenance::occupying_stamp_for_node;

constexpr std::uint32_t kSlot = 7;
constexpr int kVariants = 8;

std::uint32_t node_for_variant(int i) noexcept {
    return kSlot + (static_cast<std::uint32_t>(i) * 256u);
}
std::uint64_t tenant_for_node(std::uint32_t node_id) noexcept {
    return 1000ull + static_cast<std::uint64_t>(node_id >> 8) * 37ull;
}

} // namespace

int main() {
    std::println("=== Issue #6349: provenance occupancy ring seqlock ===");
    clear_last_stamped_node_for_test();

    // ── AC1: fail-closed collision / foreign-owner refusal stays intact ──
    {
        const auto a = node_for_variant(1);
        const auto b = node_for_variant(2);
        aura::core::provenance::note_stamped_node(a, 5001);
        CHECK(existing_stamp_for_node(a) == 5001, "AC1: first stainer owns slot");
        aura::core::provenance::note_stamped_node(b, 5002, /*refuse_foreign_owner=*/true);
        CHECK(existing_stamp_for_node(a) == 5001, "AC1: foreign same-slot stamp refused");
        CHECK(existing_stamp_for_node(b) == 0, "AC1: foreign node not recorded");
        aura::core::provenance::note_stamped_node(a, 5003, /*refuse_foreign_owner=*/true);
        CHECK(existing_stamp_for_node(a) == 5001, "AC1: foreign tenant flip refused");
        clear_last_stamped_node_for_test();
    }

    // ── AC2: multi-writer same-slot x multi-reader torn-pair stress ──
    {
        constexpr int kWriterThreads = 4;
        constexpr int kReaderThreads = 4;
        constexpr int kWriterIters = 60000;
        constexpr int kReaderIters = 120000;

        std::atomic<std::uint64_t> bad_pairs{0};
        std::atomic<std::uint64_t> bad_existing{0};
        std::atomic<std::uint64_t> observed{0};
        std::atomic<std::uint64_t> stable_reads{0};
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(kWriterThreads + kReaderThreads));

        auto read_once = [&](int i, int t) {
            const int v = (i + t) % kVariants;
            const auto node = node_for_variant(v);
            const auto occ = occupying_stamp_for_node(node);
            if (occ.node_id == 0) {
                if (occ.tenant_id != 0)
                    bad_pairs.fetch_add(1, std::memory_order_relaxed);
            } else {
                observed.fetch_add(1, std::memory_order_relaxed);
                if (occ.tenant_id != tenant_for_node(occ.node_id))
                    bad_pairs.fetch_add(1, std::memory_order_relaxed);
            }
            const auto existing = existing_stamp_for_node(node);
            if (existing != 0) {
                const auto served = occupancy_read_state_for_node(node);
                if (served == NodeOccupancyRead::Stable)
                    stable_reads.fetch_add(1, std::memory_order_relaxed);
                if (existing != tenant_for_node(node))
                    bad_existing.fetch_add(1, std::memory_order_relaxed);
            }
            return occ.node_id != 0;
        };

        // Continuous writers can briefly leave the slot odd on almost every
        // read, and readers may start before or finish after the writers.
        // Start everyone together, and halfway through the writes give every
        // reader one read while all writers are paused between stamps.
        std::latch start{1};
        std::mutex mu;
        std::condition_variable cv;
        std::atomic<bool> midpoint{false};
        int paused_writers = 0;
        int acknowledged_readers = 0;
        bool aborted = false;
        std::atomic<int> midpoint_reads{0};

        auto wait_for = [&](std::unique_lock<std::mutex>& lock, auto pred) {
            if (!cv.wait_for(lock, std::chrono::seconds(10), [&] { return aborted || pred(); })) {
                aborted = true;
                midpoint.store(true, std::memory_order_release);
                cv.notify_all();
            }
            return !aborted;
        };

        for (int t = 0; t < kWriterThreads; ++t) {
            threads.emplace_back([&, t]() {
                start.wait();
                for (int i = 0; i < kWriterIters; ++i) {
                    if (i == kWriterIters / 2) {
                        std::unique_lock lock(mu);
                        if (++paused_writers == kWriterThreads) {
                            midpoint.store(true, std::memory_order_release);
                            cv.notify_all();
                        }
                        wait_for(lock, [&] { return acknowledged_readers == kReaderThreads; });
                    }
                    const int v = (i + t * 3) % kVariants;
                    const auto node = node_for_variant(v);
                    const auto tenant = tenant_for_node(node);
                    const bool refuse = ((i + t) & 7) == 0;
                    aura::core::provenance::note_stamped_node(node, tenant, refuse);
                }
            });
        }
        for (int t = 0; t < kReaderThreads; ++t) {
            threads.emplace_back([&, t]() {
                start.wait();
                bool handled = false;
                auto acknowledge = [&]() {
                    handled = true;
                    {
                        std::unique_lock lock(mu);
                        if (wait_for(lock,
                                     [&] { return midpoint.load(std::memory_order_acquire); })) {
                            // Writers cannot resume until this reader acknowledges.
                            if (read_once(0, t))
                                midpoint_reads.fetch_add(1, std::memory_order_relaxed);
                        }
                        ++acknowledged_readers;
                    }
                    cv.notify_all();
                };
                for (int i = 0; i < kReaderIters; ++i) {
                    if (!handled && (i & 1023) == 0 && midpoint.load(std::memory_order_acquire))
                        acknowledge();
                    (void)read_once(i, t);
                }
                if (!handled)
                    acknowledge();
            });
        }
        start.count_down();
        for (auto& th : threads)
            th.join();

        std::println("  observed={} stable_reads={} midpoint_reads={} bad_pairs={} bad_existing={}",
                     observed.load(), stable_reads.load(), midpoint_reads.load(), bad_pairs.load(),
                     bad_existing.load());
        CHECK(!aborted, "AC2: writers and readers completed the midpoint handshake");
        CHECK(observed.load() > 0, "AC2: readers observed stamped slots");
        CHECK(midpoint_reads.load() == kReaderThreads,
              "AC2: every reader observed a stamp between writer phases");
        CHECK(bad_pairs.load() == 0, "AC2: no mixed (node_id, tenant_id) pair observed");
        CHECK(bad_existing.load() == 0, "AC2: existing_stamp always matches node tenant");
    }

    clear_last_stamped_node_for_test();
    std::println("test_provenance_occupancy_ring_concurrency: {} passed, {} failed",
                 aura::test::g_passed, aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
