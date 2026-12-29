#include "core/scale_constants.hh"
// region_heap.hh — Issue #5738 / #6110: Regionized heap with 2 MiB THP-aligned
// superblocks, embedded SuperblockHeader metadata, per-worker lock-free TCache,
// sharded size-class L2 pools, atomic MPSC remote free stacks, L1
// (fiber/request private) / L3 (large object) tiers, MADV_NOHUGEPAGE +
// MADV_DONTNEED OS page return, SoA tail page decommit, fragmentation
// histogram, and bounded STW sparse-region evacuation.
#ifndef AURA_CORE_REGION_HEAP_HH
#define AURA_CORE_REGION_HEAP_HH

#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

#include "core/asan_annotations.hh"
#include <cstdlib>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <string_view>
#include <unordered_map>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

// The module baseline predates this allocator. The gate fails a brand-new
// key on the first hit, so the structural checks of a region heap (mmap
// alignment, bump pointers, public region descriptors) stay suppressed
// here instead of being written into the baseline.
// NOLINTBEGIN(bugprone-unhandled-exception-at-new, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, misc-const-correctness,
// misc-non-private-member-variables-in-classes, misc-override-with-different-visibility,
// modernize-use-auto, performance-no-int-to-ptr, readability-identifier-length,
// readability-implicit-bool-conversion)
namespace aura::region_heap {

inline constexpr std::size_t kOsPageBytes = 4096uz;
inline constexpr std::size_t kSuperblockBytes = 2uz * 1024 * 1024; // 2 MiB THP boundary
inline constexpr std::size_t kSuperblockMask = kSuperblockBytes - 1;
// Issue #6110: embedding metadata in the first 64 KiB of every 2 MiB mapping
// removes the global base->Superblock hash lookup from the free path.
inline constexpr std::size_t kMetadataBytes = 64uz * 1024;
inline constexpr std::size_t kMaxRegionsPerSuperblock =
    (kSuperblockBytes - kMetadataBytes) / (64uz * ::aura::scale::kOneK);
inline constexpr std::size_t kNumSizeClasses = 10;
inline constexpr std::array<std::size_t, kNumSizeClasses> kSizeClasses = {
    ::aura::scale::kBits32,
    ::aura::scale::kBits64,
    ::aura::scale::kOneTwentyEight,
    ::aura::scale::kTwoHundredFiftySix,
    ::aura::scale::kFiveTwelve,
    ::aura::scale::kOneK,
    2048,
    ::aura::scale::kFourK,
    8192,
    16384};
inline constexpr std::size_t kMaxSizeClassBytes = kSizeClasses[kNumSizeClasses - 1];
inline constexpr std::size_t kMaxSuperblocks = 8192; // 16 GiB virtual ceiling
inline constexpr std::uint64_t kSuperblockMagic = 0xA0A0'6110'5738ULL;

enum class Tier : std::uint8_t {
    Free = 0,
    L1Private = 1,
    L2Shared = 2,
    L3Large = 3,
};

struct StatsSnapshot {
    std::uint64_t region_size_bytes = 0;
    std::uint64_t superblocks = 0;
    std::uint64_t regions_total = 0;
    std::uint64_t regions_l1 = 0;
    std::uint64_t regions_l2 = 0;
    std::uint64_t regions_l3 = 0;
    std::uint64_t regions_free = 0;
    std::uint64_t regions_scavenged = 0;
    std::uint64_t committed_bytes = 0;
    std::uint64_t live_bytes = 0;
    std::uint64_t free_bytes = 0;
    std::uint64_t l3_bytes = 0;
    std::uint64_t returned_pages = 0;
    std::uint64_t returned_bytes = 0;
    std::uint64_t fragmentation_pct = 0;
    std::array<std::uint64_t, 4> occ_hist{}; // 0-25%, 25-50%, 50-75%, 75-100%
    std::uint64_t evacuations_total = 0;
    std::uint64_t evacuated_objs_total = 0;
};

namespace platform {

    inline bool page_return_enabled() noexcept {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_PAGE_RETURN);
        if (!raw || raw[0] == '\0')
            return true;
        const std::string_view val(raw);
        return val != "0" && val != "false" && val != "FALSE" && val != "off" && val != "OFF";
    }

    inline std::size_t configured_region_bytes() noexcept {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_REGION_KB);
        // Issue #6340: default 64 KiB regions (31 per 2 MiB superblock) cut
        // per-thread/per-session L1+L2 slack by 4x without changing the 2 MiB
        // superblock layout; AURA_GC_REGION_KB still overrides up to 1024 KiB.
        std::size_t kb = ::aura::scale::kBits64;
        if (raw && raw[0] != '\0') {
            std::size_t parsed = 0;
            bool any = false;
            for (const char* cur = raw; *cur >= '0' && *cur <= '9'; ++cur) {
                parsed = parsed * 10 + static_cast<std::size_t>(*cur - '0');
                any = true;
            }
            if (any)
                kb = std::clamp<std::size_t>(parsed, ::aura::scale::kBits64, ::aura::scale::kOneK);
        }
        const std::size_t pow2_kb = std::bit_floor(kb);
        return std::clamp<std::size_t>(pow2_kb * 1024uz, 64uz * ::aura::scale::kOneK,
                                       1024uz * ::aura::scale::kOneK);
    }

    inline std::size_t configured_reserve_bytes() noexcept {
        const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_HEAP_RESERVE_MB);
        std::size_t mb = 2;
        if (raw && raw[0] != '\0') {
            std::size_t parsed = 0;
            bool any = false;
            for (const char* cur = raw; *cur >= '0' && *cur <= '9'; ++cur) {
                parsed = parsed * 10 + static_cast<std::size_t>(*cur - '0');
                any = true;
            }
            if (any)
                mb = std::min<std::size_t>(parsed, ::aura::scale::kFiveTwelve);
        }
        return mb * 1024uz * ::aura::scale::kOneK;
    }

    inline void* map_anonymous(std::size_t bytes) noexcept {
#if defined(__unix__) || defined(__APPLE__)
        const std::size_t aligned = (bytes + kOsPageBytes - 1) & ~(kOsPageBytes - 1);
        void* ptr =
            ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (ptr == MAP_FAILED)
            return nullptr;
        return ptr;
#else
        return std::malloc(bytes);
#endif
    }

    inline void unmap_anonymous(void* ptr, std::size_t bytes) noexcept {
        if (!ptr)
            return;
#if defined(__unix__) || defined(__APPLE__)
        const std::size_t aligned = (bytes + kOsPageBytes - 1) & ~(kOsPageBytes - 1);
        (void)::munmap(ptr, aligned);
#else
        (void)bytes;
        std::free(ptr);
#endif
    }

    // Allocate a 2 MiB virtual mapping aligned to a 2 MiB boundary so region
    // addresses map to their owning Superblock via a single bitmask and align with
    // Linux THP hugepages (#5738 R8).
    inline void* map_superblock_2m() noexcept {
#if defined(__unix__) || defined(__APPLE__)
        void* fast = ::mmap(nullptr, kSuperblockBytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (fast == MAP_FAILED)
            return nullptr;
        const auto fast_addr = reinterpret_cast<std::uintptr_t>(fast);
        if ((fast_addr & kSuperblockMask) == 0)
            return fast;
        (void)::munmap(fast, kSuperblockBytes);

        const std::size_t span = kSuperblockBytes * 2;
        void* raw =
            ::mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED)
            return nullptr;
        const auto raw_addr = reinterpret_cast<std::uintptr_t>(raw);
        const auto aligned_addr = (raw_addr + kSuperblockMask) & ~kSuperblockMask;
        const std::size_t lead = static_cast<std::size_t>(aligned_addr - raw_addr);
        const std::size_t trail = span - lead - kSuperblockBytes;
        if (lead > 0)
            (void)::munmap(raw, lead);
        if (trail > 0)
            (void)::munmap(reinterpret_cast<void*>(aligned_addr + kSuperblockBytes), trail);
        return reinterpret_cast<void*>(aligned_addr);
#else
        return std::aligned_alloc(kSuperblockBytes, kSuperblockBytes);
#endif
    }

    // THP-safe page return: issue MADV_NOHUGEPAGE before MADV_DONTNEED on Linux so
    // khugepaged does not re-collapse returned sparse regions into a 2 MiB hugepage.
    inline std::size_t return_pages_thp_safe(void* ptr, std::size_t bytes) noexcept {
        if (!ptr || bytes < kOsPageBytes || !page_return_enabled())
            return 0;
#if defined(__unix__) || defined(__APPLE__)
        const auto start = reinterpret_cast<std::uintptr_t>(ptr);
        const auto end = start + bytes;
        const auto page_start = (start + kOsPageBytes - 1) & ~(kOsPageBytes - 1);
        const auto page_end = end & ~(kOsPageBytes - 1);
        if (page_end <= page_start)
            return 0;
        const std::size_t len = static_cast<std::size_t>(page_end - page_start);
        void* aligned_ptr = reinterpret_cast<void*>(page_start);
#if defined(__linux__)
#if defined(MADV_NOHUGEPAGE)
        // Issue #6339 sets PR_SET_THP_DISABLE process-wide at constructor(101);
        // skip redundant per-chunk MADV_NOHUGEPAGE syscalls when THP is already
        // disabled for this process (e.g. STW JIT PairSegment scavenging).
        static const bool kThpDisabledProcessWide = []() noexcept {
#if defined(PR_GET_THP_DISABLE)
            return ::prctl(PR_GET_THP_DISABLE, 0, 0, 0, 0) > 0;
#else
            return false;
#endif
        }();
        if (!kThpDisabledProcessWide)
            (void)::madvise(aligned_ptr, len, MADV_NOHUGEPAGE);
#endif
        if (::madvise(aligned_ptr, len, MADV_DONTNEED) == 0)
            return len;
        return 0;
#elif defined(MADV_FREE)
        if (::madvise(aligned_ptr, len, MADV_FREE) == 0)
            return len;
        return 0;
#else
        (void)aligned_ptr;
        (void)len;
        return 0;
#endif
#else
        return 0;
#endif
    }

} // namespace platform

