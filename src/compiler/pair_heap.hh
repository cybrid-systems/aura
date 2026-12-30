#include "core/scale_constants.hh"
// The module baseline predates these stable-address heaps. Their structural
// checks (raw block pointers, fixed arrays, bump offsets, TLAB fields) stay
// suppressed here instead of being written into the baseline, matching the
// region_heap.hh convention.
// NOLINTBEGIN(bugprone-easily-swappable-parameters, bugprone-signed-bitwise,
// cppcoreguidelines-owning-memory, cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-definitions-in-headers, misc-non-private-member-variables-in-classes,
// modernize-return-braced-init-list, portability-avoid-pragma-once,
// readability-identifier-length)
#pragma once
#include <bit>
#include <stdexcept>
#include <vector>
#include <concepts>
#include <cstdint>

#ifndef AURA_COMPILER_GC_HEAP_REGISTRY_HH
#include "compiler/gc_heap_registry.hh"
#endif
#ifndef AURA_COMPILER_GC_SLAB_HEADER_HH
#include "compiler/gc_slab_header.hh"
#endif
#ifndef AURA_CORE_REGION_HEAP_HH
#include "core/region_heap.hh"
#endif

// Issue #5740 / #6111: stable-address chunked PairHeap with GC-aware slab
// blocks, merged per-slot owner array, and per-thread PairTlab lock-free bump
// allocator.
//
// Included inside `namespace aura::compiler` immediately after `struct Pair`
// in evaluator.ixx so PairHeap / PairTlabRegistry are exported directly from
// the `aura.compiler.evaluator` module.

