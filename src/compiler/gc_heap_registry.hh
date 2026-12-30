// gc_heap_registry.hh — Issue #6134: compile-time GC managed-heap registry
// (HeapKind + GcHeapTraits + GcManagedHeap concept) and strongly typed
// tri-state Mark (Dead / Old / Young) with C++26 contracts.
//
// Zero-overhead design:
//   * No virtual dispatch and no std::function; all heap iteration unrolls at
//     compile time via AllHeapKinds::for_each fold expressions.
//   * Adding an enumerator to HeapKind without specializing GcHeapTraits<K>
//     and registering it in AllHeapKinds fails to compile (static_assert).
//   * Mark arrays store enum class Mark : std::uint8_t (1 byte, identical
//     layout to raw byte bitmaps) and forbid raw integer writes.
//   * Cold/boundary transitions enforce C++26 pre/post/contract_assert;
//     hot-path per-slot accessors use AURA_HOT_CHECK (zero extra release cost).
//
// Plain header (not a module) so locked_string_heap.hh, cell_heap.hh,
// pair_heap.hh, runtime_shared.h, ffi_primitives.ixx, evaluator.ixx, and
// evaluator_gc.cpp all share the exact same type definitions.
#ifndef AURA_COMPILER_GC_HEAP_REGISTRY_HH
#define AURA_COMPILER_GC_HEAP_REGISTRY_HH

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/cpp26_contract_stats.h"

#if defined(__cpp_contracts)
#define AURA_GC_PRE(...) pre(__VA_ARGS__)
#define AURA_GC_POST(...) post(__VA_ARGS__)
#define AURA_GC_CONTRACT_ASSERT(...) contract_assert(__VA_ARGS__)
#else
#define AURA_GC_PRE(...)
#define AURA_GC_POST(...)
#define AURA_GC_CONTRACT_ASSERT(expr) ((void)sizeof(static_cast<bool>(expr)))
#endif

namespace aura::compiler {

// ── Strongly typed tri-state GC mark ───────────────────────────────────────
//
//   Dead  (0) — unmarked / eligible for sweep
//   Old   (1) — live in full cycle, or promoted sticky-old survivor
//   Young (2) — live young object marked during a sticky-minor cycle;
//               every surviving Young slot MUST be promoted to Old before
//               the minor sweep finishes (enforced by post(no_residual_young())).
enum class Mark : std::uint8_t {
    Dead = 0,
    Old = 1,
    Young = 2,
};

static_assert(sizeof(Mark) == 1);
static_assert(alignof(Mark) == 1);
static_assert(std::is_trivially_copyable_v<Mark>);

[[nodiscard]] constexpr bool is_live(Mark mark) noexcept {
    return mark != Mark::Dead;
}
[[nodiscard]] constexpr bool is_dead(Mark mark) noexcept {
    return mark == Mark::Dead;
}
[[nodiscard]] constexpr bool is_old(Mark mark) noexcept {
    return mark == Mark::Old;
}
[[nodiscard]] constexpr bool is_young(Mark mark) noexcept {
    return mark == Mark::Young;
}
[[nodiscard]] constexpr std::uint8_t mark_to_u8(Mark mark) noexcept {
    return static_cast<std::uint8_t>(mark);
}

// Coarse GC lifecycle stage used to contract-check mark writes:
//   Idle     — no active cycle (sticky-old marks persist across cycles;
//              arena pop may clear dead slots)
//   Marking  — RootScan / Marking / Remark (mark_old / mark_young / shade legal;
//              sweep mutations illegal)
//   Sweeping — Sweeping / Finalize (clear_in_sweep / promote_in_sweep legal;
//              fresh mark_young illegal)
enum class GcMarkStage : std::uint8_t {
    Idle = 0,
    Marking = 1,
    Sweeping = 2,
};

// ── Hot-path non-owning mark view (zero overhead in release) ───────────────
//
// Caches span(data, size) for tight mark loops (FileModeMarkContext). Must be
// refreshed after any GcMarkArray::grow_to() / reset_to() call.
class FastMarkView {
public:
    constexpr FastMarkView() noexcept = default;
    constexpr FastMarkView(Mark* ptr, std::size_t len) noexcept
        : view_(ptr, len) {}
    constexpr explicit FastMarkView(std::span<Mark> view) noexcept
        : view_(view) {}

