#include "core/scale_constants.hh"
// ──────────────────────────────────────────────────────────────
//  persistent_child_vector.hh — immutable (copy-on-write) vector
//  for per-node AST children.
//
//  Issue #221 (Issue #179 Cycle 3) + Issue #2036 (migration complete):
//  the "final form" of FlatAST's children storage. Replaces the
//  mutable std::pmr::vector<NodeId> (added in #220) with a persistent
//  (immutable) version that supports:
//    1. COW semantics: a "mutation" (with_push_back / with_insert /
//       with_erase / with_set) does NOT modify the receiver; it
//       returns a NEW PersistentChildVector with the change
//       applied. The old vector is unchanged, so any caller
//       holding a reference (or a shared_ptr to the old data)
//       continues to see the old contents.
//    2. Back-references: a closure that captured the children
//       list pre-mutation can still read the pre-mutation data
//       after the mutation, because the underlying storage is
//       reference-counted via std::shared_ptr. The old storage
//       is freed when the last shared_ptr referencing it goes
//       out of scope.
//    3. Composability with #177's MutationCheckpoint: a
//       mutation captures a snapshot (shared_ptr) of the
//       pre-mutation vector. On rollback, the snapshot is
//       reinstalled in FlatAST::children_, and the checkpoint
//       keeps the old shared_ptr alive until the rollback
//       boundary is exited.
//
//  Issue #2036 migration end-state (complete):
//    - FlatAST::children_ is std::vector<PersistentChildVector<NodeId>>
//      (no remaining pmr::vector path for children lists).
//    - Default agent-facing children APIs pin storage via SafePCVSpan
//      (children_safe / children_default / children_stable path).
//    - MutationCheckpoint snapshot_children / restore_children share
//      or abandon storage correctly (abandon_storage on teardown).
//    - Raw children() spans remain for single-statement hot paths only;
//      prefer children_safe / children_columnar for multi-round AI loops.
//
//  Header-only, no std::pmr dependency. Uses std::shared_ptr
//  (atomic refcount — safe to share across fibers / threads).
//
//  Issue #2058 / #2140 / #2906: unique-ownership hot path. When the PCV
//  is the sole holder of storage (use_count()==1) — the common FlatAST
//  pattern of "mutate then drop old view" after a move out of children_[id]
//  — cow_* / with_set exclusive + ensure_unique + in-place writes avoid a
//  new allocation and the second atomic refcount trip. Snapshot /
//  SafePCVSpan holders keep use_count()>1 so with_* still allocate
//  (COW correctness). Issue #2140 extends exclusive in-place to
//  with_set (AI multi-round local replace-one-child); Issue #4770 limits
//  that fast path to rvalue receivers (`std::move(v).with_set(i, x)`) —
//  with_set on an lvalue / const& always COWs and never modifies the
//  receiver, even when it is the sole owner. Issue #2906: FlatAST
//  locked mutate paths (set_child_locked / insert_child_locked /
//  remove_child_locked) force exclusive ownership by moving children_[id]
//  out, mutating the local PCV (cow_* → unique in-place when sole holder),
//  then moving back — canonical pattern:
//    auto kids = std::move(children_[id]);
//    kids.cow_set(i, new_child);
//    children_[id] = std::move(kids);
//  Rollback paths keep with_* (COW) semantics: they may run while
//  snapshots / SafePCVSpans alias storage, so correctness first (#2906 AC3).
//
// Test plan (test_issue_221.cpp):
//   1. Basic: construct, size, operator[], iterators
//   2. COW semantics: with_push_back / with_insert / with_erase
//      / with_set leave the receiver unchanged
//   3. Back-references: old shared_ptr stays valid after a
//      with_push_back on a copy
//   4. Multiple branches: tree of with_* operations, all
//      backed by the same original
//   5. Rollback correctness: capture pre-mutation state, mutate
//      forward, "rollback" by reinstalling the capture, verify
//      the result == pre-mutation
//   6. Empty vector: construct, with_push_back, with_erase (on
//      empty is no-op), with_set (out of range is no-op)
//   7. Comparison: ==, !=
//   8. 5000-element stress: 100 mutations each, < 2µs/op (the
//      cost is allocation, not shift)
//   9. Wire format v3 (per-node list) roundtrip: serialize the
//      persistent vector as the existing #220 wire format
// ──────────────────────────────────────────────────────────────

#ifndef AURA_CORE_PERSISTENT_CHILD_VECTOR_HH
#define AURA_CORE_PERSISTENT_CHILD_VECTOR_HH