export class PairHeap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kMaxBlocks = 8192; // 33.5M pairs
    static constexpr std::size_t kMaxPairs = kMaxBlocks * kBlockSize;
    static constexpr std::size_t kMaxSlots = kMaxBlocks << kBlockShift;
    static constexpr std::size_t kOwnerBitmapWordShift = 6;
    static constexpr std::size_t kOwnerBitmapWordMask =
        (std::size_t{1} << kOwnerBitmapWordShift) - 1;
    static constexpr std::size_t kOwnerBitmapWords = kMaxBlocks >> kOwnerBitmapWordShift;
    static_assert(kMaxBlocks == kOwnerBitmapWords << kOwnerBitmapWordShift,
                  "PairHeap owner bitmap must cover kMaxBlocks exactly");

    // Issue #6111: the GC-aware slab header sits in front of the contiguous
    // entries array and the per-slot request-arena owner record, removing the
    // separate PairOwnerHeap / CellBitmap side tables from the sweep path.
    // entries stays a plain contiguous array at a fixed offset inside the
    // slab; existing Pair* consumers (JIT PairSlotTable / block_entries_at)
    // see the same address stability and layout.
    struct Block {
        GcSlabHeader header;
        alignas(4096) std::array<std::atomic<std::uint64_t>, kBlockSize> owners;
        std::array<Pair, kBlockSize> entries;
    };

    PairHeap() noexcept {
        for (auto& slot : blocks_)
            slot.store(nullptr, std::memory_order_relaxed);
        for (auto& word : owned_blocks_bitmap_)
            word.store(0, std::memory_order_relaxed);
    }
    ~PairHeap() {
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_relaxed);
            destroy_block(blk);
        }
    }
    PairHeap(const PairHeap&) = delete;
    PairHeap& operator=(const PairHeap&) = delete;
    PairHeap(PairHeap&&) = delete;
    PairHeap& operator=(PairHeap&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return published_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool empty() const noexcept { return size() == 0; }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return allocated_blocks_.load(std::memory_order_acquire) * kBlockSize;
    }

    // Issue #6107: startup-phase slabs promote to the persistent generation
    // without copying; module unload drops roots and full GC reclaims slots.
    std::size_t mark_persistent_slabs_below(std::size_t slot_limit) noexcept {
        const std::size_t limit = std::min(slot_limit, kMaxSlots);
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

    // Fail-closed slot access (2026-12-09 review).
    [[nodiscard]] static constexpr bool slot_in_range(std::size_t idx) noexcept {
        return idx < kMaxSlots;
    }
    [[nodiscard]] static Pair& invalid_pair_slot() noexcept {
        static Pair zero{types::make_void(), types::make_void()};
        return zero;
    }
    [[nodiscard]] static types::EvalValue invalid_cell() noexcept { return types::make_void(); }

    using value_type = Pair;

    [[nodiscard]] std::size_t slot_count() const noexcept { return size(); }

    [[nodiscard]] Pair load_slot(PairSlotId slot) const noexcept {
        const std::size_t idx = slot.raw();
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_pair_slot();
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr || blk->header.reclaimed.load(std::memory_order_acquire) != 0)
            [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_pair_slot();
        }
        const Pair& p = blk->entries[idx & kBlockMask];
        return Pair{types::EvalValue(std::atomic_ref<const std::int64_t>(p.car.val).load(
                        std::memory_order_relaxed)),
                    types::EvalValue(std::atomic_ref<const std::int64_t>(p.cdr.val).load(
                        std::memory_order_relaxed))};
    }

    [[nodiscard]] types::EvalValue load_car(PairSlotId slot) const noexcept {
        return load_car_relaxed(slot.raw());
    }
    [[nodiscard]] types::EvalValue load_cdr(PairSlotId slot) const noexcept {
        return load_cdr_relaxed(slot.raw());
    }

    bool store_slot(PairSlotId slot, Pair v) noexcept {
        const std::size_t idx = slot.raw();
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        revive_if_reclaimed(blk);
        Pair& dst = blk->entries[idx & kBlockMask];
        std::atomic_ref<std::int64_t>(dst.car.val).store(v.car.val, std::memory_order_release);
        std::atomic_ref<std::int64_t>(dst.cdr.val).store(v.cdr.val, std::memory_order_release);
        return true;
    }

    bool store_car(PairSlotId slot, types::EvalValue v) noexcept {
        const std::size_t idx = slot.raw();
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        revive_if_reclaimed(blk);
        std::atomic_ref<std::int64_t>(blk->entries[idx & kBlockMask].car.val)
            .store(v.val, std::memory_order_release);
        return true;
    }

    bool store_cdr(PairSlotId slot, types::EvalValue v) noexcept {
        const std::size_t idx = slot.raw();
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/true, idx);
            return false;
        }
        revive_if_reclaimed(blk);
        std::atomic_ref<std::int64_t>(blk->entries[idx & kBlockMask].cdr.val)
            .store(v.val, std::memory_order_release);
        return true;
    }

    [[nodiscard]] Pair& operator[](std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return invalid_pair_slot();
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]]
            return invalid_pair_slot();
        revive_if_reclaimed(blk);
        return blk->entries[idx & kBlockMask];
    }
    [[nodiscard]] const Pair& operator[](std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return invalid_pair_slot();
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr || blk->header.reclaimed.load(std::memory_order_acquire) != 0)
            [[unlikely]]
            return invalid_pair_slot();
        return blk->entries[idx & kBlockMask];
    }

    [[nodiscard]] Pair* block_entries_at(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return nullptr;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return nullptr;
        revive_if_reclaimed(blk);
        return blk->entries.data();
    }

    [[nodiscard]] types::EvalValue load_car_relaxed(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_cell();
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr || blk->header.reclaimed.load(std::memory_order_acquire) != 0)
            [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_cell();
        }
        const auto raw = std::atomic_ref<const std::int64_t>(blk->entries[idx & kBlockMask].car.val)
                             .load(std::memory_order_relaxed);
        return types::EvalValue(raw);
    }
    [[nodiscard]] types::EvalValue load_cdr_relaxed(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_cell();
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr || blk->header.reclaimed.load(std::memory_order_acquire) != 0)
            [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_cell();
        }
        const auto raw = std::atomic_ref<const std::int64_t>(blk->entries[idx & kBlockMask].cdr.val)
                             .load(std::memory_order_relaxed);
        return types::EvalValue(raw);
    }

    void push_back(const Pair& pair_val) {
        const std::scoped_lock lock(block_mu_);
        const std::size_t idx = published_.load(std::memory_order_relaxed);
        if (idx >= kMaxPairs) [[unlikely]]
            throw std::length_error("PairHeap: pair capacity exceeded (kMaxBlocks * kBlockSize)");
        Block* blk = ensure_block_locked(idx >> kBlockShift);
        revive_if_reclaimed(blk);
        aura::asan::unpoison(&blk->entries[idx & kBlockMask], sizeof(Pair));
        blk->entries[idx & kBlockMask] = pair_val;
        mark_new_live_slot(blk, idx & kBlockMask);
        published_.store(idx + 1, std::memory_order_release);
    }

    class BulkAppend {
    public:
        BulkAppend() noexcept = default;
        BulkAppend(BulkAppend&& o) noexcept
            : heap_(o.heap_)
            , lock_(std::move(o.lock_))
            , start_(o.start_)
            , end_(o.end_) {
            o.heap_ = nullptr;
        }
        BulkAppend& operator=(BulkAppend&&) = delete;
        BulkAppend(const BulkAppend&) = delete;
        BulkAppend& operator=(const BulkAppend&) = delete;
        ~BulkAppend() {
            if (lock_.owns_lock())
                lock_.unlock(); // not committed: the range stays unpublished
        }

        [[nodiscard]] std::size_t begin() const noexcept { return start_; }
        [[nodiscard]] Pair* entries_at(std::size_t idx) noexcept {
            return heap_->block_entries_at(idx);
        }
        [[nodiscard]] std::size_t end() const noexcept { return end_; }
        [[nodiscard]] std::size_t size() const noexcept { return end_ - start_; }

        void commit() {
            if (!lock_.owns_lock())
                return;
            heap_->mark_live_range(start_, end_ - start_);
            heap_->published_.store(end_, std::memory_order_release);
            lock_.unlock();
        }

    private:
        friend class PairHeap;
        BulkAppend(PairHeap* heap, std::size_t n)
            : heap_(heap)
            , lock_(heap->block_mu_) {
            const std::size_t start = heap_->published_.load(std::memory_order_relaxed);
            const std::size_t room = (kMaxBlocks << kBlockShift) - start;
            if (n > room) [[unlikely]]
                throw std::length_error("PairHeap: bulk append exceeds pair capacity");
            n = std::min(n, room);
            start_ = start;
            end_ = start + n;
            for (std::size_t idx = start; idx < end_;) {
                Block* blk = heap_->ensure_block_locked(idx >> kBlockShift);
                heap_->revive_if_reclaimed(blk);
                const std::size_t off = idx & kBlockMask;
                const std::size_t run = std::min(end_ - idx, kBlockSize - off);
                aura::asan::unpoison(&blk->entries[off], run * sizeof(Pair));
                idx += run;
            }
        }

        PairHeap* heap_ = nullptr;
        std::unique_lock<std::mutex> lock_;
        std::size_t start_ = 0;
        std::size_t end_ = 0;
    };

    [[nodiscard]] BulkAppend begin_bulk(std::size_t n) { return BulkAppend(this, n); }

    void reserve(std::size_t target_count) {
        const std::scoped_lock lock(block_mu_);
        const std::size_t need_blocks =
            std::min<std::size_t>((target_count + kBlockSize - 1) >> kBlockShift, kMaxBlocks);
        // Blocks are allocated in a contiguous prefix. Reserve only needs to
        // materialise missing blocks; touching already-allocated blocks here
        // revived every reclaimed block (re-zeroing 4096 entries each) on
        // every list constructor that reserves pairs.capacity().
        const std::size_t have_blocks =
            std::min(allocated_blocks_.load(std::memory_order_relaxed), need_blocks);
        for (std::size_t blk_idx = have_blocks; blk_idx < need_blocks; ++blk_idx)
            (void)ensure_block_locked(blk_idx);
    }

    void resize(std::size_t target_count) {
        if (target_count > kMaxPairs) [[unlikely]]
            throw std::length_error("PairHeap: resize exceeds pair capacity");
        const std::scoped_lock lock(block_mu_);
        const std::size_t old_count = published_.load(std::memory_order_relaxed);
        if (target_count > old_count) {
            for (std::size_t idx = old_count; idx < target_count; ++idx) {
                Block* blk = ensure_block_locked(idx >> kBlockShift);
                revive_if_reclaimed(blk);
                aura::asan::unpoison(&blk->entries[idx & kBlockMask], sizeof(Pair));
                blk->entries[idx & kBlockMask] = Pair{types::make_void(), types::make_void()};
                mark_new_live_slot(blk, idx & kBlockMask);
            }
        }
        published_.store(target_count, std::memory_order_release);
        refresh_live_counts_locked();
    }

    void clear() noexcept {
        const std::scoped_lock lock(block_mu_);
        published_.store(0, std::memory_order_release);
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_relaxed);
            if (blk != nullptr) {
                revive_if_reclaimed(blk);
                aura::asan::unpoison(blk->entries.data(), sizeof(blk->entries));
                blk->header.reset();
            }
        }
    }

    bool reserve_tlab_range(std::size_t want_count, std::size_t& out_begin, std::size_t& out_end,
                            Pair*& out_block) {
        const std::scoped_lock lock(block_mu_);
        const std::size_t start_idx = published_.load(std::memory_order_relaxed);
        const std::size_t blk_idx = start_idx >> kBlockShift;
        if (blk_idx >= kMaxBlocks)
            return false;
        Block* blk = ensure_block_locked(blk_idx);
        revive_if_reclaimed(blk);
        const std::size_t offset_in_blk = start_idx & kBlockMask;
        const std::size_t avail_in_blk = kBlockSize - offset_in_blk;
        const std::size_t grant = std::min(want_count, avail_in_blk);
        const std::size_t finish_idx = start_idx + grant;
        aura::asan::unpoison(&blk->entries[offset_in_blk], grant * sizeof(Pair));
        for (std::size_t pos = offset_in_blk; pos < offset_in_blk + grant; ++pos) {
            blk->entries[pos].car = types::make_void();
            blk->entries[pos].cdr = types::make_void();
            mark_new_live_slot(blk, pos);
        }
        published_.store(finish_idx, std::memory_order_release);
        out_begin = start_idx;
        out_end = finish_idx;
        out_block = blk->entries.data();
        return true;
    }

    std::size_t release_unused_tail_blocks() noexcept {
        const std::scoped_lock lock(block_mu_);
        const std::size_t live_count = published_.load(std::memory_order_relaxed);
        const std::size_t keep_blocks = (live_count + kBlockSize - 1) >> kBlockShift;
        std::size_t freed_blocks = 0;
        for (std::size_t blk_idx = keep_blocks; blk_idx < kMaxBlocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_relaxed);
            if (blk != nullptr) {
                clear_owner_block(blk_idx);
                blocks_[blk_idx].store(nullptr, std::memory_order_release);
                destroy_block(blk);
                ++freed_blocks;
            }
        }
        if (freed_blocks > 0) {
            const std::size_t prev = allocated_blocks_.load(std::memory_order_relaxed);
            allocated_blocks_.store(prev >= freed_blocks ? prev - freed_blocks : 0,
                                    std::memory_order_release);
        }
        return freed_blocks;
    }

    void shrink_to_fit() noexcept { (void)release_unused_tail_blocks(); }

    [[nodiscard]] std::size_t account_bytes() const noexcept {
        return allocated_blocks_.load(std::memory_order_acquire) * sizeof(Block);
    }

    // ── Issue #6111: GC-aware slab header surface ───────────────────────────
    // Full-sweep fast path: scan each slab's embedded owner/free bitmaps and
    // entries in 64-slot words. Returns the live pair count and appends dead
    // slot ids to `reuse` (the caller's pair_reuse_freelist_). `mirror_void`
    // runs only for slots that were live before this sweep and are now freed
    // (the JIT g_pair_slots mirror must be zeroed for those).
    template <class ReuseId, class MirrorVoidFn>
        requires(std::same_as<ReuseId, std::uint32_t> || std::same_as<ReuseId, std::size_t>)
    std::size_t reclaim_unmarked_pairs(aura::compiler::Mark* seen, std::size_t n,
                                       std::vector<ReuseId>& reuse, MirrorVoidFn&& mirror_void,
                                       std::size_t* out_keep = nullptr) noexcept {
        const std::size_t published = published_.load(std::memory_order_acquire);
        const std::size_t max = std::min(n, published);
        const auto voidv = types::make_void();
        // Phase 1: locate the highest live slot (seen or arena-owned). The
        // tail above it is trimmed/unmapped by the caller, so it needs no
        // void writes, free-bit updates, or reuse-list entries.
        std::size_t live = 0;
        std::size_t highest_live_end = 0;
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            const std::size_t base = blk_idx << kBlockShift;
            if (base >= max)
                break;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr || blk->header.reclaimed.load(std::memory_order_acquire) != 0)
                continue;
            const std::size_t limit = std::min(max - base, kBlockSize);
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w) {
                const std::size_t word_start = w << 6;
                if (word_start >= limit)
                    break;
                const std::size_t count =
                    std::min<std::size_t>(::aura::scale::kBits64, limit - word_start);
                for (std::size_t k = 0; k < count; ++k) {
                    const std::size_t local = word_start + k;
                    const std::size_t idx = base + local;
                    if (seen[idx] != aura::compiler::Mark::Dead ||
                        blk->owners[local].load(std::memory_order_relaxed) != 0) {
                        if (seen[idx] == aura::compiler::Mark::Dead)
                            seen[idx] = aura::compiler::Mark::Old;
                        ++live;
                        highest_live_end = idx + 1;
                    }
                }
            }
        }
        const std::size_t keep = published > max ? published : highest_live_end;
        if (out_keep != nullptr)
            *out_keep = keep;
        if (keep == 0)
            return live;

        // Phase 2: only retained blocks (< keep) materialize free bits,
        // void entries, reuse ids, and header counters.
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            const std::size_t base = blk_idx << kBlockShift;
            if (base >= keep)
                break;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t keep_limit = std::min(keep - base, kBlockSize);
            const std::size_t swept_limit = base >= max ? 0 : std::min(max - base, kBlockSize);
            const bool was_reclaimed = blk->header.reclaimed.load(std::memory_order_acquire) != 0;
            std::uint32_t local_live = 0;
            for (std::size_t w = 0; w < GcSlabHeader::kWords; ++w) {
                const std::size_t word_start = w << 6;
                if (word_start >= keep_limit)
                    break;
                const std::size_t keep_count =
                    std::min<std::size_t>(::aura::scale::kBits64, keep_limit - word_start);
                const std::uint64_t keep_valid = keep_count >= ::aura::scale::kBits64
                                                     ? ~std::uint64_t{0}
                                                     : ((std::uint64_t{1} << keep_count) - 1);
                std::uint64_t swept_valid = 0;
                if (word_start < swept_limit) {
                    const std::size_t swept_count =
                        std::min<std::size_t>(::aura::scale::kBits64, swept_limit - word_start);
                    swept_valid = swept_count >= ::aura::scale::kBits64
                                      ? ~std::uint64_t{0}
                                      : ((std::uint64_t{1} << swept_count) - 1);
                }
                const std::uint64_t free_mask =
                    blk->header.free_bits[w].load(std::memory_order_relaxed);
                std::uint64_t dead_mask = 0;
                std::size_t live_in_word = 0;
                for (std::size_t k = 0; k < keep_count; ++k) {
                    const std::size_t local = word_start + k;
                    const std::size_t idx = base + local;
                    const bool is_swept = (swept_valid & (std::uint64_t{1} << k)) != 0;
                    const bool is_live = !is_swept || seen[idx] != aura::compiler::Mark::Dead;
                    if (is_live) {
                        ++live_in_word;
                        continue;
                    }
                    dead_mask |= (std::uint64_t{1} << k);
                }
                local_live += static_cast<std::uint32_t>(live_in_word);
                std::uint64_t new_free = free_mask;
                if (dead_mask != 0) {
                    const std::uint64_t newly_dead = dead_mask & ~free_mask & keep_valid;
                    if (newly_dead != 0) {
                        if (was_reclaimed)
                            revive_if_reclaimed(blk);
                        std::uint64_t bits = newly_dead;
                        while (bits != 0) {
                            const std::size_t bit =
                                static_cast<std::size_t>(std::countr_zero(bits));
                            bits &= (bits - 1);
                            const std::size_t local = word_start + bit;
                            Pair& dst = blk->entries[local];
                            std::atomic_ref<std::int64_t>(dst.car.val)
                                .store(voidv.val, std::memory_order_release);
                            std::atomic_ref<std::int64_t>(dst.cdr.val)
                                .store(voidv.val, std::memory_order_release);
                            mirror_void(base + local);
                            aura::asan::poison(&dst, sizeof(Pair));
                        }
                    }
                    std::uint64_t bits = dead_mask;
                    while (bits != 0) {
                        const std::size_t bit = static_cast<std::size_t>(std::countr_zero(bits));
                        bits &= (bits - 1);
                        reuse.push_back(static_cast<ReuseId>(base + word_start + bit));
                    }
                    new_free |= dead_mask;
                    (void)blk->header.mark_bits[w].fetch_and(~dead_mask, std::memory_order_relaxed);
                }
                const std::uint64_t live_mask = keep_valid & ~dead_mask;
                const std::uint64_t revived = live_mask & free_mask;
                if (revived != 0) {
                    if (was_reclaimed)
                        revive_if_reclaimed(blk);
                    std::uint64_t rbits = revived;
                    while (rbits != 0) {
                        const std::size_t bit = static_cast<std::size_t>(std::countr_zero(rbits));
                        rbits &= (rbits - 1);
                        aura::asan::unpoison(&blk->entries[word_start + bit], sizeof(Pair));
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

    void map_owner(std::size_t idx, std::uint64_t owner_id) noexcept { set_owner(idx, owner_id); }
    void note_card_dirty_slot(std::size_t idx) noexcept { mark_card_dirty(idx); }

    [[nodiscard]] Block* block_at_index(std::size_t blk_idx) const noexcept {
        if (blk_idx >= kMaxBlocks)
            return nullptr;
        return blocks_[blk_idx].load(std::memory_order_acquire);
    }
    [[nodiscard]] GcSlabHeader* header_at(std::size_t slot) const noexcept {
        if (!slot_in_range(slot))
            return nullptr;
        Block* blk = blocks_[slot >> kBlockShift].load(std::memory_order_acquire);
        return blk != nullptr ? &blk->header : nullptr;
    }

    [[nodiscard]] bool slot_on_freelist(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            return false;
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return false;
        return blk->header.free_get(idx & kBlockMask);
    }
    void set_slot_freelist(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return;
        const std::size_t local = idx & kBlockMask;
        (void)blk->header.free_set(local);
        (void)blk->header.mark_clear(local);
        aura::asan::poison(&blk->entries[local], sizeof(Pair));
    }
    void clear_slot_freelist(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return;
        revive_if_reclaimed(blk);
        const std::size_t local = idx & kBlockMask;
        aura::asan::unpoison(&blk->entries[local], sizeof(Pair));
        if (blk->header.free_clear(local))
            mark_block_card(blk, local);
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
                aura::asan::unpoison(&blk->entries[local], sizeof(Pair));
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
            aura::asan::unpoison(blk->entries.data(), sizeof(blk->entries));
        }
        refresh_live_counts();
    }
    void refresh_live_counts() const noexcept {
        const std::size_t published = published_.load(std::memory_order_acquire);
        const std::size_t limit_blocks =
            std::min(allocated_blocks_.load(std::memory_order_acquire), kMaxBlocks);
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
            std::min(allocated_blocks_.load(std::memory_order_acquire), kMaxBlocks);
        for (std::size_t blk_idx = 0; blk_idx < limit_blocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            if (!blk->header.empty_unpinned())
                continue;
            if (blk->header.reclaimed.load(std::memory_order_acquire) != 0)
                continue;
            const std::size_t ret = aura::region_heap::global_heap().decommit_tail_pages(
                blk->owners.data(), sizeof(blk->owners) + sizeof(blk->entries));
            if (ret > 0)
                blk->header.reclaimed.store(1, std::memory_order_release);
        }
    }

    // Pin / card metadata helpers. Pin bits are mirrored from GcPinRegistry;
    // card_dirty_mask records which 64-slot sub-blocks were touched.
    bool pin_slot(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            return false;
        }
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return false;
        return blk->header.pin_set(idx & kBlockMask);
    }
    bool unpin_slot(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            return false;
        }
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return false;
        return blk->header.pin_clear(idx & kBlockMask);
    }
    [[nodiscard]] bool slot_pinned(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            return false;
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return false;
        return blk->header.pin_get(idx & kBlockMask);
    }
    void mark_card_dirty(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return;
        const std::size_t local = idx & kBlockMask;
        blk->header.card_dirty_mask.fetch_or(std::uint64_t{1} << (local >> 6),
                                             std::memory_order_release);
    }
    void clear_card_dirty(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return;
        const std::size_t local = idx & kBlockMask;
        blk->header.card_dirty_mask.fetch_and(~(std::uint64_t{1} << (local >> 6)),
                                              std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t card_dirty_mask_of(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return 0;
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        return blk != nullptr ? blk->header.card_dirty_mask.load(std::memory_order_acquire) : 0;
    }
    void set_slot_mark(std::size_t idx, aura::compiler::Mark mark) const noexcept {
        set_slot_mark_raw(idx, aura::compiler::mark_to_u8(mark));
    }
    void set_slot_mark_raw(std::size_t idx, std::uint8_t mark) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return;
        const std::size_t local = idx & kBlockMask;
        if (mark != 0)
            (void)blk->header.mark_set(local);
        else
            (void)blk->header.mark_clear(local);
    }
    bool slot_mark(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            return false;
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return false;
        return blk->header.mark_get(idx & kBlockMask);
    }

    // ── merged request-arena owner record (formerly PairOwnerHeap) ──────────
    [[nodiscard]] std::uint64_t owner_at(std::size_t idx) const noexcept {
        if (!slot_in_range(idx))
            return 0;
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr)
            return 0;
        return blk->owners[idx & kBlockMask].load(std::memory_order_relaxed);
    }
    void set_owner(std::size_t idx, std::uint64_t owner_id) noexcept {
        if (!slot_in_range(idx))
            return;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) {
            if (owner_id == 0)
                return;
            blk = ensure_owner_block(idx >> kBlockShift);
            if (blk == nullptr)
                return;
        }
        revive_if_reclaimed(blk);
        blk->owners[idx & kBlockMask].store(owner_id, std::memory_order_relaxed);
        if (owner_id != 0)
            mark_owner_block_index(idx >> kBlockShift);
    }
    // Issue #6272: TLAB bump slices write owners through this raw pointer
    // without taking alloc_storage_lock_. Mark the block conservatively here
    // (once per 256-pair refill); mint_pair also marks on nonzero fast-path
    // writes so a scan-cleared bit is re-armed by a later TLAB allocation.
    [[nodiscard]] std::atomic<std::uint64_t>* ensure_block_for(std::size_t idx) {
        if (!slot_in_range(idx))
            return nullptr;
        const std::size_t blk_idx = idx >> kBlockShift;
        Block* blk = ensure_owner_block(blk_idx);
        if (blk == nullptr)
            return nullptr;
        revive_if_reclaimed(blk);
        mark_owner_block_index(blk_idx);
        return blk->owners.data();
    }
    void set_range(std::size_t start, std::size_t n, std::uint64_t owner_id) noexcept {
        if (n == 0 || !slot_in_range(start))
            return;
        const std::size_t end = std::min(start + n, kMaxSlots);
        for (std::size_t idx = start; idx < end;) {
            const std::size_t blk_idx = idx >> kBlockShift;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr) {
                if (owner_id == 0) {
                    idx += std::min(end - idx, kBlockSize - (idx & kBlockMask));
                    continue;
                }
                blk = ensure_owner_block(blk_idx);
                if (blk == nullptr)
                    return;
            } else {
                revive_if_reclaimed(blk);
            }
            const std::size_t in_blk = idx & kBlockMask;
            const std::size_t run = std::min(end - idx, kBlockSize - in_blk);
            for (std::size_t k = 0; k < run; ++k)
                blk->owners[in_blk + k].store(owner_id, std::memory_order_relaxed);
            if (owner_id != 0)
                mark_owner_block_index(blk_idx);
            idx += run;
        }
    }
    void note_range_bound(std::size_t) noexcept {}
    // Issue #6272: called by the TLAB fast path for an owner write that goes
    // through a raw owner_block pointer (no per-allocation fetch_or when the
    // block bit is already armed at slice refill).
    void mark_owner_block(std::size_t idx) noexcept {
        if (!slot_in_range(idx))
            return;
        mark_owner_block_index(idx >> kBlockShift);
    }
    void clear_owners_from(std::size_t keep_count) noexcept {
        for (std::size_t blk_idx = 0; blk_idx < kMaxBlocks; ++blk_idx) {
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            const std::size_t base = blk_idx << kBlockShift;
            if (base + kBlockSize <= keep_count)
                continue;
            const std::size_t begin = base < keep_count ? keep_count - base : 0;
            for (std::size_t slot = begin; slot < kBlockSize; ++slot)
                blk->owners[slot].store(0, std::memory_order_relaxed);
            if (begin == 0) {
                clear_owner_block(blk_idx);
                continue;
            }
            bool any_owner = false;
            for (std::size_t slot = 0; slot < begin; ++slot) {
                if (blk->owners[slot].load(std::memory_order_relaxed) != 0) {
                    any_owner = true;
                    break;
                }
            }
            if (!any_owner)
                clear_owner_block(blk_idx);
        }
    }
    void clear_owners() noexcept {
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            for (auto& owner : blk->owners)
                owner.store(0, std::memory_order_relaxed);
        }
        for (auto& word : owned_blocks_bitmap_)
            word.store(0, std::memory_order_relaxed);
    }
    template <class Fn> void for_each_owned(Fn&& fn) const noexcept {
        // Issue #6272: only blocks whose owner bitmap bit is armed can hold a
        // nonzero request-arena owner. Full-owner scans on high-water empty
        // blocks were O(allocated_blocks^2) across incremental sweep slices.
        for (std::size_t word_idx = 0; word_idx < kOwnerBitmapWords; ++word_idx) {
            std::uint64_t bits = owned_blocks_bitmap_[word_idx].load(std::memory_order_acquire);
            while (bits != 0) {
                const std::size_t bit = static_cast<std::size_t>(std::countr_zero(bits));
                bits &= bits - 1;
                const std::size_t blk_idx = (word_idx << kOwnerBitmapWordShift) + bit;
                const Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
                if (blk == nullptr) {
                    clear_owner_block(blk_idx);
                    continue;
                }
                const std::size_t base = blk_idx << kBlockShift;
                bool found = false;
                for (std::size_t i = 0; i < kBlockSize; ++i) {
                    const std::uint64_t owner = blk->owners[i].load(std::memory_order_relaxed);
                    if (owner != 0) {
                        found = true;
                        fn(base + i, owner);
                    }
                }
                if (found)
                    continue;
                clear_owner_block(blk_idx);
                // Re-check after clearing: a concurrent TLAB fast path may
                // have stored an owner while our scan raced its bitmap mark.
                // Re-arming on any visible owner closes that window.
                for (std::size_t i = 0; i < kBlockSize; ++i) {
                    if (blk->owners[i].load(std::memory_order_relaxed) != 0) {
                        mark_owner_block_index(blk_idx);
                        break;
                    }
                }
            }
        }
    }