    [[nodiscard]] constexpr std::size_t size() const noexcept { return view_.size(); }
    [[nodiscard]] constexpr Mark* data() const noexcept { return view_.data(); }
    [[nodiscard]] constexpr bool in_bounds(std::size_t idx) const noexcept {
        return idx < view_.size();
    }

    [[nodiscard]] bool is_live(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < view_.size());
        return view_[idx] != Mark::Dead;
    }

    [[nodiscard]] Mark load(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < view_.size());
        return view_[idx];
    }

    void shade(std::size_t idx, Mark mark) const noexcept {
        AURA_HOT_CHECK(idx < view_.size());
        AURA_HOT_CHECK(mark != Mark::Dead);
        view_[idx] = mark;
    }

    void mark_old(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < view_.size());
        view_[idx] = Mark::Old;
    }

    void mark_young(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < view_.size());
        view_[idx] = Mark::Young;
    }

private:
    std::span<Mark> view_{};
};

// ── Owning strongly-typed mark array with C++26 contracts ──────────────────
class GcMarkArray {
public:
    GcMarkArray() = default;
    explicit GcMarkArray(std::size_t count, Mark init = Mark::Dead)
        : slots_(count, init) {}

    [[nodiscard]] std::size_t size() const noexcept { return slots_.size(); }
    [[nodiscard]] std::size_t capacity() const noexcept { return slots_.capacity(); }
    [[nodiscard]] bool empty() const noexcept { return slots_.empty(); }
    [[nodiscard]] Mark* data() noexcept { return slots_.data(); }
    [[nodiscard]] const Mark* data() const noexcept { return slots_.data(); }

    [[nodiscard]] std::span<const Mark> span() const noexcept { return slots_; }
    [[nodiscard]] std::span<Mark> mut_span() noexcept { return slots_; }
    [[nodiscard]] std::vector<Mark>& vec() noexcept { return slots_; }
    [[nodiscard]] const std::vector<Mark>& vec() const noexcept { return slots_; }

    [[nodiscard]] FastMarkView fast_view() noexcept {
        return FastMarkView{std::span<Mark>{slots_}};
    }
    [[nodiscard]] FastMarkView fast_view(std::size_t clamp_n) noexcept {
        return FastMarkView{std::span<Mark>{slots_}.first(std::min(slots_.size(), clamp_n))};
    }

