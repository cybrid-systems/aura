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
// One concept, one policy: the checked operation asserts in range and
// returns whether this call performed the 0 -> marked transition, which is
// the "first marker wins" result the tri-color collector relies on.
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

// ByteMarkTable — non-owning concurrent view over a byte mark vector.
//
// The incremental collector keeps marks in std::vector<std::uint8_t> because
// minor cycles need three states (0 = unmarked, 1 = old, 2 = young this
// cycle). test_and_set publishes the caller's "marked" value, so the concept
// only fixes atomicity and the 0 -> marked transition report.
//
// The view caches data()/size(): the collector sizes its bitmaps before the
// mark phase and never resizes them while a view is live (grow_seen_to_heap()
// runs between slices, before any view is constructed).
class ByteMarkTable {
public:
    explicit ByteMarkTable(std::vector<std::uint8_t>& slots, std::uint8_t mark_value = 1) noexcept
        : data_(slots.data())
        , size_(slots.size())
        , mark_value_(mark_value) {}

    [[nodiscard]] bool test_and_set(std::size_t i) const noexcept {
        contract_assert(i < size_);
        if (i >= size_) [[unlikely]]
            return false;
        return std::atomic_ref<std::uint8_t>(data_[i]).exchange(mark_value_,
                                                                std::memory_order_relaxed) == 0;
    }

    [[nodiscard]] bool is_marked(std::size_t i) const noexcept {
        contract_assert(i < size_);
        if (i >= size_) [[unlikely]]
            return false;
        return std::atomic_ref<std::uint8_t>(data_[i]).load(std::memory_order_relaxed) != 0;
    }

    // Store the mark without reporting the transition. Leaf marks (strings,
    // floats) never expand from the marker, so the extra RMW of
    // test_and_set() would be pure cost.
    void mark(std::size_t i) const noexcept {
        contract_assert(i < size_);
        if (i >= size_) [[unlikely]]
            return;
        std::atomic_ref<std::uint8_t>(data_[i]).store(mark_value_, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    // Only valid while the owning vector is not resized (same rule as
    // data()); mark phases use it to zero the bitmap for a new cycle.
    void clear_all() const noexcept {
        for (std::size_t i = 0; i < size_; ++i)
            std::atomic_ref<std::uint8_t>(data_[i]).store(0, std::memory_order_relaxed);
    }

private:
    std::uint8_t* data_;
    std::size_t size_;
    std::uint8_t mark_value_;
};

static_assert(MarkTable<ByteMarkTable>);

} // namespace aura::compiler

#endif // AURA_COMPILER_GC_MARK_TABLE_HH
