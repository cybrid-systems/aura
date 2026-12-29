// RegionHeap (#6110) lock-free TCache + cross-thread remote-free chaos test.
//
// Covers:
//   * 8 threads mixing size classes 16B..16KiB plus L3 allocations;
//   * cross-thread "steal" free handoff (allocate on one worker, free on
//     another) so the atomic MPSC remote stack is exercised under contention;
//   * duplicate/live-pointer detection and pattern integrity checks;
//   * L1 acquire/release, large-block free, snapshot counters, scavenge and
//     post-reclaim reuse.
//
// Pure standard library: includes only the header under test, so it runs
// under ASan/TSan without module plumbing.

#include "core/epoch_arena.hh"
#include "core/region_heap.hh"
#include "core/startup_arena.hh"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <print>
#include <random>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

using aura::region_heap::RegionDesc;
using aura::region_heap::RegionHeap;

constexpr std::array<std::size_t, 10> kAllocSizes = {16,  32,   64,   128,  256,
                                                     512, 1024, 4096, 8192, 16384};

struct LiveSet {
    std::mutex mu;
    std::unordered_set<void*> ptrs;
    std::atomic<std::uint64_t> duplicates{0};

    void add(void* p) {
        const std::scoped_lock lock(mu);
        if (!ptrs.insert(p).second)
            duplicates.fetch_add(1, std::memory_order_relaxed);
    }
    void remove(void* p) {
        const std::scoped_lock lock(mu);
        if (ptrs.erase(p) != 1)
            duplicates.fetch_add(1, std::memory_order_relaxed);
    }
};

struct StealQueue {
    std::mutex mu;
    std::deque<std::pair<void*, std::size_t>> items;

    void push(void* p, std::size_t sz) {
        const std::scoped_lock lock(mu);
        items.emplace_back(p, sz);
    }
    bool pop(void*& p, std::size_t& sz) {
        const std::scoped_lock lock(mu);
        if (items.empty())
            return false;
        auto front = items.front();
        items.pop_front();
        p = front.first;
        sz = front.second;
        return true;
    }
};

void write_pattern(void* ptr, std::size_t size, std::uint8_t tag) {
    auto* bytes = static_cast<std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < size; ++i)
        bytes[i] = static_cast<std::uint8_t>(tag + (i & 0x3F));
}

bool check_pattern(const void* ptr, std::size_t size, std::uint8_t tag) {
    const auto* bytes = static_cast<const std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < size; ++i) {
        if (bytes[i] != static_cast<std::uint8_t>(tag + (i & 0x3F)))
            return false;
    }
    return true;
}