    // ── Read helpers (hot-path AURA_HOT_CHECK) ─────────────────────────────
    [[nodiscard]] Mark get(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < slots_.size());
        return slots_[idx];
    }
    [[nodiscard]] bool is_live(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < slots_.size());
        return slots_[idx] != Mark::Dead;
    }
    [[nodiscard]] bool is_dead(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < slots_.size());
        return slots_[idx] == Mark::Dead;
    }
    [[nodiscard]] bool is_old(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < slots_.size());
        return slots_[idx] == Mark::Old;
    }
    [[nodiscard]] bool is_young(std::size_t idx) const noexcept {
        AURA_HOT_CHECK(idx < slots_.size());
        return slots_[idx] == Mark::Young;
    }
    [[nodiscard]] Mark get_or_dead(std::size_t idx) const noexcept {
        return idx < slots_.size() ? slots_[idx] : Mark::Dead;
    }

    // ── Stage-constrained write helpers (C++26 contracts) ──────────────────
    void mark_old(std::size_t idx, GcMarkStage stage = GcMarkStage::Marking) noexcept
        AURA_GC_PRE(idx < slots_.size()) {
        AURA_GC_CONTRACT_ASSERT(stage != GcMarkStage::Sweeping);
        slots_[idx] = Mark::Old;
    }

    void mark_young(std::size_t idx, GcMarkStage stage = GcMarkStage::Marking) noexcept
        AURA_GC_PRE(idx < slots_.size()) {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Marking);
        slots_[idx] = Mark::Young;
    }

    void shade(std::size_t idx, Mark mark, GcMarkStage stage = GcMarkStage::Marking) noexcept
        AURA_GC_PRE(idx < slots_.size()) AURA_GC_PRE(mark != Mark::Dead) {
        AURA_GC_CONTRACT_ASSERT(stage != GcMarkStage::Sweeping);
        slots_[idx] = mark;
    }

    // Allocation / mutation barrier stamp (valid during any active GC phase
    // to protect newborn or re-minted slots from concurrent sweep).
    void mark_barrier_live(std::size_t idx, Mark mark = Mark::Old) noexcept
        AURA_GC_PRE(idx < slots_.size()) AURA_GC_PRE(mark != Mark::Dead) {
        slots_[idx] = mark;
    }

    void clear_in_sweep(std::size_t idx, GcMarkStage stage = GcMarkStage::Sweeping) noexcept
        AURA_GC_PRE(idx < slots_.size()) {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Sweeping || stage == GcMarkStage::Idle);
        slots_[idx] = Mark::Dead;
    }

    void promote_in_sweep(std::size_t idx, GcMarkStage stage = GcMarkStage::Sweeping) noexcept
        AURA_GC_PRE(idx < slots_.size()) {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Sweeping);
        if (slots_[idx] == Mark::Young)
            slots_[idx] = Mark::Old;
    }

    void force_old_in_sweep(std::size_t idx, GcMarkStage stage = GcMarkStage::Sweeping) noexcept
        AURA_GC_PRE(idx < slots_.size()) {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Sweeping);
        slots_[idx] = Mark::Old;
    }

    std::size_t promote_range_in_sweep(std::size_t begin, std::size_t end,
                                       GcMarkStage stage = GcMarkStage::Sweeping) noexcept {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Sweeping);
        const std::size_t limit = std::min(end, slots_.size());
        if (begin >= limit)
            return 0;
        std::size_t promoted = 0;
        const auto target = static_cast<std::byte>(Mark::Young);
        std::size_t pos = begin;
        while (pos < limit) {
            const auto bytes =
                std::as_bytes(std::span<const Mark>{slots_}.subspan(pos, limit - pos));
            const auto found = std::ranges::find(bytes, target);
            if (found == bytes.end())
                break;
            const auto offset = static_cast<std::size_t>(std::distance(bytes.begin(), found));
            slots_[pos + offset] = Mark::Old;
            ++promoted;
            pos += offset + 1;
        }
        return promoted;
    }

    std::size_t promote_all_young(GcMarkStage stage = GcMarkStage::Sweeping) noexcept
        AURA_GC_POST(no_residual_young()) {
        AURA_GC_CONTRACT_ASSERT(stage == GcMarkStage::Sweeping);
        return promote_range_in_sweep(0, slots_.size(), stage);
    }

    [[nodiscard]] bool no_residual_young() const noexcept {
        if (slots_.empty())
            return true;
        return std::memchr(slots_.data(), static_cast<int>(Mark::Young), slots_.size()) == nullptr;
    }

    // Sweep-end contract barrier: enforces no residual Mark::Young.
    void verify_sweep_complete() const noexcept AURA_GC_POST(no_residual_young()) {}

    // ── Unified sizing operations (replaces ad-hoc seen_*.resize/assign) ───
    void reset_to(std::size_t count) { slots_.assign(count, Mark::Dead); }

    void grow_to(std::size_t count) {
        if (slots_.size() < count)
            slots_.resize(count, Mark::Dead);
    }

    void trim_to(std::size_t count) {
        if (slots_.size() > count)
            slots_.resize(count);
    }

    void release_memory() {
        slots_.clear();
        slots_.shrink_to_fit();
    }