private:
    // Issue #6272: one bit per PairHeap block; set before/with any nonzero
    // owner write and cleared once a scan proves the block has no owners.
    void mark_owner_block_index(std::size_t blk_idx) const noexcept {
        if (blk_idx >= kMaxBlocks)
            return;
        auto& word = owned_blocks_bitmap_[blk_idx >> kOwnerBitmapWordShift];
        const std::uint64_t mask = std::uint64_t{1} << (blk_idx & kOwnerBitmapWordMask);
        if ((word.load(std::memory_order_relaxed) & mask) == 0)
            word.fetch_or(mask, std::memory_order_release);
    }
    void clear_owner_block(std::size_t blk_idx) const noexcept {
        if (blk_idx >= kMaxBlocks)
            return;
        owned_blocks_bitmap_[blk_idx >> kOwnerBitmapWordShift].fetch_and(
            ~(std::uint64_t{1} << (blk_idx & kOwnerBitmapWordMask)), std::memory_order_release);
    }
    static Block* alloc_block() noexcept {
        void* mem = aura::region_heap::global_heap().alloc_direct(sizeof(Block), alignof(Block));
        if (mem == nullptr)
            return nullptr;
        Block* blk = std::construct_at(static_cast<Block*>(mem));
        blk->header.reset();
        for (auto& owner : blk->owners)
            owner.store(0, std::memory_order_relaxed);
        for (auto& entry : blk->entries) {
            entry.car = types::make_void();
            entry.cdr = types::make_void();
        }
        return blk;
    }
    static void destroy_block(Block* blk) noexcept {
        if (blk == nullptr)
            return;
        aura::asan::unpoison(blk->entries.data(), sizeof(blk->entries));
        std::destroy_at(blk);
        aura::region_heap::global_heap().free_sized_aligned(blk, sizeof(Block), alignof(Block));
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
        aura::asan::unpoison(blk->entries.data(), sizeof(blk->entries));
        for (auto& entry : blk->entries) {
            entry.car = types::make_void();
            entry.cdr = types::make_void();
        }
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
    void mark_live_range(std::size_t start, std::size_t n) noexcept {
        const std::size_t end = start + n;
        for (std::size_t idx = start; idx < end;) {
            const std::size_t blk_idx = idx >> kBlockShift;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr) {
                idx += std::min(end - idx, kBlockSize - (idx & kBlockMask));
                continue;
            }
            revive_if_reclaimed(blk);
            const std::size_t in_blk = idx & kBlockMask;
            const std::size_t run = std::min(end - idx, kBlockSize - in_blk);
            for (std::size_t k = 0; k < run; ++k)
                mark_new_live_slot(blk, in_blk + k);
            idx += run;
        }
    }
    void refresh_live_counts_locked() const noexcept { refresh_live_counts(); }

    Block* ensure_block_locked(std::size_t blk_idx) {
        if (blk_idx >= kMaxBlocks) [[unlikely]]
            throw std::length_error("PairHeap: block index exceeds kMaxBlocks");
        Block* blk = blocks_[blk_idx].load(std::memory_order_relaxed);
        if (blk != nullptr)
            return blk;
        blk = alloc_block();
        if (blk == nullptr) [[unlikely]]
            throw std::bad_alloc();
        blocks_[blk_idx].store(blk, std::memory_order_release);
        allocated_blocks_.fetch_add(1, std::memory_order_release);
        return blk;
    }
    Block* ensure_owner_block(std::size_t blk_idx) {
        if (blk_idx >= kMaxBlocks) [[unlikely]]
            return nullptr;
        Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
        if (blk != nullptr)
            return blk;
        const std::scoped_lock lock(block_mu_);
        blk = blocks_[blk_idx].load(std::memory_order_relaxed);
        if (blk != nullptr)
            return blk;
        try {
            blk = ensure_block_locked(blk_idx);
        } catch (...) {
            return nullptr; // [SILENCE-PRIM-#6111] owner stamping is best-effort on OOM
        }
        return blk;
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    mutable std::array<std::atomic<std::uint64_t>, kOwnerBitmapWords> owned_blocks_bitmap_{};
    std::atomic<std::size_t> published_{0};
    std::atomic<std::size_t> allocated_blocks_{0};
    std::mutex block_mu_;
};

