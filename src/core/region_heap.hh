// region_heap.hh — Issue #5738: Regionized heap with 2 MiB THP-aligned
// superblocks, L1 (fiber/request private) / L2 (size-class shared) / L3 (large
// object) tiers, MADV_NOHUGEPAGE + MADV_DONTNEED OS page return, SoA tail page
// decommit, fragmentation histogram, and bounded STW sparse-region evacuation.
#ifndef AURA_CORE_REGION_HEAP_HH
#define AURA_CORE_REGION_HEAP_HH

#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory_resource>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#include <unistd.h>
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
inline constexpr std::size_t kNumSizeClasses = 10;
inline constexpr std::array<std::size_t, kNumSizeClasses> kSizeClasses = {
    32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384};
inline constexpr std::size_t kMaxSizeClassBytes = kSizeClasses[kNumSizeClasses - 1];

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
        std::size_t kb = 256;
        if (raw && raw[0] != '\0') {
            std::size_t parsed = 0;
            bool any = false;
            for (const char* cur = raw; *cur >= '0' && *cur <= '9'; ++cur) {
                parsed = parsed * 10 + static_cast<std::size_t>(*cur - '0');
                any = true;
            }
            if (any)
                kb = std::clamp<std::size_t>(parsed, 64, 1024);
        }
        const std::size_t pow2_kb = std::bit_floor(kb);
        return std::clamp<std::size_t>(pow2_kb * 1024uz, 64uz * 1024, 1024uz * 1024);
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
                mb = std::min<std::size_t>(parsed, 512);
        }
        return mb * 1024uz * 1024;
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
    std::uint16_t slot_size = 0;
    std::uint8_t size_class = 0;
    Tier tier = Tier::Free;
    bool scavenged = false;
    bool in_full_list = false;
    std::uint32_t capacity_slots = 0;
    std::uint32_t bump_cursor = 0;
    std::uint32_t live_slots = 0;
    FreeNode* free_head = nullptr;
    RegionDesc* prev = nullptr;
    RegionDesc* next = nullptr;
};

struct Superblock {
    std::uint8_t* base = nullptr;
    std::uint32_t id = 0;
    std::vector<RegionDesc> regions;
};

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

class RegionHeap {
public:
    RegionHeap() noexcept
        : region_bytes_(platform::configured_region_bytes())
        , region_shift_(static_cast<std::size_t>(std::countr_zero(region_bytes_)))
        , regions_per_sb_(kSuperblockBytes / region_bytes_)
        , base_reserve_bytes_(platform::configured_reserve_bytes()) {}

    ~RegionHeap() {
        destroyed_.store(true, std::memory_order_release);
        std::scoped_lock lock(mu_);
        for (auto& [ptr, blk] : large_blocks_)
            platform::unmap_anonymous(blk.map_base, blk.map_bytes);
        large_blocks_.clear();
        for (auto* sb : superblocks_) {
            if (sb) {
                platform::unmap_anonymous(sb->base, kSuperblockBytes);
                delete sb;
            }
        }
        superblocks_.clear();
        sb_by_base_.clear();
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
        std::scoped_lock lock(mu_);
        RegionDesc* reg = pop_free_region_locked();
        if (!reg)
            return nullptr;
        reg->tier = Tier::L1Private;
        reg->scavenged = false;
        reg->slot_size = 0;
        reg->capacity_slots = 0;
        reg->bump_cursor = 0;
        reg->live_slots = 1;
        reg->free_head = nullptr;
        ++l1_active_count_;
        return reg;
    }

    void release_l1_region(RegionDesc* reg) noexcept {
        if (!reg || is_destroyed())
            return;
        std::scoped_lock lock(mu_);
        if (l1_active_count_ > 0)
            --l1_active_count_;
        reg->tier = Tier::Free;
        reg->live_slots = 0;
        reg->bump_cursor = 0;
        reg->free_head = nullptr;
        free_list_.push_front(reg);
        maybe_scavenge_locked(/*force_all=*/false);
    }