private:
    std::vector<Mark> slots_;
};

// ── Managed-heap enumeration & compile-time GcHeapTraits registry ──────────
//
// Every GC-managed heap with a mark array is listed here. Adding an enumerator
// without specializing GcHeapTraits<K> and adding it to AllHeapKinds fails the
// static_asserts below at compile time.
enum class HeapKind : std::uint8_t {
    Pair = 0,
    JitPair = 1,
    Vector = 2,
    Cell = 3,
    Error = 4,
    String = 5,
    Float = 6,
    JitString = 7,
    Hash = 8,
    Opaque = 9,
    Count = 10,
};

inline constexpr std::size_t kHeapKindCount = static_cast<std::size_t>(HeapKind::Count);

// Headroom above pairs_.size() so incremental pair mark buffers absorb small
// bursts without frequent reallocation.
inline constexpr std::size_t kIncrementalPairSeenHeadroom = 256uz * 1024;

// Primary template intentionally undefined: an unregistered HeapKind cannot
// compile.
template <HeapKind K> struct GcHeapTraits;

// Concept constraining every registered GcHeapTraits<K>.
template <class Traits>
concept GcManagedHeap = requires {
    { Traits::kind } -> std::convertible_to<HeapKind>;
    { Traits::name } -> std::convertible_to<const char*>;
    { Traits::seen_name } -> std::convertible_to<const char*>;
    { Traits::headroom } -> std::convertible_to<std::size_t>;
    { Traits::has_sticky_cards } -> std::convertible_to<bool>;
    { Traits::supports_young_mark } -> std::convertible_to<bool>;
    { Traits::requires_hash_lock } -> std::convertible_to<bool>;
} && requires(GcMarkArray& marks, std::size_t count, GcMarkStage stage) {
    { Traits::grow(marks, count) } -> std::same_as<void>;
    { Traits::reset(marks, count) } -> std::same_as<void>;
    { Traits::trim(marks, count) } -> std::same_as<void>;
    { Traits::promote(marks, stage) } -> std::convertible_to<std::size_t>;
};

namespace detail {

    template <HeapKind K, std::size_t Headroom, bool HasStickyCards, bool SupportsYoungMark,
              bool RequiresHashLock>
    struct GcHeapTraitsBase {
        static constexpr HeapKind kind = K;
        static constexpr std::size_t headroom = Headroom;
        static constexpr bool has_sticky_cards = HasStickyCards;
        static constexpr bool supports_young_mark = SupportsYoungMark;
        static constexpr bool requires_hash_lock = RequiresHashLock;

        static void grow(GcMarkArray& marks, std::size_t high_water_mark) {
            marks.grow_to(high_water_mark + headroom);
        }
        static void reset(GcMarkArray& marks, std::size_t high_water_mark) {
            marks.reset_to(high_water_mark + headroom);
        }
        static void trim(GcMarkArray& marks, std::size_t high_water_mark) {
            marks.trim_to(high_water_mark + headroom);
        }

        static std::size_t promote(GcMarkArray& marks,
                                   GcMarkStage stage = GcMarkStage::Sweeping) noexcept {
            if constexpr (supports_young_mark) {
                return marks.promote_all_young(stage);
            } else {
                (void)stage;
                marks.verify_sweep_complete();
                return 0;
            }
        }

        template <class Provider>
        [[nodiscard]] static std::size_t high_water(const Provider& provider) noexcept {
            return provider.template heap_high_water<K>();
        }

        template <class Provider>
        [[nodiscard]] static decltype(auto) cards(Provider& provider) noexcept
            requires has_sticky_cards
        {
            return provider.template heap_cards<K>();
        }

        template <class Provider, class... Args>
        static decltype(auto) sweep(Provider& provider, GcMarkArray& marks, Args&&... args) {
            return provider.template heap_sweep<K>(marks, std::forward<Args>(args)...);
        }
    };

} // namespace detail

