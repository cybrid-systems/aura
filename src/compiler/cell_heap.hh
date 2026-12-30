#include "core/scale_constants.hh"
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
#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <stdexcept>
#include <vector>

#ifndef AURA_COMPILER_GC_HEAP_REGISTRY_HH
#include "compiler/gc_heap_registry.hh"
#endif
#include "compiler/gc_slab_header.hh"
#include "compiler/slot_index.hh"
#include "core/region_heap.hh"

// Issue #5476 / #6111: stable-address, atomically readable cell heap.
// Each 4096-cell slab carries an embedded GcSlabHeader (mark/free/pin bits,
// live/pin counts, card mask) and a fixed per-slot request-arena owner array,
// so sweep no longer chases cell_on_freelist_eval_ / cell_arena_owner_ vector
// resizes or separate side tables. `v` remains a contiguous array at a fixed
// offset inside the slab so fail-closed slot reads/writes and the published
// high-water contract are unchanged.
namespace aura::compiler {

class CellHeap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kMaxBlocks = 4096; // 16M cells
    static constexpr std::size_t kMaxCells = kMaxBlocks * kBlockSize;

    struct Block {
        GcSlabHeader header;
        alignas(4096) std::array<std::atomic<std::uint64_t>, kBlockSize> owners;
        std::array<std::atomic<std::int64_t>, kBlockSize> v;
    };

    CellHeap() noexcept {
        for (auto& p : blocks_)
            p.store(nullptr, std::memory_order_relaxed);
    }
    ~CellHeap() {
        for (auto& p : blocks_) {
            Block* b = p.load(std::memory_order_relaxed);
            destroy_block(b);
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

    [[nodiscard]] types::EvalValue get(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        if (b == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, i);
            return types::make_void();
        }
        if (b->header.reclaimed.load(std::memory_order_acquire) != 0) [[unlikely]]
            return types::make_void();
        return types::EvalValue(b->v[i & kBlockMask].load(std::memory_order_acquire));
    }
    [[nodiscard]] types::EvalValue operator[](std::size_t i) const noexcept { return get(i); }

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
        revive_if_reclaimed(blk);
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
        Block* b = ensure_block_locked(i);
        revive_if_reclaimed(b);
        mark_new_live_slot(b, i & kBlockMask);
        aura::asan::unpoison(&b->v[i & kBlockMask], sizeof(b->v[0]));
        b->v[i & kBlockMask].store(v.val, std::memory_order_relaxed);
        published_.store(i + 1, std::memory_order_release);
    }
    void pop_back() {
        std::scoped_lock lock(mu_);
        const std::size_t n = published_.load(std::memory_order_relaxed);
        if (n != 0) {
            published_.store(n - 1, std::memory_order_release);
            refresh_live_counts_locked();
        }
    }
    void resize(std::size_t n) {
        if (n > kMaxCells) [[unlikely]]
            throw std::length_error("CellHeap: cell capacity exceeded (kMaxBlocks * kBlockSize)");
        std::scoped_lock lock(mu_);
        const std::size_t old = published_.load(std::memory_order_relaxed);
        if (n > old) {
            for (std::size_t i = old; i < n; ++i) {
                Block* b = ensure_block_locked(i);
                revive_if_reclaimed(b);
                mark_new_live_slot(b, i & kBlockMask);
                aura::asan::unpoison(&b->v[i & kBlockMask], sizeof(b->v[0]));
                b->v[i & kBlockMask].store(0, std::memory_order_relaxed);
            }
        }
        published_.store(n, std::memory_order_release);
        refresh_live_counts_locked();
    }
    void clear() noexcept {
        std::scoped_lock lock(mu_);
        published_.store(0, std::memory_order_release);
        for (auto& p : blocks_) {
            Block* b = p.load(std::memory_order_relaxed);
            if (b == nullptr)
                continue;
            revive_if_reclaimed(b);
            aura::asan::unpoison(b->v.data(), sizeof(b->v));
            b->header.reset();
            for (auto& owner : b->owners)
                owner.store(0, std::memory_order_relaxed);
        }
    }
    std::size_t release_unused_tail_blocks() noexcept {
        const std::scoped_lock lock(mu_);
        const std::size_t live_count = published_.load(std::memory_order_relaxed);
        const std::size_t keep_blocks = (live_count + kBlockSize - 1) >> kBlockShift;
        const std::size_t limit_blocks =
            std::min(high_water_blocks_.load(std::memory_order_acquire), kMaxBlocks);
        std::size_t freed = 0;
        for (std::size_t block_index = keep_blocks; block_index < limit_blocks; ++block_index) {
            Block* block = blocks_[block_index].load(std::memory_order_relaxed);
            if (block != nullptr) {
                blocks_[block_index].store(nullptr, std::memory_order_release);
                destroy_block(block);
                ++freed;
            }
        }
        if (keep_blocks < limit_blocks)
            high_water_blocks_.store(keep_blocks, std::memory_order_release);
        return freed;
    }
    void shrink_to_fit() noexcept {}