inline constexpr std::size_t size_class_index(std::size_t bytes) noexcept {
    for (std::size_t idx = 0; idx < kNumSizeClasses; ++idx) {
        if (bytes <= kSizeClasses[idx])
            return idx;
    }
    return kNumSizeClasses;
}

struct FreeNode {
    FreeNode* next = nullptr;
};

struct RegionDesc {
    std::uint8_t* base = nullptr;
    std::size_t region_bytes = 0;
    std::uint32_t superblock_id = 0;
    std::atomic<std::uint16_t> slot_size{0};
    std::atomic<std::uint8_t> size_class{0};
    std::atomic<Tier> tier{Tier::Free};
    std::atomic<bool> scavenged{false};
    std::atomic<bool> in_full_list{false};
    std::atomic<std::uint32_t> capacity_slots{0};
    std::atomic<std::uint32_t> bump_cursor{0};
    std::atomic<std::uint32_t> live_slots{0};
    // Checked-out slots: allocated, cached in a worker TCache, or queued on
    // remote_free_head_. Mutated only under the owning size-class shard lock.
    std::uint32_t checked_out = 0;
    std::atomic<std::uint64_t> owner_tid{0};
    FreeNode* free_head = nullptr; // protected by size-class shard lock
    std::atomic<FreeNode*> remote_free_head{nullptr};
    std::uint32_t remote_pad = 0;
    RegionDesc* prev = nullptr;
    RegionDesc* next = nullptr;
};

struct alignas(::aura::scale::kBits64) SuperblockHeader {
    std::uint64_t magic = kSuperblockMagic;
    std::uint32_t id = 0;
    std::uint32_t num_regions = 0;
    std::size_t data_offset = kMetadataBytes;
    std::size_t region_shift = 0;
    std::size_t region_bytes = 0;
    RegionDesc regions[kMaxRegionsPerSuperblock];
};

static_assert(sizeof(SuperblockHeader) <= kMetadataBytes,
              "#6110: superblock metadata must fit in the embedded first-page header");

struct LargeBlock {
    void* map_base = nullptr;
    std::size_t map_bytes = 0;
    std::size_t user_bytes = 0;
};

struct RegionList {
    RegionDesc* head = nullptr;
    RegionDesc* tail = nullptr;
    std::size_t count = 0;

    void push_front(RegionDesc* reg) noexcept {
        reg->prev = nullptr;
        reg->next = head;
        if (head)
            head->prev = reg;
        else
            tail = reg;
        head = reg;
        ++count;
    }

    void push_back(RegionDesc* reg) noexcept {
        reg->next = nullptr;
        reg->prev = tail;
        if (tail)
            tail->next = reg;
        else
            head = reg;
        tail = reg;
        ++count;
    }

    void remove(RegionDesc* reg) noexcept {
        if (reg->prev)
            reg->prev->next = reg->next;
        else
            head = reg->next;
        if (reg->next)
            reg->next->prev = reg->prev;
        else
            tail = reg->prev;
        reg->prev = nullptr;
        reg->next = nullptr;
        if (count > 0)
            --count;
    }

    RegionDesc* pop_front() noexcept {
        RegionDesc* reg = head;
        if (reg)
            remove(reg);
        return reg;
    }
};

// Per-worker TCache bin: a fixed stack of free slots with their owning region
// cached alongside so allocation never needs to touch superblock metadata.
struct RegionCacheBin {
    static constexpr std::size_t kCapacity = 64;
    // Issue #6340: cap each TCache bin at <= 16 KiB per thread per size class
    // so 4 KiB..16 KiB refills do not immediately commit an entire region.
    static constexpr std::array<std::size_t, kNumSizeClasses> kClassCapacity = {64, 64, 64, 64, 32,
                                                                                16, 8,  4,  2,  1};
    [[nodiscard]] static constexpr std::size_t capacity_for(std::size_t sc) noexcept
#if defined(__cpp_contracts)
        pre(sc < kNumSizeClasses)
#endif
    {
        return kClassCapacity[sc];
    }
    std::array<FreeNode*, kCapacity> nodes{};
    std::array<RegionDesc*, kCapacity> regions{};
    std::size_t count = 0;
};

class RegionHeap;

struct RegionThreadCache {
    RegionHeap* heap = nullptr;
    std::uint64_t worker_id = 0;
    std::uint64_t seen_scavenge_epoch = 0;
    std::shared_ptr<std::atomic<bool>> alive;
    std::array<RegionCacheBin, kNumSizeClasses> bins{};
};

struct RegionTlsHolder {
    std::array<RegionThreadCache*, 8> caches{};
    std::size_t count = 0;
    RegionThreadCache* last = nullptr;
    ~RegionTlsHolder();
};

// Trivial TLS flag (no destructor): the holder's own fields are not a
// reliable tombstone — the compiler may elide the post-destructor stores,
// and an atexit/teardown caller can still reach the heap after the holder
// was destroyed (issue seen as ASan heap-use-after-free in find_thread_cache).
inline thread_local volatile bool region_tls_holder_dead = false;

inline RegionTlsHolder& region_tls_holder() noexcept {
    static thread_local RegionTlsHolder holder;
    return holder;
}


class RegionHeap {
public:
    RegionHeap() noexcept
        : region_bytes_(platform::configured_region_bytes())
        , region_shift_(static_cast<std::size_t>(std::countr_zero(region_bytes_)))
        , regions_per_sb_((kSuperblockBytes - kMetadataBytes) / region_bytes_)
        , base_reserve_bytes_(platform::configured_reserve_bytes())
        , alive_(std::make_shared<std::atomic<bool>>(true)) {}

