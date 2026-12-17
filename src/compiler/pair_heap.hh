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
#include <stdexcept>

// Issue #5740: stable-address chunked PairHeap, PairOwnerHeap, and per-thread
// PairTlab lock-free bump allocator.
//
// Included inside `namespace aura::compiler` immediately after `struct Pair`
// in evaluator.ixx so PairHeap / PairOwnerHeap / PairTlabRegistry are exported
// directly from the `aura.compiler.evaluator` module.
//
// Unlike std::pmr::vector<Pair>, fixed-size 4096-pair blocks are never moved
// or reallocated once published. Readers (car, cdr, length, GC mark) access
// slots without taking alloc_storage_lock_, and worker threads claim 256-slot
// TLAB slices and bump-allocate lock-free inside their own block.

export class PairHeap {
public:
    static constexpr std::size_t kBlockShift = 12;
    static constexpr std::size_t kBlockSize = std::size_t{1} << kBlockShift;
    static constexpr std::size_t kBlockMask = kBlockSize - 1;
    static constexpr std::size_t kMaxBlocks = 8192; // 33.5M pairs
    static constexpr std::size_t kMaxPairs = kMaxBlocks * kBlockSize;
    static constexpr std::size_t kMaxSlots = kMaxBlocks << kBlockShift;

    struct Block {
        std::array<Pair, kBlockSize> entries;
    };

    PairHeap() noexcept {
        for (auto& slot : blocks_)
            slot.store(nullptr, std::memory_order_relaxed);
    }
    ~PairHeap() {
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_relaxed);
            delete blk;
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

    // Fail-closed slot access (2026-12-09 review). A pair id can arrive
    // stale (a slot released by GC), from another body's heap, or corrupted;
    // the accessors below used to index `blocks_` with no range check and
    // dereference a possibly-null block pointer -- an out-of-bounds read of
    // the block directory followed by an arbitrary dereference. The compare
    // sits next to the block-pointer load it guards (one predictable
    // not-taken branch), and the invalid path returns a void slot instead of
    // reading memory. PairOwnerHeap::get / CellBitmap::get already follow
    // this fail-closed policy; the front accessors were the outliers.
    [[nodiscard]] static constexpr bool slot_in_range(std::size_t idx) noexcept {
        return idx < kMaxSlots;
    }
    [[nodiscard]] static Pair& invalid_pair_slot() noexcept {
        static Pair zero{types::make_void(), types::make_void()};
        return zero;
    }
    [[nodiscard]] static types::EvalValue invalid_cell() noexcept { return types::make_void(); }

    // ── typed access surface (SlotHeap, 2026-12-09 design) ──
    // The single place a pair slot is read or written once callers carry a
    // PairSlotId. Fail-closed like the raw accessors; writes are release
    // stores so a concurrent reader never observes a torn 64-bit value.
    // This is the seam GC bookkeeping (card mark / owner stamp) can move
    // into; today it only centralizes the write.
    using value_type = Pair;

    [[nodiscard]] std::size_t slot_count() const noexcept { return size(); }