    [[nodiscard]] std::size_t account_bytes() const noexcept {
        std::size_t n = 0;
        for (const auto& p : blocks_)
            if (p.load(std::memory_order_acquire) != nullptr)
                n += sizeof(Block);
        return n;
    }

    // Issue #6107: startup-phase cell slabs promote to the persistent epoch.
    std::size_t mark_persistent_slabs_below(std::size_t slot_limit) noexcept {
        const std::size_t limit = std::min(slot_limit, kMaxCells);
        const std::size_t blocks_to_mark = (limit + kBlockSize - 1) >> kBlockShift;
        std::size_t marked = 0;
        for (std::size_t block_index = 0; block_index < blocks_to_mark && block_index < kMaxBlocks;
             ++block_index) {
            Block* block = blocks_[block_index].load(std::memory_order_acquire);
            if (block == nullptr || block->header.epoch_persistent())
                continue;
            block->header.mark_epoch_persistent();
            ++marked;
        }
        return marked;
    }

    [[nodiscard]] std::size_t persistent_slab_count() const noexcept {
        std::size_t count = 0;
        for (const auto& slot : blocks_) {
            const Block* block = slot.load(std::memory_order_acquire);
            if (block != nullptr && block->header.epoch_persistent())
                ++count;
        }
        return count;
    }