bool test_cross_thread_steal_chaos() {
    std::println("--- region_heap: cross-thread alloc/free chaos ---");
    RegionHeap heap;
    constexpr int kThreads = 8;
    constexpr int kIters = 30000;
    LiveSet live;
    std::array<StealQueue, kThreads> steal;
    std::atomic<bool> failed{false};
    std::atomic<std::uint64_t> local_allocs{0};
    std::atomic<std::uint64_t> steals{0};

    std::vector<std::thread> threads;
    for (int tid = 0; tid < kThreads; ++tid) {
        threads.emplace_back([&, tid] {
            std::mt19937 rng(static_cast<unsigned>(0x6110u + tid));
            std::array<std::pair<void*, std::size_t>, 64> held{};
            std::size_t held_n = 0;
            for (int i = 0; i < kIters; ++i) {
                // Drain stolen frees addressed to this worker.
                void* stolen = nullptr;
                std::size_t stolen_sz = 0;
                while (steal[tid].pop(stolen, stolen_sz)) {
                    const auto producer_tag =
                        static_cast<std::uint8_t>(((tid + kThreads - 1) % kThreads) + 1);
                    if (!check_pattern(stolen, std::min<std::size_t>(stolen_sz, 64),
                                       producer_tag)) {
                        failed.store(true);
                        break;
                    }
                    live.remove(stolen);
                    heap.free_sized(stolen, stolen_sz);
                    steals.fetch_add(1, std::memory_order_relaxed);
                }
                // Allocate either a small/medium class or an L3 block.
                const std::size_t sz =
                    (i % 37 == 0) ? (32uz * 1024) : kAllocSizes[rng() % kAllocSizes.size()];
                void* p = heap.alloc_direct(sz, 16);
                if (p == nullptr) {
                    failed.store(true);
                    break;
                }
                live.add(p);
                local_allocs.fetch_add(1, std::memory_order_relaxed);
                write_pattern(p, std::min<std::size_t>(sz, 64), static_cast<std::uint8_t>(tid + 1));
                if (held_n < held.size()) {
                    held[held_n++] = {p, sz};
                } else {
                    // Hand every third allocation to a neighboring worker.
                    if ((i % 3) == 0) {
                        steal[(tid + 1) % kThreads].push(p, sz);
                    } else {
                        live.remove(p);
                        heap.free_sized(p, sz);
                        held_n = 0;
                    }
                }
                // Periodically flush held slots, some locally, some stolen.
                if (held_n == held.size()) {
                    for (std::size_t k = 0; k < held_n; ++k) {
                        void* hp = held[k].first;
                        const std::size_t hz = held[k].second;
                        if ((k + static_cast<std::size_t>(tid)) % 4 == 0) {
                            steal[(tid + 1) % kThreads].push(hp, hz);
                        } else {
                            if (!check_pattern(hp, std::min<std::size_t>(hz, 64),
                                               static_cast<std::uint8_t>(tid + 1))) {
                                failed.store(true);
                            }
                            live.remove(hp);
                            heap.free_sized(hp, hz);
                        }
                    }
                    held_n = 0;
                }
            }
            for (std::size_t k = 0; k < held_n; ++k) {
                live.remove(held[k].first);
                heap.free_sized(held[k].first, held[k].second);
            }
        });
    }
    for (auto& th : threads)
        th.join();

    // Drain any remaining stolen frees to the owning queue or free here.
    for (int tid = 0; tid < kThreads; ++tid) {
        void* p = nullptr;
        std::size_t sz = 0;
        while (steal[tid].pop(p, sz)) {
            live.remove(p);
            heap.free_sized(p, sz);
        }
    }

    std::size_t remaining_live = 0;
    const bool clean_live = [&] {
        const std::scoped_lock lock(live.mu);
        remaining_live = live.ptrs.size();
        return live.ptrs.empty();
    }();
    const auto snap_empty = heap.snapshot();
    if (live.duplicates.load() != 0 || failed.load() || !clean_live) {
        std::println("FAIL: chaos integrity dup={} failed={} leak={} remaining={}",
                     live.duplicates.load(), failed.load(), !clean_live, remaining_live);
        return false;
    }
    if (local_allocs.load() < static_cast<std::uint64_t>(kThreads * kIters) || steals.load() == 0) {
        std::println("FAIL: chaos counters allocs={} steals={}", local_allocs.load(),
                     steals.load());
        return false;
    }
    // At this point all user objects are freed. Scavenge drains remote frees
    // and returns pages; live_bytes must drop to zero.
    (void)heap.scavenge_free_regions(/*force_all=*/true);
    const auto snap = heap.snapshot();
    if (snap.live_bytes != 0 || snap.l3_bytes != 0) {
        std::println("FAIL: post-chaos live_bytes={} l3_before={} l3_after={}", snap.live_bytes,
                     snap_empty.l3_bytes, snap.l3_bytes);
        return false;
    }
    if (snap.returned_bytes == 0) {
        std::println("FAIL: no pages returned after chaos (returned={})", snap.returned_bytes);
        return false;
    }
    std::println("PASS: chaos allocs={} steals={} returned_bytes={} superblocks={}",
                 local_allocs.load(), steals.load(), snap.returned_bytes, snap.superblocks);
    return true;
}

