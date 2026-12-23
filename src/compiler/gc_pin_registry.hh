#include "core/scale_constants.hh"
// Issue #5909: evaluator cell slots a subsystem keeps by id but no Env or
// fiber segment names (the #5491 tier self cells).
//
// The slot is excluded from the sweep's freelist instead of being added to
// the mark roots. Marking it looked equivalent but joined the sticky
// generation accounting: a young pinned cell marked seen=1 in a minor cycle
// was never promoted, and the controller stopped cycling on a loaded runner
// (test_periodic_full_gc_reclaims_dead_old_objects). The sweep-side
// exclusion has no effect on generations or pacing.
//
// Self-contained on purpose: this header is included from two module
// purviews before the value module is visible, so it must not name any
// EvalValue type (a plain HeaderBitmap keyed by slot index only).
//
// The registry is shared_ptr-owned: an IRDefineEnvBinding released after the
// Evaluator still clears its bit through live storage.
// Structural bitmap checks (fixed atomic arrays, bit offsets, raw blocks)
// are suppressed here instead of being written into the clang-tidy baseline,
// matching the cell_heap.hh / region_heap.hh convention.
// NOLINTBEGIN(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// readability-implicit-bool-conversion)
#ifndef AURA_COMPILER_GC_PIN_REGISTRY_HH
#define AURA_COMPILER_GC_PIN_REGISTRY_HH

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace aura::compiler {

// Lock-free slot bitmap (4096 slots per block, up to 16M slots). get() is the
// sweep-side hot path and never allocates; set() allocates a block once.
class GcPinBitmap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kWordsPerBlock = kBlockSize / 64;
    static constexpr std::size_t kMaxBlocks = 4096; // 16M slots

    GcPinBitmap() noexcept {
        for (auto& block : blocks_)
            block.store(nullptr, std::memory_order_relaxed);
    }
    ~GcPinBitmap() {
        for (auto& block : blocks_)
            delete block.load(std::memory_order_relaxed);
    }
    GcPinBitmap(const GcPinBitmap&) = delete;
    GcPinBitmap& operator=(const GcPinBitmap&) = delete;
    GcPinBitmap(GcPinBitmap&&) = delete;
    GcPinBitmap& operator=(GcPinBitmap&&) = delete;

    [[nodiscard]] bool get(std::size_t slot) const noexcept {
        const Block* block = block_at(slot);
        if (block == nullptr)
            return false;
        const std::uint64_t word =
            block->words[(slot & kBlockMask) >> 6].load(std::memory_order_acquire);
        return (word >> (slot & ::aura::scale::kSixtyThree)) & 1U;
    }

    void set(std::size_t slot) {
        Block* block = ensure_block(slot);
        if (block == nullptr)
            return;
        block->words[(slot & kBlockMask) >> 6].fetch_or(
            std::uint64_t{1} << (slot & ::aura::scale::kSixtyThree), std::memory_order_acq_rel);
    }

    void clear(std::size_t slot) noexcept {
        Block* block = block_at(slot);
        if (block == nullptr)
            return;
        block->words[(slot & kBlockMask) >> 6].fetch_and(
            ~(std::uint64_t{1} << (slot & ::aura::scale::kSixtyThree)), std::memory_order_acq_rel);
    }

private:
    struct Block {
        std::array<std::atomic<std::uint64_t>, kWordsPerBlock> words{};
    };

    [[nodiscard]] Block* block_at(std::size_t slot) const noexcept {
        const std::size_t index = slot >> kBlockShift;
        if (index >= kMaxBlocks)
            return nullptr;
        return blocks_[index].load(std::memory_order_acquire);
    }

    Block* ensure_block(std::size_t slot) {
        const std::size_t index = slot >> kBlockShift;
        if (index >= kMaxBlocks)
            return nullptr;
        Block* block = blocks_[index].load(std::memory_order_acquire);
        if (block != nullptr)
            return block;
        std::scoped_lock lock(grow_mutex_);
        block = blocks_[index].load(std::memory_order_acquire);
        if (block == nullptr) {
            block = new Block{};
            for (auto& word : block->words)
                word.store(0, std::memory_order_relaxed);
            blocks_[index].store(block, std::memory_order_release);
        }
        return block;
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::mutex grow_mutex_;
};

struct GcPinRegistry {
    GcPinBitmap pinned;

    // Issue #6111: optional mirror into CellHeap::Block::header pin_bits /
    // pin_count. The callback is detached before the owning Evaluator's
    // CellHeap is torn down; the shared_ptr registry may outlive it.
    using PinMirrorFn = void (*)(void* ctx, std::size_t slot, bool set) noexcept;

    void attach_mirror(void* ctx, PinMirrorFn fn) noexcept {
        mirror_ctx_.store(ctx, std::memory_order_release);
        mirror_fn_.store(fn, std::memory_order_release);
    }
    void detach_mirror() noexcept {
        mirror_fn_.store(nullptr, std::memory_order_release);
        mirror_ctx_.store(nullptr, std::memory_order_release);
    }
    void mirror_pin(std::size_t slot, bool set) noexcept {
        const auto fn = mirror_fn_.load(std::memory_order_acquire);
        void* const ctx = mirror_ctx_.load(std::memory_order_acquire);
        if (fn != nullptr && ctx != nullptr)
            fn(ctx, slot, set);
    }
    void clear_pin(std::size_t slot) noexcept {
        pinned.clear(slot);
        mirror_pin(slot, false);
    }
    void set_pin(std::size_t slot) {
        pinned.set(slot);
        mirror_pin(slot, true);
    }

private:
    std::atomic<PinMirrorFn> mirror_fn_{nullptr};
    std::atomic<void*> mirror_ctx_{nullptr};
};

} // namespace aura::compiler

// NOLINTEND(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// readability-implicit-bool-conversion)

#endif // AURA_COMPILER_GC_PIN_REGISTRY_HH