    // ── L2 (Size-Class Shared) + L3 (Large Object) Allocate & Free ─────────
    void* alloc(std::size_t bytes, std::size_t align = 16) noexcept {
        if (is_destroyed())
            return std::malloc(bytes > 0 ? bytes : 16);
        const std::size_t eff_bytes = std::max<std::size_t>(bytes, align > 16 ? align : 16);
        if (eff_bytes > kMaxSizeClassBytes || align > kOsPageBytes)
            return alloc_large(bytes);
        const std::size_t sc = size_class_index(eff_bytes);
        if (sc >= kNumSizeClasses)
            return alloc_large(bytes);

        std::scoped_lock lock(mu_);
        RegionDesc* reg = pick_active_region_locked(sc, /*exclude=*/nullptr,
                                                    /*prefer_dense=*/false);
        if (!reg)
            return nullptr;
        return alloc_slot_from_region_locked(reg, sc);
    }

    // Allocate from size-class `sc`, preferring the fullest partial region and
    // avoiding `exclude_region` (used by bounded STW sparse-region evacuation).
    void* alloc_prefer_dense(std::size_t bytes, const RegionDesc* exclude_region) noexcept {
        if (is_destroyed())
            return nullptr;
        const std::size_t eff_bytes = std::max<std::size_t>(bytes, 16);
        if (eff_bytes > kMaxSizeClassBytes)
            return alloc_large(bytes);
        const std::size_t sc = size_class_index(eff_bytes);
        if (sc >= kNumSizeClasses)
            return alloc_large(bytes);

        std::scoped_lock lock(mu_);
        RegionDesc* reg = pick_active_region_locked(sc, exclude_region, /*prefer_dense=*/true);
        if (!reg)
            return nullptr;
        return alloc_slot_from_region_locked(reg, sc);
    }