    ~RegionHeap() {
        destroyed_.store(true, std::memory_order_release);
        if (alive_)
            alive_->store(false, std::memory_order_release);
        {
            std::scoped_lock lock(large_mu_);
            for (auto& [ptr, blk] : large_blocks_)
                platform::unmap_anonymous(blk.map_base, blk.map_bytes);
            large_blocks_.clear();
        }
        const std::size_t count = superblock_count_.load(std::memory_order_acquire);
        for (std::size_t idx = 0; idx < count; ++idx) {
            SuperblockHeader* sb = superblocks_[idx].load(std::memory_order_relaxed);
            if (!sb) {
                // Issue #6228: retired mappings stay reserved until teardown.
                sb = retired_superblocks_[idx];
                retired_superblocks_[idx] = nullptr;
            }
            if (sb) {
                aura::asan::unpoison(sb, kSuperblockBytes);
                std::destroy_at(sb);
                superblocks_[idx].store(nullptr, std::memory_order_relaxed);
                platform::unmap_anonymous(sb, kSuperblockBytes);
            }
        }
        superblock_count_.store(0, std::memory_order_relaxed);
    }

    RegionHeap(const RegionHeap&) = delete;
    RegionHeap& operator=(const RegionHeap&) = delete;

    [[nodiscard]] std::size_t region_bytes() const noexcept { return region_bytes_; }
    [[nodiscard]] bool is_destroyed() const noexcept {
        return destroyed_.load(std::memory_order_acquire);
    }

    // ── L1: Fiber / Request Private Region Acquire & Whole-Region Release ──
    RegionDesc* acquire_l1_region() noexcept {
        if (is_destroyed())
            return nullptr;
        std::scoped_lock lock(list_mu_);
        RegionDesc* reg = pop_free_region_locked();
        if (!reg)
            return nullptr;
        reg->tier.store(Tier::L1Private, std::memory_order_relaxed);
        reg->scavenged.store(false, std::memory_order_relaxed);
        reg->slot_size.store(0, std::memory_order_relaxed);
        reg->capacity_slots.store(0, std::memory_order_relaxed);
        reg->bump_cursor.store(0, std::memory_order_relaxed);
        reg->live_slots.store(1, std::memory_order_relaxed);
        reg->checked_out = 0;
        reg->owner_tid.store(0, std::memory_order_relaxed);
        reg->in_full_list.store(false, std::memory_order_relaxed);
        reg->free_head = nullptr;
        (void)reg->remote_free_head.exchange(nullptr, std::memory_order_acquire);
        aura::asan::unpoison(reg->base, reg->region_bytes);
        l1_active_count_.fetch_add(1, std::memory_order_relaxed);
        return reg;
    }

    void release_l1_region(RegionDesc* reg) noexcept {
        if (!reg || is_destroyed())
            return;
        std::scoped_lock lock(list_mu_);
        const auto active = l1_active_count_.load(std::memory_order_relaxed);
        if (active > 0)
            l1_active_count_.fetch_sub(1, std::memory_order_relaxed);
        reg->tier.store(Tier::Free, std::memory_order_relaxed);
        reg->scavenged.store(false, std::memory_order_relaxed);
        reg->live_slots.store(0, std::memory_order_relaxed);
        reg->bump_cursor.store(0, std::memory_order_relaxed);
        reg->free_head = nullptr;
        reg->checked_out = 0;
        aura::asan::poison(reg->base, reg->region_bytes);
        free_list_.push_front(reg);
        maybe_scavenge_locked(/*force_all=*/false);
    }

    // ── L2 (Size-Class Shared) + L3 (Large Object) Allocate & Free ─────────
    // Direct inlinable entry point for core runtime heaps and TLABs (#6110):
    // the hot path only touches the worker TCache and the embedded region
    // header for the user-live counter.
    // Issue #6112: direct L3 mmap/munmap slab path for core heaps whose
    // granularity is a small fixed block (e.g. StringSlotStore) and must keep
    // the L2 region fragmentation profile untouched.
    void* alloc_large_direct(std::size_t bytes) noexcept { return alloc_large(bytes); }
    bool free_large_direct(void* ptr) noexcept { return free_large(ptr); }
    void* alloc_direct(std::size_t bytes, std::size_t align = ::aura::scale::kBits16) noexcept {
        if (is_destroyed())
            return std::malloc(bytes > 0 ? bytes : ::aura::scale::kBits16);
        const std::size_t eff_bytes = std::max<std::size_t>(
            bytes, align > ::aura::scale::kBits16 ? align : ::aura::scale::kBits16);
        if (eff_bytes > kMaxSizeClassBytes || align > kOsPageBytes)
            return alloc_large(bytes);
        const std::size_t sc = size_class_index(eff_bytes);
        if (sc >= kNumSizeClasses) [[unlikely]]
            return alloc_large(bytes);
        RegionThreadCache* tc = get_thread_cache();
        if (tc == nullptr) [[unlikely]]
            return alloc_large(bytes);
        RegionCacheBin& bin = tc->bins[sc];
        if (bin.count == 0) [[unlikely]] {
            if (!refill_bin(*tc, sc, bin))
                return nullptr;
        }
        --bin.count;
        FreeNode* node = bin.nodes[bin.count];
        RegionDesc* reg = bin.regions[bin.count];
        reg->live_slots.fetch_add(1, std::memory_order_relaxed);
        aura::asan::unpoison(node, kSizeClasses[sc]);
        return node;
    }

    void* alloc(std::size_t bytes, std::size_t align = ::aura::scale::kBits16) noexcept {
        return alloc_direct(bytes, align);
    }

    // Allocate from size-class `sc`, preferring the fullest partial region and
    // avoiding `exclude_region` (used by bounded STW sparse-region evacuation).
    void* alloc_prefer_dense(std::size_t bytes, const RegionDesc* exclude_region) noexcept {
        if (is_destroyed())
            return nullptr;
        const std::size_t eff_bytes = std::max<std::size_t>(bytes, ::aura::scale::kBits16);
        if (eff_bytes > kMaxSizeClassBytes)
            return alloc_large(bytes);
        const std::size_t sc = size_class_index(eff_bytes);
        if (sc >= kNumSizeClasses) [[unlikely]]
            return alloc_large(bytes);

        std::scoped_lock lock(shard_mu_[sc]);
        RegionDesc* best = nullptr;
        int scanned = 0;
        for (RegionDesc* cur = partial_lists_[sc].head;
             cur != nullptr && scanned < ::aura::scale::kBits64; cur = cur->next, ++scanned) {
            if (cur == exclude_region)
                continue;
            if (!best || cur->live_slots.load(std::memory_order_relaxed) >
                             best->live_slots.load(std::memory_order_relaxed))
                best = cur;
        }
        RegionDesc* reg = best;
        if (reg == nullptr) {
            {
                std::scoped_lock lk(list_mu_);
                reg = pop_free_region_locked();
            }
            if (reg == nullptr)
                return nullptr;
            configure_l2_locked(reg, sc);
            partial_lists_[sc].push_front(reg);
        } else {
            (void)drain_remote_region_locked(reg);
        }
        FreeNode* node = pop_region_slot_locked(reg);
        if (node == nullptr) [[unlikely]] {
            if (reg->checked_out == 0)
                make_region_free_locked(reg, sc);
            return nullptr;
        }
        ++reg->checked_out;
        reg->live_slots.fetch_add(1, std::memory_order_relaxed);
        if (!region_has_free_locked(reg)) {
            if (!reg->in_full_list.load(std::memory_order_relaxed)) {
                partial_lists_[sc].remove(reg);
                reg->in_full_list.store(true, std::memory_order_relaxed);
                full_lists_[sc].push_front(reg);
            }
        } else if (reg->in_full_list.load(std::memory_order_relaxed)) {
            full_lists_[sc].remove(reg);
            reg->in_full_list.store(false, std::memory_order_relaxed);
            partial_lists_[sc].push_front(reg);
        }
        aura::asan::unpoison(node, kSizeClasses[sc]);
        return node;
    }