bool test_l1_l2_l3_and_reuse() {
    std::println("--- region_heap: L1/L2/L3 + reclaim reuse ---");
    RegionHeap heap;
    RegionDesc* l1 = heap.acquire_l1_region();
    if (!l1 || l1->base == nullptr || l1->region_bytes == 0) {
        std::println("FAIL: L1 acquire returned null");
        return false;
    }
    l1->base[0] = 0x5A;
    if (l1->base[0] != 0x5A) {
        std::println("FAIL: L1 region not writable");
        return false;
    }
    heap.release_l1_region(l1);
    RegionDesc* l1b = heap.acquire_l1_region();
    if (!l1b) {
        std::println("FAIL: L1 re-acquire failed");
        return false;
    }
    heap.release_l1_region(l1b);

    void* large = heap.alloc_direct(96 * 1024, 16);
    if (!large) {
        std::println("FAIL: L3 alloc failed");
        return false;
    }
    std::memset(large, 0x77, 96 * 1024);
    const auto with_large = heap.snapshot();
    if (with_large.l3_bytes < 96 * 1024 || with_large.regions_l3 != 1) {
        std::println("FAIL: L3 snapshot l3_bytes={} regions_l3={}", with_large.l3_bytes,
                     with_large.regions_l3);
        return false;
    }
    heap.free_sized(large, 96 * 1024);
    const auto without_large = heap.snapshot();
    if (without_large.regions_l3 != 0 || without_large.l3_bytes != 0) {
        std::println("FAIL: L3 free accounting regions={} bytes={}", without_large.regions_l3,
                     without_large.l3_bytes);
        return false;
    }

    // Spike then free: region pages return and a subsequent alloc succeeds.
    std::vector<void*> ptrs;
    ptrs.reserve(4096);
    for (int i = 0; i < 4096; ++i) {
        void* p = heap.alloc_direct(128, 16);
        if (!p) {
            std::println("FAIL: L2 spike alloc failed at {}", i);
            return false;
        }
        ptrs.push_back(p);
    }
    for (void* p : ptrs)
        heap.free_sized(p, 128);
    const auto before_scavenge = heap.snapshot();
    (void)heap.scavenge_free_regions(/*force_all=*/true);
    const auto after = heap.snapshot();
    if (after.live_bytes != 0 || after.returned_bytes == 0) {
        std::println("FAIL: reclaim live={} returned={}", after.live_bytes, after.returned_bytes);
        return false;
    }
    // Issue #6228: force_all must retire empty 2MiB superblocks (warm floor 0).
    if (before_scavenge.superblocks > 1 && after.superblocks >= before_scavenge.superblocks) {
        std::println("FAIL: #6228 empty superblocks not retired before={} after={}",
                     before_scavenge.superblocks, after.superblocks);
        return false;
    }
    void* again = heap.alloc_direct(128, 16);
    if (!again) {
        std::println("FAIL: reuse alloc failed");
        return false;
    }
    heap.free_sized(again, 128);

    // Snapshot must scale into exported PMR resource path too.
    if (heap.snapshot().fragmentation_pct > 100) {
        std::println("FAIL: fragmentation pct invalid");
        return false;
    }
    std::println("PASS: L1/L2/L3 and reclaim reuse returned_bytes={} superblocks {}->{}",
                 after.returned_bytes, before_scavenge.superblocks, after.superblocks);
    return true;
}


