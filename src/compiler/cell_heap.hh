// The module baseline predates these stable-address heaps. Their structural
// checks (raw block pointers, fixed atomic arrays, bit offsets) stay
// suppressed here instead of being written into the baseline, matching the
// region_heap.hh convention.
// NOLINTBEGIN(bugprone-signed-bitwise, bugprone-unhandled-self-assignment,
// cert-oop54-cpp, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-definitions-in-headers, misc-explicit-constructor,
// modernize-return-braced-init-list, portability-avoid-pragma-once,
// readability-identifier-length)
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stdexcept>

#include "compiler/slot_index.hh"

// Issue #5476: stable-address, atomically readable cell heap.
//
// cells_ used to be a pmr::vector<EvalValue>; Env::lookup reads a cell on
// every variable reference while another body may alloc_cell (push_back)
// and reallocate the vector. Locking per lookup cost 4x on hot recursion
// (measured 1710ms -> 6.3s on the 2M recursion bench), so the storage is
// chunked instead: fixed blocks of std::atomic<int64_t> (EvalValue is a
// single int64), block pointers published in a fixed atomic array, and a
// published size with release/acquire ordering. Readers never lock and
// never chase a reallocating buffer.
namespace aura::compiler {

class CellHeap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kMaxBlocks = 4096; // 16M cells
    static constexpr std::size_t kMaxCells = kMaxBlocks * kBlockSize;

    struct Block {
        std::array<std::atomic<std::int64_t>, kBlockSize> v;
    };

    CellHeap() noexcept {
        for (auto& p : blocks_)
            p.store(nullptr, std::memory_order_relaxed);
    }
    ~CellHeap() {
        for (auto& p : blocks_) {
            Block* b = p.load(std::memory_order_relaxed);
            delete b;
        }
    }
    CellHeap(const CellHeap&) = delete;
    CellHeap& operator=(const CellHeap&) = delete;
    CellHeap(CellHeap&&) = delete;
    CellHeap& operator=(CellHeap&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return published_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    // Fail-closed slot access (2026-12-09 review). A cell id can arrive
    // stale (slot released by GC), from another body's heap, or corrupted;
    // block_at now range-checks the directory and this path tolerates a
    // null block instead of dereferencing it. CellBitmap::get already
    // returns false for the same two cases; the payload heap was the outlier.
    [[nodiscard]] types::EvalValue get(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        if (b == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, i);
            return types::make_void();
        }
        return types::EvalValue(b->v[i & kBlockMask].load(std::memory_order_relaxed));
    }
    [[nodiscard]] types::EvalValue operator[](std::size_t i) const noexcept { return get(i); }

    // ── typed access surface (SlotHeap, 2026-12-09 design) ──
    using value_type = types::EvalValue;