template <>
struct GcHeapTraits<HeapKind::Pair>
    : detail::GcHeapTraitsBase<HeapKind::Pair, kIncrementalPairSeenHeadroom, true, true, false> {
    static constexpr const char* name = "pair";
    static constexpr const char* seen_name = "seen_pair";
};

template <>
struct GcHeapTraits<HeapKind::JitPair>
    : detail::GcHeapTraitsBase<HeapKind::JitPair, 0, false, false, false> {
    static constexpr const char* name = "jit_pair";
    static constexpr const char* seen_name = "seen_jit_pair";
};

template <>
struct GcHeapTraits<HeapKind::Vector>
    : detail::GcHeapTraitsBase<HeapKind::Vector, 0, true, true, false> {
    static constexpr const char* name = "vector";
    static constexpr const char* seen_name = "seen_vec";
};

template <>
struct GcHeapTraits<HeapKind::Cell>
    : detail::GcHeapTraitsBase<HeapKind::Cell, 0, true, true, false> {
    static constexpr const char* name = "cell";
    static constexpr const char* seen_name = "seen_ev_cell";
};

template <>
struct GcHeapTraits<HeapKind::Error>
    : detail::GcHeapTraitsBase<HeapKind::Error, 0, false, false, false> {
    static constexpr const char* name = "error";
    static constexpr const char* seen_name = "seen_err";
};

template <>
struct GcHeapTraits<HeapKind::String>
    : detail::GcHeapTraitsBase<HeapKind::String, 0, false, true, false> {
    static constexpr const char* name = "string";
    static constexpr const char* seen_name = "seen_string";
};

template <>
struct GcHeapTraits<HeapKind::Float>
    : detail::GcHeapTraitsBase<HeapKind::Float, 0, false, true, false> {
    static constexpr const char* name = "boxed_float";
    static constexpr const char* seen_name = "seen_float";
};

template <>
struct GcHeapTraits<HeapKind::JitString>
    : detail::GcHeapTraitsBase<HeapKind::JitString, 0, false, true, false> {
    static constexpr const char* name = "jit_string";
    static constexpr const char* seen_name = "seen_jit_string";
};

template <>
struct GcHeapTraits<HeapKind::Hash>
    : detail::GcHeapTraitsBase<HeapKind::Hash, 0, true, true, true> {
    static constexpr const char* name = "hash_table";
    static constexpr const char* seen_name = "seen_hash";
};

template <>
struct GcHeapTraits<HeapKind::Opaque>
    : detail::GcHeapTraitsBase<HeapKind::Opaque, 0, false, false, false> {
    static constexpr const char* name = "opaque";
    static constexpr const char* seen_name = "seen_opaque";
};

// ── Compile-time HeapKind registry list ────────────────────────────────────
template <HeapKind... Ks> struct HeapKindList {
    static constexpr std::size_t count = sizeof...(Ks);
    static constexpr std::array<HeapKind, count> kinds = {Ks...};
    static constexpr std::array<const char*, count> seen_names = {GcHeapTraits<Ks>::seen_name...};
    static constexpr std::array<const char*, count> heap_names = {GcHeapTraits<Ks>::name...};

    static_assert(count == kHeapKindCount,
                  "Every HeapKind enumerator must be registered in AllHeapKinds");
    static_assert((GcManagedHeap<GcHeapTraits<Ks>> && ...),
                  "Every registered GcHeapTraits<K> must satisfy GcManagedHeap");

    // Verify exact 1:1 ordinal bijection (no duplicates, no skipped enum values).
    static constexpr bool is_bijection = []() {
        std::array<bool, kHeapKindCount> seen{};
        for (const HeapKind kind : kinds) {
            const auto idx = static_cast<std::size_t>(kind);
            if (idx >= kHeapKindCount || seen.at(idx))
                return false;
            seen.at(idx) = true;
        }
        return true;
    }();
    static_assert(is_bijection, "AllHeapKinds must cover every HeapKind enumerator exactly once");

    template <class Fn> static constexpr void for_each(Fn&& func) {
        (func.template operator()<Ks>(), ...);
    }
};

