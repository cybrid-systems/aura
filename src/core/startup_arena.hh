// startup_arena.hh - Issue #6107: startup-phase persistent bump arena.
//
// The startup phase is an explicit process/evaluator flag set before the
// service constructs its heap and cleared after entry evaluation or first
// listen readiness. Long-lived startup metadata is bump-allocated from
// RegionHeap-backed chunks; seal_and_promote() marks the whole arena as a
// persistent epoch so the GC can keep it out of young-generation churn.
// Per-module startup slices remain owned by #6113 ModuleEpochArena and are
// released by gc_module/reset_module.
#ifndef AURA_CORE_STARTUP_ARENA_HH
#define AURA_CORE_STARTUP_ARENA_HH

#include "core/region_heap.hh"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace aura::core {

inline std::atomic<bool> g_startup_phase_active{false};
inline std::atomic<std::uint64_t> g_startup_arena_alloc_bytes_total{0};
inline std::atomic<std::uint64_t> g_startup_arena_freed_bytes_total{0};
inline std::atomic<std::uint64_t> g_startup_arena_promotions_total{0};

inline void begin_startup_phase() noexcept {
    g_startup_phase_active.store(true, std::memory_order_release);
}

inline void end_startup_phase() noexcept {
    g_startup_phase_active.store(false, std::memory_order_release);
}

[[nodiscard]] inline bool startup_phase_active() noexcept {
    return g_startup_phase_active.load(std::memory_order_acquire);
}

struct StartupArenaStats {
    std::size_t blocks = 0;
    std::size_t capacity_bytes = 0;
    std::size_t used_bytes = 0;
    std::uint64_t allocations = 0;
    std::uint64_t retired_records = 0;
    std::uint64_t retired_bytes = 0;
    bool sealed = false;
    bool persistent = false;
};

struct StartupModuleRecord {
    std::uint64_t module_epoch = 0;
    std::uint64_t source_bytes = 0;
    const void* module_arena = nullptr;
    const void* module_env = nullptr;
    std::size_t pair_begin = 0;
    std::size_t pair_end = 0;
    std::size_t cell_begin = 0;
    std::size_t cell_end = 0;
    std::size_t string_begin = 0;
    std::size_t string_end = 0;
    std::size_t vector_begin = 0;
    std::size_t vector_end = 0;
    bool retired = false;
};

class StartupBumpArena final {
public:
    StartupBumpArena() = default;
    ~StartupBumpArena() { release_(); }

    StartupBumpArena(const StartupBumpArena&) = delete;
    StartupBumpArena& operator=(const StartupBumpArena&) = delete;
    StartupBumpArena(StartupBumpArena&&) = delete;
    StartupBumpArena& operator=(StartupBumpArena&&) = delete;

    void begin_phase() noexcept {
        sealed_.store(false, std::memory_order_release);
        persistent_.store(false, std::memory_order_release);
    }

    [[nodiscard]] void* allocate(std::size_t bytes,
                                 std::size_t alignment = alignof(std::max_align_t)) {
        if (bytes == 0)
            bytes = 1;
        if (alignment == 0 || !std::has_single_bit(alignment))
            return nullptr;
        const AllocSpec spec{bytes, alignment};
        const std::scoped_lock lock(mu_);
        if (sealed_.load(std::memory_order_acquire))
            return nullptr;
        if (try_bump_(spec))
            return last_alloc_;
        const std::size_t overhead = spec.alignment > kInitialBlockBytes ? spec.alignment : 0;
        const std::size_t needed =
            (spec.bytes > std::numeric_limits<std::size_t>::max() - overhead - kInitialBlockBytes)
                ? std::numeric_limits<std::size_t>::max()
                : spec.bytes + overhead + kInitialBlockBytes;
        if (needed == std::numeric_limits<std::size_t>::max())
            throw std::bad_alloc();
        const std::size_t block_bytes = std::max(kInitialBlockBytes, needed);
        void* raw = region_heap::global_heap().alloc_large_direct(block_bytes);
        if (raw == nullptr)
            throw std::bad_alloc();
        blocks_.push_back(Block{static_cast<std::byte*>(raw), block_bytes, 0});
        if (!try_bump_(spec))
            throw std::bad_alloc();
        return last_alloc_;
    }

