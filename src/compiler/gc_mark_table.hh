// gc_mark_table.hh — GC mark-bit storage concept and the byte-vector
// adapter shared by the incremental collector and the parallel mark packets.
//
// Review R1 (2026-12-09): the GC carried two independent mark-bit
// implementations with different out-of-range policies:
//   * serve/gc_coordinator.h MarkBitVector — an out-of-range set() is a
//     silent no-op, so a heap that grew past the vector silently loses
//     marks and the sweep frees live objects;
//   * evaluator_gc.cpp seen_* vectors — an ad-hoc "idx < size()" check at
//     every call site, so one forgotten check is an out-of-bounds write.
//
// Issue #6134: ByteMarkTable now operates over strongly-typed Mark storage
// (GcMarkArray / std::vector<Mark>) with no raw integer mark writes.
//
// This is a plain header (not a module) because gc_card_table.hh,
// gc_work_packet.hh and evaluator_gc.cpp are included/purview code and must
// all see the same type shape.
#ifndef AURA_COMPILER_GC_MARK_TABLE_HH
#define AURA_COMPILER_GC_MARK_TABLE_HH

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "compiler/gc_heap_registry.hh"
#include "core/simd_kernels.hh" // Issue #6176: SIMD mark-bitmap clear

namespace aura::compiler {

// MarkTable — one mark slot per heap index.
//
//   test_and_set(i) -> bool  true iff slot i was unmarked before this call.
//                            Concurrent calls for different slots must not
//                            lose updates (the mark phase is parallel).
//   is_marked(i)    -> bool
//   size()          -> number of slots
//   clear_all()              reset every slot to unmarked
//
// Deliberately no "mark(i) -> void": the transition report is what makes
// double-marking observable, and it is the value the collectors use.
template <class T>
concept MarkTable = requires(T& t, const T& ct, std::size_t i) {
    { t.test_and_set(i) } -> std::same_as<bool>;
    { ct.is_marked(i) } -> std::same_as<bool>;
    { ct.size() } -> std::convertible_to<std::size_t>;
    { t.clear_all() };
};

// ByteMarkTable — non-owning concurrent view over a Mark array.
//
// The incremental collector keeps marks in GcMarkArray (std::vector<Mark>)
// because minor cycles need three states (Mark::Dead, Mark::Old, Mark::Young).
// test_and_set publishes the caller's Mark value atomically via
// std::atomic_ref<Mark> (lock-free 1-byte enum).
//
// The view caches data()/size(): the collector sizes its bitmaps before the
// mark phase and never resizes them while a view is live (grow_seen_to_heap()
// runs between slices, before any view is constructed).
class ByteMarkTable {
public:
    explicit ByteMarkTable(GcMarkArray& slots, Mark mark_value = Mark::Old) noexcept
        AURA_GC_PRE(mark_value != Mark::Dead)
        : data_(slots.data())
        , size_(slots.size())
        , mark_value_(mark_value) {}

    explicit ByteMarkTable(std::vector<Mark>& slots, Mark mark_value = Mark::Old) noexcept
        AURA_GC_PRE(mark_value != Mark::Dead)
        : data_(slots.data())
        , size_(slots.size())
        , mark_value_(mark_value) {}

    [[nodiscard]] bool test_and_set(std::size_t i) const noexcept {
        AURA_GC_CONTRACT_ASSERT(i < size_);
        if (i >= size_) [[unlikely]]
            return false;
        return std::atomic_ref<Mark>(data_[i]).exchange(mark_value_, std::memory_order_relaxed) ==
               Mark::Dead;
    }

    [[nodiscard]] bool is_marked(std::size_t i) const noexcept {
        AURA_GC_CONTRACT_ASSERT(i < size_);
        if (i >= size_) [[unlikely]]
            return false;
        return std::atomic_ref<Mark>(data_[i]).load(std::memory_order_relaxed) != Mark::Dead;
    }

    // Store the mark without reporting the transition. Leaf marks (strings,
    // floats) never expand from the marker, so the extra RMW of
    // test_and_set() would be pure cost.
    void mark(std::size_t i) const noexcept {
        AURA_GC_CONTRACT_ASSERT(i < size_);
        if (i >= size_) [[unlikely]]
            return;
        std::atomic_ref<Mark>(data_[i]).store(mark_value_, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    // Only valid while the owning vector is not resized (same rule as
    // data()); mark phases use it to zero the bitmap for a new cycle.
    void clear_all() const noexcept {
        static_assert(sizeof(Mark) == 1 && static_cast<unsigned>(Mark::Dead) == 0,
                      "SIMD mark bitmap clear requires Dead == 0");
        simd::fill_zero_bytes(data_, size_ * sizeof(Mark));
    }

private:
    Mark* data_;
    std::size_t size_;
    Mark mark_value_;
};

static_assert(MarkTable<ByteMarkTable>);

} // namespace aura::compiler

#endif // AURA_COMPILER_GC_MARK_TABLE_HH