using AllHeapKinds =
    HeapKindList<HeapKind::Pair, HeapKind::JitPair, HeapKind::Vector, HeapKind::Cell,
                 HeapKind::Error, HeapKind::String, HeapKind::Float, HeapKind::JitString,
                 HeapKind::Hash, HeapKind::Opaque>;

// ── Unified mark storage across all registered HeapKinds ───────────────────
class GcMarkRegistry {
public:
    template <HeapKind K> [[nodiscard]] GcMarkArray& marks() noexcept {
        return tables_[static_cast<std::size_t>(K)];
    }

    template <HeapKind K> [[nodiscard]] const GcMarkArray& marks() const noexcept {
        return tables_[static_cast<std::size_t>(K)];
    }

    [[nodiscard]] GcMarkArray& marks(HeapKind kind) noexcept
        AURA_GC_PRE(static_cast<std::size_t>(kind) < kHeapKindCount) {
        return std::span{tables_}[static_cast<std::size_t>(kind)];
    }

    [[nodiscard]] const GcMarkArray& marks(HeapKind kind) const noexcept
        AURA_GC_PRE(static_cast<std::size_t>(kind) < kHeapKindCount) {
        return std::span{tables_}[static_cast<std::size_t>(kind)];
    }

    // Reset all registered mark arrays to Mark::Dead at their provider's
    // high-water (used at Full GC start).
    template <class Provider> void reset_all(const Provider& provider, bool include_hash = true) {
        AllHeapKinds::for_each([&]<HeapKind K>() {
            if constexpr (GcHeapTraits<K>::requires_hash_lock) {
                if (!include_hash)
                    return;
            }
            GcHeapTraits<K>::reset(marks<K>(), GcHeapTraits<K>::high_water(provider));
        });
    }

    // Reset without per-heap headroom (used by STW snapshots with fixed bounds).
    template <class Provider>
    void reset_all_exact(const Provider& provider, bool include_hash = true) {
        AllHeapKinds::for_each([&]<HeapKind K>() {
            if constexpr (GcHeapTraits<K>::requires_hash_lock) {
                if (!include_hash)
                    return;
            }
            marks<K>().reset_to(GcHeapTraits<K>::high_water(provider));
        });
    }

    // Grow all registered mark arrays to at least their provider's high-water
    // (+ headroom), preserving existing Old/Young marks (Sticky Minor start &
    // grow_seen_to_heap).
    template <class Provider> void grow_all(const Provider& provider, bool include_hash = true) {
        AllHeapKinds::for_each([&]<HeapKind K>() {
            if constexpr (GcHeapTraits<K>::requires_hash_lock) {
                if (!include_hash)
                    return;
            }
            GcHeapTraits<K>::grow(marks<K>(), GcHeapTraits<K>::high_water(provider));
        });
    }

    // Promote every surviving Mark::Young -> Mark::Old across all registered
    // heaps and enforce post(all_no_residual_young()).
    std::size_t promote_all_young(GcMarkStage stage = GcMarkStage::Sweeping) noexcept
        AURA_GC_POST(all_no_residual_young()) {
        std::size_t total = 0;
        AllHeapKinds::for_each([&]<HeapKind K>() {
            if constexpr (GcHeapTraits<K>::supports_young_mark) {
                total += GcHeapTraits<K>::promote(marks<K>(), stage);
            }
        });
        return total;
    }

    [[nodiscard]] bool all_no_residual_young() const noexcept {
        bool all_clear = true;
        AllHeapKinds::for_each([&]<HeapKind K>() {
            if (!marks<K>().no_residual_young())
                all_clear = false;
        });
        return all_clear;
    }

    void verify_sweep_complete() const noexcept AURA_GC_POST(all_no_residual_young()) {}

private:
    std::array<GcMarkArray, kHeapKindCount> tables_{};
};

} // namespace aura::compiler

#endif // AURA_COMPILER_GC_HEAP_REGISTRY_HH