    template <typename T, typename... Args> [[nodiscard]] T* create(Args&&... args) {
        void* raw = allocate(sizeof(T), alignof(T));
        if (raw == nullptr)
            return nullptr;
        return std::construct_at(static_cast<T*>(raw), std::forward<Args>(args)...);
    }

    void seal_and_promote() noexcept {
        const std::scoped_lock lock(mu_);
        sealed_.store(true, std::memory_order_release);
        if (!persistent_.exchange(true, std::memory_order_acq_rel)) {
            g_startup_arena_promotions_total.fetch_add(1, std::memory_order_relaxed);
            g_startup_arena_alloc_bytes_total.fetch_add(used_bytes_.load(std::memory_order_relaxed),
                                                        std::memory_order_relaxed);
        }
    }

    void note_retired(std::size_t bytes) noexcept {
        retired_records_.fetch_add(1, std::memory_order_relaxed);
        retired_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }

    [[nodiscard]] bool sealed() const noexcept { return sealed_.load(std::memory_order_acquire); }

    [[nodiscard]] bool persistent() const noexcept {
        return persistent_.load(std::memory_order_acquire);
    }

    [[nodiscard]] StartupArenaStats stats() const noexcept {
        const std::scoped_lock lock(mu_);
        StartupArenaStats result;
        result.blocks = blocks_.size();
        for (const Block& block : blocks_)
            result.capacity_bytes += block.size;
        result.used_bytes = used_bytes_.load(std::memory_order_relaxed);
        result.allocations = allocations_.load(std::memory_order_relaxed);
        result.retired_records = retired_records_.load(std::memory_order_relaxed);
        result.retired_bytes = retired_bytes_.load(std::memory_order_relaxed);
        result.sealed = sealed_.load(std::memory_order_relaxed);
        result.persistent = persistent_.load(std::memory_order_relaxed);
        return result;
    }

    [[nodiscard]] std::size_t used_bytes() const noexcept {
        return used_bytes_.load(std::memory_order_relaxed);
    }

private:
    static constexpr std::size_t kInitialBlockBytes = 16uz * 1024;
    struct Block {
        std::byte* base = nullptr;
        std::size_t size = 0;
        std::size_t used = 0;
    };
    struct AllocSpec {
        std::size_t bytes = 0;
        std::size_t alignment = 0;
    };

    [[nodiscard]] bool try_bump_(const AllocSpec& spec) noexcept {
        if (blocks_.empty())
            return false;
        Block& block = blocks_.back();
        std::span<std::byte> remainder(block.base, block.size);
        remainder = remainder.subspan(block.used);
        void* candidate = remainder.data();
        std::size_t space = remainder.size();
        void* aligned = std::align(spec.alignment, spec.bytes, candidate, space);
        if (aligned == nullptr)
            return false;
        block.used = block.size - space + spec.bytes;
        last_alloc_ = static_cast<std::byte*>(aligned);
        used_bytes_.fetch_add(spec.bytes, std::memory_order_relaxed);
        allocations_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void release_() noexcept {
        std::uint64_t freed = 0;
        for (const Block& block : blocks_) {
            if (block.base == nullptr)
                continue;
            region_heap::global_heap().free_large_direct(block.base);
            freed += block.size;
        }
        if (freed != 0)
            g_startup_arena_freed_bytes_total.fetch_add(freed, std::memory_order_relaxed);
        blocks_.clear();
    }

    mutable std::mutex mu_;
    std::vector<Block> blocks_;
    void* last_alloc_ = nullptr;
    std::atomic<bool> sealed_{false};
    std::atomic<bool> persistent_{false};
    std::atomic<std::size_t> used_bytes_{0};
    std::atomic<std::uint64_t> allocations_{0};
    std::atomic<std::uint64_t> retired_records_{0};
    std::atomic<std::uint64_t> retired_bytes_{0};
};

} // namespace aura::core

#endif // AURA_CORE_STARTUP_ARENA_HH
