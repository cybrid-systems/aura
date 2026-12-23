#include "core/scale_constants.hh"
// gc_slab_header.hh — Issue #6111: GC-aware fixed-size slab block header.
//
// Embedded directly inside PairHeap::Block and CellHeap::Block so sweep and
// write-barrier paths touch one slab header instead of a stack of side tables.
// The header stores per-slot mark / free / pin bitmaps plus pin_count,
// live_count, card_dirty_mask, epoch_flags and an active TLAB lease counter.
// Pure standard library: no EvalValue / module dependency, included from both
// heap headers and standalone tests.
#ifndef AURA_COMPILER_GC_SLAB_HEADER_HH
#define AURA_COMPILER_GC_SLAB_HEADER_HH

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

// Structural slab metadata checks stay suppressed here, matching the
// cell_heap.hh / region_heap.hh convention.
// NOLINTBEGIN(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// readability-identifier-length, readability-implicit-bool-conversion)

namespace aura::compiler {

struct alignas(::aura::scale::kBits64) GcSlabHeader {
    static constexpr std::size_t kSlots = 4096;
    static constexpr std::size_t kWords = kSlots / 64;
    static constexpr std::size_t kMask = kSlots - 1;
    static constexpr std::uint32_t kEpochPersistent = std::uint32_t{1} << 0;

    std::array<std::atomic<std::uint64_t>, kWords> mark_bits{};
    std::array<std::atomic<std::uint64_t>, kWords> free_bits{};
    std::array<std::atomic<std::uint64_t>, kWords> pin_bits{};
    std::atomic<std::uint64_t> card_dirty_mask{0};
    std::atomic<std::uint32_t> pin_count{0};
    std::atomic<std::uint32_t> live_count{0};
    std::atomic<std::uint32_t> epoch_flags{0};
    std::atomic<std::uint32_t> tlab_leases{0};
    std::atomic<std::uint8_t> reclaimed{0};

    [[nodiscard]] static constexpr std::size_t local_slot(std::size_t slot) noexcept {
        return slot & kMask;
    }
    [[nodiscard]] static constexpr std::size_t word_of(std::size_t local) noexcept {
        return local >> 6;
    }
    [[nodiscard]] static constexpr std::uint64_t bit_of(std::size_t local) noexcept {
        return std::uint64_t{1} << (local & 63u);
    }

    template <typename Bits>
    [[nodiscard]] static bool bit_get(const Bits& bits, std::size_t local) noexcept {
        return (bits[word_of(local)].load(std::memory_order_acquire) & bit_of(local)) != 0;
    }

    template <typename Bits> static bool bit_set(Bits& bits, std::size_t local) noexcept {
        const std::uint64_t mask = bit_of(local);
        const std::uint64_t old = bits[word_of(local)].fetch_or(mask, std::memory_order_acq_rel);
        return (old & mask) == 0;
    }

    template <typename Bits> static bool bit_clear(Bits& bits, std::size_t local) noexcept {
        const std::uint64_t mask = bit_of(local);
        const std::uint64_t old = bits[word_of(local)].fetch_and(~mask, std::memory_order_acq_rel);
        return (old & mask) != 0;
    }

    [[nodiscard]] bool mark_get(std::size_t local) const noexcept {
        return bit_get(mark_bits, local);
    }
    bool mark_set(std::size_t local) noexcept { return bit_set(mark_bits, local); }
    bool mark_clear(std::size_t local) noexcept { return bit_clear(mark_bits, local); }

    [[nodiscard]] bool free_get(std::size_t local) const noexcept {
        return bit_get(free_bits, local);
    }
    // Returns true when the slot transitioned free -> live.
    bool free_clear(std::size_t local) noexcept {
        if (!bit_clear(free_bits, local))
            return false;
        const auto cur = live_count.load(std::memory_order_relaxed);
        live_count.store(cur + 1, std::memory_order_relaxed);
        return true;
    }
    // Returns true when the slot transitioned live -> free.
    bool free_set(std::size_t local) noexcept {
        if (!bit_set(free_bits, local))
            return false;
        const auto cur = live_count.load(std::memory_order_relaxed);
        if (cur > 0)
            live_count.store(cur - 1, std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]] bool pin_get(std::size_t local) const noexcept {
        return bit_get(pin_bits, local);
    }
    bool pin_set(std::size_t local) noexcept {
        if (!bit_set(pin_bits, local))
            return false;
        pin_count.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool pin_clear(std::size_t local) noexcept {
        if (!bit_clear(pin_bits, local))
            return false;
        const auto cur = pin_count.load(std::memory_order_relaxed);
        if (cur > 0)
            pin_count.store(cur - 1, std::memory_order_relaxed);
        return true;
    }

    void reset() noexcept {
        for (std::size_t w = 0; w < kWords; ++w) {
            mark_bits[w].store(0, std::memory_order_relaxed);
            free_bits[w].store(0, std::memory_order_relaxed);
            pin_bits[w].store(0, std::memory_order_relaxed);
        }
        card_dirty_mask.store(0, std::memory_order_relaxed);
        pin_count.store(0, std::memory_order_relaxed);
        live_count.store(0, std::memory_order_relaxed);
        epoch_flags.store(0, std::memory_order_relaxed);
        tlab_leases.store(0, std::memory_order_relaxed);
        reclaimed.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] bool empty_unpinned() const noexcept {
        return live_count.load(std::memory_order_acquire) == 0 &&
               pin_count.load(std::memory_order_acquire) == 0 &&
               tlab_leases.load(std::memory_order_acquire) == 0;
    }

    void mark_epoch_persistent() noexcept {
        epoch_flags.fetch_or(kEpochPersistent, std::memory_order_acq_rel);
    }

    [[nodiscard]] bool epoch_persistent() const noexcept {
        return (epoch_flags.load(std::memory_order_acquire) & kEpochPersistent) != 0;
    }
};

} // namespace aura::compiler

// NOLINTEND(bugprone-signed-bitwise, cppcoreguidelines-owning-memory,
// cppcoreguidelines-pro-bounds-constant-array-index, misc-const-correctness,
// misc-non-private-member-variables-in-classes, modernize-use-auto,
// readability-identifier-length, readability-implicit-bool-conversion)

#endif // AURA_COMPILER_GC_SLAB_HEADER_HH
