#include "core/scale_constants.hh"
// slot_index.hh — typed heap slot ids and the single mutable-access surface
// (2026-12-09 design round, follow-up to the fail-closed heap guards).
//
// PROBLEM
// ------
// The evaluator keeps several slot heaps: pairs (PairHeap), cells (CellHeap),
// strings (LockedStringHeap), vectors/opaque (plain containers). Every heap
// indexes with a bare integer, and every heap invents its own access shape:
//
//   * PairHeap        operator[] -> Pair&           (raw reference, no hook)
//   * CellHeap        Ref proxy -> atomic store     (no hook)
//   * LockedStringHeap note_write(idx) required     (wrapper, but manual)
//   * opaque_heap_    std::vector<void*>            (no guard at all)
//
// Two consequences, both observed as real bugs:
//   1. A slot id from one heap can be passed to another (all are uint32 /
//      size_t); the only defence was a per-site bounds check, and most sites
//      had none. The 2026-12-09 heap round closed the two loudest holes with
//      fail-closed guards; the type system still cannot tell a pair id from
//      a cell id.
//   2. "Every heap write is visible to GC bookkeeping" is a convention
//      enforced by review. PairHeap hands out Pair&, so a write through it
//      cannot be observed at all; the card table is stamped by callers of
//      the mutation pipeline, not by the heap.
//
// DESIGN
// ------
// SlotIndex<Kind> is a strong id: the only way to build one is from_raw(),
// which is deliberately named so that each conversion site is a visible
// claim "this untyped id is a <Kind> slot". Kinds are empty structs; no
// runtime cost, and a PairSlotId cannot be passed where a CellSlotId is wanted.
//
// SlotHeap<H, Kind> is the access-surface concept. It requires:
//   H::value_type                     — the element type
//   ch.load_slot(SlotIndex<Kind>)     — total, fail-closed read
//   h.store_slot(SlotIndex<Kind>, v)  — checked write, false if the slot is
//                                       not live / out of range
//   ch.slot_count()                   — published high-water
// The concept deliberately says nothing about liveness or locking: a caller
// still has to prove the slot is published and that it holds the heap lock
// (or is in a stopped-the-world phase) before mutating. Those stay call-site
// preconditions; the concept only guarantees the shape is uniform so a shared
// algorithm (mark / sweep / compact / remap) can be written once.
//
// BARRIER CONTRACT (Review 2026-12-10)
// ------------------------------------
// A store_* is a plain release store; it does NOT run a GC barrier. The caller
// owes one of these three, and nothing else:
//   1. overwriting a LIVE slot: read the old value for SATB, then store, then
//      card-mark the new value, all under one cached flag word
//      (aura_gc_barrier_load(); see set-car! / set-cdr! / atomic:update! for
//      the canonical shape: satb -> store -> card -> arena promote);
//   2. writing a FRESH slot (the id came from alloc_cell / pairs_.push_back in
//      the same function): no SATB (the old value is void) and no card (the
//      slot is young) — this is why the spine packers in
//      evaluator_primitives_mutate.cpp / _query_workspace.cpp store without a
//      barrier;
//   3. writing during mark/sweep/compact under STW or the alloc lock: the
//      barrier bits are not read there, and evaluator_gc.cpp writes directly
//      for exactly that reason.
// A new store_* site that is none of the three is a liveness bug, not a style
// issue: the object it points at can be swept while still reachable.
//
// MIGRATION POLICY
// ----------------
// The raw accessors stay during the migration; they are the legacy path.
// New code uses the typed surface. Each wave converts one subsystem and is
// measured separately:
//   W1  infrastructure + GC pair writes (this change)
//   W2  eval_flat pair reads (interpreter hot path, measure)
//   W3  mutate primitive pair/cell writes (decoded language refs)
//   W4  cells / strings / opaque / vector heaps
// Do not write a concept over today's three surfaces without this header:
// `requires { h[i]; }` constrains nothing and is worse than no concept.
#ifndef AURA_COMPILER_SLOT_INDEX_HH
#define AURA_COMPILER_SLOT_INDEX_HH

#include <array>
#include <atomic>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>
#include <utility>