    // ── Issue #6111: GC-aware slab header surface ───────────────────────────
    // Full-sweep fast path: scan each cell slab's owner/free bitmaps and
    // entries in 64-slot words. `is_pinned(idx)` is consulted only for dead
    // candidates (mirror/registry pin check). Dead slots are blanked to void
    // and appended to `reuse` (the caller's cell_reuse_eval_).
    template <class IsPinnedFn>
    std::size_t reclaim_unmarked_cells(aura::compiler::Mark* seen, std::size_t n,
                                       std::vector<std::size_t>& reuse,
                                       IsPinnedFn&& is_pinned) noexcept {
        std::size_t live = 0;
        const std::size_t max = std::min(n, published_.load(std::memory_order_acquire));
        const auto void_val = types::make_void().val;
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            const std::size_t base = blk_idx << kBlockShift;
            if (base >= max)
                break;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t limit = std::min(max - base, kBlockSize);
            const bool was_reclaimed = blk->header.reclaimed.load(std::memory_order_acquire) != 0;
            std::uint32_t local_live = 0;
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w) {
                const std::size_t word_start = w << 6;
                if (word_start >= limit)
                    break;
                const std::size_t count =
                    std::min<std::size_t>(::aura::scale::kBits64, limit - word_start);
                const std::uint64_t free_mask =
                    blk->header.free_bits[w].load(std::memory_order_relaxed);
                std::uint64_t live_mask = 0;
                std::uint64_t dead_mask = 0;
                for (std::size_t k = 0; k < count; ++k) {
                    const std::size_t local = word_start + k;
                    const std::size_t idx = base + local;
                    bool is_live = seen[idx] != aura::compiler::Mark::Dead ||
                                   blk->owners[local].load(std::memory_order_relaxed) != 0;
                    if (!is_live && is_pinned(idx))
                        is_live = true;
                    if (is_live) {
                        if (seen[idx] == aura::compiler::Mark::Dead &&
                            blk->owners[local].load(std::memory_order_relaxed) == 0)
                            seen[idx] = aura::compiler::Mark::Old;
                        live_mask |= (std::uint64_t{1} << k);
                    } else {
                        dead_mask |= (std::uint64_t{1} << k);
                    }
                }
                live += static_cast<std::size_t>(std::popcount(live_mask));
                local_live += static_cast<std::uint32_t>(std::popcount(live_mask));
                std::uint64_t new_free = free_mask;
                if (dead_mask != 0) {
                    const std::uint64_t newly_dead = dead_mask & ~free_mask;
                    if (newly_dead != 0) {
                        if (was_reclaimed)
                            revive_if_reclaimed(blk);
                        std::uint64_t bits = newly_dead;
                        while (bits != 0) {
                            const std::size_t bit =
                                static_cast<std::size_t>(std::countr_zero(bits));
                            bits &= (bits - 1);
                            blk->v[word_start + bit].store(void_val, std::memory_order_release);
                            aura::asan::poison(&blk->v[word_start + bit], sizeof(blk->v[0]));
                        }
                    }
                    std::uint64_t bits = dead_mask;
                    while (bits != 0) {
                        const std::size_t bit = static_cast<std::size_t>(std::countr_zero(bits));
                        bits &= (bits - 1);
                        reuse.push_back(base + word_start + bit);
                    }
                    new_free |= dead_mask;
                    (void)blk->header.mark_bits[w].fetch_and(~dead_mask, std::memory_order_relaxed);
                }
                const std::uint64_t revived = live_mask & free_mask;
                if (revived != 0) {
                    if (was_reclaimed)
                        revive_if_reclaimed(blk);
                    std::uint64_t rbits = revived;
                    while (rbits != 0) {
                        const std::size_t bit = static_cast<std::size_t>(std::countr_zero(rbits));
                        rbits &= (rbits - 1);
                        aura::asan::unpoison(&blk->v[word_start + bit], sizeof(blk->v[0]));
                    }
                    new_free &= ~revived;
                }
                if (new_free != free_mask)
                    blk->header.free_bits[w].store(new_free, std::memory_order_release);
            }
            blk->header.live_count.store(local_live, std::memory_order_relaxed);
        }
        return live;
    }
    [[nodiscard]] Block* block_at_index(std::size_t blk_idx) const noexcept {
        if (blk_idx >= kMaxBlocks)
            return nullptr;
        return blocks_[blk_idx].load(std::memory_order_acquire);
    }
    [[nodiscard]] GcSlabHeader* header_at(std::size_t slot) const noexcept {
        const Block* b = block_at(slot);
        return b != nullptr ? const_cast<GcSlabHeader*>(&b->header) : nullptr;
    }
    [[nodiscard]] bool slot_on_freelist(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        if (b == nullptr)
            return false;
        return b->header.free_get(i & kBlockMask);
    }
    void set_slot_freelist(std::size_t i) noexcept {
        Block* b = block_at_mut(i);
        if (b == nullptr)
            return;
        const std::size_t local = i & kBlockMask;
        (void)b->header.free_set(local);
        (void)b->header.mark_clear(local);
        aura::asan::poison(&b->v[local], sizeof(b->v[0]));
    }
    void clear_slot_freelist(std::size_t i) noexcept {
        Block* b = block_at_mut(i);
        if (b == nullptr)
            return;
        revive_if_reclaimed(b);
        const std::size_t local = i & kBlockMask;
        aura::asan::unpoison(&b->v[local], sizeof(b->v[0]));
        if (b->header.free_clear(local))
            mark_block_card(b, local);
    }
    void snapshot_freelist_to(std::vector<std::uint8_t>& out, std::size_t count) const {
        out.assign(count, 0);
        const std::size_t limit = std::min(count, published_.load(std::memory_order_acquire));
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            const Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t base = blk_idx << kBlockShift;
            if (base >= limit)
                break;
            const std::size_t end = std::min(limit, base + kBlockSize);
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w) {
                const std::uint64_t bits = blk->header.free_bits[w].load(std::memory_order_relaxed);
                if (bits == 0)
                    continue;
                std::uint64_t live_bits = bits;
                while (live_bits != 0) {
                    const std::size_t bit = static_cast<std::size_t>(std::countr_zero(live_bits));
                    live_bits &= (live_bits - 1);
                    const std::size_t idx = base + (w << 6) + bit;
                    if (idx < end)
                        out[idx] = 1;
                }
            }
        }
    }
    void clear_freelist_from(std::size_t keep) noexcept {
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t base = blk_idx << kBlockShift;
            if (base >= keep)
                continue;
            const std::size_t end = std::min(keep - base, kBlockSize);
            for (std::size_t slot = base + end; slot < base + kBlockSize; ++slot) {
                const std::size_t local = slot - base;
                (void)blk->header.bit_clear(blk->header.free_bits, local);
                aura::asan::unpoison(&blk->v[local], sizeof(blk->v[0]));
            }
        }
        refresh_live_counts();
    }
    void clear_all_freelist() noexcept {
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w)
                blk->header.free_bits[w].store(0, std::memory_order_relaxed);
            aura::asan::unpoison(blk->v.data(), sizeof(blk->v));
        }
        refresh_live_counts();
    }
    void refresh_live_counts() const noexcept {
        const std::size_t published = published_.load(std::memory_order_acquire);
        const std::size_t limit_blocks =
            std::min(high_water_blocks_.load(std::memory_order_acquire), kMaxBlocks);
        for (std::size_t blk_idx = 0; blk_idx < limit_blocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t base = blk_idx << kBlockShift;
            const std::size_t live_limit =
                base >= published ? 0 : std::min(published - base, kBlockSize);
            std::uint32_t live = 0;
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w) {
                const std::size_t word_start = w << 6;
                if (word_start >= live_limit)
                    break;
                const std::uint64_t free_bits =
                    blk->header.free_bits[w].load(std::memory_order_relaxed);
                const std::size_t bits_in_word =
                    std::min<std::size_t>(::aura::scale::kBits64, live_limit - word_start);
                const std::uint64_t valid_mask = bits_in_word >= ::aura::scale::kBits64
                                                     ? ~std::uint64_t{0}
                                                     : ((std::uint64_t{1} << bits_in_word) - 1);
                const std::uint64_t free_valid = free_bits & valid_mask;
                live += static_cast<std::uint32_t>(
                    bits_in_word - static_cast<std::size_t>(std::popcount(free_valid)));
            }
            blk->header.live_count.store(live, std::memory_order_relaxed);
        }
    }
    void reclaim_empty_blocks() noexcept {
        const std::size_t limit_blocks =
            std::min(high_water_blocks_.load(std::memory_order_acquire), kMaxBlocks);
        for (std::size_t blk_idx = 0; blk_idx < limit_blocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            if (!blk->header.empty_unpinned())
                continue;
            if (blk->header.reclaimed.load(std::memory_order_acquire) != 0)
                continue;
            const std::size_t ret = aura::region_heap::global_heap().decommit_tail_pages(
                blk->owners.data(), sizeof(blk->owners) + sizeof(blk->v));
            if (ret > 0)
                blk->header.reclaimed.store(1, std::memory_order_release);
        }
    }
    bool pin_slot(std::size_t i) noexcept {
        Block* b = block_at_mut(i);
        return b != nullptr && b->header.pin_set(i & kBlockMask);
    }
    bool unpin_slot(std::size_t i) noexcept {
        Block* b = block_at_mut(i);
        return b != nullptr && b->header.pin_clear(i & kBlockMask);
    }
    [[nodiscard]] bool slot_pinned(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        return b != nullptr && b->header.pin_get(i & kBlockMask);
    }
    void set_slot_mark(std::size_t i, aura::compiler::Mark mark) const noexcept {
        set_slot_mark_raw(i, aura::compiler::mark_to_u8(mark));
    }
    void set_slot_mark_raw(std::size_t i, std::uint8_t mark) const noexcept {
        Block* b = block_at_mut(i);
        if (b == nullptr)
            return;
        if (mark != 0)
            (void)b->header.mark_set(i & kBlockMask);
        else
            (void)b->header.mark_clear(i & kBlockMask);
    }
    [[nodiscard]] bool slot_mark(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        return b != nullptr && b->header.mark_get(i & kBlockMask);
    }

    // ── request-arena owner record moved into the cell slab ──────────────────
    [[nodiscard]] std::uint64_t owner_at(std::size_t i) const noexcept {
        const Block* b = block_at(i);
        if (b == nullptr)
            return 0;
        return b->owners[i & kBlockMask].load(std::memory_order_relaxed);
    }
    void set_owner(std::size_t i, std::uint64_t owner_id) noexcept {
        Block* b = block_at_mut(i);
        if (b == nullptr) {
            if (owner_id == 0)
                return;
            const std::size_t blk_idx = i >> kBlockShift;
            if (blk_idx >= kMaxBlocks)
                return;
            try {
                std::scoped_lock lock(mu_);
                b = ensure_block_locked(i);
            } catch (...) {
                return; // [SILENCE-PRIM-#6111] owner stamping is best-effort on OOM
            }
        }
        revive_if_reclaimed(b);
        b->owners[i & kBlockMask].store(owner_id, std::memory_order_relaxed);
    }