// Issue #5740: Per-thread 256-slot Pair TLAB node + Evaluator-owned registry.
// Each worker thread holds a shared_ptr<PairTlabNode> in TLS; the Evaluator
// also keeps a shared_ptr in PairTlabRegistry. Either the thread or the
// Evaluator can exit first without UAF.
export struct alignas(::aura::scale::kBits64) PairTlabNode {
    static constexpr std::size_t kBatchSize = 256;

    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    std::atomic<bool> detached{false};
    std::atomic<bool> thread_exited{false};
    std::uint64_t epoch = 0;
    // Issue #6021: tenant+1 stamped into the whole reserved slice/free batch
    // under alloc_storage_lock_; the fast path only uses the slice while the
    // current tenant stamp matches.
    std::uint64_t tenant_stamp = 0;

    // Bump slice within a single PairHeap block.
    Pair* block_base = nullptr;
    std::atomic<std::uint64_t>* owner_block = nullptr;
    std::size_t cur_id = 0;
    std::size_t end_id = 0;

    // Batch-popped freelist slots owned exclusively by this thread.
    std::array<std::size_t, kBatchSize> free_buf{};
    std::size_t free_n = 0;

    // Deferred shared-reclaim pacing & hit counters (flushed on refill or drain).
    std::size_t pending_shared_allocs = 0;
    std::size_t pending_tlab_hits = 0;