    [[nodiscard]] Pair load_slot(PairSlotId slot) const noexcept {
        const std::size_t idx = slot.raw();
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_pair_slot();
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_pair_slot();
        }
        const Pair& p = blk->entries[idx & kBlockMask];
        return Pair{types::EvalValue(std::atomic_ref<const std::int64_t>(p.car.val).load(
                        std::memory_order_relaxed)),
                    types::EvalValue(std::atomic_ref<const std::int64_t>(p.cdr.val).load(
                        std::memory_order_relaxed))};
    }

    // Single-field reads with the same fail-closed policy. These are the
    // typed replacements for `pairs_[i].car` / `.cdr` in the interpreter.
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
        return blk->entries[idx & kBlockMask];
    }
    [[nodiscard]] const Pair& operator[](std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return invalid_pair_slot();
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]]
            return invalid_pair_slot();
        return blk->entries[idx & kBlockMask];
    }

    [[nodiscard]] Pair* block_entries_at(std::size_t idx) noexcept {
        if (!slot_in_range(idx)) [[unlikely]]
            return nullptr;
        Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        return blk != nullptr ? blk->entries.data() : nullptr;
    }

    [[nodiscard]] types::EvalValue load_car_relaxed(std::size_t idx) const noexcept {
        if (!slot_in_range(idx)) [[unlikely]] {
            heap_slot_reject::note(/*is_store=*/false, idx);
            return invalid_cell();
        }
        const Block* blk = blocks_[idx >> kBlockShift].load(std::memory_order_acquire);
        if (blk == nullptr) [[unlikely]] {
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
        if (blk == nullptr) [[unlikely]] {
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
        blk->entries[idx & kBlockMask] = pair_val;
        published_.store(idx + 1, std::memory_order_release);
    }

    // Issue #5856: reserve n pair slots under ONE block lock without
    // publishing them. The guard holds block_mu_ until commit(), so no
    // other pair writer (even one that bypasses alloc_storage_lock_) can
    // take the same range; readers/markers keep seeing the old size until
    // the release store in commit(), which makes the unfilled window
    // invisible. This removes the per-pair lock a bulk row/list builder
    // used to pay (10k×8 rows = 90k locks). Fill through operator[].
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
                (void)heap_->ensure_block_locked(idx >> kBlockShift);
                idx += std::min(end_ - idx, kBlockSize - (idx & kBlockMask));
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
        for (std::size_t blk_idx = 0; blk_idx < need_blocks; ++blk_idx)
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
                blk->entries[idx & kBlockMask] = Pair{types::make_void(), types::make_void()};
            }
        }
        published_.store(target_count, std::memory_order_release);
    }

    void clear() noexcept {
        const std::scoped_lock lock(block_mu_);
        published_.store(0, std::memory_order_release);
    }

    // Reserve up to `want_count` contiguous slots within a single stable block
    // for a per-thread PairTlab. Caller holds alloc_storage_lock_.
    bool reserve_tlab_range(std::size_t want_count, std::size_t& out_begin, std::size_t& out_end,
                            Pair*& out_block) {
        const std::scoped_lock lock(block_mu_);
        const std::size_t start_idx = published_.load(std::memory_order_relaxed);
        const std::size_t blk_idx = start_idx >> kBlockShift;
        if (blk_idx >= kMaxBlocks)
            return false;
        Block* blk = ensure_block_locked(blk_idx);
        const std::size_t offset_in_blk = start_idx & kBlockMask;
        const std::size_t avail_in_blk = kBlockSize - offset_in_blk;
        const std::size_t grant = std::min(want_count, avail_in_blk);
        const std::size_t finish_idx = start_idx + grant;
        for (std::size_t pos = offset_in_blk; pos < offset_in_blk + grant; ++pos) {
            blk->entries[pos].car = types::make_void();
            blk->entries[pos].cdr = types::make_void();
        }
        published_.store(finish_idx, std::memory_order_release);
        out_begin = start_idx;
        out_end = finish_idx;
        out_block = blk->entries.data();
        return true;
    }

    // Release completely unused tail blocks under STW quiescence so PairHeap
    // RSS drops cleanly after spike-and-free (#5738 + #5740).
    std::size_t release_unused_tail_blocks() noexcept {
        const std::scoped_lock lock(block_mu_);
        const std::size_t live_count = published_.load(std::memory_order_relaxed);
        const std::size_t keep_blocks = (live_count + kBlockSize - 1) >> kBlockShift;
        std::size_t freed_blocks = 0;
        for (std::size_t blk_idx = keep_blocks; blk_idx < kMaxBlocks; ++blk_idx) {
            const Block* blk = blocks_[blk_idx].load(std::memory_order_relaxed);
            if (blk != nullptr) {
                blocks_[blk_idx].store(nullptr, std::memory_order_release);
                delete blk;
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

private:
    Block* ensure_block_locked(std::size_t blk_idx) {
        if (blk_idx >= kMaxBlocks) [[unlikely]]
            throw std::length_error("PairHeap: block index exceeds kMaxBlocks");
        Block* blk = blocks_[blk_idx].load(std::memory_order_relaxed);
        if (blk != nullptr)
            return blk;
        blk = new Block{};
        for (auto& entry : blk->entries) {
            entry.car = types::make_void();
            entry.cdr = types::make_void();
        }
        blocks_[blk_idx].store(blk, std::memory_order_release);
        allocated_blocks_.fetch_add(1, std::memory_order_release);
        return blk;
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::atomic<std::size_t> published_{0};
    std::atomic<std::size_t> allocated_blocks_{0};
    std::mutex block_mu_;
};

// Stable-block per-pair request-arena owner table matching PairHeap geometry.
// Replaces std::vector<std::uint64_t> pair_arena_owner_ so concurrent TLAB
// allocations never race a vector resize.
export class PairOwnerHeap {
public:
    static constexpr std::size_t kBlockShift = PairHeap::kBlockShift;
    static constexpr std::size_t kBlockSize = PairHeap::kBlockSize;
    static constexpr std::size_t kBlockMask = PairHeap::kBlockMask;
    static constexpr std::size_t kMaxBlocks = PairHeap::kMaxBlocks;

    struct Block {
        std::array<std::atomic<std::uint64_t>, kBlockSize> owners;
    };

    PairOwnerHeap() noexcept {
        for (auto& slot : blocks_)
            slot.store(nullptr, std::memory_order_relaxed);
    }
    ~PairOwnerHeap() {
        for (auto& slot : blocks_) {
            Block* blk = slot.load(std::memory_order_relaxed);
            delete blk;
        }
    }
    PairOwnerHeap(const PairOwnerHeap&) = delete;
    PairOwnerHeap& operator=(const PairOwnerHeap&) = delete;
    PairOwnerHeap(PairOwnerHeap&&) = delete;
    PairOwnerHeap& operator=(PairOwnerHeap&&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return high_water_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t get(std::size_t idx) const noexcept {
        const std::size_t blk_idx = idx >> kBlockShift;
        if (blk_idx >= kMaxBlocks)
            return 0;
        const Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
        if (blk == nullptr)
            return 0;
        return blk->owners[idx & kBlockMask].load(std::memory_order_relaxed);
    }

    // Issue #5739 follow-up: visit only slots that carry a non-zero owner.
    // A block exists only when a non-zero owner was stored into it, so a
    // heap with no arena pairs costs a scan of the (mostly null) block
    // pointers, not size() atomics per sweep slice. The owner array of a
    // block that was since cleared is still scanned; that is proportional
    // to the arena's pair blocks.
    template <class Fn> void for_each_owned(Fn&& fn) const noexcept {
        for (std::size_t b = 0; b < kMaxBlocks; ++b) {
            const Block* blk = blocks_[b].load(std::memory_order_acquire);
            if (blk == nullptr)
                continue;
            for (std::size_t i = 0; i < kBlockSize; ++i) {
                const std::uint64_t owner = blk->owners[i].load(std::memory_order_relaxed);
                if (owner != 0)
                    fn((b << kBlockShift) + i, owner);
            }
        }
    }

    void set(std::size_t idx, std::uint64_t owner_id) {
        const std::size_t blk_idx = idx >> kBlockShift;
        if (blk_idx >= kMaxBlocks)
            return;
        Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
        if (blk == nullptr) {
            if (owner_id == 0)
                return;
            blk = ensure_block(blk_idx);
        }
        blk->owners[idx & kBlockMask].store(owner_id, std::memory_order_relaxed);
        note_high_water(idx + 1);
    }

    [[nodiscard]] std::atomic<std::uint64_t>* ensure_block_for(std::size_t idx) {
        const std::size_t blk_idx = idx >> kBlockShift;
        if (blk_idx >= kMaxBlocks)
            return nullptr;
        Block* blk = ensure_block(blk_idx);
        return blk->owners.data();
    }

    // Issue #5856: one owner id for an unpublished bulk range, block-wise.
    void set_range(std::size_t start, std::size_t n, std::uint64_t owner_id) {
        const std::size_t end = start + n;
        for (std::size_t idx = start; idx < end;) {
            const std::size_t blk_idx = idx >> kBlockShift;
            if (blk_idx >= kMaxBlocks)
                return;
            Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
            if (blk == nullptr) {
                if (owner_id == 0) {
                    idx += std::min(end - idx, kBlockSize - (idx & kBlockMask));
                    continue;
                }
                blk = ensure_block(blk_idx);
            }
            const std::size_t in_blk = idx & kBlockMask;
            const std::size_t run = std::min(end - idx, kBlockSize - in_blk);
            for (std::size_t k = 0; k < run; ++k)
                blk->owners[in_blk + k].store(owner_id, std::memory_order_relaxed);
            idx += run;
        }
        note_high_water(end);
    }

    void note_range_bound(std::size_t end_idx) noexcept { note_high_water(end_idx); }

    void clear_from(std::size_t keep_count) noexcept {
        const std::size_t cur_hi = high_water_.load(std::memory_order_acquire);
        if (keep_count >= cur_hi)
            return;
        std::size_t idx = keep_count;
        while (idx < cur_hi) {
            const std::size_t blk_idx = idx >> kBlockShift;
            Block* blk =
                blk_idx < kMaxBlocks ? blocks_[blk_idx].load(std::memory_order_acquire) : nullptr;
            const std::size_t blk_end = std::min(cur_hi, (blk_idx + 1) << kBlockShift);
            if (blk != nullptr) {
                for (std::size_t slot = idx; slot < blk_end; ++slot)
                    blk->owners[slot & kBlockMask].store(0, std::memory_order_relaxed);
            }
            idx = blk_end;
        }
        high_water_.store(keep_count, std::memory_order_release);
    }

    void clear() noexcept { clear_from(0); }

    std::size_t release_unused_tail_blocks(std::size_t keep_count) noexcept {
        const std::scoped_lock lock(block_mu_);
        const std::size_t keep_blocks = (keep_count + kBlockSize - 1) >> kBlockShift;
        std::size_t freed_blocks = 0;
        for (std::size_t blk_idx = keep_blocks; blk_idx < kMaxBlocks; ++blk_idx) {
            const Block* blk = blocks_[blk_idx].load(std::memory_order_relaxed);
            if (blk != nullptr) {
                blocks_[blk_idx].store(nullptr, std::memory_order_release);
                delete blk;
                ++freed_blocks;
            }
        }
        if (high_water_.load(std::memory_order_relaxed) > keep_count)
            high_water_.store(keep_count, std::memory_order_release);
        return freed_blocks;
    }

    [[nodiscard]] std::size_t account_bytes() const noexcept {
        std::size_t total = 0;
        for (const auto& slot : blocks_) {
            if (slot.load(std::memory_order_acquire) != nullptr)
                total += sizeof(Block);
        }
        return total;
    }

private:
    void note_high_water(std::size_t bound) noexcept {
        std::size_t cur = high_water_.load(std::memory_order_relaxed);
        while (cur < bound &&
               !high_water_.compare_exchange_weak(cur, bound, std::memory_order_release,
                                                  std::memory_order_relaxed)) {
        }
    }

    Block* ensure_block(std::size_t blk_idx) {
        Block* blk = blocks_[blk_idx].load(std::memory_order_acquire);
        if (blk != nullptr)
            return blk;
        const std::scoped_lock lock(block_mu_);
        blk = blocks_[blk_idx].load(std::memory_order_relaxed);
        if (blk != nullptr)
            return blk;
        blk = new Block{};
        for (auto& cell : blk->owners)
            cell.store(0, std::memory_order_relaxed);
        blocks_[blk_idx].store(blk, std::memory_order_release);
        return blk;
    }

    std::array<std::atomic<Block*>, kMaxBlocks> blocks_{};
    std::atomic<std::size_t> high_water_{0};
    std::mutex block_mu_;
};

// Issue #5740: Per-thread 256-slot Pair TLAB node + Evaluator-owned registry.
// Each worker thread holds a shared_ptr<PairTlabNode> in TLS; the Evaluator
// also keeps a shared_ptr in PairTlabRegistry. Either the thread or the
// Evaluator can exit first without UAF.
export struct alignas(64) PairTlabNode {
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