private:
    static Block* alloc_block() {
        void* mem = aura::region_heap::global_heap().alloc_direct(sizeof(Block), alignof(Block));
        if (mem == nullptr)
            throw std::bad_alloc();
        Block* blk = std::construct_at(static_cast<Block*>(mem));
        blk->header.reset();
        for (auto& owner : blk->owners)
            owner.store(0, std::memory_order_relaxed);
        for (auto& cell : blk->v)
            cell.store(0, std::memory_order_relaxed);
        return blk;
    }
    static void destroy_block(Block* blk) noexcept {
        if (blk == nullptr)
            return;
        aura::asan::unpoison(blk->v.data(), sizeof(blk->v));
        std::destroy_at(blk);
        aura::region_heap::global_heap().free_sized_aligned(blk, sizeof(Block), alignof(Block));
    }
    [[nodiscard]] Block* block_at(std::size_t i) const noexcept {
        const std::size_t b = i >> kBlockShift;
        if (b >= kMaxBlocks) [[unlikely]]
            return nullptr;
        return blocks_[b].load(std::memory_order_acquire);
    }
    [[nodiscard]] Block* block_at_mut(std::size_t i) const noexcept {
        const std::size_t b = i >> kBlockShift;
        if (b >= kMaxBlocks) [[unlikely]]
            return nullptr;
        return blocks_[b].load(std::memory_order_acquire);
    }
    Block* ensure_block_locked(std::size_t i) {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks) [[unlikely]]
            throw std::length_error("CellHeap: cell capacity exceeded (kMaxBlocks * kBlockSize)");
        Block* b = blocks_[bi].load(std::memory_order_relaxed);
        if (b != nullptr)
            return b;
        b = alloc_block();
        blocks_[bi].store(b, std::memory_order_release);
        if (bi + 1 > high_water_blocks_.load(std::memory_order_relaxed))
            high_water_blocks_.store(bi + 1, std::memory_order_release);
        return b;
    }
    static void revive_if_reclaimed(Block* blk) noexcept {
        if (blk == nullptr)
            return;
        if (blk->header.reclaimed.load(std::memory_order_acquire) == 0)
            return;
        std::uint8_t expected = 1;
        if (!blk->header.reclaimed.compare_exchange_strong(expected, 2, std::memory_order_acq_rel,
                                                           std::memory_order_acquire)) {
            while (blk->header.reclaimed.load(std::memory_order_acquire) != 0) {
            }
            return;
        }
        aura::asan::unpoison(blk->v.data(), sizeof(blk->v));
        const auto void_val = types::make_void().val;
        for (auto& cell : blk->v)
            cell.store(void_val, std::memory_order_relaxed);
        for (auto& owner : blk->owners)
            owner.store(0, std::memory_order_relaxed);
        blk->header.reclaimed.store(0, std::memory_order_release);
    }
    static void mark_block_card(Block* blk, std::size_t local) noexcept {
        const std::uint64_t mask = std::uint64_t{1} << (local >> 6);
        if ((blk->header.card_dirty_mask.load(std::memory_order_relaxed) & mask) == 0)
            blk->header.card_dirty_mask.fetch_or(mask, std::memory_order_release);
    }
    static void mark_new_live_slot(Block* blk, std::size_t local) noexcept {
        if (!blk->header.free_clear(local))
            blk->header.live_count.fetch_add(1, std::memory_order_relaxed);
        mark_block_card(blk, local);
    }
    void refresh_live_counts_locked() const noexcept { refresh_live_counts(); }
    void write(std::size_t i, types::EvalValue v) noexcept {
        Block* b = block_at_mut(i);
        if (b == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, i);
            return;
        }
        revive_if_reclaimed(b);
        b->v[i & kBlockMask].store(v.val, std::memory_order_release);
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::atomic<std::size_t> high_water_blocks_{0};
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
        const std::uint64_t bit = std::uint64_t{1} << (i & ::aura::scale::kSixtyThree);
        return (b->w[word].load(std::memory_order_relaxed) & bit) != 0;
    }

    void set(std::size_t i) {
        const std::size_t bi = i >> kBlockShift;
        if (bi >= kMaxBlocks)
            return;
        Block* b = ensure_block(bi);
        const std::size_t word = (i & kBlockMask) >> 6;
        b->w[word].fetch_or(std::uint64_t{1} << (i & ::aura::scale::kSixtyThree),
                            std::memory_order_release);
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
        b->w[word].fetch_and(~(std::uint64_t{1} << (i & ::aura::scale::kSixtyThree)),
                             std::memory_order_release);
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
            const std::size_t bit = i & ::aura::scale::kSixtyThree;
            if (bit == 0 && blk_end - i >= ::aura::scale::kBits64) {
                b->w[word].store(0, std::memory_order_release);
                i += ::aura::scale::kBits64;
            } else {
                const std::size_t take =
                    std::min<std::size_t>(::aura::scale::kBits64 - bit, blk_end - i);
                const std::uint64_t mask =
                    (take >= ::aura::scale::kBits64 ? ~std::uint64_t{0}
                                                    : ((std::uint64_t{1} << take) - 1) << bit);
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
            const std::size_t bit = i & ::aura::scale::kSixtyThree;
            if (bit != 0) {
                const std::uint64_t keep = (std::uint64_t{1} << bit) - 1;
                b->w[word].fetch_and(keep, std::memory_order_release);
                i = (i | ::aura::scale::kSixtyThree) + 1; // advance past this word
            } else {
                b->w[word].store(0, std::memory_order_release);
                i += ::aura::scale::kBits64;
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
                const std::size_t word_end =
                    std::min(block_end, (idx | ::aura::scale::kSixtyThree) + 1);
                if (bits != 0) {
                    for (std::size_t slot = idx; slot < word_end; ++slot) {
                        if ((bits & (std::uint64_t{1} << (slot & ::aura::scale::kSixtyThree))) != 0)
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