bool test_module_epoch_arena() {
    std::println("--- epoch_arena: seal + intrusive refcount + RegionHeap release ---");
    const auto created_before =
        aura::core::g_module_epoch_arenas_created_total.load(std::memory_order_relaxed);
    const auto released_before =
        aura::core::g_module_epoch_arenas_released_total.load(std::memory_order_relaxed);
    {
        aura::core::ModuleEpochArenaPtr arena{aura::core::ModuleEpochArena::create("mod", 7)};
        auto* raw = arena.get();
        if (!raw || raw->epoch() != 7 || raw->sealed() || raw->references() != 1) {
            std::println("FAIL: fresh epoch state epoch={} sealed={} refs={}",
                         raw ? raw->epoch() : 0, raw ? raw->sealed() : false,
                         raw ? raw->references() : 0);
            return false;
        }
        auto* small = reinterpret_cast<std::uint32_t*>(raw->allocate(64, alignof(std::uint64_t)));
        auto* large = static_cast<std::byte*>(raw->allocate(128 * 1024, 64));
        if (!small || !large || (reinterpret_cast<std::uintptr_t>(large) % 64) != 0) {
            std::println("FAIL: epoch arena allocation/alignment");
            return false;
        }
        small[0] = 0x6113;
        large[0] = std::byte{0x5a};
        if (!raw->sealed_span(small, 1).empty()) {
            std::println("FAIL: unsealed arena exposed spans");
            return false;
        }
        raw->seal();
        if (!raw->sealed()) {
            std::println("FAIL: seal did not latch");
            return false;
        }
        const auto small_span = raw->sealed_span(small, 1);
        const auto large_span = raw->sealed_span(large, 128 * 1024);
        if (small_span.empty() || small_span[0] != 0x6113 || large_span.size() != 128 * 1024 ||
            large_span[0] != std::byte{0x5a}) {
            std::println("FAIL: sealed span content/size");
            return false;
        }
        if (raw->sealed_span(
                   static_cast<const std::uint32_t*>(static_cast<const void*>(&created_before)), 1)
                .size() != 0) {
            std::println("FAIL: sealed span accepted foreign pointer");
            return false;
        }
        if (raw->allocate(16, 16) != nullptr) {
            std::println("FAIL: sealed arena accepted builder allocation");
            return false;
        }
        auto snapshot = aura::core::ModuleEpochArenaPtr::retain_borrowed(raw);
        if (raw->references() != 2) {
            std::println("FAIL: retain count={}", raw->references());
            return false;
        }
        const auto stats = raw->stats();
        if (stats.blocks < 1 || stats.capacity_bytes < 128 * 1024 ||
            stats.used_bytes < 128 * 1024 || stats.allocations != 2 || !stats.sealed) {
            std::println("FAIL: stats blocks={} cap={} used={} allocs={} sealed={}", stats.blocks,
                         stats.capacity_bytes, stats.used_bytes, stats.allocations, stats.sealed);
            return false;
        }
        snapshot = {};
        if (raw->references() != 1) {
            std::println("FAIL: snapshot release refs={}", raw->references());
            return false;
        }
        const auto freed_before_drop = raw->freed_bytes();
        (void)freed_before_drop;
    }
    if (aura::core::g_module_epoch_arenas_created_total.load(std::memory_order_relaxed) !=
            created_before + 1 ||
        aura::core::g_module_epoch_arenas_released_total.load(std::memory_order_relaxed) !=
            released_before + 1) {
        std::println(
            "FAIL: arena create/release counters created={} released={}",
            aura::core::g_module_epoch_arenas_created_total.load(std::memory_order_relaxed),
            aura::core::g_module_epoch_arenas_released_total.load(std::memory_order_relaxed));
        return false;
    }
    std::println("PASS: ModuleEpochArena seal/spans/refcount/RegionHeap release");
    return true;
}