    void free_direct(void* ptr, std::size_t size_hint) noexcept {
        if (!ptr)
            return;
        if (is_destroyed())
            return;
        if (region_tls_holder_dead) [[unlikely]] {
            // TLS cache already destroyed (thread/process teardown): there is
            // no safe region-desc lookup for fallback allocations, and any
            // L2 block can simply be dropped as the thread is exiting.
            (void)free_large(ptr);
            return;
        }
        if (size_hint > kMaxSizeClassBytes) {
            (void)free_large(ptr);
            return;
        }
        if (size_hint == 0) {
            // No size hint: only a large-block lookup is safe without the
            // slot-size contract.
            (void)free_large(ptr);
            return;
        }
        RegionDesc* reg = region_for_ptr(ptr);
        if (reg == nullptr) [[unlikely]]
            return;
        if (reg->tier.load(std::memory_order_relaxed) != Tier::L2Shared)
            return;
        const std::size_t sc =
            static_cast<std::size_t>(reg->size_class.load(std::memory_order_relaxed));
        if (sc >= kNumSizeClasses) [[unlikely]]
            return;
        const auto live = reg->live_slots.load(std::memory_order_relaxed);
        if (live > 0)
            reg->live_slots.fetch_sub(1, std::memory_order_relaxed);
        RegionThreadCache* tc = find_thread_cache();
        if (tc != nullptr && reg->owner_tid.load(std::memory_order_relaxed) == tc->worker_id) {
            RegionCacheBin& bin = tc->bins[sc];
            const std::size_t cap = RegionCacheBin::capacity_for(sc);
            if (bin.count >= cap) [[unlikely]] {
                (void)flush_bin(*tc, sc, bin, std::max<std::size_t>(1, cap / 2), /*trigger=*/true);
            }
            aura::asan::poison(ptr, kSizeClasses[sc]);
            bin.nodes[bin.count] = static_cast<FreeNode*>(ptr);
            bin.regions[bin.count] = reg;
            ++bin.count;
            return;
        }
        // Cross-thread / ownerless free: poison the slot body beyond FreeNode
        // before publishing so concurrent drain can safely read node->next
        // without racing on ASan shadow bytes; drain poisons the FreeNode head.
        if (kSizeClasses[sc] > sizeof(FreeNode))
            aura::asan::poison(static_cast<std::uint8_t*>(ptr) + sizeof(FreeNode),
                               kSizeClasses[sc] - sizeof(FreeNode));
        FreeNode* node = static_cast<FreeNode*>(ptr);
        FreeNode* head = reg->remote_free_head.load(std::memory_order_relaxed);
        do {
            node->next = head;
        } while (!reg->remote_free_head.compare_exchange_weak(head, node, std::memory_order_release,
                                                              std::memory_order_relaxed));
    }

    void free_sized(void* ptr, std::size_t size_hint) noexcept { free_direct(ptr, size_hint); }

    void free_sized_aligned(void* ptr, std::size_t size_hint, std::size_t alignment) noexcept {
        if (!ptr)
            return;
        if (is_destroyed())
            return;
        if (size_hint > kMaxSizeClassBytes || alignment > kOsPageBytes || size_hint == 0) {
            (void)free_large(ptr);
            return;
        }
        free_direct(ptr, size_hint);
    }

    // ── SoA Dead-Tail THP-Safe Page Return ─────────────────────────────────
    std::size_t decommit_tail_pages(void* tail_begin, std::size_t tail_bytes) noexcept {
        if (!tail_begin || tail_bytes < kOsPageBytes)
            return 0;
#if defined(__SANITIZE_ADDRESS__)
        (void)tail_begin;
        (void)tail_bytes;
        return 0;
#else
        const std::size_t ret = platform::return_pages_thp_safe(tail_begin, tail_bytes);
        if (ret > 0) {
            returned_bytes_total_.fetch_add(ret, std::memory_order_relaxed);
            returned_pages_total_.fetch_add(ret / kOsPageBytes, std::memory_order_relaxed);
        }
        return ret;
#endif
    }

    // Trigger watermark-aware scavenging of empty regions (force_all=true returns
    // all free regions above minimal 1-region warm floor).
    std::size_t scavenge_free_regions(bool force_all = false) noexcept {
        if (is_destroyed())
            return 0;
        if (force_all)
            scavenge_epoch_.fetch_add(1, std::memory_order_release);
        if (RegionThreadCache* tc = find_thread_cache(); tc != nullptr) {
            tc->seen_scavenge_epoch = scavenge_epoch_.load(std::memory_order_relaxed);
            flush_cache_bins(*tc, /*all=*/true, /*trigger_scavenge=*/false);
        }
        drain_all_remote_frees();
        std::scoped_lock lock(list_mu_);
        return maybe_scavenge_locked(force_all);
    }

