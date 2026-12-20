// epoch_arena.hh — Issue #6113: module-epoch immutable snapshot arena.
//
// A ModuleEpochArena owns one module revision's immutable compilation
// products. The builder side bump-allocates into large regions acquired from
// the process RegionHeap (#6110) and keeps allocation metadata in a small
// block list; seal() freezes the revision so readers expose columns as plain
// std::span views. Lifetime is managed by an atomic reference count: readers
// (for example old module snapshots in flight while a new epoch compiles)
// retain the old arena; when the last reference drops, every backing region
// returns to RegionHeap in one pass.
//
// Pure C++26 standard library. No PMR virtual allocation on this path.
#ifndef AURA_CORE_EPOCH_ARENA_HH
#define AURA_CORE_EPOCH_ARENA_HH

#include "core/region_heap.hh"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace aura::core {

// Process-wide observability counters. They back tests and diagnostics without
// adding a public engine query key.
inline std::atomic<std::uint64_t> g_module_epoch_arenas_created_total{0};
inline std::atomic<std::uint64_t> g_module_epoch_arenas_released_total{0};
inline std::atomic<std::uint64_t> g_module_epoch_arenas_live{0};
inline std::atomic<std::uint64_t> g_module_epoch_snapshots_sealed_total{0};
inline std::atomic<std::uint64_t> g_module_epoch_persistent_total{0};

struct ModuleEpochStats {
    std::uint32_t epoch = 0;
    std::uint32_t references = 0;
    bool sealed = false;
    std::size_t blocks = 0;
    std::size_t capacity_bytes = 0;
    std::size_t used_bytes = 0;
    std::uint64_t allocations = 0;
    bool persistent = false;
};

class ModuleEpochArena {
public:
    inline static constexpr std::size_t kInitialBlockBytes = 4uz * 1024;
    inline static constexpr std::size_t kPageAlignment = 4096;

    ModuleEpochArena(std::string module_key, std::uint32_t epoch)
        : module_key_(std::move(module_key))
        , epoch_(epoch) {
        g_module_epoch_arenas_created_total.fetch_add(1, std::memory_order_relaxed);
        g_module_epoch_arenas_live.fetch_add(1, std::memory_order_relaxed);
    }
    ~ModuleEpochArena() {
        for (const Block& block : blocks_) {
            if (block.base == nullptr)
                continue;
            freed_bytes_.fetch_add(block.size, std::memory_order_relaxed);
            if (block.aligned_new)
                ::operator delete(block.base, std::align_val_t{block.alignment});
            else
                region_heap::global_heap().free_large_direct(block.base);
        }
        blocks_.clear();
        g_module_epoch_arenas_released_total.fetch_add(1, std::memory_order_relaxed);
        g_module_epoch_arenas_live.fetch_sub(1, std::memory_order_relaxed);
    }
    ModuleEpochArena(const ModuleEpochArena&) = delete;
    ModuleEpochArena& operator=(const ModuleEpochArena&) = delete;
    ModuleEpochArena(ModuleEpochArena&&) = delete;
    ModuleEpochArena& operator=(ModuleEpochArena&&) = delete;

    // Create with one owning reference. Use ModuleEpochArenaPtr to hold it.
    [[nodiscard]] static ModuleEpochArena* create(std::string module_key = {},
                                                  std::uint32_t epoch = 0) {
        auto arena = std::make_unique<ModuleEpochArena>(std::move(module_key), epoch);
        return arena.release();
    }