#include "core/alloc_account.hh"
#include "core/runtime_config.hh"
#include <algorithm>
#include <atomic>
#include "core/fiber_context.hh" // Issue #4716: fiber-local execution context
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace aura::ast {

// Issue #2058: process-wide PCV hot-path metrics (unique in-place vs COW alloc).
// Issue #2406: optional TLS freelist hits for exclusive short-lived allocs.
struct PcvHotpathMetrics {
    std::atomic<std::uint64_t> unique_inplace_total{0};
    std::atomic<std::uint64_t> cow_alloc_total{0};
    std::atomic<std::uint64_t> ensure_unique_clone_total{0};
    std::atomic<std::uint64_t> cow_set_total{0};
    std::atomic<std::uint64_t> cow_insert_total{0};
    std::atomic<std::uint64_t> cow_erase_total{0};
    std::atomic<std::uint64_t> cow_push_total{0};
    // Issue #2140: with_set exclusive vs shared paths.
    std::atomic<std::uint64_t> with_set_exclusive_total{0};
    std::atomic<std::uint64_t> with_set_cow_total{0};
    // Issue #2406 / #2521: TLS scratch freelist (production default ON;
    // AURA_PCV_TLS=0 forces off).
    std::atomic<std::uint64_t> tls_scratch_hit_total{0};
    std::atomic<std::uint64_t> tls_scratch_miss_total{0};
    std::atomic<std::uint64_t> tls_scratch_recycle_total{0};
    // Issue #2906: FlatAST locked move-out exclusive vs COW (append at
    // struct END — never insert mid-struct: stale module BMIs writing at
    // wrong offsets corrupt neighboring heap, e.g. IR cache string keys).
    std::atomic<std::uint64_t> flatast_locked_move_out_exclusive_total{0};
    std::atomic<std::uint64_t> flatast_locked_move_out_cow_total{0};
    // Issue #3167: SafePCVSpan held across a successful structural Guard
    // whose mutation cone contains the span's owner node. Bumped by
    // FlatAST::force_refresh_pcv_span() when the captured fingerprint
    // (node_id + generation + wrap_epoch + node_gen) no longer matches
    // the live FlatAST state — production default contract: force
    // refresh on next use or surface stale marker; Soft/Off skips bump
    // (AC2 happy path keeps zero extra work).
    std::atomic<std::uint64_t> pcv_span_stale_across_guard_total{0};
    // Issue #3233: SafePCVSpan held across Guard still aliases storage
    // (use_count()>1) after fingerprint mismatch. Production locked
    // set_child force-inplace exclusive (no full COW alloc). Append at
    // struct END (#2906). Soft leaves this 0 (COW unchanged).
    std::atomic<std::uint32_t> stale_span_force_exclusive_enabled{0};
    std::atomic<std::uint64_t> stale_span_force_exclusive_total{0};
};

// Issue #3292: PcvHotpathMetrics is append-only at struct END (#2906).
// Mid-struct field insertion breaks stale module BMIs that write at the
// old offsets and corrupts neighboring heap (e.g. IR cache string keys →
// double free) — the exact class of bug #2906 already paid for once.
// These static_asserts pin the last metric's offset + the struct size so
// any field inserted before the final metric fails the build (compile-time
// only, zero runtime cost). When a NEW metric is legitimately appended,
// update the expected values here deliberately (#2906 lineage).
static_assert(offsetof(PcvHotpathMetrics, stale_span_force_exclusive_total) ==
                  ::aura::scale::kOneTwentyEight,
              "Issue #3292: PcvHotpathMetrics last metric must stay at offset 128 "
              "(append-only at struct END, #2906)");
static_assert(offsetof(PcvHotpathMetrics, pcv_span_stale_across_guard_total) == 112,
              "Issue #3292: pcv_span_stale_across_guard_total must stay at offset 112 "
              "(no mid-struct insert before the last metrics, #2906)");
static_assert(offsetof(PcvHotpathMetrics, flatast_locked_move_out_exclusive_total) == 96,
              "Issue #3292: flatast_locked_move_out_exclusive_total must stay at offset 96 "
              "(#2906 exclusive metric anchor)");
static_assert(sizeof(PcvHotpathMetrics) == 136, "Issue #3292: PcvHotpathMetrics size must stay 136 "
                                                "(append-only at struct END, #2906)");
inline PcvHotpathMetrics& g_pcv_hotpath_metrics() noexcept {
    static PcvHotpathMetrics m;
    return m;
}
inline void reset_pcv_hotpath_metrics_for_test() noexcept {
    auto& m = g_pcv_hotpath_metrics();
    m.unique_inplace_total.store(0, std::memory_order_relaxed);
    m.cow_alloc_total.store(0, std::memory_order_relaxed);
    m.ensure_unique_clone_total.store(0, std::memory_order_relaxed);
    m.cow_set_total.store(0, std::memory_order_relaxed);
    m.cow_insert_total.store(0, std::memory_order_relaxed);
    m.cow_erase_total.store(0, std::memory_order_relaxed);
    m.cow_push_total.store(0, std::memory_order_relaxed);
    m.with_set_exclusive_total.store(0, std::memory_order_relaxed);
    m.with_set_cow_total.store(0, std::memory_order_relaxed);
    m.flatast_locked_move_out_exclusive_total.store(0, std::memory_order_relaxed);
    m.flatast_locked_move_out_cow_total.store(0, std::memory_order_relaxed);
    m.pcv_span_stale_across_guard_total.store(0, std::memory_order_relaxed);
    m.stale_span_force_exclusive_total.store(0, std::memory_order_relaxed);
    m.tls_scratch_hit_total.store(0, std::memory_order_relaxed);
    m.tls_scratch_miss_total.store(0, std::memory_order_relaxed);
    m.tls_scratch_recycle_total.store(0, std::memory_order_relaxed);
}

inline constexpr int kPcvHotpathIssue = 2058;
// Issue #2140: exclusive with_set (refcount==1) in-place, no alloc.
inline constexpr int kPcvExclusiveSetIssue = 2140;
// Issue #2906: FlatAST locked mutate forces exclusive PCV via move-out.
inline constexpr int kPcvFlatastLockedExclusiveIssue = 2906;
// Issue #2406: TLS scratch freelist foundation for exclusive PCV allocs.
// Issue #2521: production default ON (mirror Moving compact / HighMutation).
inline constexpr int kPcvTlsScratchIssue = 2406;
inline constexpr int kPcvTlsDefaultOnIssue = 2521;
// Issue #3167: SafePCVSpan fingerprint (node_id + generation + wrap_epoch
// + node_gen) captured at children_safe time, checked on force_refresh
// after a structural Guard exits. AC1 production / AC2 happy path / AC3
// non-regression / AC4 additive counter only.
inline constexpr int kPcvSpanStaleAcrossGuardIssue = 3167;
// Issue #3233: next locked set_child after fingerprint mismatch forces
// exclusive in-place even if a stale SafePCVSpan still holds a ref.
inline constexpr int kPcvStaleSpanExclusiveIssue = 3233;
// Issue #3429: shared-but-not-stale cow_set / with_set consumes the
// #2406 TLS freelist before heap (I1 residual of #2521/#2906).
inline constexpr int kPcvSharedCowTlsIssue = 3429;
// Issue #3491: production NDEBUG unique cow_set / exclusive with_set
// are store-to-slot only (no process-wide RMW). Soft / unit keep
// counters. AURA_PCV_METRICS forces notes on the production pack.
inline constexpr int kPcvUniqueZeroAtomicIssue = 3491;
// Issue #3328: production children_stable / query re-use of a held
// SafePCVSpan must force_refresh_pcv_span or surface structured
// stale-span (across-guard). Soft keeps is_stale + #3167 counter only.
// Reuses pcv_span_stale_across_guard_total — no new metric / query key.
inline constexpr int kPcvSpanQueryRefreshIssue = 3328;
// Issue #3829: children_columnar dense SafePCVSpan must capture the same
// across-Guard fingerprint (node_id + generation + wrap_epoch + node_gen)
// as children_safe_view. pin_query_children uses columnar; without this
// stamp has_fingerprint() gates are no-ops on dense spans. Soft export
// remains identity (pcv_span_for_agent_export); PCV 6-arg path unchanged.
inline constexpr int kPcvDenseColumnarFingerprintIssue = 3829;

[[nodiscard]] inline bool pcv_stale_span_exclusive_enabled() noexcept {
    return g_pcv_hotpath_metrics().stale_span_force_exclusive_enabled.load(
               std::memory_order_relaxed) != 0;
}
inline void pcv_set_stale_span_exclusive_enabled(bool on) noexcept {
    g_pcv_hotpath_metrics().stale_span_force_exclusive_enabled.store(on ? 1u : 0u,
                                                                     std::memory_order_relaxed);
}

// Issue #3491: unique / force_inplace cow_set and exclusive with_set
// must not RMW g_pcv_hotpath_metrics under production NDEBUG (AC1).
// Soft / unit / AURA_PCV_METRICS still bump (AC3). Shared TLS-then-heap
// keeps its own notes.
#if defined(AURA_PRODUCTION_PACK) && defined(NDEBUG) && !defined(AURA_PCV_METRICS)
#define AURA_PCV_NOTE(counter) ((void)0)
#else
#define AURA_PCV_NOTE(counter)                                                                     \
    ::aura::ast::g_pcv_hotpath_metrics().counter.fetch_add(1, std::memory_order_relaxed)
#endif

// Issue #3233: MutationCheckpoint children_ snapshot is a live observer
// (must COW). Issue #4716: the depth is EXECUTION CONTEXT — a checkpoint
// opened inside a fiber that yields must still read live (and must not make
// a sibling fiber's snapshot appear live), so it lives in the running
// fiber's context instead of a thread_local.
inline void pcv_checkpoint_live_enter() noexcept {
    ++aura::core::fiber_ctx::active().pcv_checkpoint_live;
}
inline void pcv_checkpoint_live_exit() noexcept {
    auto& live = aura::core::fiber_ctx::active().pcv_checkpoint_live;
    if (live > 0)
        --live;
}
[[nodiscard]] inline bool pcv_checkpoint_children_live() noexcept {
    return aura::core::fiber_ctx::active().pcv_checkpoint_live != 0;
}
// Sentinel for an un-captured SafePCVSpan (default-constructed or empty
// children_safe). captured_node_id() == kPcvSpanNoOwner means callers must
// not call is_stale / force_refresh on this handle (use_count()==0).
inline constexpr std::uint32_t kPcvSpanNoOwner = std::numeric_limits<std::uint32_t>::max();

// Issue #2406 / #2521: TLS freelist for exclusive short-lived PCV allocs.
// Issue #3429: shared-but-not-stale with_set / cow_set consumes it first.
// Production default ON (AC1). Override:
//   AURA_PCV_TLS=0|f|F|n|N  → force off (deterministic alloc accounting)
//   AURA_PCV_TLS=1|t|T|y|Y  → force on
// Cross-fiber steal: non-owner thread deletes, does not recycle (AC3).
[[nodiscard]] inline bool pcv_tls_scratch_enabled() noexcept {
    static const bool on = [] {
        if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_PCV_TLS)) {
            if (e[0] == '\0')
                return true; // empty → production default
            if (e[0] == '0' || e[0] == 'f' || e[0] == 'F' || e[0] == 'n' || e[0] == 'N')
                return false;
            if (e[0] == '1' || e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y')
                return true;
        }
        return true; // Issue #2521: production default ON
    }();
    return on;
}