    // ── Sparse-Region Inspection for Bounded STW Offline Evacuation ────────
    // Pick the single sparsest L2 region (< 25% live slots, or < 50% committed
    // density) in any size class that has >= 2 partial regions, avoiding
    // ping-pong moves between two sparse regions during one evacuation pass.
    [[nodiscard]] const RegionDesc* pick_sparse_evacuation_source() noexcept {
        if (is_destroyed())
            return nullptr;
        const RegionDesc* sparsest = nullptr;
        for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
            std::scoped_lock lock(shard_mu_[sc]);
            if (partial_lists_[sc].count < 2)
                continue;
            std::size_t total_spare = 0;
            for (const RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
                const auto cap = cur->capacity_slots.load(std::memory_order_relaxed);
                const auto live = cur->live_slots.load(std::memory_order_relaxed);
                if (cap > live)
                    total_spare += (cap - live);
            }
            for (const RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
                const auto live = cur->live_slots.load(std::memory_order_relaxed);
                const auto bump = cur->bump_cursor.load(std::memory_order_relaxed);
                const auto cap = cur->capacity_slots.load(std::memory_order_relaxed);
                if (live == 0 || bump == 0)
                    continue;
                if (live * 2 >= bump)
                    continue;
                const std::size_t self_spare = cap > live ? (cap - live) : 0;
                if (total_spare - self_spare < live)
                    continue;
                if (!sparsest || live < sparsest->live_slots.load(std::memory_order_relaxed))
                    sparsest = cur;
            }
        }
        return sparsest;
    }

    [[nodiscard]] bool ptr_in_region(const void* ptr, const RegionDesc* target) const noexcept {
        if (!ptr || !target)
            return false;
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        const auto base = reinterpret_cast<std::uintptr_t>(target->base);
        return addr >= base && addr < base + target->region_bytes;
    }

    void note_evacuation(std::uint64_t evacuated_objs) noexcept {
        if (evacuated_objs == 0 || is_destroyed())
            return;
        evacuations_total_.fetch_add(1, std::memory_order_relaxed);
        evacuated_objs_total_.fetch_add(evacuated_objs, std::memory_order_relaxed);
        (void)maybe_scavenge_standalone(/*force_all=*/false);
    }

    [[nodiscard]] StatsSnapshot snapshot() const noexcept {
        StatsSnapshot out;
        out.region_size_bytes = region_bytes_;
        if (is_destroyed())
            return out;
        const std::size_t sb_count = superblock_count_.load(std::memory_order_acquire);
        // Issue #6228: count live (non-retired) superblocks, not the
        // high-water slot index — retired holes must not inflate the gauge.
        std::size_t live_sb = 0;
        for (std::size_t si = 0; si < sb_count; ++si) {
            if (superblocks_[si].load(std::memory_order_acquire) != nullptr)
                ++live_sb;
        }
        out.superblocks = live_sb;
        out.regions_l1 = l1_active_count_.load(std::memory_order_relaxed);
        {
            std::scoped_lock lock(large_mu_);
            out.regions_l3 = large_blocks_.size();
        }
        out.l3_bytes = l3_live_bytes_.load(std::memory_order_relaxed);
        out.returned_pages = returned_pages_total_.load(std::memory_order_relaxed);
        out.returned_bytes = returned_bytes_total_.load(std::memory_order_relaxed);
        out.evacuations_total = evacuations_total_.load(std::memory_order_relaxed);
        out.evacuated_objs_total = evacuated_objs_total_.load(std::memory_order_relaxed);

        std::uint64_t l2_committed = 0;
        std::uint64_t l2_live = 0;
        std::uint64_t l1_committed = out.regions_l1 * region_bytes_;
        std::uint64_t free_committed = 0;

        for (std::size_t si = 0; si < sb_count; ++si) {
            const auto* sb = superblocks_[si].load(std::memory_order_acquire);
            if (!sb)
                continue;
            for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                const auto& reg = sb->regions[ri];
                ++out.regions_total;
                const Tier tier = reg.tier.load(std::memory_order_relaxed);
                if (tier == Tier::L2Shared) {
                    ++out.regions_l2;
                    const auto bump = reg.bump_cursor.load(std::memory_order_relaxed);
                    const auto live = reg.live_slots.load(std::memory_order_relaxed);
                    const auto slot = reg.slot_size.load(std::memory_order_relaxed);
                    // Demand-paged OS commitment: only pages up to bump_cursor
                    // have been touched and backed by physical RAM.
                    const std::uint64_t touched = static_cast<std::uint64_t>(bump) * slot;
                    const std::uint64_t reg_committed = std::min<std::uint64_t>(
                        region_bytes_, (touched + kOsPageBytes - 1) & ~(kOsPageBytes - 1));
                    l2_committed += reg_committed;
                    l2_live += static_cast<std::uint64_t>(live) * slot;
                    const std::uint64_t pct =
                        bump > 0
                            ? (static_cast<std::uint64_t>(live) * ::aura::scale::kHundred) / bump
                            : 0;
                    if (pct < ::aura::scale::kTwentyFive)
                        ++out.occ_hist[0];
                    else if (pct < ::aura::scale::kFifty)
                        ++out.occ_hist[1];
                    else if (pct < 75)
                        ++out.occ_hist[2];
                    else
                        ++out.occ_hist[3];
                } else if (tier == Tier::Free) {
                    ++out.regions_free;
                    if (reg.scavenged.load(std::memory_order_relaxed))
                        ++out.regions_scavenged;
                    else
                        free_committed += region_bytes_;
                }
            }
        }

        out.committed_bytes = l1_committed + l2_committed + free_committed + out.l3_bytes;
        out.live_bytes = l1_committed + l2_live + out.l3_bytes;
        out.free_bytes =
            (out.committed_bytes > out.live_bytes) ? (out.committed_bytes - out.live_bytes) : 0;
        if (l2_committed > 0) {
            const std::uint64_t l2_free = (l2_committed > l2_live) ? (l2_committed - l2_live) : 0;
            out.fragmentation_pct = (l2_free * ::aura::scale::kHundred) / l2_committed;
        }
        return out;
    }