    [[nodiscard]] std::size_t slot_count() const noexcept { return size(); }
    [[nodiscard]] types::EvalValue load_slot(CellSlotId slot) const noexcept {
        return get(slot.raw());
    }
    bool store_slot(CellSlotId slot, types::EvalValue v) noexcept {
        const std::size_t i = slot.raw();
        const std::size_t b = i >> kBlockShift;
        if (b >= kMaxBlocks) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, i);
            return false;
        }
        Block* blk = blocks_[b].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, i);
            return false;
        }
        blk->v[i & kBlockMask].store(v.val, std::memory_order_release);
        return true;
    }

    class Ref {
    public:
        Ref(CellHeap& h, std::size_t i) noexcept
            : heap_(&h)
            , i_(i) {}
        operator types::EvalValue() const noexcept { return heap_->get(i_); }
        Ref& operator=(types::EvalValue v) noexcept {
            heap_->write(i_, v);
            return *this;
        }
        Ref& operator=(const Ref& o) noexcept { return *this = static_cast<types::EvalValue>(o); }

    private:
        CellHeap* heap_;
        std::size_t i_;
    };
    [[nodiscard]] Ref operator[](std::size_t i) noexcept { return Ref(*this, i); }

    void push_back(types::EvalValue v) {
        std::scoped_lock lock(mu_);
        const std::size_t i = published_.load(std::memory_order_relaxed);
        if (i >= kMaxCells) [[unlikely]]
            throw std::length_error("CellHeap: cell capacity exceeded (kMaxBlocks * kBlockSize)");
        Block* b = ensure_block(i);
        b->v[i & kBlockMask].store(v.val, std::memory_order_relaxed);
        published_.store(i + 1, std::memory_order_release);
    }
    void pop_back() {
        std::scoped_lock lock(mu_);
        const std::size_t n = published_.load(std::memory_order_relaxed);
        if (n != 0)
            published_.store(n - 1, std::memory_order_release);
    }
    void resize(std::size_t n) {
        if (n > kMaxCells) [[unlikely]]
            throw std::length_error("CellHeap: cell capacity exceeded (kMaxBlocks * kBlockSize)");
        std::scoped_lock lock(mu_);
        const std::size_t old = published_.load(std::memory_order_relaxed);
        if (n > old) {
            for (std::size_t i = old; i < n; ++i)
                ensure_block(i)->v[i & kBlockMask].store(0, std::memory_order_relaxed);
        }
        published_.store(n, std::memory_order_release);
    }
    void clear() noexcept {
        std::scoped_lock lock(mu_);
        published_.store(0, std::memory_order_release);
    }
    // Issue #5738: release completely unused tail blocks under STW quiescence so
    // CellHeap capacity does not ratchet forever after a spike-and-free.
    std::size_t release_unused_tail_blocks() noexcept {
        const std::scoped_lock lock(mu_);
        const std::size_t live_count = published_.load(std::memory_order_relaxed);
        const std::size_t keep_blocks = (live_count + kBlockSize - 1) >> kBlockShift;
        std::size_t freed = 0;
        for (std::size_t block_index = keep_blocks; block_index < kMaxBlocks; ++block_index) {
            const Block* block = blocks_[block_index].load(std::memory_order_relaxed);
            if (block != nullptr) {
                blocks_[block_index].store(nullptr, std::memory_order_release);
                delete block;
                ++freed;
            }
        }
        return freed;
    }
    void shrink_to_fit() noexcept {}

    // Issue #5636: each live block is value-initialized, so it is resident.
    [[nodiscard]] std::size_t account_bytes() const noexcept {
        std::size_t n = 0;
        for (const auto& p : blocks_)
            if (p.load(std::memory_order_acquire) != nullptr)
                n += sizeof(Block);
        return n;
    }

private:
    [[nodiscard]] Block* block_at(std::size_t i) const noexcept {
        const std::size_t b = i >> kBlockShift;
        if (b >= kMaxBlocks) [[unlikely]]
            return nullptr;
        return blocks_[b].load(std::memory_order_acquire);
    }
    Block* ensure_block(std::size_t i) {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks) [[unlikely]]
            throw std::length_error("CellHeap: cell capacity exceeded (kMaxBlocks * kBlockSize)");
        Block* b = blocks_[bi].load(std::memory_order_acquire);
        if (b != nullptr)
            return b;
        b = new Block{};
        for (auto& c : b->v)
            c.store(0, std::memory_order_relaxed);
        blocks_[bi].store(b, std::memory_order_release);
        return b;
    }
    void write(std::size_t i, types::EvalValue v) noexcept {
        // The slot was published before this reader got its id; the block
        // pointer is stable, so an atomic store is enough. An unpublished or
        // foreign slot has no block: drop the write instead of dereferencing
        // null (fail-closed, same policy as get).
        Block* b = block_at(i);
        if (b == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, i);
            return;
        }
        b->v[i & kBlockMask].store(v.val, std::memory_order_release);
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::atomic<std::size_t> published_{0};
    std::mutex mu_;
};