// Test override (process-local). nullopt = use env; true/false force.
inline std::atomic<int>& pcv_tls_scratch_test_override() noexcept {
    static std::atomic<int> v{-1}; // -1 env, 0 off, 1 on
    return v;
}
[[nodiscard]] inline bool pcv_tls_scratch_active() noexcept {
    const int o = pcv_tls_scratch_test_override().load(std::memory_order_relaxed);
    if (o == 0)
        return false;
    if (o == 1)
        return true;
    return pcv_tls_scratch_enabled();
}
inline void set_pcv_tls_scratch_for_test(bool on) noexcept {
    pcv_tls_scratch_test_override().store(on ? 1 : 0, std::memory_order_relaxed);
}
inline void clear_pcv_tls_scratch_for_test() noexcept {
    pcv_tls_scratch_test_override().store(-1, std::memory_order_relaxed);
}

template <typename T> class PersistentChildVector {
public:
    using value_type = T;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    // All accessors return const references / pointers — the
    // vector is immutable. Mutations go through the with_*
    // methods, which return a new vector.
    using reference = const T&;
    using const_reference = const T&;
    using pointer = const T*;
    using const_pointer = const T*;
    using iterator = const T*;
    using const_iterator = const T*;

    constexpr PersistentChildVector() noexcept = default;

    PersistentChildVector(std::initializer_list<T> init) {
        if (init.size() == 0)
            return;
        size_ = init.size();
        data_ = make_storage(init.size());
        std::copy(init.begin(), init.end(), data_->data.get());
    }

    explicit PersistentChildVector(size_type n) {
        if (n == 0)
            return;
        size_ = n;
        data_ = make_storage(n);
        // value-initialized
        for (std::size_t i = 0; i < n; ++i)
            data_->data[i] = T{};
    }

    PersistentChildVector(size_type n, const T& v) {
        if (n == 0)
            return;
        size_ = n;
        data_ = make_storage(n);
        std::fill_n(data_->data.get(), n, v);
    }

    // Range constructor (used by FlatAST's add_X methods that
    // build a per-node list from a std::span<NodeId> or a
    // temporary std::vector). Constructs in O(n) — no per-
    // element COW copies.
    template <typename It> PersistentChildVector(It first, It last) {
        auto n = static_cast<size_type>(std::distance(first, last));
        if (n == 0)
            return;
        size_ = n;
        data_ = make_storage(n);
        std::copy(first, last, data_->data.get());
    }

    // Fill-constructor: pre-allocates the buffer (one allocation)
    // and calls fill(i) for each element. Saves one allocation vs
    // the range-constructor pattern (which needs a temp std::vector
    // + a PCV copy). Used by FlatAST's add_X methods when the
    // element count is known up front.
    //
    // Example:
    //   children_[id] = PersistentChildVector<NodeId>(
    //       3, [](size_t i) -> NodeId {
    //           return i == 0 ? cond : (i == 1 ? then_b : else_b);
    //       });
    template <typename FillFn> PersistentChildVector(size_type n, FillFn fill) {
        if (n == 0)
            return;
        size_ = n;
        data_ = make_storage(n);
        for (size_type i = 0; i < n; ++i) {
            data_->data[i] = fill(i);
        }
    }

    // Copy / move: O(1) (shared_ptr copy).
    ~PersistentChildVector() = default;
    PersistentChildVector(const PersistentChildVector&) = default;
    PersistentChildVector& operator=(const PersistentChildVector&) = default;
    // Custom move: the default move would leave size_ at its old
    // value (size_t is trivially copyable, not moved). The shared_ptr
    // gets reset to null by its own move. The result would be a
    // "moved-from" vector with size > 0 but data() == nullptr — a
    // bug waiting to crash. We explicitly reset size_ on move.
    PersistentChildVector(PersistentChildVector&& other) noexcept
        : data_(std::move(other.data_))
        , size_(other.size_) {
        other.size_ = 0;
    }
    PersistentChildVector& operator=(PersistentChildVector&& other) noexcept {
        if (this != &other) {
            data_ = std::move(other.data_);
            size_ = other.size_;
            other.size_ = 0;
        }
        return *this;
    }

    // ── Capacity (const) ──────────────────────────────────────
    constexpr size_type size() const noexcept {
        if (!data_ || !data_->data)
            return 0;
        const auto cap = data_->size;
        return (cap != 0 && size_ > cap) ? cap : size_;
    }
    constexpr bool empty() const noexcept { return size() == 0; }
    constexpr const_pointer data() const noexcept { return data_ ? data_->data.get() : nullptr; }
    // Issue #1624: SoAColumnarFull — contiguous column view + shape stamp
    // (arity = children count for PCV cache locality / shape matching).
    [[nodiscard]] std::span<const T> columnar_accessor() const noexcept {
        return std::span<const T>(data(), size_);
    }
    [[nodiscard]] constexpr size_type stable_shape_id() const noexcept { return size_; }
    // ref-count of the underlying storage. Useful for tests
    // verifying COW semantics (a mutation should leave the
    // old storage with refcount > 1).
    long use_count() const noexcept { return data_.use_count(); }

    // Issue #2058: sole owner of storage (safe for in-place mutate).
    // Empty / null storage is treated as unique.
    [[nodiscard]] bool is_unique() const noexcept { return !data_ || data_.use_count() == 1; }
    // Issue #3233: generation stamped at last children_safe pin (0 = never).
    [[nodiscard]] std::uint64_t last_pin_generation() const noexcept {
        return data_ ? data_->last_pin_generation : 0;
    }
    void stamp_last_pin_generation(std::uint64_t gen) const noexcept {
        if (data_)
            data_->last_pin_generation = gen;
    }

    // Issue #300 follow-up #1: identity of the shared storage
    // block (for teardown dedup when aliased PCVs exist).
    const void* storage_identity() const noexcept { return data_.get(); }
    // Drop the shared_ptr without running its destructor
    // (used when another PCV slot still owns the refcount).
    void abandon_storage() noexcept {
        data_ = nullptr;
        size_ = 0;
    }

    // Issue #2058: if shared, clone into private storage (refcount 1).
    // No-op when already unique or empty. Returns true if a clone ran.
    bool ensure_unique() {
        if (!data_ || data_.use_count() == 1)
            return false;
        auto out = make_storage_owned(size_);
        const T* src = src_data();
        if (src && size_ > 0)
            std::copy(src, src + size_, out->data.get());
        data_ = std::move(out);
        g_pcv_hotpath_metrics().ensure_unique_clone_total.fetch_add(1, std::memory_order_relaxed);
        note_pcv_alloc();
        return true;
    }

    // ── Element access (const) ───────────────────────────────
    const_reference operator[](size_type i) const noexcept pre(i < size_) {
        contract_assert(data_ != nullptr);
        return data_->data[i];
    }
    const_reference at(size_type i) const {
        if (i >= size_)
            throw std::out_of_range("PersistentChildVector::at");
        return data_->data[i];
    }
    const_reference front() const { return data_->data[0]; }
    const_reference back() const { return data_->data[size_ - 1]; }

    // ── Iterators (const) ──────────────────────────────────────
    // Safe for empty / default-constructed vectors: when data_
    // is null (no underlying Storage), begin() == end() ==
    // nullptr. The for-range loop on an empty PCV is a no-op.
    // Cap at Storage::size so a stale size_ cannot walk past
    // TLS-recycled capacity (kTlsMaxElems) into heap metadata.
    const_iterator begin() const noexcept {
        return (data_ && data_->data) ? data_->data.get() : nullptr;
    }
    const_iterator end() const noexcept {
        if (!data_ || !data_->data)
            return nullptr;
        const auto cap = data_->size;
        const auto n = (cap != 0 && size_ > cap) ? cap : size_;
        return data_->data.get() + n;
    }
    const_iterator cbegin() const noexcept { return begin(); }
    const_iterator cend() const noexcept { return end(); }

    // ── COW mutations (return a new vector) ──────────────────
    //
    // Each with_* method:
    //  - Allocates a new buffer (size +/- 1, or size with one
    //    element replaced).
    //  - Copies the old elements (with the change applied).
    //  - Returns the new vector. The receiver is unchanged.

    // Helper: get a pointer to the elements, or nullptr if the
    // storage is empty (no underlying buffer). The with_* methods
    // use this to skip the std::copy when the source is empty
    // (calling std::copy with a null source is UB).
    const T* src_data() const noexcept { return data_ ? data_->data.get() : nullptr; }

    PersistentChildVector with_push_back(const T& v) const {
        auto out = make_storage_owned(size_ + 1);
        const T* src = src_data();
        if (src)
            std::copy(src, src + size_, out->data.get());
        out->data[size_] = v;
        auto result = from_storage(out, size_ + 1);
        contract_assert(result.size() == size_ + 1);
        note_pcv_alloc(); // Issue #2406: TLS hit skips cow_alloc
        return result;
    }

    PersistentChildVector with_push_back(T&& v) const {
        auto out = make_storage_owned(size_ + 1);
        const T* src = src_data();
        if (src)
            std::move(src, src + size_, out->data.get());
        out->data[size_] = std::move(v);
        auto result = from_storage(out, size_ + 1);
        contract_assert(result.size() == size_ + 1);
        note_pcv_alloc();
        return result;
    }

    PersistentChildVector with_insert(size_type pos, const T& v) const {
        if (pos > size_)
            pos = size_;
        auto out = make_storage_owned(size_ + 1);
        const T* src = src_data();
        if (src) {
            std::copy(src, src + pos, out->data.get());
            std::copy(src + pos, src + size_, out->data.get() + pos + 1);
        }
        out->data[pos] = v;
        auto result = from_storage(out, size_ + 1);
        contract_assert(result.size() == size_ + 1);
        note_pcv_alloc();
        return result;
    }

    PersistentChildVector with_erase(size_type pos) const {
        if (pos >= size_)
            return *this; // no-op
        auto out = make_storage_owned(size_ - 1);
        const T* src = src_data();
        if (src) {
            std::copy(src, src + pos, out->data.get());
            std::copy(src + pos + 1, src + size_, out->data.get() + pos);
        }
        auto result = from_storage(out, size_ - 1);
        contract_assert(result.size() == size_ - 1);
        note_pcv_alloc();
        return result;
    }

    // Issue #2140: when this handle is the sole storage owner
    // (use_count()==1), write in place and return the same storage
    // without allocating. Shared storage (snapshot / SafePCVSpan /
    // multi-holder) always COWs so observers keep pre-mutation data.
    // Empty / OOB is a no-op.
    // Issue #4770: the in-place fast path is only legal when the caller
    // gives up the receiver, i.e. on an rvalue (`std::move(v).with_set`)
    // — exactly like cow_set. The lvalue / const overload below always
    // COWs so `auto old = v; auto next = v.with_set(...)` (or any const&
    // view of a uniquely-held PCV) never sees the receiver change. The
    // previous const overload wrote through the sole-owner receiver,
    // breaking the header contract "with_set does NOT modify the receiver".
    PersistentChildVector with_set(size_type i, const T& v) && {
        if (i >= size_)
            return std::move(*this); // no-op
        // Exclusive path: sole owner may mutate the element buffer in place.
        // unique_ptr<T[]>::get() yields T* even through const Storage — same
        // discipline as cow_set (#2058). Never write when use_count()>1.
        if (data_ && data_.use_count() == 1) {
            data_->data.get()[i] = v;
            AURA_PCV_NOTE(unique_inplace_total);
            AURA_PCV_NOTE(with_set_exclusive_total);
            return std::move(*this); // same storage identity, updated element
        }
        return with_set_cow(i, v);
    }

    // Issue #4770: const / lvalue receiver — never mutates *this.
    PersistentChildVector with_set(size_type i, const T& v) const& {
        if (i >= size_)
            return *this; // no-op
        return with_set_cow(i, v);
    }

private:
    // Shared / const-receiver path: always COW (never write through an
    // alias or a caller-visible receiver). Issue #3429: TLS freelist
    // first (#2406); heap only on miss.
    PersistentChildVector with_set_cow(size_type i, const T& v) const {
        auto out = tls_pcv_acquire(size_);
        if (!out)
            out = heap_pcv_allocate(size_);
        const T* src = src_data();
        if (src)
            std::copy(src, src + size_, out->data.get());
        out->data[i] = v;
        auto result = from_storage(out, size_);
        contract_assert(result.size() == size_);
        note_pcv_alloc();
        g_pcv_hotpath_metrics().with_set_cow_total.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

public:
    // ── Issue #2058: unique-path / COW hybrid mutators ────────
    // Non-const: when this is the sole storage owner, write in place
    // (zero alloc, no extra atomic). When shared (snapshot / pin /
    // SafePCVSpan), allocate like with_* and replace self.
    // FlatAST locked paths should move children_[id] out, call cow_*,
    // then move back — so the common case is unique.

    void cow_set(size_type i, const T& v, bool force_inplace = false) {
        AURA_PCV_NOTE(cow_set_total);
        if (i >= size_)
            return;
        if ((is_unique() || force_inplace) && data_) {
            // Storage is shared_ptr<const Storage> but unique_ptr<T[]>::get()
            // on const unique_ptr still yields T* — sole owner may write.
            // Issue #3233: force_inplace = stale SafePCVSpan extra ref after
            // Guard fingerprint mismatch (Agent must re-pin; no full COW).
            // Issue #3491: production NDEBUG unique path is store-to-slot
            // only (AURA_PCV_NOTE no-ops the RMW).
            data_->data.get()[i] = v;
            AURA_PCV_NOTE(unique_inplace_total);
            if (force_inplace && !is_unique())
                AURA_PCV_NOTE(stale_span_force_exclusive_total);
            return;
        }
        // Issue #3429: shared-but-not-stale — with_set TLS-acquires before heap.
        *this = with_set(i, v);
    }

    void cow_push_back(const T& v) {
        g_pcv_hotpath_metrics().cow_push_total.fetch_add(1, std::memory_order_relaxed);
        // Exact-size storage: push always allocates a larger buffer.
        // Moving the PCV first (FlatAST pattern) still avoids an extra
        // atomic refcount bump on the assignment path.
        *this = with_push_back(v);
    }

    void cow_insert(size_type pos, const T& v) {
        g_pcv_hotpath_metrics().cow_insert_total.fetch_add(1, std::memory_order_relaxed);
        // Insert always changes size → always need new buffer (no spare capacity).
        *this = with_insert(pos, v);
    }

    void cow_erase(size_type pos) {
        g_pcv_hotpath_metrics().cow_erase_total.fetch_add(1, std::memory_order_relaxed);
        if (pos >= size_)
            return;
        // Erase always changes size → new buffer. Unique still allocates but
        // avoids an extra shared_ptr copy when the caller moved the PCV first.
        *this = with_erase(pos);
    }

    // ── Comparison ───────────────────────────────────────────
    bool operator==(const PersistentChildVector& other) const {
        if (size_ != other.size_)
            return false;
        if (size_ == 0)
            return true; // both empty
        return std::equal(data_->data.get(), data_->data.get() + size_, other.data_->data.get());
    }
    bool operator!=(const PersistentChildVector& other) const { return !(*this == other); }

    // Issue #370: expose the SafePCVSpan<T> as a friend so it
    // can access the private Storage type + data_ member
    // needed to construct a lifetime-pinned view. (Without
    // this friend, SafePCVSpan would need to take its own
    // copy of Storage — doubling the alloc cost.)
    template <typename U> friend class SafePCVSpan;

    // Issue #370: free function form of share_storage. Friend
    // access grants read of the private data_; SafePCVSpan
    // uses this to grab the shared_ptr without needing a
    // public member.
    // Issue #4769: this used to be a *templated* friend defined in
    // the class body (`template <typename U> friend ... share_storage(
    // const PersistentChildVector<U>&) { ... }`). Every instantiation of
    // PersistentChildVector<T> re-defined the same namespace-scope
    // function template, so a TU that instantiated two element types
    // (e.g. PCV<NodeId> + PCV<int>) failed with "redefinition of
    // share_storage". It is now a non-template hidden friend: one
    // distinct overload per T, found by ADL exactly as before.
    friend auto share_storage(const PersistentChildVector& v) noexcept { return v.data_; }

private:
    // Internal storage. Holds a unique_ptr<T[]> (mutable,
    // since we write into it during construction) and a size.
    // The PersistentChildVector stores a shared_ptr to const
    // Storage, which gives us:
    //  - O(1) copy (shared_ptr refcount++)
    //  - Automatic memory management
    //  - Const-correctness on the outside (the vector's
    //    accessors all take const; the elements are reached
    //    through storage->data, which is mutable in the const
    //    storage because we want the elements to be readable
    //    through const this). Wait — that's not const-correct.
    //    The storage holds a const T[] view via const_cast at
    //    boundary. Below we use a different approach.
    //
    // Actually the cleanest design: storage is const,
    // elements are const, but the storage is initialized with
    // a mutable buffer that's never exposed. The const on
    // Storage makes the elements const, but to write into
    // them during construction we use placement new on a
    // mutable buffer (separate from the shared_ptr). Then the
    // shared_ptr takes ownership of the (now const) buffer.
    //
    // For simplicity, we use a mutable unique_ptr<T[]> inside
    // a const wrapper. The wrapper's const-ness enforces the
    // vector's immutability: once a vector is constructed, you
    // can only get a shared_ptr to its storage; you can't
    // modify the storage without going through a with_*
    // method (which produces a new storage).
    struct Storage {
        std::unique_ptr<T[]> data;
        size_type size;

        Storage() noexcept = default;
        Storage(size_type n)
            : data(std::make_unique<T[]>(n))
            , size(n) {
            // Issue #5636: monotonic bytes obtained for this storage.
            // Not subtracted on free (a cross-thread sub would wrap a shard).
            aura::core::alloc_account::pcv_bytes().fetch_add(
                static_cast<std::uint64_t>(n) * sizeof(T) + sizeof(Storage));
        }
        // Issue #3233: last children_safe pin generation (mutable so a
        // const StoragePtr from share_storage can stamp). 0 = never pinned.
        mutable std::uint64_t last_pin_generation = 0;
    };

    using StoragePtr = std::shared_ptr<const Storage>;

    StoragePtr data_;
    size_type size_ = 0; // mirrored from data_->size for O(1) access

    // Issue #2406: TLS freelist for exclusive short-lived Storage.
    // Pool holds Storage of capacity kTlsMaxElems (logical size still n).
    // Deleter returns to freelist only on the allocating thread; cross-
    // fiber steal falls back to delete (safe). Default path: make_shared.
    static constexpr size_type kTlsMaxElems = 64;
    static constexpr std::size_t kTlsSlots = 4;

    struct TlsFreelist {
        std::unique_ptr<Storage> slots[kTlsSlots]{};
        // owner thread id for cross-fiber safety (0 = unset)
        std::uintptr_t owner_tid = 0;
    };

    static TlsFreelist& tls_freelist() noexcept {
        thread_local TlsFreelist fl;
        return fl;
    }

    static std::uintptr_t current_tid() noexcept {
        // Opaque stable id for this thread; not a system tid.
        thread_local char tls_token{};
        return reinterpret_cast<std::uintptr_t>(&tls_token);
    }

    // #4936: takes ownership; returning without moving `owned` frees it.
    static void tls_recycle(std::unique_ptr<Storage> owned) noexcept {
        if (!owned) {
            return;
        }
        if (!pcv_tls_scratch_active()) {
            return;
        }
        auto& fl = tls_freelist();
        const auto tid = current_tid();
        if (fl.owner_tid != 0 && fl.owner_tid != tid) {
            // Allocated on another thread (fiber steal) — free, do not recycle.
            return;
        }
        fl.owner_tid = tid;
        for (std::size_t i = 0; i < kTlsSlots; ++i) {
            if (!fl.slots[i]) {
                // Reset logical fill for reuse (capacity remains kTlsMaxElems).
                fl.slots[i] = std::move(owned);
                g_pcv_hotpath_metrics().tls_scratch_recycle_total.fetch_add(
                    1, std::memory_order_relaxed);
                return;
            }
        }
        // freelist full: `owned` frees the storage
    }

    static void tls_storage_deleter(const Storage* p) noexcept {
        tls_recycle(std::unique_ptr<Storage>(const_cast<Storage*>(p)));
    }

    // Issue #3429: pop a warm #2406 TLS slot. Empty when inactive,
    // oversized, or the freelist is cold — caller heap-falls-back.
    static StoragePtr tls_pcv_acquire(size_type n) {
        if (!pcv_tls_scratch_active() || n == 0 || n > kTlsMaxElems)
            return {};
        auto& fl = tls_freelist();
        const auto tid = current_tid();
        if (fl.owner_tid == 0)
            fl.owner_tid = tid;
        for (std::size_t i = 0; i < kTlsSlots; ++i) {
            if (fl.slots[i]) {
                Storage* raw = fl.slots[i].release();
                // Drop leftover child ids from the previous tenant so
                // a stale PCV size_ cannot re-walk old NodeIds.
                if (raw && raw->data)
                    std::fill_n(raw->data.get(), kTlsMaxElems, T{});
                if (raw)
                    raw->last_pin_generation = 0;
                g_pcv_hotpath_metrics().tls_scratch_hit_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                tls_last_alloc_was_hit() = true;
                return StoragePtr(raw, tls_storage_deleter);
            }
        }
        return {};
    }

    static StoragePtr heap_pcv_allocate(size_type n) {
        if (n == 0) {
            tls_last_alloc_was_hit() = false;
            return std::make_shared<Storage>();
        }
        if (pcv_tls_scratch_active() && n <= kTlsMaxElems) {
            g_pcv_hotpath_metrics().tls_scratch_miss_total.fetch_add(1, std::memory_order_relaxed);
            tls_last_alloc_was_hit() = false;
            // The shared_ptr owns it at once; on a failed control-block
            // allocation it runs the deleter itself.
            return StoragePtr(new Storage(kTlsMaxElems), tls_storage_deleter);
        }
        tls_last_alloc_was_hit() = false;
        return std::make_shared<Storage>(n);
    }

    static StoragePtr make_from_tls_or_new(size_type n) {
        if (auto hit = tls_pcv_acquire(n); hit)
            return hit;
        return heap_pcv_allocate(n);
    }

    // Allocate a fresh shared storage with the given capacity.
    // The elements are uninitialized (the caller fills them).
    static StoragePtr make_storage(size_type n) {
        if (n == 0) {
            // Non-TLS alloc: clear the thread-local last-hit flag so a later
            // note_pcv_alloc() does not mis-classify this as a TLS freelist
            // hit (flag can linger from a prior TLS-on stress in the same
            // thread, e.g. an earlier batch member).
            tls_last_alloc_was_hit() = false;
            return std::make_shared<Storage>();
        }
        // Issue #2406 / #2521: constructors share TLS path when active + small.
        if (pcv_tls_scratch_active() && n <= kTlsMaxElems)
            return make_from_tls_or_new(n);
        tls_last_alloc_was_hit() = false;
        return std::make_shared<Storage>(n);
    }

    // Same as make_storage but the elements are filled (the
    // caller writes into the unique_ptr directly). The
    // returned StoragePtr owns the storage; the Storage is
    // mutable inside (the unique_ptr<T[]>), so the caller
    // can write to storage->data[i] before the storage is
    // shared out.
    //
    // Issue #2406 / #2521: when TLS is active (production default)
    // and n is small, prefer freelist (hit avoids malloc). Callers
    // still may bump cow_alloc_total; with_* use note_pcv_alloc() so
    // TLS hits do not inflate cow_alloc (exclusive stress AC2).
    static StoragePtr make_storage_owned(size_type n) {
        if (n == 0) {
            // Non-TLS alloc: clear the thread-local last-hit flag so a later
            // note_pcv_alloc() does not mis-classify this as a TLS freelist
            // hit (flag can linger from a prior TLS-on stress in the same
            // thread, e.g. an earlier batch member).
            tls_last_alloc_was_hit() = false;
            return std::make_shared<Storage>();
        }
        if (pcv_tls_scratch_active() && n <= kTlsMaxElems)
            return make_from_tls_or_new(n);
        tls_last_alloc_was_hit() = false;
        return std::make_shared<Storage>(n);
    }

    // Issue #2406: bump cow_alloc only when the last make_storage_owned
    // was not a TLS freelist hit (compare hit counter delta is awkward;
    // use thread_local last-hit flag set in make_from_tls_or_new).
    static bool& tls_last_alloc_was_hit() noexcept {
        thread_local bool hit = false;
        return hit;
    }

    static void note_pcv_alloc() noexcept {
        if (tls_last_alloc_was_hit()) {
            tls_last_alloc_was_hit() = false;
            return; // TLS freelist hit — not a process heap cow_alloc
        }
        g_pcv_hotpath_metrics().cow_alloc_total.fetch_add(1, std::memory_order_relaxed);
    }

    // Convert a freshly-allocated StoragePtr + size to a
    // PersistentChildVector. The storage's data has been
    // written by the caller; the size is recorded.
    static PersistentChildVector from_storage(StoragePtr s, size_type n) {
        PersistentChildVector out;
        out.data_ = std::move(s);
        out.size_ = n;
        return out;
    }

    // (share_storage was moved to a public free function
    // share_storage(pcv) below; see Issue #370.)
};

// ─────────────────────────────────────────────────────────────
//  SafePCVSpan<T> — lifetime-pinned view of a PersistentChildVector
//
//  Issue #370: raw std::span<const T> returned by
//  PersistentChildVector::data() / PersistentChildVector::begin/end()
//  borrows the underlying storage. After a with_* mutation
//  replaces the underlying PCV in FlatAST::children_[id], the
//  span — if held by a closure, MutationRecord, AI Agent state,
//  FFI buffer, etc. — dangles. Even if the storage refcount is
//  >1 (because the holder copies the span pointer), raw pointers
//  into the storage are unsafe across any modification path
//  (including rollback via MutationCheckpoint that frees the
//  storage when the LAST shared_ptr releases it).
//
//  SafePCVSpan fixes this by carrying the shared_ptr alongside
//  the span. As long as the SafePCVSpan is alive, the storage
//  it borrows stays valid. When the SafePCVSpan is destructed,
//  the shared_ptr releases its refcount.
//
//  Usage (preferred over raw span):
//
//    auto safe = flat.children_safe(id);  // SafePCVSpan<NodeId>
//    for (NodeId c : safe.span()) {
//        ...                                 // safe even after mutate
//    }
//    // safe dtor releases the shared_ptr
//
//  Raw std::span (flat.children(id).span()):
//
//    auto span = flat.children(id);         // std::span<const NodeId>
//    // WARNING: span dangles if the PCV at flat.children_[id]
//    //          is replaced via with_* or rollback before span
//    //          is read.
//
//  Trade-off: one atomic increment per call (1 ref bump). The
//  bump is amortized across all reads via the same SafePCVSpan.
//
//  Thread safety: SafePCVSpan holds an atomic shared_ptr; multiple
//  threads can hold independent SafePCVSpans of the same PCV
//  without data races (the storage is immutable).
// ─────────────────────────────────────────────────────────────
template <typename T> class SafePCVSpan {
public:
    using value_type = T;
    using size_type = typename PersistentChildVector<T>::size_type;
    using iterator = const T*;
    using const_iterator = const T*;

    SafePCVSpan() noexcept = default;
    // Issue #3402: dense child_data_ span is owned by FlatAST, so no PCV
    // Storage keep is required. Storage is a private nested type; naming
    // it at the call site does not compile. Keep stays empty (use_count 0).
    // Issue #3829: prefer the 5-arg dense fingerprint ctor below when the
    // span may be held across Guard (pin_query_children / agent export).
    explicit SafePCVSpan(std::span<const T> sp) noexcept
        : span_(sp) {}
    // Issue #3829: dense columnar span with across-Guard fingerprint and
    // no PCV Storage keep (FlatAST owns child_data_). Same fingerprint
    // shape as the 6-arg PCV ctor so has_fingerprint / is_stale /
    // force_refresh / pcv_span_for_agent_export work for columnar pins.
    SafePCVSpan(std::span<const T> sp, std::uint32_t node_id, std::uint64_t generation,
                std::uint32_t wrap_epoch, std::uint16_t node_gen) noexcept
        : span_(sp)
        , captured_node_id_(node_id)
        , captured_generation_(generation)
        , captured_wrap_epoch_(wrap_epoch)
        , captured_node_gen_(node_gen) {}
    // Issue #370 / #2036: legacy 2-arg ctor (no fingerprint). is_stale() on
    // such a span returns false (no captured_node_id_); callers that need
    // stale detection must use the 6-arg ctor below.
    SafePCVSpan(std::span<const T> sp,
                std::shared_ptr<const typename PersistentChildVector<T>::Storage> keep)
        : span_(sp)
        , keep_(std::move(keep)) {}

    // Issue #3167: 6-arg ctor captures FlatAST (node_id, generation,
    // wrap_epoch, node_gen) at the moment of children_safe_view. After a
    // successful structural Guard mutates the owner node, the captured
    // fingerprint no longer matches the live FlatAST state and is_stale()
    // returns true; callers can then call FlatAST::force_refresh_pcv_span()
    // to re-pin (production contract — Soft/Off keeps COW frozen view, AC1
    // AC2 AC3 AC4 / #3167 I2 residual).
    SafePCVSpan(std::span<const T> sp,
                std::shared_ptr<const typename PersistentChildVector<T>::Storage> keep,
                std::uint32_t node_id, std::uint64_t generation, std::uint32_t wrap_epoch,
                std::uint16_t node_gen) noexcept
        : span_(sp)
        , keep_(std::move(keep))
        , captured_node_id_(node_id)
        , captured_generation_(generation)
        , captured_wrap_epoch_(wrap_epoch)
        , captured_node_gen_(node_gen) {}
    // Issue #6195: dense snapshot pin. The anchor keeps the immutable
    // DenseChildSnapshot (and its contiguous NodeId buffer) alive for the
    // lifetime of every held span, even across later structural mutations.
    SafePCVSpan(std::span<const T> sp, std::shared_ptr<const void> anchor, std::uint32_t node_id,
                std::uint64_t generation, std::uint32_t wrap_epoch, std::uint16_t node_gen) noexcept
        : span_(sp)
        , anchor_(std::move(anchor))
        , captured_node_id_(node_id)
        , captured_generation_(generation)
        , captured_wrap_epoch_(wrap_epoch)
        , captured_node_gen_(node_gen) {}

    [[nodiscard]] std::span<const T> span() const noexcept { return span_; }
    [[nodiscard]] size_type size() const noexcept { return span_.size(); }
    [[nodiscard]] bool empty() const noexcept { return span_.empty(); }
    // Issue #1520: SoAColumnar-compatible data() for pure columnar hot paths.
    [[nodiscard]] const T* data() const noexcept { return span_.data(); }
    // Issue #1624: SoAColumnarFull — preferred name for DOD hot paths.
    [[nodiscard]] std::span<const T> columnar_accessor() const noexcept { return span_; }
    [[nodiscard]] size_type stable_shape_id() const noexcept { return span_.size(); }
    [[nodiscard]] const T& operator[](size_type i) const pre(i < span_.size()) { return span_[i]; }

    // Issue #1520: range-for over pinned children without materializing.
    [[nodiscard]] const_iterator begin() const noexcept { return span_.data(); }
    [[nodiscard]] const_iterator end() const noexcept { return span_.data() + span_.size(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return begin(); }
    [[nodiscard]] const_iterator cend() const noexcept { return end(); }

    // Refcount of the kept storage. Mostly for tests; useful
    // diagnostic for AI agents to verify their hold doesn't
    // leak (held across many calls would accumulate).
    [[nodiscard]] long use_count() const noexcept {
        return keep_.use_count() + anchor_.use_count();
    }
    [[nodiscard]] bool has_storage_pin() const noexcept {
        return keep_ != nullptr || anchor_ != nullptr;
    }

    // Issue #3167: stale-across-guard fingerprint accessors.
    [[nodiscard]] std::uint32_t captured_node_id() const noexcept { return captured_node_id_; }
    [[nodiscard]] std::uint64_t captured_generation() const noexcept {
        return captured_generation_;
    }
    [[nodiscard]] std::uint32_t captured_wrap_epoch() const noexcept {
        return captured_wrap_epoch_;
    }
    [[nodiscard]] std::uint16_t captured_node_gen() const noexcept { return captured_node_gen_; }
    [[nodiscard]] bool has_fingerprint() const noexcept {
        return captured_node_id_ != kPcvSpanNoOwner;
    }

    // Issue #3167: stale check. Returns true iff this span was captured at
    // a different (generation, wrap_epoch, node_gen) than current AND has
    // a captured_node_id_ (legacy 2-arg ctor → always false). Default-
    // constructed (no owner) also returns false. Callers should compare
    // against FlatAST::generation() / wrap_epoch() / node_gen_for(id).
    [[nodiscard]] bool is_stale(std::uint64_t current_generation, std::uint32_t current_wrap_epoch,
                                std::uint16_t current_node_gen) const noexcept {
        if (captured_node_id_ == kPcvSpanNoOwner)
            return false;
        return captured_generation_ != current_generation ||
               captured_wrap_epoch_ != current_wrap_epoch || captured_node_gen_ != current_node_gen;
    }

private:
    std::span<const T> span_;
    std::shared_ptr<const typename PersistentChildVector<T>::Storage> keep_;
    std::shared_ptr<const void> anchor_;
    // Issue #3167: stale-across-guard fingerprint. captured_node_id_ ==
    // kPcvSpanNoOwner means legacy / default-constructed (no observation
    // possible; is_stale() short-circuits to false).
    std::uint32_t captured_node_id_ = kPcvSpanNoOwner;
    std::uint64_t captured_generation_ = 0;
    std::uint32_t captured_wrap_epoch_ = 0;
    std::uint16_t captured_node_gen_ = 0;
};

// Issue #1520 / #1624: compile-time SoAColumnar / SoAColumnarFull shape
// checks for SafePCVSpan + PersistentChildVector (size/empty/data +
// columnar_accessor / stable_shape_id).
namespace detail {
    template <typename C> constexpr bool safe_pcv_soa_shape() {
        return requires(const C& c) {
            { c.size() } -> std::convertible_to<std::size_t>;
            { c.empty() } -> std::convertible_to<bool>;
            { c.data() };
        };
    }
    template <typename C> constexpr bool safe_pcv_soa_full_shape() {
        return safe_pcv_soa_shape<C>() &&
            requires(const C & c)
        {
            {c.columnar_accessor()};
            {c.stable_shape_id()}->std::convertible_to<std::size_t>;
        };
    }
} // namespace detail
static_assert(detail::safe_pcv_soa_shape<SafePCVSpan<std::uint32_t>>(),
              "Issue #1520: SafePCVSpan must expose size/empty/data for SoAColumnar");
static_assert(detail::safe_pcv_soa_full_shape<SafePCVSpan<std::uint32_t>>(),
              "Issue #1624: SafePCVSpan must satisfy SoAColumnarFull shape");
static_assert(detail::safe_pcv_soa_full_shape<PersistentChildVector<std::uint32_t>>(),
              "Issue #1624: PersistentChildVector must satisfy SoAColumnarFull shape");
// Issue #2614: ChildColumnar shape (size/empty/data + begin/end) for hot walks.
namespace detail {
    template <typename C> constexpr bool safe_pcv_child_columnar_shape() {
        return safe_pcv_soa_shape<C>() &&
            requires(const C & c)
        {
            {c.begin()};
            {c.end()};
        };
    }
} // namespace detail
static_assert(detail::safe_pcv_child_columnar_shape<SafePCVSpan<std::uint32_t>>(),
              "Issue #2614: SafePCVSpan must satisfy ChildColumnar shape (begin/end)");
static_assert(detail::safe_pcv_child_columnar_shape<PersistentChildVector<std::uint32_t>>(),
              "Issue #2614: PersistentChildVector must satisfy ChildColumnar shape");
// Issue #3167: SafePCVSpan must expose the stale-across-guard fingerprint
// shape (captured_node_id / captured_generation / captured_wrap_epoch /
// captured_node_gen + has_fingerprint + is_stale) for FlatAST::force_refresh
// _pcv_span wiring. AC1 AC2 AC4 / I2 residual.
namespace detail {
    template <typename C> constexpr bool safe_pcv_fingerprint_shape() {
        return requires(const C& c) {
            { c.captured_node_id() } -> std::convertible_to<std::uint32_t>;
            { c.captured_generation() } -> std::convertible_to<std::uint64_t>;
            { c.captured_wrap_epoch() } -> std::convertible_to<std::uint32_t>;
            { c.captured_node_gen() } -> std::convertible_to<std::uint16_t>;
            { c.has_fingerprint() } -> std::convertible_to<bool>;
            {
                c.is_stale(std::uint64_t{}, std::uint32_t{}, std::uint16_t{})
            } -> std::convertible_to<bool>;
        };
    }
} // namespace detail
static_assert(detail::safe_pcv_fingerprint_shape<SafePCVSpan<std::uint32_t>>(),
              "Issue #3167: SafePCVSpan must expose fingerprint + is_stale");

} // namespace aura::ast

#endif // AURA_CORE_PERSISTENT_CHILD_VECTOR_HH