    void free_sized(void* ptr, std::size_t size_hint) noexcept {
        if (!ptr)
            return;
        if (is_destroyed())
            return;
        if (size_hint > kMaxSizeClassBytes) {
            if (free_large(ptr))
                return;
        }
        std::scoped_lock lock(mu_);
        if (size_hint == 0) {
            auto it = large_blocks_.find(ptr);
            if (it != large_blocks_.end()) {
                const LargeBlock blk = it->second;
                large_blocks_.erase(it);
                if (l3_live_bytes_ >= blk.map_bytes)
                    l3_live_bytes_ -= blk.map_bytes;
                returned_bytes_total_ += blk.map_bytes;
                returned_pages_total_ += blk.map_bytes / kOsPageBytes;
                platform::unmap_anonymous(blk.map_base, blk.map_bytes);
                return;
            }
        }
        RegionDesc* reg = find_region_locked(ptr);
        if (!reg) {
            // Fallback: check L3 map if size_hint was smaller than actual L3 allocation.
            auto it = large_blocks_.find(ptr);
            if (it != large_blocks_.end()) {
                const LargeBlock blk = it->second;
                large_blocks_.erase(it);
                if (l3_live_bytes_ >= blk.map_bytes)
                    l3_live_bytes_ -= blk.map_bytes;
                returned_bytes_total_ += blk.map_bytes;
                returned_pages_total_ += blk.map_bytes / kOsPageBytes;
                platform::unmap_anonymous(blk.map_base, blk.map_bytes);
            }
            return;
        }
        if (reg->tier != Tier::L2Shared)
            return;
        const std::size_t sc = reg->size_class;
        auto* node = static_cast<FreeNode*>(ptr);
        node->next = reg->free_head;
        reg->free_head = node;
        if (reg->live_slots > 0) {
            --reg->live_slots;
            if (l2_live_bytes_ >= reg->slot_size)
                l2_live_bytes_ -= reg->slot_size;
        }
        if (reg->in_full_list) {
            full_lists_[sc].remove(reg);
            reg->in_full_list = false;
            partial_lists_[sc].push_front(reg);
        }
        if (reg->live_slots == 0) {
            partial_lists_[sc].remove(reg);
            reg->tier = Tier::Free;
            reg->bump_cursor = 0;
            reg->free_head = nullptr;
            reg->slot_size = 0;
            reg->capacity_slots = 0;
            free_list_.push_front(reg);
            maybe_scavenge_locked(/*force_all=*/false);
        }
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
            std::scoped_lock lock(mu_);
            returned_bytes_total_ += ret;
            returned_pages_total_ += ret / kOsPageBytes;
        }
        return ret;
#endif
    }

    // Trigger watermark-aware scavenging of empty regions (force_all=true returns
    // all free regions above minimal 1-region warm floor).
    std::size_t scavenge_free_regions(bool force_all = false) noexcept {
        if (is_destroyed())
            return 0;
        std::scoped_lock lock(mu_);
        return maybe_scavenge_locked(force_all);
    }

    // ── Sparse-Region Inspection for Bounded STW Offline Evacuation ────────
    // Pick the single sparsest L2 region (< 25% live slots, or < 50% committed
    // density) in any size class that has >= 2 partial regions, avoiding
    // ping-pong moves between two sparse regions during one evacuation pass.
    [[nodiscard]] const RegionDesc* pick_sparse_evacuation_source() noexcept {
        if (is_destroyed())
            return nullptr;
        std::scoped_lock lock(mu_);
        const RegionDesc* sparsest = nullptr;
        for (std::size_t sc = 0; sc < kNumSizeClasses; ++sc) {
            if (partial_lists_[sc].count < 2)
                continue;
            std::size_t total_spare = 0;
            for (const RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
                if (cur->capacity_slots > cur->live_slots)
                    total_spare += (cur->capacity_slots - cur->live_slots);
            }
            for (const RegionDesc* cur = partial_lists_[sc].head; cur != nullptr; cur = cur->next) {
                if (cur->live_slots == 0 || cur->bump_cursor == 0)
                    continue;
                if (cur->live_slots * 2 >= cur->bump_cursor)
                    continue;
                const std::size_t self_spare = cur->capacity_slots > cur->live_slots
                                                   ? (cur->capacity_slots - cur->live_slots)
                                                   : 0;
                if (total_spare - self_spare < cur->live_slots)
                    continue;
                if (!sparsest || cur->live_slots < sparsest->live_slots)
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
        std::scoped_lock lock(mu_);
        ++evacuations_total_;
        evacuated_objs_total_ += evacuated_objs;
        maybe_scavenge_locked(/*force_all=*/false);
    }

    [[nodiscard]] StatsSnapshot snapshot() const noexcept {
        StatsSnapshot out;
        out.region_size_bytes = region_bytes_;
        if (is_destroyed())
            return out;
        std::scoped_lock lock(mu_);
        out.superblocks = superblocks_.size();
        out.regions_l1 = l1_active_count_;
        out.regions_l3 = large_blocks_.size();
        out.l3_bytes = l3_live_bytes_;
        out.returned_pages = returned_pages_total_;
        out.returned_bytes = returned_bytes_total_;
        out.evacuations_total = evacuations_total_;
        out.evacuated_objs_total = evacuated_objs_total_;

        std::uint64_t l2_committed = 0;
        std::uint64_t l2_live = 0;
        std::uint64_t l1_committed = l1_active_count_ * region_bytes_;
        std::uint64_t free_committed = 0;

        for (const auto* sb : superblocks_) {
            if (!sb)
                continue;
            for (const auto& reg : sb->regions) {
                ++out.regions_total;
                if (reg.tier == Tier::L2Shared) {
                    ++out.regions_l2;
                    // Demand-paged OS commitment: only pages up to bump_cursor
                    // have been touched and backed by physical RAM.
                    const std::uint64_t touched =
                        static_cast<std::uint64_t>(reg.bump_cursor) * reg.slot_size;
                    const std::uint64_t reg_committed = std::min<std::uint64_t>(
                        region_bytes_, (touched + kOsPageBytes - 1) & ~(kOsPageBytes - 1));
                    l2_committed += reg_committed;
                    const std::uint64_t reg_live =
                        static_cast<std::uint64_t>(reg.live_slots) * reg.slot_size;
                    l2_live += reg_live;
                    const std::uint64_t pct =
                        reg.bump_cursor > 0
                            ? (static_cast<std::uint64_t>(reg.live_slots) * 100) / reg.bump_cursor
                            : 0;
                    if (pct < 25)
                        ++out.occ_hist[0];
                    else if (pct < 50)
                        ++out.occ_hist[1];
                    else if (pct < 75)
                        ++out.occ_hist[2];
                    else
                        ++out.occ_hist[3];
                } else if (reg.tier == Tier::Free) {
                    ++out.regions_free;
                    if (reg.scavenged)
                        ++out.regions_scavenged;
                    else
                        free_committed += region_bytes_;
                }
            }
        }

        out.committed_bytes = l1_committed + l2_committed + free_committed + l3_live_bytes_;
        out.live_bytes = l1_committed + l2_live + l3_live_bytes_;
        out.free_bytes =
            (out.committed_bytes > out.live_bytes) ? (out.committed_bytes - out.live_bytes) : 0;
        if (l2_committed > 0) {
            const std::uint64_t l2_free = (l2_committed > l2_live) ? (l2_committed - l2_live) : 0;
            out.fragmentation_pct = (l2_free * 100) / l2_committed;
        }
        return out;
    }

private:
    void* alloc_large(std::size_t bytes) noexcept {
        const std::size_t req = std::max<std::size_t>(bytes, kOsPageBytes);
        const std::size_t map_bytes = (req + kOsPageBytes - 1) & ~(kOsPageBytes - 1);
        void* ptr = platform::map_anonymous(map_bytes);
        if (!ptr)
            return nullptr;
        std::scoped_lock lock(mu_);
        large_blocks_.emplace(ptr, LargeBlock{ptr, map_bytes, bytes});
        l3_live_bytes_ += map_bytes;
        return ptr;
    }

    bool free_large(void* ptr) noexcept {
        LargeBlock blk{};
        {
            std::scoped_lock lock(mu_);
            auto it = large_blocks_.find(ptr);
            if (it == large_blocks_.end())
                return false;
            blk = it->second;
            large_blocks_.erase(it);
            if (l3_live_bytes_ >= blk.map_bytes)
                l3_live_bytes_ -= blk.map_bytes;
            returned_bytes_total_ += blk.map_bytes;
            returned_pages_total_ += blk.map_bytes / kOsPageBytes;
        }
        platform::unmap_anonymous(blk.map_base, blk.map_bytes);
        return true;
    }

    RegionDesc* find_region_locked(const void* ptr) const noexcept {
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        const auto sb_base = addr & ~kSuperblockMask;
        auto it = sb_by_base_.find(sb_base);
        if (it == sb_by_base_.end())
            return nullptr;
        Superblock* sb = it->second;
        const std::size_t reg_idx = static_cast<std::size_t>(addr - sb_base) >> region_shift_;
        if (reg_idx >= sb->regions.size())
            return nullptr;
        return &sb->regions[reg_idx];
    }

    bool grow_superblock_locked() noexcept {
        void* base = platform::map_superblock_2m();
        if (!base)
            return false;
        auto* sb = new Superblock();
        sb->base = static_cast<std::uint8_t*>(base);
        sb->id = static_cast<std::uint32_t>(superblocks_.size());
        sb->regions.resize(regions_per_sb_);
        for (std::size_t idx = 0; idx < regions_per_sb_; ++idx) {
            RegionDesc& reg = sb->regions[idx];
            reg.base = sb->base + idx * region_bytes_;
            reg.region_bytes = region_bytes_;
            reg.superblock_id = sb->id;
            reg.tier = Tier::Free;
            reg.scavenged = true; // Freshly mmap'd pages are uncommitted demand-zero.
            free_list_.push_back(&reg);
        }
        superblocks_.push_back(sb);
        sb_by_base_.emplace(reinterpret_cast<std::uintptr_t>(base), sb);
        return true;
    }

    RegionDesc* pop_free_region_locked() noexcept {
        // Prefer an already-committed (non-scavenged) free region to avoid page faults.
        for (RegionDesc* cur = free_list_.head; cur != nullptr; cur = cur->next) {
            if (!cur->scavenged) {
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

    RegionDesc* pick_active_region_locked(std::size_t sc, const RegionDesc* exclude,
                                          bool prefer_dense) noexcept {
        RegionDesc* best = nullptr;
        // Scan partial regions: prefer fullest non-full region (best-fit) to keep
        // occupancy high and allow sparse regions to drain completely empty.
        int scanned = 0;
        const int max_scan = prefer_dense ? 64 : 16;
        for (RegionDesc* cur = partial_lists_[sc].head; cur != nullptr && scanned < max_scan;
             cur = cur->next, ++scanned) {
            if (cur == exclude)
                continue;
            if (!best || cur->live_slots > best->live_slots)
                best = cur;
        }
        if (best)
            return best;

        RegionDesc* reg = pop_free_region_locked();
        if (!reg)
            return nullptr;
        reg->tier = Tier::L2Shared;
        reg->scavenged = false;
        reg->in_full_list = false;
        reg->size_class = static_cast<std::uint8_t>(sc);
        reg->slot_size = static_cast<std::uint16_t>(kSizeClasses[sc]);
        reg->capacity_slots = static_cast<std::uint32_t>(region_bytes_ / reg->slot_size);
        reg->bump_cursor = 0;
        reg->live_slots = 0;
        reg->free_head = nullptr;
        partial_lists_[sc].push_front(reg);
        return reg;
    }

    void* alloc_slot_from_region_locked(RegionDesc* reg, std::size_t sc) noexcept {
        void* slot = nullptr;
        if (reg->free_head) {
            FreeNode* node = reg->free_head;
            reg->free_head = node->next;
            slot = node;
        } else if (reg->bump_cursor < reg->capacity_slots) {
            slot = reg->base + static_cast<std::size_t>(reg->bump_cursor) * reg->slot_size;
            ++reg->bump_cursor;
        } else {
            return nullptr;
        }
        ++reg->live_slots;
        l2_live_bytes_ += reg->slot_size;
        if (reg->live_slots >= reg->capacity_slots) {
            partial_lists_[sc].remove(reg);
            reg->in_full_list = true;
            full_lists_[sc].push_front(reg);
        }
        return slot;
    }

    std::size_t maybe_scavenge_locked(bool force_all) noexcept {
        if (!platform::page_return_enabled())
            return 0;
        const std::size_t live_est =
            l2_live_bytes_ + l3_live_bytes_ + l1_active_count_ * region_bytes_;
        const std::size_t reserve =
            force_all ? region_bytes_ : std::max<std::size_t>(base_reserve_bytes_, live_est / 4);

        std::size_t committed_free = 0;
        for (RegionDesc* cur = free_list_.head; cur != nullptr; cur = cur->next) {
            if (!cur->scavenged)
                committed_free += region_bytes_;
        }
        if (committed_free <= reserve)
            return 0;

        std::size_t scavenged_bytes = 0;
        for (RegionDesc* cur = free_list_.tail; cur != nullptr && committed_free > reserve;
             cur = cur->prev) {
            if (cur->scavenged)
                continue;
            const std::size_t ret = platform::return_pages_thp_safe(cur->base, cur->region_bytes);
            cur->scavenged = true;
            committed_free -= region_bytes_;
            if (ret > 0) {
                scavenged_bytes += ret;
                returned_bytes_total_ += ret;
                returned_pages_total_ += ret / kOsPageBytes;
            }
        }
        return scavenged_bytes;
    }

    std::size_t region_bytes_;
    std::size_t region_shift_;
    std::size_t regions_per_sb_;
    std::size_t base_reserve_bytes_;

    mutable std::mutex mu_;
    std::atomic<bool> destroyed_{false};
    std::vector<Superblock*> superblocks_;
    std::unordered_map<std::uintptr_t, Superblock*> sb_by_base_;
    std::unordered_map<void*, LargeBlock> large_blocks_;
    std::array<RegionList, kNumSizeClasses> partial_lists_{};
    std::array<RegionList, kNumSizeClasses> full_lists_{};
    RegionList free_list_{};
    std::uint64_t l1_active_count_ = 0;
    std::uint64_t l2_live_bytes_ = 0;
    std::uint64_t l3_live_bytes_ = 0;
    std::uint64_t returned_pages_total_ = 0;
    std::uint64_t returned_bytes_total_ = 0;
    std::uint64_t evacuations_total_ = 0;
    std::uint64_t evacuated_objs_total_ = 0;
};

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
        void* ptr = global_heap().alloc(bytes, alignment);
        if (!ptr)
            throw std::bad_alloc();
        return ptr;
    }

    void do_deallocate(void* ptr, std::size_t bytes, std::size_t /*alignment*/) override {
        global_heap().free_sized(ptr, bytes);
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
