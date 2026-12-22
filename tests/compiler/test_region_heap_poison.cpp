// @category: unit
// @reason: Issue #6130 — Self-managed heap (RegionHeap / PairHeap & CellHeap
//          slabs / RequestArena) ASan manual poison/unpoison verification,
//          dangling-pointer use-after-poison detection under ASan, and
//          zero-overhead non-ASan behavior.

#include "test_harness.hpp"

#include "core/asan_annotations.hh"
#include "core/region_heap.hh"
#include "core/request_arena.hh"
#include "compiler/gc_heap_registry.hh"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.value;

#include "compiler/cell_heap.hh"

namespace {

using aura::compiler::CellHeap;
using aura::compiler::CellSlotId;
using aura::compiler::Pair;
using aura::compiler::PairHeap;
using aura::compiler::types::make_int;
using aura::compiler::types::make_void;
using aura::region_heap::RegionHeap;
using aura::req_arena::RequestArenaFrame;
using aura::test::g_failed;
using aura::test::g_passed;

#if AURA_ASAN_ENABLED
// Fork a child that executes a known dangling-pointer access and verify ASan
// aborts/exits non-zero with "use-after-poison" on stderr.
template <class TriggerFn>
bool expect_asan_use_after_poison(const char* label, TriggerFn&& trigger) {
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0)
        return false;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        (void)::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        trigger();
        ::_exit(0);
    }
    ::close(pipefd[1]);
    std::string stderr_out;
    char buf[512];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n <= 0)
            break;
        stderr_out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    (void)::waitpid(pid, &status, 0);
    const bool died_nonzero =
        (WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status);
    const bool has_uap = stderr_out.find("use-after-poison") != std::string::npos;
    if (!died_nonzero || !has_uap) {
        std::println("  [diag] {} status={} has_uap={} stderr_snippet={}", label, status, has_uap,
                     stderr_out.substr(0, 300));
    }
    return died_nonzero && has_uap;
}
#endif

void test_region_heap_l2_and_l1() {
    std::println("\n--- #6130: RegionHeap L2/L1 poison & unpoison ---");
    RegionHeap heap;

    // L2 single-thread alloc / free / reuse
    auto* p = static_cast<std::uint64_t*>(heap.alloc_direct(64));
    CHECK(p != nullptr, "RegionHeap L2 alloc returns non-null");
    CHECK(!aura::asan::address_is_poisoned(p), "RegionHeap L2 fresh slot is unpoisoned");
    p[0] = 0x1122334455667788ULL;
    p[7] = 0xAABBCCDDEEFF0011ULL;
    heap.free_direct(p, 64);

    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(p),
              "ASan: RegionHeap L2 freed slot head is poisoned");
        CHECK(aura::asan::address_is_poisoned(p + 7),
              "ASan: RegionHeap L2 freed slot tail is poisoned");
    } else {
        CHECK(!aura::asan::address_is_poisoned(p),
              "Non-ASan: address_is_poisoned is constexpr false");
    }

    // Re-allocating reuses the TCache slot and unpoisons it.
    auto* p2 = static_cast<std::uint64_t*>(heap.alloc_direct(64));
    CHECK(p2 != nullptr, "RegionHeap L2 re-alloc succeeds");
    CHECK(!aura::asan::address_is_poisoned(p2), "RegionHeap L2 re-allocated slot is unpoisoned");
    p2[0] = 42;
    p2[7] = 99;
    heap.free_direct(p2, 64);

    // Cross-thread remote free + drain
    auto* remote_p = static_cast<std::uint64_t*>(heap.alloc_direct(64));
    CHECK(remote_p != nullptr, "RegionHeap L2 alloc for cross-thread free");
    remote_p[0] = 123;
    remote_p[7] = 456;
    std::thread t([&heap, remote_p]() { heap.free_direct(remote_p, 64); });
    t.join();
    (void)heap.scavenge_free_regions(/*force_all=*/true);
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(remote_p),
              "ASan: RegionHeap remote-freed slot is poisoned after drain");
    }

    // L1 acquire / release
    auto* reg = heap.acquire_l1_region();
    CHECK(reg != nullptr, "RegionHeap L1 acquire returns non-null");
    CHECK(!aura::asan::address_is_poisoned(reg->base), "RegionHeap L1 acquired region unpoisoned");
    reg->base[0] = 0x5A;
    reg->base[reg->region_bytes - 1] = 0xA5;
    heap.release_l1_region(reg);
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(reg->base),
              "ASan: RegionHeap L1 released region is poisoned");
    }