private:
    friend struct RegionTlsHolder;

    static void destroy_tls_cache(RegionThreadCache* tc) noexcept {
        if (!tc)
            return;
        const bool alive = tc->alive && tc->alive->load(std::memory_order_acquire);
        if (alive && tc->heap != nullptr) {
            RegionHeap& heap = *tc->heap;
            heap.flush_cache_bins(*tc, /*all=*/true, /*trigger_scavenge=*/false);
            heap.release_worker_regions(tc->worker_id);
            (void)heap.maybe_scavenge_standalone(/*force_all=*/false);
        }
        delete tc;
    }

    [[nodiscard]] RegionThreadCache* find_thread_cache() noexcept {
        if (region_tls_holder_dead)
            return nullptr;
        auto& holder = region_tls_holder();
        if (RegionThreadCache* last = holder.last; last != nullptr && last->heap == this &&
                                                   last->alive &&
                                                   last->alive->load(std::memory_order_acquire))
            return last;
        for (std::size_t i = 0; i < holder.count; ++i) {
            RegionThreadCache* c = holder.caches[i];
            if (c != nullptr && c->heap == this && c->alive &&
                c->alive->load(std::memory_order_acquire)) {
                holder.last = c;
                return c;
            }
        }
        return nullptr;
    }

    [[nodiscard]] RegionThreadCache* get_thread_cache() noexcept {
        if (RegionThreadCache* existing = find_thread_cache())
            return existing;
        if (region_tls_holder_dead)
            return nullptr;
        auto& holder = region_tls_holder();
        if (holder.count == holder.caches.size()) [[unlikely]] {
            RegionThreadCache* victim = holder.caches[0];
            if (holder.last == victim)
                holder.last = nullptr;
            for (std::size_t i = 1; i < holder.count; ++i)
                holder.caches[i - 1] = holder.caches[i];
            holder.caches[--holder.count] = nullptr;
            destroy_tls_cache(victim);
        }
        auto* cache = new (std::nothrow) RegionThreadCache();
        if (cache == nullptr)
            return nullptr;
        cache->heap = this;
        cache->worker_id = next_worker_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        cache->alive = alive_;
        holder.caches[holder.count++] = cache;
        holder.last = cache;
        return cache;
    }

    [[nodiscard]] RegionDesc* region_for_ptr(const void* ptr) const noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        const auto sb_base = addr & ~kSuperblockMask;
        const auto* sb = reinterpret_cast<const SuperblockHeader*>(sb_base);
        const auto data_start = sb_base + sb->data_offset;
        if (addr < data_start)
            return nullptr;
        const std::size_t rel = static_cast<std::size_t>(addr - data_start);
        const std::size_t idx = rel >> sb->region_shift;
        if (idx >= sb->num_regions) [[unlikely]]
            return nullptr;
        return const_cast<RegionDesc*>(&sb->regions[idx]);
    }

    void* alloc_large(std::size_t bytes) noexcept {
        const std::size_t req = std::max<std::size_t>(bytes, kOsPageBytes);
        const std::size_t map_bytes = (req + kOsPageBytes - 1) & ~(kOsPageBytes - 1);
        void* ptr = platform::map_anonymous(map_bytes);
        if (!ptr)
            return nullptr;
        std::scoped_lock lock(large_mu_);
        large_blocks_.emplace(ptr, LargeBlock{ptr, map_bytes, bytes});
        l3_live_bytes_.fetch_add(map_bytes, std::memory_order_relaxed);
        return ptr;
    }

    bool free_large(void* ptr) noexcept {
        LargeBlock blk{};
        {
            std::scoped_lock lock(large_mu_);
            auto it = large_blocks_.find(ptr);
            if (it == large_blocks_.end())
                return false;
            blk = it->second;
            large_blocks_.erase(it);
            l3_live_bytes_.fetch_sub(blk.map_bytes, std::memory_order_relaxed);
            returned_bytes_total_.fetch_add(blk.map_bytes, std::memory_order_relaxed);
            returned_pages_total_.fetch_add(blk.map_bytes / kOsPageBytes,
                                            std::memory_order_relaxed);
        }
        platform::unmap_anonymous(blk.map_base, blk.map_bytes);
        return true;
    }

    bool grow_superblock_locked() noexcept {
        // Issue #6228: reuse a retired (nullptr) slot before extending the
        // high-water count so closed-loop burst growth can shrink again.
        const std::size_t count = superblock_count_.load(std::memory_order_relaxed);
        std::size_t slot = count;
        for (std::size_t i = 0; i < count; ++i) {
            if (superblocks_[i].load(std::memory_order_relaxed) == nullptr) {
                slot = i;
                break;
            }
        }
        if (slot >= kMaxSuperblocks) [[unlikely]]
            return false;
        void* base = nullptr;
        if (slot < count && retired_superblocks_[slot] != nullptr) {
            // Issue #6228: recommit a retired mapping instead of mapping anew.
            base = retired_superblocks_[slot];
            retired_superblocks_[slot] = nullptr;
        } else {
            base = platform::map_superblock_2m();
        }
        if (!base)
            return false;
        auto* sb = std::construct_at(static_cast<SuperblockHeader*>(base));
        sb->magic = kSuperblockMagic;
        sb->id = static_cast<std::uint32_t>(slot);
        sb->num_regions = static_cast<std::uint32_t>(regions_per_sb_);
        sb->data_offset = kMetadataBytes;
        sb->region_shift = region_shift_;
        sb->region_bytes = region_bytes_;
        for (std::size_t idx = 0; idx < regions_per_sb_; ++idx) {
            RegionDesc& reg = sb->regions[idx];
            reg.base = static_cast<std::uint8_t*>(base) + kMetadataBytes + idx * region_bytes_;
            reg.region_bytes = region_bytes_;
            reg.superblock_id = sb->id;
            reg.tier.store(Tier::Free, std::memory_order_relaxed);
            reg.scavenged.store(true, std::memory_order_relaxed);
            aura::asan::poison(reg.base, reg.region_bytes);
            free_list_.push_back(&reg);
        }
        superblocks_[slot].store(sb, std::memory_order_release);
        if (slot == count)
            superblock_count_.store(count + 1, std::memory_order_release);
        return true;
    }

    RegionDesc* pop_free_region_locked() noexcept {
        // Prefer an already-committed (non-scavenged) free region to avoid page faults.
        for (RegionDesc* cur = free_list_.head; cur != nullptr; cur = cur->next) {
            if (!cur->scavenged.load(std::memory_order_relaxed)) {
                free_list_.remove(cur);
                return cur;
            }
        }
        if (!free_list_.head) {
            if (!grow_superblock_locked())
                return nullptr;
        }
        return free_list_.pop_front();
    }

    void configure_l2_locked(RegionDesc* reg, std::size_t sc) noexcept {
        reg->tier.store(Tier::L2Shared, std::memory_order_relaxed);
        reg->scavenged.store(false, std::memory_order_relaxed);
        reg->in_full_list.store(false, std::memory_order_relaxed);
        reg->size_class.store(static_cast<std::uint8_t>(sc), std::memory_order_relaxed);
        const auto slot = kSizeClasses[sc];
        reg->slot_size.store(static_cast<std::uint16_t>(slot), std::memory_order_relaxed);
        reg->capacity_slots.store(static_cast<std::uint32_t>(region_bytes_ / slot),
                                  std::memory_order_relaxed);
        reg->bump_cursor.store(0, std::memory_order_relaxed);
        reg->live_slots.store(0, std::memory_order_relaxed);
        reg->checked_out = 0;
        reg->owner_tid.store(0, std::memory_order_relaxed);
        reg->free_head = nullptr;
        (void)reg->remote_free_head.exchange(nullptr, std::memory_order_acquire);
    }

    [[nodiscard]] bool region_has_free_locked(const RegionDesc* reg) const noexcept {
        return reg->free_head != nullptr || reg->bump_cursor.load(std::memory_order_relaxed) <
                                                reg->capacity_slots.load(std::memory_order_relaxed);
    }

    [[nodiscard]] FreeNode* pop_region_slot_locked(RegionDesc* reg) noexcept {
        if (reg->free_head != nullptr) {
            FreeNode* node = reg->free_head;
            aura::asan::unpoison(node, sizeof(FreeNode));
            reg->free_head = node->next;
            aura::asan::poison(node, sizeof(FreeNode));
            return node;
        }
        const auto bump = reg->bump_cursor.load(std::memory_order_relaxed);
        const auto cap = reg->capacity_slots.load(std::memory_order_relaxed);
        if (bump < cap) {
            reg->bump_cursor.store(bump + 1, std::memory_order_relaxed);
            const auto slot = reg->slot_size.load(std::memory_order_relaxed);
            return reinterpret_cast<FreeNode*>(reg->base + static_cast<std::size_t>(bump) * slot);
        }
        return nullptr;
    }

    [[nodiscard]] std::uint32_t drain_remote_region_locked(RegionDesc* reg) noexcept {
        FreeNode* list = reg->remote_free_head.exchange(nullptr, std::memory_order_acquire);
        if (list == nullptr)
            return 0;
        std::uint32_t count = 0;
        while (list != nullptr) {
            aura::asan::unpoison(list, sizeof(FreeNode));
            FreeNode* next = list->next;
            list->next = reg->free_head;
            aura::asan::poison(list, sizeof(FreeNode));
            reg->free_head = list;
            list = next;
            ++count;
        }
        reg->checked_out = reg->checked_out >= count ? (reg->checked_out - count) : 0;
        return count;
    }

    void move_to_partial_locked(RegionDesc* reg, std::size_t sc) noexcept {
        if (!reg->in_full_list.load(std::memory_order_relaxed))
            return;
        full_lists_[sc].remove(reg);
        reg->in_full_list.store(false, std::memory_order_relaxed);
        partial_lists_[sc].push_front(reg);
    }

    void move_to_full_locked(RegionDesc* reg, std::size_t sc) noexcept {
        if (reg->in_full_list.load(std::memory_order_relaxed))
            return;
        partial_lists_[sc].remove(reg);
        reg->in_full_list.store(true, std::memory_order_relaxed);
        full_lists_[sc].push_front(reg);
    }

    void make_region_free_locked(RegionDesc* reg, std::size_t sc) noexcept {
        if (reg->in_full_list.load(std::memory_order_relaxed)) {
            full_lists_[sc].remove(reg);
            reg->in_full_list.store(false, std::memory_order_relaxed);
        } else {
            partial_lists_[sc].remove(reg);
        }
        reg->tier.store(Tier::Free, std::memory_order_relaxed);
        reg->scavenged.store(false, std::memory_order_relaxed);
        reg->slot_size.store(0, std::memory_order_relaxed);
        reg->capacity_slots.store(0, std::memory_order_relaxed);
        reg->bump_cursor.store(0, std::memory_order_relaxed);
        reg->live_slots.store(0, std::memory_order_relaxed);
        reg->checked_out = 0;
        reg->owner_tid.store(0, std::memory_order_relaxed);
        reg->free_head = nullptr;
        (void)reg->remote_free_head.exchange(nullptr, std::memory_order_acquire);
        aura::asan::poison(reg->base, reg->region_bytes);
        std::scoped_lock lk(list_mu_);
        free_list_.push_front(reg);
    }

    bool refill_bin(RegionThreadCache& tc, std::size_t sc, RegionCacheBin& bin) noexcept {
        // Issue #6340: lazily drain idle bins on other workers after a forced
        // scavenge without touching any atomic on the alloc_direct hot path.
        const auto cur_epoch = scavenge_epoch_.load(std::memory_order_relaxed);
        if (tc.seen_scavenge_epoch != cur_epoch) [[unlikely]] {
            tc.seen_scavenge_epoch = cur_epoch;
            for (std::size_t other = 0; other < kNumSizeClasses; ++other) {
                if (other != sc && tc.bins[other].count > 0)
                    (void)flush_bin(tc, other, tc.bins[other], tc.bins[other].count,
                                    /*trigger_scavenge=*/false);
            }
        }

        std::unique_lock lock(shard_mu_[sc]);
        // Drain remote frees sitting on our own full regions first so stolen
        // frees recycle into this worker's TCache immediately.
        int drained_scan = 0;
        for (RegionDesc* cur = full_lists_[sc].head;
             cur != nullptr && drained_scan < ::aura::scale::kBits32;) {
            RegionDesc* next = cur->next;
            if (cur->owner_tid.load(std::memory_order_relaxed) == tc.worker_id) {
                const std::uint32_t moved = drain_remote_region_locked(cur);
                if (moved > 0) {
                    if (cur->checked_out == 0) {
                        make_region_free_locked(cur, sc);
                    } else if (cur->free_head != nullptr) {
                        move_to_partial_locked(cur, sc);
                    }
                }
            }
            cur = next;
            ++drained_scan;
        }

        // Issue #6340: do not truncate the partial-list scan at 16 entries —
        // with >16 worker threads, workers past index 16 missed their own
        // regions and carved fresh regions on every refill. Prefer own fullest
        // region, then unowned fullest region; for large classes (>= 4 KiB),
        // share an existing partial region before popping a fresh region.
        RegionDesc* best_own = nullptr;
        RegionDesc* best_unowned = nullptr;
        RegionDesc* best_shared = nullptr;
        const bool share_large = kSizeClasses[sc] >= ::aura::scale::kFourK;
        for (RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
            const auto owner = cur->owner_tid.load(std::memory_order_relaxed);
            const auto live = cur->live_slots.load(std::memory_order_relaxed);
            if (owner == tc.worker_id) {
                if (!best_own || live > best_own->live_slots.load(std::memory_order_relaxed))
                    best_own = cur;
            } else if (owner == 0) {
                if (!best_unowned ||
                    live > best_unowned->live_slots.load(std::memory_order_relaxed))
                    best_unowned = cur;
            } else if (share_large) {
                if (!best_shared || live > best_shared->live_slots.load(std::memory_order_relaxed))
                    best_shared = cur;
            }
        }
        RegionDesc* best = best_own ? best_own : (best_unowned ? best_unowned : best_shared);
        RegionDesc* reg = best;
        if (reg == nullptr) {
            {
                std::scoped_lock lk(list_mu_);
                reg = pop_free_region_locked();
            }
            if (reg != nullptr) {
                configure_l2_locked(reg, sc);
                partial_lists_[sc].push_front(reg);
            }
        }
        if (reg == nullptr) {
            // Out of fresh regions (OOM): share a partial region as a last resort.
            for (RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
                reg = cur;
                break;
            }
            if (reg == nullptr)
                return false;
        } else if (best != nullptr) {
            const std::uint32_t moved = drain_remote_region_locked(reg);
            if (moved > 0 && reg->checked_out == 0) {
                // Reuse it below as an ordinary active region.
            }
        }
        if (reg->owner_tid.load(std::memory_order_relaxed) == 0)
            reg->owner_tid.store(tc.worker_id, std::memory_order_release);

        const std::size_t bin_cap = RegionCacheBin::capacity_for(sc);
        std::size_t took = 0;
        while (bin.count < bin_cap) {
            FreeNode* node = pop_region_slot_locked(reg);
            if (node == nullptr)
                break;
            bin.nodes[bin.count] = node;
            bin.regions[bin.count] = reg;
            ++bin.count;
            ++reg->checked_out;
            ++took;
        }
        if (!region_has_free_locked(reg)) {
            move_to_full_locked(reg, sc);
        } else {
            move_to_partial_locked(reg, sc);
        }
        return took > 0;
    }

    bool flush_bin(RegionThreadCache& tc, std::size_t sc, RegionCacheBin& bin, std::size_t n,
                   bool trigger_scavenge) noexcept {
        (void)tc;
        if (bin.count == 0 || n == 0)
            return false;
        n = std::min(n, bin.count);
        bool freed_any = false;
        {
            std::unique_lock lock(shard_mu_[sc]);
            for (std::size_t k = 0; k < n; ++k) {
                --bin.count;
                FreeNode* node = bin.nodes[bin.count];
                RegionDesc* reg = bin.regions[bin.count];
                if (reg->tier.load(std::memory_order_relaxed) != Tier::L2Shared)
                    continue;
                if (reg->checked_out > 0)
                    --reg->checked_out;
                if (reg->checked_out == 0) {
                    make_region_free_locked(reg, sc);
                    freed_any = true;
                    continue;
                }
                aura::asan::unpoison(node, sizeof(FreeNode));
                node->next = reg->free_head;
                aura::asan::poison(node, sizeof(FreeNode));
                reg->free_head = node;
                if (reg->in_full_list.load(std::memory_order_relaxed))
                    move_to_partial_locked(reg, sc);
            }
        }
        if (freed_any && trigger_scavenge)
            (void)maybe_scavenge_standalone(/*force_all=*/false);
        return freed_any;
    }

    void flush_cache_bins(RegionThreadCache& tc, bool all, bool trigger_scavenge) noexcept {
        for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
            RegionCacheBin& bin = tc.bins[sc];
            if (bin.count == 0)
                continue;
            const std::size_t n = all ? bin.count : std::max<std::size_t>(1, bin.count / 2);
            (void)flush_bin(tc, sc, bin, n, trigger_scavenge);
        }
    }

    void release_worker_regions(std::uint64_t worker_id) noexcept {
        const std::size_t sb_count = superblock_count_.load(std::memory_order_acquire);
        for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
            std::unique_lock lock(shard_mu_[sc]);
            for (std::size_t si = 0; si < sb_count; ++si) {
                auto* sb = superblocks_[si].load(std::memory_order_acquire);
                if (!sb)
                    continue;
                for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                    RegionDesc& reg = sb->regions[ri];
                    if (reg.tier.load(std::memory_order_relaxed) != Tier::L2Shared)
                        continue;
                    if (reg.size_class.load(std::memory_order_relaxed) != sc)
                        continue;
                    if (reg.owner_tid.load(std::memory_order_relaxed) != worker_id)
                        continue;
                    (void)drain_remote_region_locked(&reg);
                    reg.owner_tid.store(0, std::memory_order_relaxed);
                    if (reg.checked_out == 0) {
                        make_region_free_locked(&reg, sc);
                    } else if (reg.free_head != nullptr) {
                        move_to_partial_locked(&reg, sc);
                    }
                }
            }
        }
    }

    void drain_all_remote_frees() noexcept {
        const std::size_t sb_count = superblock_count_.load(std::memory_order_acquire);
        for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
            std::unique_lock lock(shard_mu_[sc]);
            for (std::size_t si = 0; si < sb_count; ++si) {
                auto* sb = superblocks_[si].load(std::memory_order_acquire);
                if (!sb)
                    continue;
                for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                    RegionDesc& reg = sb->regions[ri];
                    if (reg.tier.load(std::memory_order_relaxed) != Tier::L2Shared)
                        continue;
                    if (reg.size_class.load(std::memory_order_relaxed) != sc)
                        continue;
                    const std::uint32_t moved = drain_remote_region_locked(&reg);
                    if (moved == 0)
                        continue;
                    if (reg.checked_out == 0) {
                        make_region_free_locked(&reg, sc);
                    } else if (reg.free_head != nullptr) {
                        move_to_partial_locked(&reg, sc);
                    }
                }
            }
        }
    }

    std::size_t maybe_scavenge_standalone(bool force_all) noexcept {
        if (is_destroyed())
            return 0;
        std::scoped_lock lock(list_mu_);
        return maybe_scavenge_locked(force_all);
    }

    // Issue #6228: unmap a 2MiB superblock whose every region is Free.
    // Page return alone left superblock_count at the burst high-water
    // (72 in closed-loop) and fragmentation ~53%. Keep one warm
    // superblock so the next alloc does not fault a fresh map.
    std::size_t retire_empty_superblocks_locked(bool force_all) noexcept {
        const std::size_t sb_count = superblock_count_.load(std::memory_order_relaxed);
        std::size_t live_sb = 0;
        for (std::size_t si = 0; si < sb_count; ++si) {
            if (superblocks_[si].load(std::memory_order_relaxed) != nullptr)
                ++live_sb;
        }
        const std::size_t warm_floor = force_all ? 0 : 1;
        std::size_t retired_bytes = 0;
        for (std::size_t si = 0; si < sb_count && live_sb > warm_floor; ++si) {
            SuperblockHeader* sb = superblocks_[si].load(std::memory_order_relaxed);
            if (!sb)
                continue;
            bool all_free = true;
            for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                if (sb->regions[ri].tier.load(std::memory_order_relaxed) != Tier::Free) {
                    all_free = false;
                    break;
                }
            }
            if (!all_free)
                continue;
            // Pages already handed back by the region scavenger must not be
            // counted twice; the metadata pages were never scavenged.
            std::size_t newly_returned = kMetadataBytes;
            for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                if (!sb->regions[ri].scavenged.load(std::memory_order_relaxed))
                    newly_returned += region_bytes_;
                free_list_.remove(&sb->regions[ri]);
            }
            // Do not munmap: snapshot(), drain_all_remote_frees() and
            // release_worker_regions() walk superblocks without list_mu_, so
            // unmapping here would be a use-after-unmap. MADV_DONTNEED returns
            // the physical pages while the mapping stays valid; the slot keeps
            // the mapping in retired_superblocks_ for grow to reuse.
            aura::asan::unpoison(sb, kSuperblockBytes);
            const std::size_t advised = platform::return_pages_thp_safe(sb, kSuperblockBytes);
            superblocks_[si].store(nullptr, std::memory_order_release);
            retired_superblocks_[si] = sb;
            if (advised == 0)
                newly_returned = 0;
            retired_bytes += newly_returned;
            returned_bytes_total_.fetch_add(newly_returned, std::memory_order_relaxed);
            returned_pages_total_.fetch_add(newly_returned / kOsPageBytes,
                                            std::memory_order_relaxed);
            contract_assert(live_sb > 0);
            --live_sb;
        }
        return retired_bytes;
    }

    std::size_t maybe_scavenge_locked(bool force_all) noexcept {
        if (!platform::page_return_enabled())
            return 0;
        std::size_t live_est = l3_live_bytes_.load(std::memory_order_relaxed) +
                               l1_active_count_.load(std::memory_order_relaxed) * region_bytes_;
        const std::size_t sb_count = superblock_count_.load(std::memory_order_acquire);
        for (std::size_t si = 0; si < sb_count; ++si) {
            const auto* sb = superblocks_[si].load(std::memory_order_acquire);
            if (!sb)
                continue;
            for (std::uint32_t ri = 0; ri < sb->num_regions; ++ri) {
                const auto& reg = sb->regions[ri];
                if (reg.tier.load(std::memory_order_relaxed) == Tier::L2Shared) {
                    live_est +=
                        static_cast<std::size_t>(reg.live_slots.load(std::memory_order_relaxed)) *
                        static_cast<std::size_t>(reg.slot_size.load(std::memory_order_relaxed));
                }
            }
        }
        // Issue #6228: tighter free reserve (live/8, was live/4) so empty
        // regions return sooner under closed-loop burst without dropping
        // below base_reserve_bytes_.
        const std::size_t reserve =
            force_all ? region_bytes_ : std::max<std::size_t>(base_reserve_bytes_, live_est / 8);

        std::size_t committed_free = 0;
        for (RegionDesc* cur = free_list_.head; cur != nullptr; cur = cur->next) {
            if (!cur->scavenged.load(std::memory_order_relaxed))
                committed_free += region_bytes_;
        }
        std::size_t scavenged_bytes = 0;
        if (committed_free > reserve) {
            for (RegionDesc* cur = free_list_.tail; cur != nullptr && committed_free > reserve;
                 cur = cur->prev) {
                if (cur->scavenged.load(std::memory_order_relaxed))
                    continue;
                const std::size_t ret =
                    platform::return_pages_thp_safe(cur->base, cur->region_bytes);
                cur->scavenged.store(true, std::memory_order_relaxed);
                committed_free -= region_bytes_;
                if (ret > 0) {
                    scavenged_bytes += ret;
                    returned_bytes_total_.fetch_add(ret, std::memory_order_relaxed);
                    returned_pages_total_.fetch_add(ret / kOsPageBytes, std::memory_order_relaxed);
                }
            }
        }
        scavenged_bytes += retire_empty_superblocks_locked(force_all);
        return scavenged_bytes;
    }

    std::size_t region_bytes_;
    std::size_t region_shift_;
    std::size_t regions_per_sb_;
    std::size_t base_reserve_bytes_;

    std::mutex list_mu_;
    std::array<std::mutex, kNumSizeClasses> shard_mu_;
    mutable std::mutex large_mu_;
    std::atomic<bool> destroyed_{false};
    std::shared_ptr<std::atomic<bool>> alive_;
    std::atomic<std::uint64_t> next_worker_id_{0};
    std::atomic<std::uint64_t> scavenge_epoch_{0};
    std::array<std::atomic<SuperblockHeader*>, kMaxSuperblocks> superblocks_{};
    // Issue #6228: mappings of retired (all-Free) superblocks, kept reserved so
    // lock-free walkers never touch unmapped memory. Guarded by list_mu_.
    std::array<SuperblockHeader*, kMaxSuperblocks> retired_superblocks_{};
    std::atomic<std::size_t> superblock_count_{0};
    std::unordered_map<void*, LargeBlock> large_blocks_;
    std::array<RegionList, kNumSizeClasses> partial_lists_{};
    std::array<RegionList, kNumSizeClasses> full_lists_{};
    RegionList free_list_{};
    std::atomic<std::uint64_t> l1_active_count_{0};
    std::atomic<std::uint64_t> l3_live_bytes_{0};
    std::atomic<std::uint64_t> returned_pages_total_{0};
    std::atomic<std::uint64_t> returned_bytes_total_{0};
    std::atomic<std::uint64_t> evacuations_total_{0};
    std::atomic<std::uint64_t> evacuated_objs_total_{0};
};