    void lock() noexcept {
        while (busy.test_and_set(std::memory_order_acquire)) {
        }
    }
    void unlock() noexcept { busy.clear(std::memory_order_release); }
};

export class PairTlabRegistry {
public:
    PairTlabRegistry() = default;
    ~PairTlabRegistry() { detach_all(); }
    PairTlabRegistry(const PairTlabRegistry&) = delete;
    PairTlabRegistry& operator=(const PairTlabRegistry&) = delete;

    std::shared_ptr<PairTlabNode> register_node() {
        auto node = std::make_shared<PairTlabNode>();
        const std::scoped_lock lock(reg_mu_);
        if (destroyed_) {
            node->detached.store(true, std::memory_order_release);
            return node;
        }
        nodes_.push_back(node);
        return node;
    }

    void detach_all() noexcept {
        const std::scoped_lock lock(reg_mu_);
        destroyed_ = true;
        for (auto& node : nodes_) {
            node->lock();
            node->detached.store(true, std::memory_order_release);
            node->cur_id = 0;
            node->end_id = 0;
            node->free_n = 0;
            node->block_base = nullptr;
            node->owner_block = nullptr;
            node->pending_shared_allocs = 0;
            node->pending_tlab_hits = 0;
            node->unlock();
        }
        nodes_.clear();
    }