namespace aura::compiler {

// Heap kinds. Empty tags: distinct types, zero size, no runtime meaning.
struct PairSlotKind {};
struct CellSlotKind {};
struct VectorSlotKind {};

template <class Kind> struct SlotIndex {
    using kind = Kind;
    static_assert(std::is_empty_v<Kind>, "slot kind tags are empty structs");

    constexpr SlotIndex() noexcept = default;

    // The only conversion from an untyped id. Named so a review can grep
    // every place that claims to know a slot's kind. The raw constructor is
    // private, so a bare integer cannot implicitly become a pair slot.
    [[nodiscard]] static constexpr SlotIndex from_raw(std::uint32_t raw) noexcept {
        return SlotIndex(raw);
    }
    // Same claim, from a std::size_t loop/index variable. All current heap
    // geometries are capped well below 2^32 (PairHeap 33.5M, CellHeap 16.7M).
    [[nodiscard]] static constexpr SlotIndex from_size(std::size_t raw) noexcept {
        return SlotIndex(static_cast<std::uint32_t>(raw));
    }
    [[nodiscard]] constexpr std::uint32_t raw() const noexcept { return value_; }

    friend constexpr bool operator==(SlotIndex, SlotIndex) = default;

private:
    std::uint32_t value_ = 0;

    constexpr explicit SlotIndex(std::uint32_t raw) noexcept
        : value_(raw) {}
};

using PairSlotId = SlotIndex<PairSlotKind>;
using CellSlotId = SlotIndex<CellSlotKind>;
using VectorSlotId = SlotIndex<VectorSlotKind>;

// -- reject accounting (review 2026-12-10) --
// store_slot / store_car / store_cdr are fail-closed: an out-of-range id or
// an unallocated block returns false and nothing is written. That is the
// right behavior, but every caller writes `(void)store_...` -- a rejected
// write is a silently lost update, and it shows up later as a wrong result
// with no trace of where the value went. Counting happens at the choke point
// all heaps share so the loss is observable instead of inferred.
namespace heap_slot_reject {

    inline std::atomic<std::uint64_t>& store_total() noexcept {
        static std::atomic<std::uint64_t> total{0};
        return total;
    }
    inline std::atomic<std::uint64_t>& load_total() noexcept {
        static std::atomic<std::uint64_t> total{0};
        return total;
    }

    // Only the fail branch reaches this, so the hot path pays nothing. One stderr
    // line per process points at the bug; the counters carry the volume.
    //
    // No varargs and no allocation: this runs under the heap choke points'
    // noexcept contract. The decimal slot id is rendered by hand for the same
    // reason the format string is not: the clang-tidy gate rejects new
    // cppcoreguidelines-pro-type-vararg / cert-err33-c findings.
    inline void note(bool is_store, std::size_t slot) noexcept {
        auto& total = is_store ? store_total() : load_total();
        const auto count = total.fetch_add(1, std::memory_order_relaxed) + 1;
        static std::atomic<bool> reported{false};
        if (count != 1 || reported.exchange(true, std::memory_order_relaxed))
            return;
        std::array<char, ::aura::scale::kBits32> digits{};
        // 32 bytes hold any 64-bit decimal id (20 digits max), so the full
        // range is safe and no pointer arithmetic is needed.
        const auto converted = std::to_chars(digits.begin(), digits.end(), slot);
        if (converted.ec == std::errc{})
            *converted.ptr = '\0'; // digits stays NUL-filled on failure
        (void)std::fputs("[heap] ", stderr);
        (void)std::fputs(is_store ? "store" : "load", stderr);
        (void)std::fputs(" rejected: slot ", stderr);
        (void)std::fputs(digits.data(), stderr);
        (void)std::fputs(" not live in this heap (counted as heap-slot-reject-*-total)\n", stderr);
    }

} // namespace heap_slot_reject

// The mutable-access surface a heap must offer to share mark / remap /
// compact algorithms. See the header comment for what it does NOT promise.
template <class H, class Kind>
concept SlotHeap = requires(H& heap, const H& const_heap, SlotIndex<Kind> slot) {
    typename H::value_type;
    { const_heap.load_slot(slot) } -> std::same_as<typename H::value_type>;
    { heap.store_slot(slot, std::declval<typename H::value_type>()) } -> std::same_as<bool>;
    { const_heap.slot_count() } -> std::convertible_to<std::size_t>;
};

} // namespace aura::compiler

#endif // AURA_COMPILER_SLOT_INDEX_HH