// Issue #5740: per-cell boolean flags with the same stable-block layout as
// CellHeap. cells_ itself is already chunked (#5476), so a store no longer
// needs the global alloc_storage_lock_ for the cell payload; the remaining
// per-store bookkeeping (workspace-root bit, explicit-'() bit) used
// std::vector<uint8_t> and therefore still took the lock. Readers of this
// bitmap are lock-free; only the first block allocation takes a mutex.
class CellBitmap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kWordsPerBlock = kBlockSize / 64;
    static constexpr std::size_t kMaxBlocks = 8192; // 32M slots

    struct Block {
        std::array<std::atomic<std::uint64_t>, kWordsPerBlock> w;
    };

    CellBitmap() noexcept {
        for (auto& p : blocks_)
            p.store(nullptr, std::memory_order_relaxed);
    }
    ~CellBitmap() {
        for (auto& p : blocks_) {
            Block* b = p.load(std::memory_order_relaxed);
            delete b;
        }
    }
    CellBitmap(const CellBitmap&) = delete;
    CellBitmap& operator=(const CellBitmap&) = delete;
    CellBitmap(CellBitmap&&) = delete;
    CellBitmap& operator=(CellBitmap&&) = delete;

    [[nodiscard]] bool get(std::size_t i) const noexcept {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks)
            return false;
        const Block* b = blocks_[bi].load(std::memory_order_acquire);
        if (b == nullptr)
            return false;
        const std::size_t word = (i & kBlockMask) >> 6;
        const std::uint64_t bit = std::uint64_t{1} << (i & 63);
        return (b->w[word].load(std::memory_order_relaxed) & bit) != 0;
    }

    void set(std::size_t i) {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks)
            return;
        Block* b = ensure_block(bi);
        const std::size_t word = (i & kBlockMask) >> 6;
        b->w[word].fetch_or(std::uint64_t{1} << (i & 63), std::memory_order_release);
        note_high_water(i + 1);
    }

    void clear(std::size_t i) noexcept {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks)
            return;
        Block* b = blocks_[bi].load(std::memory_order_acquire);
        if (b == nullptr)
            return;
        const std::size_t word = (i & kBlockMask) >> 6;
        b->w[word].fetch_and(~(std::uint64_t{1} << (i & 63)), std::memory_order_release);
    }

    // Issue #5856: clear n bits starting at start in one pass. Used for a
    // freshly claimed bulk range, before it is published; no other writer
    // can own those bits, and the atomic store keeps a concurrent reader's
    // fetch_or/clear well-defined.
    void clear_range(std::size_t start, std::size_t n) noexcept {
        std::size_t end = start + n;
        for (std::size_t i = start; i < end;) {
            const std::size_t bi = i >> kBlockShift;
            if (bi >= kMaxBlocks)
                return;
            Block* b = blocks_[bi].load(std::memory_order_acquire);
            const std::size_t blk_end = std::min(end, (bi + 1) << kBlockShift);
            if (b == nullptr) {
                i = blk_end;
                continue;
            }
            const std::size_t word = (i & kBlockMask) >> 6;
            const std::size_t bit = i & 63;
            if (bit == 0 && blk_end - i >= 64) {
                b->w[word].store(0, std::memory_order_release);
                i += 64;
            } else {
                const std::size_t take = std::min<std::size_t>(64 - bit, blk_end - i);
                const std::uint64_t mask =
                    (take >= 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << take) - 1) << bit);
                b->w[word].fetch_and(~mask, std::memory_order_release);
                i += take;
            }
        }
    }

    // Used by panic restore: marks at ids >= n are dropped. Bits below n
    // are untouched. The next mint of a truncated id clears its own bit.
    void clear_from(std::size_t n) noexcept {
        const std::size_t hi = high_water_.load(std::memory_order_acquire);
        if (n >= hi)
            return;
        std::size_t i = n;
        while (i < hi) {
            const std::size_t bi = i >> kBlockShift;
            Block* b = bi < kMaxBlocks ? blocks_[bi].load(std::memory_order_acquire) : nullptr;
            if (b == nullptr) {
                i = (bi + 1) << kBlockShift;
                continue;
            }
            const std::size_t word = (i & kBlockMask) >> 6;
            const std::size_t bit = i & 63;
            if (bit != 0) {
                const std::uint64_t keep = (std::uint64_t{1} << bit) - 1;
                b->w[word].fetch_and(keep, std::memory_order_release);
                i = (i | 63) + 1; // advance past this word
            } else {
                b->w[word].store(0, std::memory_order_release);
                i += 64;
            }
        }
        high_water_.store(n, std::memory_order_release);
    }

    [[nodiscard]] std::size_t high_water() const noexcept {
        return high_water_.load(std::memory_order_acquire);
    }

    void clear_all() noexcept { clear_from(0); }

    std::size_t release_unused_tail_blocks(std::size_t keep_slots) noexcept {
        const std::scoped_lock lock(mu_);
        const std::size_t keep_blocks = (keep_slots + kBlockSize - 1) >> kBlockShift;
        std::size_t freed = 0;
        for (std::size_t block_index = keep_blocks; block_index < kMaxBlocks; ++block_index) {
            const Block* block = blocks_[block_index].load(std::memory_order_relaxed);
            if (block != nullptr) {
                blocks_[block_index].store(nullptr, std::memory_order_release);
                delete block;
                ++freed;
            }
        }
        if (high_water_.load(std::memory_order_relaxed) > keep_slots)
            high_water_.store(keep_slots, std::memory_order_release);
        return freed;
    }

    void snapshot_to(std::vector<std::uint8_t>& dest, std::size_t count) const {
        dest.assign(count, 0);
        const std::size_t limit = std::min(count, high_water_.load(std::memory_order_acquire));
        std::size_t idx = 0;
        while (idx < limit) {
            const std::size_t block_idx = idx >> kBlockShift;
            const Block* block = block_idx < kMaxBlocks
                                     ? blocks_[block_idx].load(std::memory_order_acquire)
                                     : nullptr;
            const std::size_t block_end = std::min(limit, (block_idx + 1) << kBlockShift);
            if (block == nullptr) {
                idx = block_end;
                continue;
            }
            while (idx < block_end) {
                const std::size_t word_idx = (idx & kBlockMask) >> 6;
                const std::uint64_t bits = block->w[word_idx].load(std::memory_order_relaxed);
                const std::size_t word_end = std::min(block_end, (idx | 63) + 1);
                if (bits != 0) {
                    for (std::size_t slot = idx; slot < word_end; ++slot) {
                        if ((bits & (std::uint64_t{1} << (slot & 63))) != 0)
                            dest[slot] = 1;
                    }
                }
                idx = word_end;
            }
        }
    }

    [[nodiscard]] std::size_t account_bytes() const noexcept {
        std::size_t total = 0;
        for (const auto& ptr : blocks_) {
            if (ptr.load(std::memory_order_acquire) != nullptr)
                total += sizeof(Block);
        }
        return total;
    }

private:
    void note_high_water(std::size_t n) noexcept {
        std::size_t cur = high_water_.load(std::memory_order_relaxed);
        while (cur < n && !high_water_.compare_exchange_weak(cur, n, std::memory_order_relaxed,
                                                             std::memory_order_relaxed)) {
        }
    }
    Block* ensure_block(std::size_t bi) {
        Block* b = blocks_[bi].load(std::memory_order_acquire);
        if (b != nullptr)
            return b;
        std::scoped_lock lock(mu_);
        b = blocks_[bi].load(std::memory_order_relaxed);
        if (b != nullptr)
            return b;
        b = new Block{};
        for (auto& w : b->w)
            w.store(0, std::memory_order_relaxed);
        blocks_[bi].store(b, std::memory_order_release);
        return b;
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::atomic<std::size_t> high_water_{0};
    std::mutex mu_;
};

} // namespace aura::compiler

// NOLINTEND(bugprone-signed-bitwise, bugprone-unhandled-self-assignment,
// cert-oop54-cpp, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-definitions-in-headers, misc-explicit-constructor,
// modernize-return-braced-init-list, portability-avoid-pragma-once,
// readability-identifier-length)