    void retain() noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }
    void release() noexcept {
        if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
    }
    [[nodiscard]] std::uint32_t references() const noexcept {
        return refs_.load(std::memory_order_acquire);
    }

    [[nodiscard]] const std::string& module_key() const noexcept { return module_key_; }
    [[nodiscard]] std::uint32_t epoch() const noexcept { return epoch_; }
    [[nodiscard]] bool sealed() const noexcept { return sealed_.load(std::memory_order_acquire); }

    // Builder-side bump allocation. Returns nullptr when the arena is sealed;
    // callers create the next epoch instead of writing into a snapshot.
    [[nodiscard]] std::byte* allocate(std::size_t bytes,
                                      std::size_t alignment = alignof(std::max_align_t)) {
        if (bytes == 0)
            bytes = 1;
        if (alignment == 0 || !std::has_single_bit(alignment))
            throw std::bad_alloc();
        const std::scoped_lock lock(mu_);
        if (sealed_.load(std::memory_order_relaxed))
            return nullptr;
        const AllocSpec spec{bytes, alignment};
        if (try_bump_allocate(spec))
            return last_alloc_;
        const std::size_t overhead = alignment > kPageAlignment ? alignment : std::size_t{0};
        const std::size_t needed = bytes + overhead;
        const std::size_t block_bytes = std::max(kInitialBlockBytes, std::bit_ceil(needed));
        const bool direct_aligned = alignment > kPageAlignment;
        void* base = nullptr;
        if (direct_aligned) {
            base = ::operator new(block_bytes, std::align_val_t{alignment});
        } else {
            base = region_heap::global_heap().alloc_large_direct(block_bytes);
        }
        if (base == nullptr)
            throw std::bad_alloc();
        blocks_.push_back(
            Block{static_cast<std::byte*>(base), block_bytes, 0, direct_aligned, alignment});
        created_bytes_.fetch_add(block_bytes, std::memory_order_relaxed);
        if (!try_bump_allocate(spec))
            throw std::bad_alloc();
        return last_alloc_;
    }

    // Bump arenas keep every builder allocation until the epoch is released.
    void deallocate(void* /*ptr*/, std::size_t /*bytes*/, std::size_t /*alignment*/) noexcept {}

    template <typename T, typename... Args> [[nodiscard]] T* create_object(Args&&... args) {
        void* raw = allocate(sizeof(T), alignof(T));
        if (raw == nullptr)
            return nullptr;
        return std::construct_at(static_cast<T*>(raw), std::forward<Args>(args)...);
    }

    void seal() noexcept {
        const std::scoped_lock lock(mu_);
        if (sealed_.exchange(true, std::memory_order_acq_rel))
            return;
        g_module_epoch_snapshots_sealed_total.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue #6107: startup epochs promote to the persistent generation at the
    // end of the explicit startup phase without copying their RegionHeap slabs.
    void mark_startup_origin() noexcept { startup_origin_.store(true, std::memory_order_release); }

    [[nodiscard]] bool startup_origin() const noexcept {
        return startup_origin_.load(std::memory_order_acquire);
    }

    void promote_persistent() noexcept {
        if (persistent_.exchange(true, std::memory_order_acq_rel))
            return;
        g_module_epoch_persistent_total.fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] bool persistent() const noexcept {
        return persistent_.load(std::memory_order_acquire);
    }

    // Plain offset-free span view of a sealed allocation. Returns an empty
    // span before seal or when the range is not owned by this arena.
    template <typename T>
    [[nodiscard]] std::span<const T> sealed_span(const T* base, std::size_t count) const noexcept {
        if (!sealed() || base == nullptr)
            return {};
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
            return {};
        if (count != 0) {
            const auto begin_addr = reinterpret_cast<std::uintptr_t>(base);
            const auto end_addr = begin_addr + count * sizeof(T);
            bool inside = false;
            for (const Block& block : blocks_) {
                if (block.base == nullptr)
                    continue;
                const auto block_begin = reinterpret_cast<std::uintptr_t>(block.base);
                const auto block_end = block_begin + block.size;
                if (begin_addr >= block_begin && end_addr <= block_end) {
                    inside = true;
                    break;
                }
            }
            if (!inside)
                return {};
        }
        return std::span<const T>(base, count);
    }

    [[nodiscard]] ModuleEpochStats stats() const noexcept {
        ModuleEpochStats out;
        out.epoch = epoch_;
        out.references = refs_.load(std::memory_order_acquire);
        out.sealed = sealed();
        const std::scoped_lock lock(mu_);
        out.blocks = blocks_.size();
        for (const Block& block : blocks_)
            out.capacity_bytes += block.size;
        out.used_bytes = requested_bytes_.load(std::memory_order_relaxed);
        out.allocations = allocations_.load(std::memory_order_relaxed);
        out.persistent = persistent();
        return out;
    }

    [[nodiscard]] std::uint64_t created_bytes() const noexcept {
        return created_bytes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t freed_bytes() const noexcept {
        return freed_bytes_.load(std::memory_order_relaxed);
    }

private:
    struct Block {
        std::byte* base = nullptr;
        std::size_t size = 0;
        std::size_t used = 0;
        bool aligned_new = false;
        std::size_t alignment = 0;
    };

    struct AllocSpec {
        std::size_t bytes = 0;
        std::size_t alignment = 0;
    };

    [[nodiscard]] bool try_bump_allocate(const AllocSpec& spec) noexcept {
        last_alloc_ = nullptr;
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
        requested_bytes_.fetch_add(spec.bytes, std::memory_order_relaxed);
        allocations_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    std::string module_key_;
    std::uint32_t epoch_ = 0;
    std::atomic<std::uint32_t> refs_{1};
    std::atomic<bool> sealed_{false};
    std::atomic<bool> persistent_{false};
    std::atomic<bool> startup_origin_{false};
    mutable std::mutex mu_;
    std::vector<Block> blocks_;
    std::byte* last_alloc_ = nullptr;
    std::atomic<std::size_t> requested_bytes_{0};
    std::atomic<std::uint64_t> allocations_{0};
    std::atomic<std::uint64_t> created_bytes_{0};
    std::atomic<std::uint64_t> freed_bytes_{0};
};

// Intrusive reference-counted handle. The raw-pointer constructor adopts an
// existing reference; retain_borrowed() adds a new one.
class ModuleEpochArenaPtr {
public:
    ModuleEpochArenaPtr() noexcept = default;
    explicit ModuleEpochArenaPtr(ModuleEpochArena* arena) noexcept
        : arena_(arena) {}
    [[nodiscard]] static ModuleEpochArenaPtr retain_borrowed(ModuleEpochArena* arena) noexcept {
        if (arena != nullptr)
            arena->retain();
        return ModuleEpochArenaPtr(arena);
    }
    ModuleEpochArenaPtr(const ModuleEpochArenaPtr& other) noexcept
        : arena_(other.arena_) {
        if (arena_ != nullptr)
            arena_->retain();
    }
    ModuleEpochArenaPtr(ModuleEpochArenaPtr&& other) noexcept
        : arena_(std::exchange(other.arena_, nullptr)) {}
    ModuleEpochArenaPtr& operator=(const ModuleEpochArenaPtr& other) noexcept {
        if (this == &other)
            return *this;
        if (other.arena_ != nullptr)
            other.arena_->retain();
        reset();
        arena_ = other.arena_;
        return *this;
    }
    ModuleEpochArenaPtr& operator=(ModuleEpochArenaPtr&& other) noexcept {
        if (this == &other)
            return *this;
        reset();
        arena_ = std::exchange(other.arena_, nullptr);
        return *this;
    }
    ~ModuleEpochArenaPtr() { reset(); }

    void reset() noexcept {
        if (arena_ != nullptr) {
            arena_->release();
            arena_ = nullptr;
        }
    }
    [[nodiscard]] ModuleEpochArena* get() const noexcept { return arena_; }
    [[nodiscard]] ModuleEpochArena* operator->() const noexcept { return arena_; }
    [[nodiscard]] ModuleEpochArena& operator*() const noexcept { return *arena_; }
    [[nodiscard]] explicit operator bool() const noexcept { return arena_ != nullptr; }

private:
    ModuleEpochArena* arena_ = nullptr;
};

} // namespace aura::core

#endif // AURA_CORE_EPOCH_ARENA_HH