#if AURA_ASAN_ENABLED
    CHECK(expect_asan_use_after_poison("RegionHeap L2 UAF",
                                       [&heap]() {
                                           auto* slot = static_cast<volatile std::uint64_t*>(
                                               heap.alloc_direct(64));
                                           slot[0] = 1;
                                           heap.free_direct(const_cast<std::uint64_t*>(slot), 64);
                                           (void)slot[0];
                                       }),
          "ASan detects RegionHeap L2 use-after-poison");
    CHECK(expect_asan_use_after_poison("RegionHeap L1 UAF",
                                       [&heap]() {
                                           auto* r = heap.acquire_l1_region();
                                           auto* bytes =
                                               static_cast<volatile std::uint8_t*>(r->base);
                                           bytes[0] = 7;
                                           heap.release_l1_region(r);
                                           (void)bytes[0];
                                       }),
          "ASan detects RegionHeap L1 use-after-poison");
#endif
}

void test_request_arena_poison() {
    std::println("\n--- #6130: RequestArena poison & unpoison ---");
    RequestArenaFrame frame;
    frame.begin(1);

    auto* a = static_cast<std::uint64_t*>(frame.bump_alloc(sizeof(std::uint64_t) * 4, 8));
    CHECK(a != nullptr, "RequestArena bump_alloc succeeds");
    CHECK(!aura::asan::address_is_poisoned(a), "RequestArena fresh bump_alloc is unpoisoned");
    a[0] = 1001;
    a[3] = 1004;

    frame.reset_and_maybe_poison(/*do_poison=*/false);
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(a),
              "ASan: RequestArena reset poisons head_chunk data");
    }

    // Next request reuses head_chunk and unpoisons the new bump range.
    frame.begin(2);
    auto* b = static_cast<std::uint64_t*>(frame.bump_alloc(sizeof(std::uint64_t) * 4, 8));
    CHECK(b != nullptr, "RequestArena reuse bump_alloc succeeds");
    CHECK(!aura::asan::address_is_poisoned(b), "RequestArena reused bump_alloc is unpoisoned");
    b[0] = 2001;
    b[3] = 2004;

    frame.finish_graduation(1);
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(b),
              "ASan: RequestArena finish_graduation poisons head_chunk data");
    }

#if AURA_ASAN_ENABLED
    CHECK(expect_asan_use_after_poison("RequestArena UAF",
                                       []() {
                                           RequestArenaFrame f;
                                           f.begin(99);
                                           auto* ptr = static_cast<volatile std::uint64_t*>(
                                               f.bump_alloc(sizeof(std::uint64_t) * 2, 8));
                                           ptr[0] = 0xCAFE;
                                           f.reset_and_maybe_poison(/*do_poison=*/false);
                                           (void)ptr[0];
                                       }),
          "ASan detects RequestArena use-after-poison");
#endif
}

void test_cell_heap_slab_poison() {
    std::println("\n--- #6130: CellHeap GC-aware slab poison & unpoison ---");
    CellHeap heap;
    heap.push_back(make_int(11));
    heap.push_back(make_int(22));
    heap.push_back(make_int(33));

    auto* blk = heap.block_at_index(0);
    CHECK(blk != nullptr, "CellHeap block 0 allocated");
    CHECK(!aura::asan::address_is_poisoned(&blk->v[1]), "CellHeap live slot is unpoisoned");

    // Reclaim slot 1 via reclaim_unmarked_cells
    std::array<aura::compiler::Mark, 3> seen{aura::compiler::Mark::Old, aura::compiler::Mark::Dead,
                                             aura::compiler::Mark::Old};
    std::vector<std::size_t> reuse;
    (void)heap.reclaim_unmarked_cells(seen.data(), seen.size(), reuse,
                                      [](std::size_t) { return false; });
    CHECK(reuse.size() == 1 && reuse[0] == 1, "CellHeap reclaimed unmarked slot 1");
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(&blk->v[1]),
              "ASan: CellHeap reclaimed slot 1 is poisoned");
        CHECK(!aura::asan::address_is_poisoned(&blk->v[0]),
              "ASan: CellHeap live slot 0 remains unpoisoned");
        CHECK(!aura::asan::address_is_poisoned(&blk->v[2]),
              "ASan: CellHeap live slot 2 remains unpoisoned");
    }

    // Reuse slot 1 via clear_slot_freelist + store_slot
    heap.clear_slot_freelist(1);
    CHECK(!aura::asan::address_is_poisoned(&blk->v[1]),
          "CellHeap slot 1 unpoisoned after clear_slot_freelist");
    CHECK(heap.store_slot(CellSlotId::from_size(1), make_int(222)),
          "CellHeap store_slot succeeds on revived slot 1");

