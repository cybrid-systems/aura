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
        std::atomic<bool> done{false};
        std::vector<std::thread> threads;
        threads.reserve(static_cast<std::size_t>(kWriterThreads + kReaderThreads));

        for (int t = 0; t < kWriterThreads; ++t) {
            threads.emplace_back([t, &bad_pairs]() {
                for (int i = 0; i < kWriterIters; ++i) {
                    const int v = (i + t * 3) % kVariants;
                    const auto node = node_for_variant(v);
                    const auto tenant = tenant_for_node(node);
                    const bool refuse = ((i + t) & 7) == 0;
                    aura::core::provenance::note_stamped_node(node, tenant, refuse);
                }
            });
        }
        for (int t = 0; t < kReaderThreads; ++t) {
            threads.emplace_back([t, &bad_pairs, &bad_existing, &observed, &stable_reads, &done]() {
                for (int i = 0; i < kReaderIters; ++i) {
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
                }
                (void)done;
            });
        }
        for (auto& th : threads)
            th.join();

        std::println("  observed={} stable_reads={} bad_pairs={} bad_existing={}", observed.load(),
                     stable_reads.load(), bad_pairs.load(), bad_existing.load());
        CHECK(observed.load() > 0, "AC2: readers observed stamped slots");
        CHECK(bad_pairs.load() == 0, "AC2: no mixed (node_id, tenant_id) pair observed");
        CHECK(bad_existing.load() == 0, "AC2: existing_stamp always matches node tenant");
    }

    clear_last_stamped_node_for_test();
    std::println("test_provenance_occupancy_ring_concurrency: {} passed, {} failed",
                 aura::test::g_passed, aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