bool test_startup_bump_arena() {
    const auto promos_before =
        aura::core::g_startup_arena_promotions_total.load(std::memory_order_relaxed);
    const auto freed_before =
        aura::core::g_startup_arena_freed_bytes_total.load(std::memory_order_relaxed);
    aura::core::begin_startup_phase();
    if (!aura::core::startup_phase_active()) {
        std::println("FAIL: startup phase flag did not activate");
        return false;
    }
    {
        aura::core::StartupBumpArena arena;
        arena.begin_phase();
        auto* record = arena.create<aura::core::StartupModuleRecord>();
        if (record == nullptr) {
            std::println("FAIL: StartupBumpArena create returned null");
            return false;
        }
        record->module_epoch = 42;
        record->source_bytes = 4096;
        auto* payload = static_cast<std::byte*>(arena.allocate(1024, 64));
        if (payload == nullptr || (reinterpret_cast<std::uintptr_t>(payload) % 64) != 0) {
            std::println("FAIL: StartupBumpArena aligned allocation");
            return false;
        }
        std::memset(payload, 0x5a, 1024);
        arena.seal_and_promote();
        const auto stats = arena.stats();
        if (!stats.sealed || !stats.persistent || stats.allocations != 2 ||
            stats.used_bytes < 1024 ||
            aura::core::g_startup_arena_promotions_total.load(std::memory_order_relaxed) !=
                promos_before + 1) {
            std::println("FAIL: StartupBumpArena stats use={} allocs={} sealed={} persistent={}",
                         stats.used_bytes, stats.allocations, stats.sealed, stats.persistent);
            return false;
        }
        if (arena.allocate(16, 8) != nullptr) {
            std::println("FAIL: sealed StartupBumpArena accepted allocation");
            return false;
        }
        arena.note_retired(sizeof(aura::core::StartupModuleRecord));
        const auto retired = arena.stats();
        if (retired.retired_records != 1 || retired.retired_bytes == 0) {
            std::println("FAIL: StartupBumpArena retired accounting");
            return false;
        }
    }
    aura::core::end_startup_phase();
    if (aura::core::startup_phase_active()) {
        std::println("FAIL: startup phase flag did not clear");
        return false;
    }
    const auto freed_after =
        aura::core::g_startup_arena_freed_bytes_total.load(std::memory_order_relaxed);
    if (freed_after <= freed_before) {
        std::println("FAIL: StartupBumpArena RegionHeap blocks were not released");
        return false;
    }
    std::println("PASS: StartupBumpArena bump/seal/promote/retire RegionHeap release");
    return true;
}
} // namespace


bool test_multiworker_compact_partial_reuse() {
    std::println("--- #6340: 24-worker partial reuse and bounded large-class TCache ---");
    aura::region_heap::RegionHeap heap;
    if (heap.region_bytes() != 64uz * 1024) {
        std::println("FAIL: #6340 default region_bytes={} expected 65536", heap.region_bytes());
        return false;
    }
    constexpr int kWorkers = 24;
    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    std::atomic<bool> failed{false};
    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&]() {
            std::vector<void*> ptrs;
            ptrs.reserve(8);
            for (int r = 0; r < 4; ++r) {
                void* p4k = heap.alloc(4096);
                void* p16k = heap.alloc(16384);
                void* p64 = heap.alloc(64);
                if (!p4k || !p16k || !p64) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
                ptrs.push_back(p4k);
                ptrs.push_back(p16k);
                heap.free_sized(p64, 64);
            }
            for (std::size_t i = 0; i < ptrs.size(); i += 2) {
                heap.free_sized(ptrs[i], 4096);
                heap.free_sized(ptrs[i + 1], 16384);
            }
        });
    }
    for (auto& t : workers)
        t.join();
    if (failed.load()) {
        std::println("FAIL: #6340 allocation failure");
        return false;
    }
    (void)heap.scavenge_free_regions(/*force_all=*/true);
    const auto snap = heap.snapshot();
    if (snap.superblocks > 4 || snap.committed_bytes > 4uz * 1024 * 1024) {
        std::println("FAIL: #6340 superblocks={} committed={} (expected <=4 sb, <=4MiB)",
                     snap.superblocks, snap.committed_bytes);
        return false;
    }
    std::println("PASS: #6340 24-worker compact superblocks={} committed={}", snap.superblocks,
                 snap.committed_bytes);
    return true;
}

int main() {
    if (!test_multiworker_compact_partial_reuse())
        return 1;
    const bool ok = test_cross_thread_steal_chaos() && test_l1_l2_l3_and_reuse() &&
                    test_module_epoch_arena() && test_startup_bump_arena();
    return ok ? 0 : 1;
}