#if AURA_ASAN_ENABLED
    CHECK(expect_asan_use_after_poison("CellHeap slab UAF",
                                       []() {
                                           CellHeap h;
                                           h.push_back(make_int(77));
                                           auto* b = h.block_at_index(0);
                                           auto* raw = &b->v[0];
                                           h.set_slot_freelist(0);
                                           (void)raw->load(std::memory_order_relaxed);
                                       }),
          "ASan detects CellHeap slab use-after-poison");
#endif
}

void test_pair_heap_slab_poison() {
    std::println("\n--- #6130: PairHeap GC-aware slab poison & unpoison ---");
    PairHeap heap;
    heap.push_back(Pair{make_int(1), make_int(2)});
    heap.push_back(Pair{make_int(3), make_int(4)});
    heap.push_back(Pair{make_int(5), make_int(6)});

    auto* blk = heap.block_at_index(0);
    CHECK(blk != nullptr, "PairHeap block 0 allocated");
    CHECK(!aura::asan::address_is_poisoned(&blk->entries[1]), "PairHeap live slot is unpoisoned");

    // Reclaim slot 1 via reclaim_unmarked_pairs
    std::array<aura::compiler::Mark, 3> seen{aura::compiler::Mark::Old, aura::compiler::Mark::Dead,
                                             aura::compiler::Mark::Old};
    std::vector<std::size_t> reuse;
    (void)heap.reclaim_unmarked_pairs(seen.data(), seen.size(), reuse, [](std::size_t) {});
    CHECK(reuse.size() == 1 && reuse[0] == 1, "PairHeap reclaimed unmarked slot 1");
    if constexpr (aura::asan::kEnabled) {
        CHECK(aura::asan::address_is_poisoned(&blk->entries[1]),
              "ASan: PairHeap reclaimed slot 1 is poisoned");
        CHECK(!aura::asan::address_is_poisoned(&blk->entries[0]),
              "ASan: PairHeap live slot 0 remains unpoisoned");
        CHECK(!aura::asan::address_is_poisoned(&blk->entries[2]),
              "ASan: PairHeap live slot 2 remains unpoisoned");
    }

    // Reuse slot 1 via clear_slot_freelist + store_slot
    heap.clear_slot_freelist(1);
    CHECK(!aura::asan::address_is_poisoned(&blk->entries[1]),
          "PairHeap slot 1 unpoisoned after clear_slot_freelist");
    heap[1] = Pair{make_int(30), make_int(40)};
    CHECK(heap.load_car_relaxed(1).val == make_int(30).val,
          "PairHeap store/load succeeds on revived slot 1");

#if AURA_ASAN_ENABLED
    CHECK(expect_asan_use_after_poison("PairHeap slab UAF",
                                       []() {
                                           PairHeap h;
                                           h.push_back(Pair{make_int(10), make_int(20)});
                                           auto* b = h.block_at_index(0);
                                           volatile std::int64_t* raw = &b->entries[0].car.val;
                                           h.set_slot_freelist(0);
                                           (void)*raw;
                                       }),
          "ASan detects PairHeap slab use-after-poison");
#endif
}

void test_non_asan_hot_path_bench() {
    if constexpr (aura::asan::kEnabled)
        return;
    std::println("\n--- #6130: Non-ASan RegionHeap alloc+free hot path timing ---");
    RegionHeap heap;
    constexpr int kIters = 500000;
    std::array<double, 3> samples{};
    for (int s = 0; s < 3; ++s) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            void* p = heap.alloc_direct(64);
            heap.free_direct(p, 64);
        }
        const auto t1 = std::chrono::steady_clock::now();
        samples[s] =
            std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(kIters);
    }
    std::sort(samples.begin(), samples.end());
    std::println("  RegionHeap alloc+free median: {:.2f} ns/op (samples: {:.2f}, {:.2f}, {:.2f})",
                 samples[1], samples[0], samples[1], samples[2]);
    CHECK(samples[1] < 100.0, "Non-ASan RegionHeap alloc+free hot path median < 100 ns/op");
}

} // namespace

int main() {
    test_region_heap_l2_and_l1();
    test_request_arena_poison();
    test_cell_heap_slab_poison();
    test_pair_heap_slab_poison();
    test_non_asan_hot_path_bench();

    std::println("\n=== #6130 test_region_heap_poison: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed == 0 ? 0 : 1;
}