    // Drain every registered TLAB under the caller's alloc_storage_lock_.
    // Calls `return_slot(id)` for every unused bump or freelist slot and
    // `flush_allocs(count)` for deferred reclaim pacing counts.
    template <typename ReturnSlotFn, typename FlushAllocsFn>
    void drain_all(std::uint64_t new_epoch, ReturnSlotFn&& return_slot,
                   FlushAllocsFn&& flush_allocs) {
        const std::scoped_lock lock(reg_mu_);
        std::size_t write_idx = 0;
        for (std::size_t read_idx = 0; read_idx < nodes_.size(); ++read_idx) {
            auto& node = nodes_[read_idx];
            node->lock();
            if (node->pending_shared_allocs > 0 || node->pending_tlab_hits > 0) {
                flush_allocs(node->pending_shared_allocs, node->pending_tlab_hits);
                node->pending_shared_allocs = 0;
                node->pending_tlab_hits = 0;
            }
            for (std::size_t free_idx = 0; free_idx < node->free_n; ++free_idx)
                return_slot(node->free_buf[free_idx]);
            node->free_n = 0;
            for (std::size_t bump_id = node->cur_id; bump_id < node->end_id; ++bump_id)
                return_slot(bump_id);
            node->cur_id = 0;
            node->end_id = 0;
            node->block_base = nullptr;
            node->owner_block = nullptr;
            node->epoch = new_epoch;
            const bool dead_thread = node->thread_exited.load(std::memory_order_acquire);
            node->unlock();
            if (!dead_thread) {
                if (write_idx != read_idx)
                    nodes_[write_idx] = std::move(node);
                ++write_idx;
            }
        }
        nodes_.resize(write_idx);
    }

private:
    std::mutex reg_mu_;
    bool destroyed_ = false;
    std::vector<std::shared_ptr<PairTlabNode>> nodes_;
};

// NOLINTEND(bugprone-easily-swappable-parameters, bugprone-signed-bitwise,
// cppcoreguidelines-owning-memory, cppcoreguidelines-pro-bounds-constant-array-index,
// cppcoreguidelines-special-member-functions, misc-const-correctness,
// misc-definitions-in-headers, misc-non-private-member-variables-in-classes,
// modernize-return-braced-init-list, portability-avoid-pragma-once,
// readability-identifier-length)