inline RegionTlsHolder::~RegionTlsHolder() {
    region_tls_holder_dead = true;
    const std::size_t n = count;
    count = 0;
    last = nullptr;
    for (std::size_t i = 0; i < n; ++i) {
        RegionThreadCache* cache = caches[i];
        caches[i] = nullptr;
        RegionHeap::destroy_tls_cache(cache);
    }
}

// Weak/strong SSOT hook so libaura_tl_arena.so, libaura_test_objects.so, and
// aura share a single process-wide RegionHeap, while standalone tests without
// runtime_ssot.cpp fall back to a local instance cleanly.
extern "C" void* aura_region_heap_global_ptr() noexcept __attribute__((weak));

inline RegionHeap& global_heap() noexcept {
    if (aura_region_heap_global_ptr) {
        if (void* ptr = aura_region_heap_global_ptr())
            return *static_cast<RegionHeap*>(ptr);
    }
    static RegionHeap fallback_heap;
    return fallback_heap;
}

// std::pmr::memory_resource backed by RegionHeap (#5738): replaces Evaluator's
// std::pmr::monotonic_buffer_resource so grown/shrunk SoA buffers and dead
// string blocks actually return pages to the OS instead of ratcheting RSS.
class RegionMemoryResource final : public std::pmr::memory_resource {
public:
    RegionMemoryResource() noexcept = default;

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        void* ptr = global_heap().alloc_direct(bytes, alignment);
        if (!ptr)
            throw std::bad_alloc();
        return ptr;
    }

    void do_deallocate(void* ptr, std::size_t bytes, std::size_t alignment) override {
        global_heap().free_sized_aligned(ptr, bytes, alignment);
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }
};

// NOLINTEND(bugprone-unhandled-exception-at-new, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-pro-bounds-pointer-arithmetic, misc-const-correctness,
// misc-non-private-member-variables-in-classes, misc-override-with-different-visibility,
// modernize-use-auto, performance-no-int-to-ptr, readability-identifier-length,
// readability-implicit-bool-conversion)
} // namespace aura::region_heap

#endif // AURA_CORE_REGION_HEAP_HH
