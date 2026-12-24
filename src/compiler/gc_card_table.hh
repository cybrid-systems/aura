// The module baseline predates this remembered-set header. Its structural
// checks (fixed card/top arrays, block ownership, card bit math) stay
// suppressed here instead of being written into the baseline, matching the
// cell_heap.hh / region_heap.hh convention.
// NOLINTBEGIN(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// portability-avoid-pragma-once)
#pragma once

// Issue #5744: lock-free chunked 1-bit-per-card remembered set and young-block
// tracker with a 2-level summary bitmask.
// - Mutator write barrier: check-before-fetch_or (zero atomic RMW on already-
//   dirty cards; 1 bit per 2^CardShift objects).
// - Collector scan: O(dirty summary words + dirty cards) via std::countr_zero.

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include "core/simd_kernels.hh" // Issue #6176: SIMD card-block scrub

namespace aura::compiler {

template <std::size_t CardShift> class StickyCardTable {
public:
    static constexpr std::size_t kCardSpan = std::size_t{1} << CardShift;
    static constexpr std::size_t kWordsPerBlock = 64;
    static constexpr std::size_t kCardsPerBlock = kWordsPerBlock * 64;
    static constexpr std::size_t kMaxBlocks = 256;
    static constexpr std::size_t kTopWords = kMaxBlocks / 64;

    StickyCardTable() noexcept {
        for (auto& slot : blocks_)
            slot.store(nullptr, std::memory_order_relaxed);
        for (auto& top_word : top_summary_)
            top_word.store(0, std::memory_order_relaxed);
    }

    ~StickyCardTable() {
        for (auto& slot : blocks_) {
            CardBlock* block_ptr = slot.exchange(nullptr, std::memory_order_acq_rel);
            if (block_ptr != nullptr) {
                // Issue #6176: scrub the retired block's dirty-word bitmap
                // with the shared SIMD zero kernel before free.
                simd::fill_zero_bytes(block_ptr->words.data(), sizeof(block_ptr->words));
            }
            delete block_ptr;
        }
    }

    StickyCardTable(const StickyCardTable&) = delete;
    StickyCardTable& operator=(const StickyCardTable&) = delete;
    StickyCardTable(StickyCardTable&&) = delete;
    StickyCardTable& operator=(StickyCardTable&&) = delete;

    // Marks the card containing `obj_index` dirty. Returns true if the card
    // transitioned from clean to dirty (or overflowed), false if already dirty.
    bool mark_dirty(std::size_t obj_index) noexcept {
        const std::size_t card_index = obj_index >> CardShift;
        const std::size_t block_index = card_index >> 12;
        if (block_index >= kMaxBlocks) [[unlikely]] {
            overflowed_.store(true, std::memory_order_release);
            return true;
        }
        CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
        if (block_ptr == nullptr) [[unlikely]] {
            block_ptr = ensure_block(block_index);
            if (block_ptr == nullptr) [[unlikely]] {
                overflowed_.store(true, std::memory_order_release);
                return true;
            }
        }
        const std::size_t word_index = (card_index >> 6) & 63u;
        const std::uint64_t bit_mask = std::uint64_t{1} << (card_index & 63u);
        auto& word_atom = block_ptr->words[word_index];
        if ((word_atom.load(std::memory_order_relaxed) & bit_mask) != 0)
            return false;
        const std::uint64_t prev_word = word_atom.fetch_or(bit_mask, std::memory_order_release);
        const std::uint64_t summary_mask = std::uint64_t{1} << word_index;
        if ((block_ptr->summary.load(std::memory_order_relaxed) & summary_mask) == 0)
            block_ptr->summary.fetch_or(summary_mask, std::memory_order_release);
        const std::size_t top_index = block_index >> 6;
        const std::uint64_t top_mask = std::uint64_t{1} << (block_index & 63u);
        if ((top_summary_[top_index].load(std::memory_order_relaxed) & top_mask) == 0)
            top_summary_[top_index].fetch_or(top_mask, std::memory_order_release);
        return (prev_word & bit_mask) == 0;
    }

    [[nodiscard]] bool has_dirty() const noexcept {
        if (overflowed_.load(std::memory_order_acquire))
            return true;
        for (const auto& top_word : top_summary_) {
            if (top_word.load(std::memory_order_acquire) != 0)
                return true;
        }
        return false;
    }

    [[nodiscard]] bool overflowed() const noexcept {
        return overflowed_.load(std::memory_order_acquire);
    }

    // Read-only query for diagnostics (#6129): whether the card covering
    // obj_index is currently dirty. Never clears the bit.
    [[nodiscard]] bool is_dirty(std::size_t obj_index) const noexcept {
        const std::size_t card_index = obj_index >> CardShift;
        const std::size_t block_index = card_index >> 12;
        if (block_index >= kMaxBlocks)
            return overflowed_.load(std::memory_order_acquire);
        const CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
        if (block_ptr == nullptr)
            return false;
        const std::size_t word_index = (card_index >> 6) & 63u;
        const std::uint64_t bit_mask = std::uint64_t{1} << (card_index & 63u);
        return (block_ptr->words[word_index].load(std::memory_order_acquire) & bit_mask) != 0;
    }

    [[nodiscard]] bool take_overflowed() noexcept {
        return overflowed_.exchange(false, std::memory_order_acq_rel);
    }

    [[nodiscard]] std::size_t count_dirty_cards() const noexcept {
        std::size_t total = 0;
        for (std::size_t top_index = 0; top_index < kTopWords; ++top_index) {
            std::uint64_t top_bits = top_summary_[top_index].load(std::memory_order_acquire);
            while (top_bits != 0) {
                const unsigned bit_pos = static_cast<unsigned>(std::countr_zero(top_bits));
                top_bits &= (top_bits - 1);
                const std::size_t block_index = (top_index << 6) | bit_pos;
                const CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
                if (block_ptr == nullptr)
                    continue;
                std::uint64_t sum_bits = block_ptr->summary.load(std::memory_order_acquire);
                while (sum_bits != 0) {
                    const unsigned word_pos = static_cast<unsigned>(std::countr_zero(sum_bits));
                    sum_bits &= (sum_bits - 1);
                    const std::uint64_t card_bits =
                        block_ptr->words[word_pos].load(std::memory_order_acquire);
                    total += static_cast<std::size_t>(std::popcount(card_bits));
                }
            }
        }
        return total;
    }

    // Drains every dirty card in ascending card-index order, clearing each card
    // bit before invoking `callback(card_index)`. Returns the number of dirty
    // cards visited.
    //
    // Review R2 (2026-12-09): two-level summary bits are retired only after
    // their child word is observed empty, and the retirement is re-validated
    // against the child. The old order — summary.exchange(0) first, then
    // words.exchange(0) — could drop a bit set by a concurrent mark_dirty
    // between the two exchanges, leaving the summary set with an empty word.
    // The card was then never scanned and the next cycle saw nothing dirty,
    // so a young object reachable only through that card was collected.
    //
    // Invariant, asserted by verify_invariant(): every non-zero child word
    // implies its parent summary bit is set. Writers publish the child bit
    // before the parent bit, which is what makes the re-check sound.
    template <typename CallbackFn> std::size_t drain_dirty_cards(CallbackFn&& callback) noexcept {
        std::size_t visited = 0;
        for (std::size_t top_index = 0; top_index < kTopWords; ++top_index) {
            std::uint64_t top_bits = top_summary_[top_index].load(std::memory_order_acquire);
            while (top_bits != 0) {
                const unsigned bit_pos = static_cast<unsigned>(std::countr_zero(top_bits));
                top_bits &= (top_bits - 1);
                const std::size_t block_index = (top_index << 6) | bit_pos;
                CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
                if (block_ptr == nullptr) {
                    retire_if_empty(top_summary_[top_index], bit_pos, nullptr);
                    continue;
                }
                std::uint64_t sum_bits = block_ptr->summary.load(std::memory_order_acquire);
                const std::size_t block_card_base = block_index << 12;
                while (sum_bits != 0) {
                    const unsigned word_pos = static_cast<unsigned>(std::countr_zero(sum_bits));
                    sum_bits &= (sum_bits - 1);
                    std::uint64_t card_bits =
                        block_ptr->words[word_pos].exchange(0, std::memory_order_acq_rel);
                    if (card_bits != 0) {
                        const std::size_t word_card_base =
                            block_card_base | (static_cast<std::size_t>(word_pos) << 6);
                        while (card_bits != 0) {
                            const unsigned card_pos =
                                static_cast<unsigned>(std::countr_zero(card_bits));
                            card_bits &= (card_bits - 1);
                            callback(word_card_base | static_cast<std::size_t>(card_pos));
                            ++visited;
                        }
                    }
                    retire_if_empty(block_ptr->summary, word_pos, &block_ptr->words[word_pos]);
                }
                retire_if_empty(top_summary_[top_index], bit_pos, &block_ptr->summary);
            }
        }
        return visited;
    }

    // Card-shape aware drain: hands out [begin, end) index ranges instead of
    // card indices so callers never re-derive `card_index << CardShift`.
    // Review R2: the scan sites used hard-coded 6 / 4 / 12 shifts; a change
    // to the table's CardShift silently mis-scanned the heap.
    template <typename RangeFn>
    std::size_t drain_dirty_ranges(RangeFn&& on_range, std::size_t limit) noexcept {
        return drain_dirty_cards([&](std::size_t card_index) {
            const std::size_t beg = card_index * kCardSpan;
            const std::size_t end = std::min(beg + kCardSpan, limit);
            if (beg < end)
                on_range(beg, end);
        });
    }

    // Debug / test hook: the two-level summary must be a superset of the
    // dirty words, at both levels. Cheap enough for a unit test, never called
    // from the collector.
    void verify_invariant() const noexcept {
        for (std::size_t block_index = 0; block_index < kMaxBlocks; ++block_index) {
            const CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
            if (block_ptr == nullptr)
                continue;
            const std::uint64_t summary = block_ptr->summary.load(std::memory_order_acquire);
            std::uint64_t union_words = 0;
            for (std::size_t word_pos = 0; word_pos < kWordsPerBlock; ++word_pos) {
                if (block_ptr->words[word_pos].load(std::memory_order_acquire) != 0)
                    union_words |= (std::uint64_t{1} << word_pos);
            }
            contract_assert((union_words & ~summary) == 0);
            if (union_words != 0) {
                const std::uint64_t top_mask = std::uint64_t{1} << (block_index & 63u);
                contract_assert((top_summary_[block_index >> 6].load(std::memory_order_acquire) &
                                 top_mask) != 0);
            }
        }
    }

    void clear_all() noexcept {
        overflowed_.store(false, std::memory_order_release);
        for (std::size_t top_index = 0; top_index < kTopWords; ++top_index) {
            std::uint64_t top_bits = top_summary_[top_index].exchange(0, std::memory_order_acq_rel);
            while (top_bits != 0) {
                const unsigned bit_pos = static_cast<unsigned>(std::countr_zero(top_bits));
                top_bits &= (top_bits - 1);
                const std::size_t block_index = (top_index << 6) | bit_pos;
                CardBlock* block_ptr = blocks_[block_index].load(std::memory_order_acquire);
                if (block_ptr == nullptr)
                    continue;
                std::uint64_t sum_bits = block_ptr->summary.exchange(0, std::memory_order_acq_rel);
                while (sum_bits != 0) {
                    const unsigned word_pos = static_cast<unsigned>(std::countr_zero(sum_bits));
                    sum_bits &= (sum_bits - 1);
                    block_ptr->words[word_pos].store(0, std::memory_order_release);
                }
            }
        }
    }

private:
    // Retires `bit` from `parent` only when `child` is empty, then re-checks
    // the child. Writers publish the child bit before the parent bit, so a
    // child that became non-empty after our clear must restore the parent bit
    // (otherwise its dirty card would wait for the next cycle — or forever).
    // A null child means "nothing under this bit" and retires unconditionally.
    static void retire_if_empty(std::atomic<std::uint64_t>& parent, unsigned bit,
                                const std::atomic<std::uint64_t>* child) noexcept {
        if (child != nullptr && child->load(std::memory_order_acquire) != 0)
            return;
        const std::uint64_t mask = std::uint64_t{1} << bit;
        parent.fetch_and(~mask, std::memory_order_acq_rel);
        if (child != nullptr && child->load(std::memory_order_acquire) != 0)
            parent.fetch_or(mask, std::memory_order_release);
    }

    struct CardBlock {
        std::atomic<std::uint64_t> summary{0};
        std::array<std::atomic<std::uint64_t>, kWordsPerBlock> words{};

        CardBlock() noexcept {
            for (auto& word_atom : words)
                word_atom.store(0, std::memory_order_relaxed);
        }
    };

    CardBlock* ensure_block(std::size_t block_index) noexcept {
        CardBlock* fresh = new (std::nothrow) CardBlock();
        if (fresh == nullptr)
            return nullptr;
        CardBlock* expected = nullptr;
        if (blocks_[block_index].compare_exchange_strong(expected, fresh, std::memory_order_acq_rel,
                                                         std::memory_order_acquire)) {
            return fresh;
        }
        delete fresh;
        return expected;
    }

    std::array<std::atomic<CardBlock*>, kMaxBlocks> blocks_{};
    std::array<std::atomic<std::uint64_t>, kTopWords> top_summary_{};
    std::atomic<bool> overflowed_{false};
};

} // namespace aura::compiler

// NOLINTEND(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// portability-avoid-pragma-once)
