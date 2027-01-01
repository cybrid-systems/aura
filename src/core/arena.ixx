module;
#include "core/scale_constants.hh"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdlib> // Issue #2166: getenv AURA_ARENA_MOVING_COMPACT
#include <cstring> // Issue #2166: memcpy for Moving densify
#include <expected>
#include <format>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "core/gc_hooks.h"
#include "core/cpp26_contract_stats.h"
#include "core/workspace_epoch.hh" // current_mutation_epoch (was transitive via audit header)
#include "core/arena_auto_policy_stats.h"
#include "core/densify_consistency_report.h" // Issue #2973 pre-densify counters
#include "core/epoch_arena.hh"               // Issue #6113: per-module immutable epoch arena
#include "core/startup_arena.hh"             // Issue #6107: explicit startup phase flag
#include "core/lifetime_consistency_proof.hh" // Issue #3308: stamp LCP BEFORE post_moving_live_canaries_.clear()
#include "core/moving_cover_probe.h" // Issue #3633: root-remap covered-old probe (window-exit reconciliation)
#include "core/moving_densify_health.hh" // Issue #3123 production auto-arm + clear reason
#include "core/transparent_string_hash.hh" // C++20 heterogeneous-lookup hash for std::unordered_map<std::string, V>
#include "core/ownership.hh" // Issue #4936: NoCopy
#include "core/runtime_config.hh"
#include <sys/mman.h>
#include <unistd.h>
export module aura.core.arena;
import std;
import aura.core.error;
import aura.core.lifetime_pin;
import aura.core.envframe_lifetime;

export using ::aura::core::ModuleEpochArena;
export using ::aura::core::ModuleEpochArenaPtr;
export using ::aura::core::ModuleEpochStats;

// Issue #1390: one-shot stderr warning when request_defrag() is
// called with no GC safepoint registered. Exported as free
// functions inside namespace aura::ast so callers (and the
// (arena:warn-no-safepoint) primitive) can find them via the
// qualified name aura::ast::was_no_safepoint_warned().
//
// warn_no_safepoint_once(): emit a stderr warning the FIRST time
// it's called (across the whole process). Subsequent calls are
// silent — operators already know about the issue.
//
// was_no_safepoint_warned(): read-only query — has the warning
// fired yet? Used by (arena:warn-no-safepoint) primitive.
//
// IMPORTANT: both functions share the SAME static atomic flag.
// Using two separate static locals would give was_..._warned()
// its own copy (always false), so it would never observe the
// warning fired by warn_..._once(). Sharing the flag via a
// function-local static in a shared accessor guarantees they
// observe the same state.

namespace aura::ast {

// Issue #1518: MutationBoundary soft-gate for auto live_compact.
// Optional probe (0 when unset / evaluator not linked). Wired from
// evaluator_fiber_mutation via set_arena_mutation_boundary_depth_fn.
using ArenaMutationBoundaryDepthFn = std::size_t (*)() noexcept;
export inline std::atomic<ArenaMutationBoundaryDepthFn> g_arena_mutation_boundary_depth_fn{nullptr};

export inline void set_arena_mutation_boundary_depth_fn(ArenaMutationBoundaryDepthFn fn) noexcept {
    g_arena_mutation_boundary_depth_fn.store(fn, std::memory_order_relaxed);
}

[[nodiscard]] inline std::size_t arena_mutation_boundary_depth() noexcept {
    auto* fn = g_arena_mutation_boundary_depth_fn.load(std::memory_order_relaxed);
    return fn != nullptr ? fn() : 0;
}

// Issue #3739: production auto-arm live_compact(Moving) restamp. Compact-hook
// re_pin skips unified_restamp when workspace_flat() is null (alloc-path
// auto-arm often has no workspace). Same Densify site as Phase-5 / #3677.
// Optional probe (no-op when unset / evaluator not linked).
using ArenaUnifiedRestampDensifyFn = void (*)(void* eval) noexcept;
export inline std::atomic<ArenaUnifiedRestampDensifyFn> g_arena_unified_restamp_densify_fn{nullptr};

export inline void set_arena_unified_restamp_densify_fn(ArenaUnifiedRestampDensifyFn fn) noexcept {
    g_arena_unified_restamp_densify_fn.store(fn, std::memory_order_relaxed);
}

namespace arena_no_safepoint_detail {
    export inline std::atomic<bool>& no_safepoint_warned_flag() noexcept {
        static std::atomic<bool> flag{false};
        return flag;
    }
} // namespace arena_no_safepoint_detail

export inline void warn_no_safepoint_once() noexcept {
    bool expected = false;
    if (arena_no_safepoint_detail::no_safepoint_warned_flag().compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        std::fprintf(stderr, "[aura arena] WARNING: request_defrag() called "
                             "but no GC safepoint is registered "
                             "(g_arena_safepoint_check is null). The defrag "
                             "flag will never be observed by an allocation "
                             "safepoint. Either register a safepoint via "
                             "gc_hooks.h (fiber:spawn path) or use "
                             "(arena:defrag-now) for explicit compaction. "
                             "This warning is emitted once per process.\n");
    }
}

export inline bool was_no_safepoint_warned() noexcept {
    return arena_no_safepoint_detail::no_safepoint_warned_flag().load(std::memory_order_acquire);
}

// Test-only: reset the one-shot no-safepoint warning so a suite can
// deterministically assert the initial "not fired" state even when
// earlier allocation pressure fired it first — e.g. the #743 small-tier
// exhaustion auto-path calls request_defrag() during AC1 / service
// construction on slower CI hosts before the suite's own request.
// Never call from production code.
export inline void reset_no_safepoint_warned_for_test() noexcept {
    arena_no_safepoint_detail::no_safepoint_warned_flag().store(false, std::memory_order_release);
}

// Issue #658: small-object tier exhaustion fallbacks to main pmr arena.
export inline std::atomic<std::uint64_t> arena_small_tier_fallback_total{0};

// Issue #4242: tombstone-key quarantine refusals — SmallObjectPool::
// try_allocate refused to hand a recycled slot that is still a
// last_object_remap_ key to a new object (freelist park or bump fail-close).
// Declared before SmallObjectPool so its in-class bodies can bind it.
export inline std::atomic<std::uint64_t> g_moving_remap_tombstone_quarantine_total{0};

// ── ArenaStats — per-arena memory accounting ─────────────────────
//
// Issue #2381 — concurrency contract:
// ArenaStats is a *snapshot* POD returned by ASTArena::stats(). Live
// writers fall into two classes:
//
//   1. Concurrent-safe (atomic on ASTArena, snapshotted here):
//      shape_inval_on_compact, root_remap_* — written via
//      fetch_add(relaxed) so concurrent invoke_compact_hook_ /
//      invoke_root_remap_callback_ never data-race (AC1/AC2).
//
//   2. GUARDED_BY(per-arena compact serial) — all other std::size_t
//      fields below. live_compact / compact buffer mutation is
//      single-thread-per-arena by design (#1518 / #2166). Do not
//      convert these to atomic without an explicit race analysis;
//      static discipline: keep them plain size_t for zero-cost
//      snapshot/merge.
//
export struct ArenaStats {
    // GUARDED_BY(per-arena compact serial)
    std::size_t capacity = 0;         // total buffer size
    std::size_t used = 0;             // bytes consumed
    std::size_t peak_used = 0;        // historical high-water mark
    std::size_t allocation_count = 0; // number of allocation calls
    std::size_t wasted = 0;           // alignment padding
    // Issue #187 (P0): compaction observability. The first 4 fields
    // are pure accounting (already shipped). The new 3 are added for
    // production memory stability so we can see whether compaction
    // is helping and trigger auto-compact at the right threshold.
    // GUARDED_BY(per-arena compact serial)
    std::size_t compaction_count = 0;       // number of compact() calls
    std::size_t last_compaction_saved = 0;  // bytes reclaimed by last compact
    std::size_t total_compaction_saved = 0; // lifetime bytes reclaimed
    // Issue #324: yield-check observability. Bumped whenever
    // compact() detects an active fiber context (g_current_fiber
    // != nullptr) — the compaction itself does NOT yield (that's
    // a separate P1 follow-up requiring WorkerContext-aware
    // integration). The counter exposes how often compact() was
    // called in a context where yielding would have been
    // appropriate, so AI agents can monitor long-running
    // compaction in fiber-heavy workloads.
    // GUARDED_BY(per-arena compact serial)
    std::size_t compaction_yield_checks = 0;
    // Issue #300 (P1): live-object defragmentation observability.
    // Hooks for the full live-object-moving defrag path (separate
    // follow-up commits B/C):
    //   - defrag_attempted_count: # of defrag() passes attempted
    //   - last_defrag_saved:      bytes reclaimed by last defrag
    // Foundation-only: both stay 0 until the defrag path is
    // implemented in #300 follow-up commits. The (arena:defrag-stats)
    // primitive returns 0 for the defrag slot until then.
    // GUARDED_BY(per-arena compact serial)
    std::size_t defrag_attempted_count = 0;
    std::size_t last_defrag_saved = 0;
    // Issue #685: alloc-path auto-compact policy observability.
    // GUARDED_BY(per-arena compact serial)
    std::size_t auto_alloc_trigger_count = 0;
    std::size_t frag_reduced_bp = 0;
    // Issue #2381: concurrent-safe counter — snapshotted from
    // ASTArena::shape_inval_on_compact_ atomic (not plain ++ on stats_).
    std::size_t shape_inval_on_compact = 0;
    // GUARDED_BY(per-arena compact serial)
    std::size_t defrag_savings_alloc = 0;
    // Issue #1467 Phase 1 + #1518: live-object-moving defrag observability.
    // GUARDED_BY(per-arena compact serial)
    std::size_t live_defrag_attempted_count = 0;
    std::size_t live_objects_marked_total = 0;
    // Issue #1518: live relocate / compact coordination metrics.
    // GUARDED_BY(per-arena compact serial)
    std::size_t live_relocate_count = 0;         // freelist slots + mark-phase relocates
    std::size_t compact_deopt_triggered = 0;     // Shape/JIT deopt fired post-compact
    std::size_t compact_deopt_throttled = 0;     // deopt storm throttle skips
    std::size_t frag_post_compact_bp = 0;        // last post-compact frag ratio (basis points)
    std::size_t compact_soft_gated_boundary = 0; // skipped due to MutationBoundary
    // Issue #2004: explicit live_compact observability. Soft / Force counts,
    // bytes reclaimed (sum across all calls), freelist hits, generation
    // restamps, and # LifetimePins invalidated on success.
    // GUARDED_BY(per-arena compact serial)
    std::size_t live_compact_soft_count = 0;
    std::size_t live_compact_force_count = 0;
    std::size_t live_compact_reclaimed_bytes_total = 0;
    std::size_t live_compact_freelist_hits_total = 0;
    std::size_t live_compact_gen_restamps_total = 0;
    std::size_t live_compact_invalidated_pins_total = 0;
    // Issue #2265 Phase 3: # LifetimePins whose ptr_ was remapped to a
    // new address under Moving densify (preserve vs invalidate policy).
    // GUARDED_BY(per-arena compact serial)
    std::size_t live_compact_remapped_pins_total = 0;
    // Issue #2267 / #2381: RootRemapPass per-arena counters (mirrors
    // process-level atomics g_root_remap_*). Concurrent-safe via
    // ASTArena atomics; values snapshotted here by stats().
    std::size_t root_remap_stable_ref_total = 0;
    std::size_t root_remap_stable_ref_fail_total = 0;
    std::size_t root_remap_closure_capture_total = 0;
    std::size_t root_remap_closure_capture_fail_total = 0;
    // Issue #2157: Force blocked by live pin / EnvFrameLifetimeGuard hold.
    // GUARDED_BY(per-arena compact serial)
    std::size_t force_compact_blocked_by_pin = 0;
    std::size_t force_compact_blocked_by_envframe_guard = 0;
    // Issue #2166: opt-in Moving compact.
    // GUARDED_BY(per-arena compact serial)
    std::size_t live_compact_moving_count = 0;
    std::size_t objects_moved_total = 0;
    std::size_t moving_blocked_precondition_total = 0;
    // Issue #2495: Moving densify windows that moved tracked objects but left
    // untracked external candidates unmapped (fail-closed signal).
    // GUARDED_BY(per-arena compact serial)
    std::size_t moving_untracked_external_roots_total = 0;
    // Issue #3633: uncovered relocations (appended at end — no mid-struct insert).
    std::size_t moving_uncovered_relocation_total = 0;

    std::string format() const {
        return std::format("arena: {:.1f}MB / {:.1f}MB (peak {:.1f}MB) | {} allocs | {}B wasted | "
                           "{} compactions (last saved {}B, total {}B) | "
                           "{} defrags (last saved {}B) | "
                           "{} live-defrags ({} marked, {} relocates) | "
                           "deopt {}/{} throttled | frag_post {}bp",
                           static_cast<double>(used) / 1048576.0,
                           static_cast<double>(capacity) / 1048576.0,
                           static_cast<double>(peak_used) / 1048576.0, allocation_count, wasted,
                           compaction_count, last_compaction_saved, total_compaction_saved,
                           defrag_attempted_count, last_defrag_saved, live_defrag_attempted_count,
                           live_objects_marked_total, live_relocate_count, compact_deopt_triggered,
                           compact_deopt_throttled, frag_post_compact_bp);
    }

    // Fragmentation ratio: (capacity - used) / capacity.
    // 0.0 = fully packed, 1.0 = completely empty.
    // Issue #187: this is the key signal for auto-compact triggers.
    [[nodiscard]] double fragmentation_ratio() const noexcept {
        return capacity == 0 ? 0.0
                             : static_cast<double>(capacity - used) / static_cast<double>(capacity);
    }

    void merge(const ArenaStats& other) {
        used += other.used;
        capacity += other.capacity;
        peak_used = std::max(peak_used, other.peak_used);
        allocation_count += other.allocation_count;
        wasted += other.wasted;
        compaction_count += other.compaction_count;
        total_compaction_saved += other.total_compaction_saved;
        // last_compaction_saved: take the more recent (larger count)
        if (other.compaction_count > 0)
            last_compaction_saved = other.last_compaction_saved;
        // Issue #300: defrag counters. Same merge discipline as compact.
        defrag_attempted_count += other.defrag_attempted_count;
        // Issue #1467 Phase 1: live-defrag counters (same sum discipline).
        live_defrag_attempted_count += other.live_defrag_attempted_count;
        live_objects_marked_total += other.live_objects_marked_total;
        // Issue #1518: live-relocate / deopt coordination merge.
        live_relocate_count += other.live_relocate_count;
        compact_deopt_triggered += other.compact_deopt_triggered;
        compact_deopt_throttled += other.compact_deopt_throttled;
        compact_soft_gated_boundary += other.compact_soft_gated_boundary;
        // Issue #2004: explicit live_compact counters (Soft / Force counts,
        // reclaimed bytes, freelist hits, gen restamps, invalidated pins).
        live_compact_soft_count += other.live_compact_soft_count;
        live_compact_force_count += other.live_compact_force_count;
        live_compact_reclaimed_bytes_total += other.live_compact_reclaimed_bytes_total;
        live_compact_freelist_hits_total += other.live_compact_freelist_hits_total;
        live_compact_gen_restamps_total += other.live_compact_gen_restamps_total;
        live_compact_invalidated_pins_total += other.live_compact_invalidated_pins_total;
        live_compact_remapped_pins_total += other.live_compact_remapped_pins_total;
        root_remap_stable_ref_total += other.root_remap_stable_ref_total;
        root_remap_stable_ref_fail_total += other.root_remap_stable_ref_fail_total;
        root_remap_closure_capture_total += other.root_remap_closure_capture_total;
        root_remap_closure_capture_fail_total += other.root_remap_closure_capture_fail_total;
        force_compact_blocked_by_pin += other.force_compact_blocked_by_pin;
        force_compact_blocked_by_envframe_guard += other.force_compact_blocked_by_envframe_guard;
        live_compact_moving_count += other.live_compact_moving_count;
        objects_moved_total += other.objects_moved_total;
        moving_blocked_precondition_total += other.moving_blocked_precondition_total;
        moving_untracked_external_roots_total += other.moving_untracked_external_roots_total;
        moving_uncovered_relocation_total += other.moving_uncovered_relocation_total; // Issue #3633
        if (other.frag_post_compact_bp > 0)
            frag_post_compact_bp = other.frag_post_compact_bp;
        if (other.defrag_attempted_count > 0)
            last_defrag_saved = other.last_defrag_saved;
        auto_alloc_trigger_count += other.auto_alloc_trigger_count;
        frag_reduced_bp += other.frag_reduced_bp;
        shape_inval_on_compact += other.shape_inval_on_compact;
        defrag_savings_alloc += other.defrag_savings_alloc;
    }
};

// Issue #4415: production Moving freelist exclusion. Declared here so
// SmallObjectPool can admit before the predicate is defined below.
[[nodiscard]] inline bool production_moving_freelist_exclusive_active() noexcept;

// Test seam: when > 0 the next production-Moving admit fails closed
// (no recycle, no freelist handoff) and the counter decrements.
// Uninjected production: one relaxed load. Not a query key.
export inline std::atomic<std::uint32_t> g_moving_freelist_lock_fail_inject_remaining{0};
// Bumped on every production-Moving admit that is not a same-thread
// nest: a real try_lock, or an injected failure that does not lock.
// Soft / Off never bump.
export inline std::atomic<std::uint64_t> g_moving_freelist_lock_attempts{0};
// Invoked on the densify thread after recycle and before the new
// slots are taken, while the freelist mutex is still held. Production
// hook is nullptr (one relaxed load).
using MovingFreelistHeldHook = void (*)(void*) noexcept;
export inline std::atomic<MovingFreelistHeldHook> g_moving_freelist_held_hook{nullptr};
export inline std::atomic<void*> g_moving_freelist_held_hook_ctx{nullptr};

export inline void reset_moving_freelist_exclusion_for_test() noexcept {
    g_moving_freelist_lock_fail_inject_remaining.store(0, std::memory_order_relaxed);
    g_moving_freelist_lock_attempts.store(0, std::memory_order_relaxed);
    g_moving_freelist_held_hook.store(nullptr, std::memory_order_relaxed);
    g_moving_freelist_held_hook_ctx.store(nullptr, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t moving_freelist_thread_tag() noexcept {
    static std::atomic<std::uint64_t> next{1};
    thread_local const std::uint64_t tag = next.fetch_add(1, std::memory_order_relaxed);
    return tag;
}

// Issue #5536: storage that does not value-initialize. vector<byte>::resize
// faults every page (8 MiB arena + 3 MiB small pool per ASTArena). Upstream
// chunks past this block already come from ::operator new and are not
// zeroed, so a caller must construct or overwrite a slot before reading it.
// Shrink keeps the allocation and the data pointer: the monotonic bump may
// sit past size() and still inside the original block (rebuild_resource_
// is intentionally empty). Growth drops the old block and does not copy;
// no production path grows these buffers.
struct UninitByteBuf {
    static_assert(alignof(std::max_align_t) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
                  "operator new alignment must cover the arena bump");

    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t cap_ = 0;

    UninitByteBuf() = default;
    explicit UninitByteBuf(std::size_t bytes) { resize(bytes); }
    UninitByteBuf(const UninitByteBuf&) = delete;
    UninitByteBuf& operator=(const UninitByteBuf&) = delete;
    UninitByteBuf(UninitByteBuf&&) = delete;
    UninitByteBuf& operator=(UninitByteBuf&&) = delete;
    ~UninitByteBuf() { release_block_(data_, cap_); }

    [[nodiscard]] std::byte* data() noexcept { return data_; }
    [[nodiscard]] const std::byte* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

    void resize(std::size_t bytes) {
        if (bytes <= cap_) {
            size_ = bytes;
            return;
        }
        auto* fresh = allocate_block_(bytes);
        release_block_(data_, cap_);
        data_ = fresh;
        size_ = bytes;
        cap_ = bytes;
    }

private:
    // Issue #6047: the 8 MiB main slab and the 3 MiB small pool are sparse
    // (a few hundred KiB live per arena). With transparent huge pages set to
    // "always" (the Debian default) khugepaged collapses every 2 MiB range
    // that holds one touched page into a resident huge page, so slab RSS
    // ratcheted up in 2 MiB steps over a long run while used/alloc_calls
    // stayed flat, and MADV_DONTNEED reclaim could not bring it back. Map the
    // slab directly and opt it out of THP before the first fault; untouched
    // pages then stay non-resident.
    [[nodiscard]] static std::byte* allocate_block_(std::size_t bytes) {
#if defined(__linux__)
        void* block =
            ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (block == MAP_FAILED)
            throw std::bad_alloc();
#if defined(MADV_NOHUGEPAGE)
        (void)::madvise(block, bytes, MADV_NOHUGEPAGE);
#endif
        return static_cast<std::byte*>(block);
#else
        return static_cast<std::byte*>(::operator new(bytes));
#endif
    }

    static void release_block_(std::byte* block, std::size_t bytes) noexcept {
#if defined(__linux__)
        if (block != nullptr)
            (void)::munmap(block, bytes);
#else
        (void)bytes;
        ::operator delete(block);
#endif
    }
};

// Issue #6047 / #6113: reclaimable slab resource for ASTArena. A monotonic
// resource never reuses do_deallocate() blocks, so FlatAST/pmr vector
// reallocations and temporary AST objects keep bumping into new pages of the
// 8 MiB slab. This resource keeps freed ranges in intrusive size-class free
// lists embedded in the slab itself (no per-allocation RB-tree nodes), reuses
// them with boundary-tag coalescing, and returns fully-free pages to OS.
class ArenaSlabResource final : public std::pmr::memory_resource {
public:
    ArenaSlabResource(std::byte* base, std::size_t cap, std::pmr::memory_resource* upstream)
        : base_(base)
        , cap_((cap / kGranule) * kGranule)
        , slab_(base_, cap_)
        , upstream_(upstream != nullptr ? upstream : std::pmr::new_delete_resource()) {
        reset_slab_locked_();
    }
    ~ArenaSlabResource() override { release_upstream_(); }

    void release() noexcept {
        const std::scoped_lock lock(mtx_);
        release_upstream_();
        reset_slab_locked_();
        (void)release_free_pages_locked_();
    }

    // Return fully-free pages in the slab to the OS. Partial pages and the
    // first/last page of each free extent (which hold the intrusive block
    // header/footer) stay resident.
    std::size_t release_free_pages() noexcept {
        const std::scoped_lock lock(mtx_);
        return release_free_pages_locked_();
    }

private:
    static constexpr std::size_t kGranule = 16;
    static constexpr std::size_t kHeaderBytes = 32;
    static constexpr std::size_t kTagBytes = 16;
    static constexpr std::size_t kFooterBytes = 16;
    static constexpr std::size_t kMinFreeUnits = (kHeaderBytes + kFooterBytes) / kGranule;
    static constexpr std::size_t kNumBins = 32;
    static constexpr std::uint32_t kFreeMagic = 0x6047F4EE;
    static constexpr std::uint32_t kAllocMagic = 0x6047A110;
    static constexpr std::uint32_t kFooterMagic = 0x6047F007;
    static constexpr std::uint32_t kTagMagic = 0x6047CA6E;

    struct BlockHeader {
        std::uint32_t magic = 0;
        std::uint32_t units = 0;
        std::size_t offset = 0;
        BlockHeader* prev = nullptr;
        BlockHeader* next = nullptr;
    };
    struct BlockFooter {
        std::uint32_t magic = 0;
        std::uint32_t units = 0;
        std::uint64_t reserved = 0;
    };
    struct AllocTag {
        std::size_t block_offset = 0;
        std::uint32_t magic = 0;
        std::uint32_t units = 0;
    };
    struct FallbackBlock {
        void* ptr = nullptr;
        std::size_t bytes = 0;
        std::size_t align = 0;
    };
    struct Extent {
        std::size_t offset = 0;
        std::uint32_t units = 0;
    };
    struct AllocRequest {
        std::size_t bytes = 0;
        std::size_t alignment = 0;
    };
    struct FitResult {
        std::size_t payload_offset = 0;
        std::uint32_t units = 0;
        bool fits = false;
    };

    template <typename Metadata> [[nodiscard]] Metadata* block_at(std::size_t offset) noexcept {
        return reinterpret_cast<Metadata*>(slab_.subspan(offset).data());
    }

    [[nodiscard]] static std::size_t bin_for_units(std::uint32_t units) noexcept {
        const std::size_t width = units == 0 ? 1 : std::bit_width(units);
        return width - 1 < kNumBins ? width - 1 : kNumBins - 1;
    }

    void reset_slab_locked_() noexcept {
        bins_.fill(nullptr);
        if (cap_ < kMinFreeUnits * kGranule)
            return;
        const Extent whole{0, static_cast<std::uint32_t>(cap_ / kGranule)};
        write_free_header_(whole);
        push_free_block_(whole);
    }

    void write_free_header_(const Extent& extent) noexcept {
        auto* header = block_at<BlockHeader>(extent.offset);
        *header = BlockHeader{kFreeMagic, extent.units, extent.offset, nullptr, nullptr};
        auto* footer = block_at<BlockFooter>(
            extent.offset + (static_cast<std::size_t>(extent.units) - 1) * kGranule);
        *footer = BlockFooter{kFooterMagic, extent.units, 0};
    }

    void write_alloc_block_(const Extent& extent, std::size_t payload_offset) noexcept {
        auto* header = block_at<BlockHeader>(extent.offset);
        *header = BlockHeader{kAllocMagic, extent.units, extent.offset, nullptr, nullptr};
        auto* tag = block_at<AllocTag>(payload_offset - kTagBytes);
        *tag = AllocTag{extent.offset, kTagMagic, extent.units};
        auto* footer = block_at<BlockFooter>(
            extent.offset + (static_cast<std::size_t>(extent.units) - 1) * kGranule);
        *footer = BlockFooter{kFooterMagic, extent.units, 0};
    }

    void push_free_block_(const Extent& extent) noexcept {
        auto* header = block_at<BlockHeader>(extent.offset);
        const std::size_t bin_index = bin_for_units(extent.units);
        BlockHeader*& head = bins_.at(bin_index);
        header->prev = nullptr;
        header->next = head;
        if (head != nullptr)
            head->prev = header;
        head = header;
    }

    void unlink_free_block_(BlockHeader* header) noexcept {
        const std::size_t bin_index = bin_for_units(header->units);
        BlockHeader*& head = bins_.at(bin_index);
        if (header->prev != nullptr)
            header->prev->next = header->next;
        else
            head = header->next;
        if (header->next != nullptr)
            header->next->prev = header->prev;
        header->prev = nullptr;
        header->next = nullptr;
    }

    [[nodiscard]] FitResult layout_fit_(const Extent& block,
                                        const AllocRequest& request) const noexcept {
        FitResult result;
        const auto base_addr = reinterpret_cast<std::uintptr_t>(slab_.data());
        const std::uintptr_t raw = base_addr + block.offset + kHeaderBytes + kTagBytes;
        const std::uintptr_t aligned =
            (raw + request.alignment - 1) & ~(static_cast<std::uintptr_t>(request.alignment) - 1);
        const auto payload_off = static_cast<std::size_t>(aligned - base_addr);
        const std::size_t payload_bytes = ((request.bytes + kGranule - 1) / kGranule) * kGranule;
        const std::size_t total_end = payload_off + payload_bytes + kFooterBytes;
        const std::size_t block_end =
            block.offset + static_cast<std::size_t>(block.units) * kGranule;
        if (total_end > block_end)
            return result;
        const std::size_t units = (total_end - block.offset) / kGranule;
        if (units > std::numeric_limits<std::uint32_t>::max())
            return result;
        result.payload_offset = payload_off;
        result.units = static_cast<std::uint32_t>(units);
        result.fits = true;
        return result;
    }

    std::size_t release_free_pages_locked_() noexcept {
        std::size_t released = 0;
        for (const BlockHeader* head : bins_) {
            for (const BlockHeader* current = head; current != nullptr; current = current->next) {
                const Extent extent{current->offset, current->units};
                released += advise_free_extent_(extent);
            }
        }
        return released;
    }

    std::size_t advise_free_extent_(const Extent& extent) noexcept {
#if defined(__unix__) || defined(__APPLE__)
        if (slab_.data() == nullptr || extent.units == 0)
            return 0;
        long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size <= 0)
            page_size = ::aura::scale::kFourK;
        const auto page = static_cast<std::uintptr_t>(page_size);
        const auto base_addr = reinterpret_cast<std::uintptr_t>(slab_.data());
        const std::uintptr_t start_addr = base_addr + extent.offset;
        const std::uintptr_t end_addr =
            start_addr + static_cast<std::size_t>(extent.units) * kGranule;
        const std::uintptr_t page_mask = ~(page - 1);
        // Preserve the first and last page: the intrusive header/footer live
        // there and must survive MADV_DONTNEED.
        const std::uintptr_t first_end = (start_addr & page_mask) + page;
        const std::uintptr_t last_start = (end_addr - 1) & page_mask;
        if (last_start <= first_end)
            return 0;
        const auto advise_off = static_cast<std::size_t>(first_end - base_addr);
        const auto advise_len = static_cast<std::size_t>(last_start - first_end);
        void* ptr = static_cast<void*>(slab_.subspan(advise_off).data());
        return aura::region_heap::platform::return_pages_thp_safe(ptr, advise_len);
#else
        (void)extent;
        return 0;
#endif
    }

    void free_extent_(Extent extent) noexcept {
        if (extent.offset >= kFooterBytes) {
            const auto* prev_footer = block_at<BlockFooter>(extent.offset - kFooterBytes);
            if (prev_footer->magic == kFooterMagic) {
                const std::uint32_t prev_units = prev_footer->units;
                const std::size_t prev_bytes = static_cast<std::size_t>(prev_units) * kGranule;
                if (prev_units >= kMinFreeUnits && prev_bytes <= extent.offset) {
                    const std::size_t prev_offset = extent.offset - prev_bytes;
                    auto* prev_header = block_at<BlockHeader>(prev_offset);
                    if (prev_header->magic == kFreeMagic && prev_header->units == prev_units) {
                        unlink_free_block_(prev_header);
                        extent.offset = prev_offset;
                        extent.units += prev_units;
                    }
                }
            }
        }
        const std::size_t next_offset =
            extent.offset + static_cast<std::size_t>(extent.units) * kGranule;
        if (next_offset < cap_) {
            auto* next_header = block_at<BlockHeader>(next_offset);
            if (next_header->magic == kFreeMagic) {
                const std::uint32_t next_units = next_header->units;
                const std::size_t next_end =
                    next_offset + static_cast<std::size_t>(next_units) * kGranule;
                if (next_units >= kMinFreeUnits && next_end <= cap_) {
                    unlink_free_block_(next_header);
                    extent.units += next_units;
                }
            }
        }
        write_free_header_(extent);
        push_free_block_(extent);
        if (static_cast<std::size_t>(extent.units) * kGranule >= 64uz * ::aura::scale::kOneK)
            (void)advise_free_extent_(extent);
    }

    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        const std::scoped_lock lock(mtx_);
        if (bytes == 0)
            bytes = 1;
        if (alignment == 0 || !std::has_single_bit(alignment))
            throw std::bad_alloc();
        if (base_ != nullptr && cap_ >= kMinFreeUnits * kGranule) {
            const std::size_t min_units =
                (bytes + kHeaderBytes + kTagBytes + kFooterBytes + kGranule - 1) / kGranule;
            const auto capped_units = static_cast<std::uint32_t>(
                std::min<std::size_t>(min_units, std::numeric_limits<std::uint32_t>::max()));
            const std::size_t first_bin = bin_for_units(capped_units);
            const AllocRequest request{bytes, alignment};
            for (std::size_t bin_index = first_bin; bin_index < kNumBins; ++bin_index) {
                for (BlockHeader* current = bins_.at(bin_index); current != nullptr;
                     current = current->next) {
                    const Extent block{current->offset, current->units};
                    const FitResult fit = layout_fit_(block, request);
                    if (!fit.fits)
                        continue;
                    unlink_free_block_(current);
                    const std::uint32_t remainder =
                        block.units > fit.units ? block.units - fit.units : 0;
                    std::uint32_t alloc_units = fit.units;
                    if (remainder >= kMinFreeUnits) {
                        const std::size_t rem_offset =
                            block.offset + static_cast<std::size_t>(fit.units) * kGranule;
                        const Extent remainder_extent{rem_offset, remainder};
                        write_free_header_(remainder_extent);
                        push_free_block_(remainder_extent);
                    } else if (remainder > 0) {
                        alloc_units = block.units;
                    }
                    write_alloc_block_(Extent{block.offset, alloc_units}, fit.payload_offset);
                    return static_cast<void*>(slab_.subspan(fit.payload_offset).data());
                }
            }
        }
        // Slab exhausted: fall back to the configured upstream. Freed
        // fallback blocks return to upstream immediately.
        void* ptr = upstream_->allocate(bytes, alignment);
        fallback_.insert_or_assign(ptr, FallbackBlock{ptr, bytes, alignment});
        return ptr;
    }

    void do_deallocate(void* ptr, std::size_t bytes, std::size_t /*alignment*/) override {
        const std::scoped_lock lock(mtx_);
        if (ptr == nullptr)
            return;
        (void)bytes;
        if (base_ != nullptr && cap_ > 0) {
            const auto base_addr = reinterpret_cast<std::uintptr_t>(slab_.data());
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            if (addr >= base_addr + kHeaderBytes + kTagBytes && addr < base_addr + cap_) {
                const auto payload_off = static_cast<std::size_t>(addr - base_addr);
                auto* tag = block_at<AllocTag>(payload_off - kTagBytes);
                if (tag->magic != kTagMagic)
                    return;
                const std::size_t offset = tag->block_offset;
                const std::uint32_t units = tag->units;
                if (offset >= cap_ || units < 2 ||
                    offset + static_cast<std::size_t>(units) * kGranule > cap_)
                    return;
                const auto* header = block_at<BlockHeader>(offset);
                if (header->magic != kAllocMagic || header->units != units)
                    return;
                tag->magic = 0;
                free_extent_(Extent{offset, units});
                return;
            }
        }
        if (const auto it = fallback_.find(ptr); it != fallback_.end()) {
            const FallbackBlock block = it->second;
            fallback_.erase(it);
            upstream_->deallocate(ptr, block.bytes, block.align);
        }
    }

    void release_upstream_() noexcept {
        for (const auto& [ptr, block] : fallback_) {
            if (ptr != nullptr)
                upstream_->deallocate(ptr, block.bytes, block.align);
        }
        fallback_.clear();
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

    std::byte* base_ = nullptr;
    std::size_t cap_ = 0;
    std::span<std::byte> slab_{};
    std::pmr::memory_resource* upstream_ = nullptr;
    mutable std::mutex mtx_;
    std::array<BlockHeader*, kNumBins> bins_{};
    std::unordered_map<void*, FallbackBlock> fallback_;
};

// ── SmallObjectPool — fixed-size class allocator ─────────────────
//
// Three tiers for frequently allocated small objects:
//   Tier 0: 16 bytes  (LiteralInt, Variable, etc.)
//   Tier 1: 32 bytes  (small Call, IfExpr, etc.)
//   Tier 2: 64 bytes  (Lambda, larger nodes)
//
// Each tier gets its own bump pointer within a pre-allocated buffer.
// When a tier's region fills up, overflow goes to the caller's
// fallback allocator (the main monotonic_buffer_resource).
//
export class SmallObjectPool {
public:
    // Size classes (must be sorted ascending)
    static constexpr std::size_t kTierSizes[] = {16, 32, 64};
    static constexpr std::size_t kNumTiers = 3;
    static constexpr std::size_t kSmallPoolSize = 3uz * 1024 * 1024;        // 3MB total
    static constexpr std::size_t kPerTierSize = kSmallPoolSize / kNumTiers; // 1MB each
    static constexpr std::size_t kMaxSmallSize = kTierSizes[kNumTiers - 1]; // 64

    // Issue #742: consteval tier layout invariants (zero runtime cost).
    static_assert(kTierSizes[0] < kTierSizes[1] && kTierSizes[1] < kTierSizes[2],
                  "SmallObjectPool tier sizes must be strictly ascending");
    static_assert(kTierSizes[0] >= ::aura::scale::kBits16 && kTierSizes[2] <= kMaxSmallSize,
                  "SmallObjectPool tier range must be [16, kMaxSmallSize]");

    SmallObjectPool()
        : buffer_(kSmallPoolSize) {
        for (std::size_t i = 0; i < kNumTiers; ++i) {
            classes_[i].start = buffer_.data() + i * kPerTierSize;
            classes_[i].bump = classes_[i].start;
            classes_[i].end = classes_[i].start + kPerTierSize;
            classes_[i].obj_sz = kTierSizes[i];
        }
    }

    // Allocate from the best-fitting tier. Returns nullptr if too large
    // or if the tier is exhausted (caller should fallback).
    // Issue #1242: also clamp against absolute buffer_.data()+size so a
    // stale tier.end after shrink/rebind cannot yield an out-of-buffer pointer.
    // Issue #1518: prefer freelist recycle (live-relocate protocol) before bump.
    void* try_allocate(std::size_t size) pre(size > 0) pre(size <= kMaxSmallSize) {
        // Issue #4415: peer allocate_raw must not pop a slot this pool is
        // recycling. Soft / Off: guard is a predicate load, no mutex.
        const MovingFreelistGuard freelist_guard(*this);
        if (freelist_guard.denied())
            return nullptr;
        const auto* buf_end = buffer_.data() + buffer_.size();
        for (std::size_t ti = 0; ti < kNumTiers; ++ti) {
            auto& c = classes_[ti];
            if (size > c.obj_sz)
                continue;
            // Issue #1518: freelist hit = lazy live-relocate into a freed slot.
            // Issue #4242: a slot still carrying a #3469 tombstone key must
            // not be handed to a new object — bind/resolve would chase the
            // new occupant onto the prior-window destination (apply UAF).
            // Pop and PARK quarantined heads (freed at reset(); the fold
            // never drops a key into a state where the address is safe to
            // hand out mid-life — key-dropped addresses are live_new homes
            // or still-tombstoned keys).
            if (free_heads_[ti] != nullptr) {
                void** link = &free_heads_[ti];
                while (*link != nullptr && quarantine_pred_ != nullptr &&
                       quarantine_pred_(quarantine_ctx_, *link)) {
                    void* parked = *link;
                    *link = *static_cast<void**>(parked);
                    if (free_count_ > 0)
                        --free_count_;
                    quarantined_.push_back(parked);
                    g_moving_remap_tombstone_quarantine_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                }
                if (*link != nullptr) {
                    void* ptr = *link;
                    free_heads_[ti] = *static_cast<void**>(ptr);
                    if (free_count_ > 0)
                        --free_count_;
                    allocated_from_small_ += c.obj_sz;
                    ++recycle_hits_;
                    // Issue #4427: alloc probes share the 1/256 sampler.
                    // AURA_HOT_RECORD() is a per-call atomic under
                    // AURA_HOT_MODE_ENFORCE, which broke the sampling AC
                    // (and the hot-path budget) on the issue lane.
                    aura::core::cpp26::record_hotpath_invariant_hit_sampled();
                    return ptr;
                }
            }
            // Hard cap: bump must stay within both tier.end and buffer.
            const std::byte* hard_end = c.end < buf_end ? c.end : buf_end;
            void* ptr = c.bump;
            auto* next = c.bump + c.obj_sz;
            if (next <= hard_end && next >= c.start) {
                // Issue #4242: a rewind (rebind_tiers / reset_small_pool_tiers)
                // can aim bump at a tombstone-keyed slot — fail the tier
                // closed rather than hand out a stale-chasable address.
                if (quarantine_pred_ != nullptr && quarantine_pred_(quarantine_ctx_, ptr)) {
                    AURA_HOT_RECORD(); // Issue #2142 tier overflow probe
                    return nullptr;
                }
                c.bump = next;
                allocated_from_small_ += c.obj_sz;
                // Issue #4427: sampled alloc probe (see freelist hit).
                aura::core::cpp26::record_hotpath_invariant_hit_sampled();
                return ptr;
            }
            // This tier is exhausted — signal overflow (no bump advance).
            AURA_HOT_RECORD(); // Issue #2142 tier overflow probe
            return nullptr;
        }
        return nullptr; // too large for any tier
    }

    // Issue #1518: return a destroyed small object to the freelist so
    // subsequent try_allocate can reuse the slot (live-relocate protocol
    // without moving still-live pointers). Safe: only called after dtor.
    // Returns true if the pointer was owned by this pool and recycled.
    bool recycle(void* p, std::size_t size) noexcept {
        // Issue #4415: a missed exclusion does not link the slot.
        const MovingFreelistGuard freelist_guard(*this);
        if (freelist_guard.denied())
            return false;
        if (p == nullptr || size == 0 || size > kMaxSmallSize)
            return false;
        auto* bp = static_cast<std::byte*>(p);
        if (buffer_.empty() || bp < buffer_.data() || bp >= buffer_.data() + buffer_.size())
            return false;
        for (std::size_t ti = 0; ti < kNumTiers; ++ti) {
            auto& c = classes_[ti];
            if (size > c.obj_sz)
                continue;
            if (bp < c.start || bp >= c.end)
                continue;
            // Slot alignment: offset from start must be multiple of obj_sz.
            const auto off = static_cast<std::size_t>(bp - c.start);
            if (off % c.obj_sz != 0)
                return false;
            *static_cast<void**>(p) = free_heads_[ti];
            free_heads_[ti] = p;
            ++free_count_;
            if (allocated_from_small_ >= c.obj_sz)
                allocated_from_small_ -= c.obj_sz;
            ++recycle_puts_;
            return true;
        }
        return false;
    }

    // Issue #4242: quarantine hook — installed by ASTArena so try_allocate
    // can refuse slots that are still last_object_remap_ keys (one
    // empty()-load fast path while the table is empty; Soft/Off/Force never
    // fill it). pred/ctx must outlive the arena (ASTArena sets both once in
    // its constructor).
    using QuarantinePred = bool (*)(void* ctx, void* candidate) noexcept;
    void set_quarantine_pred(QuarantinePred pred, void* ctx) noexcept {
        quarantine_pred_ = pred;
        quarantine_ctx_ = ctx;
    }
    // Issue #4242: slots parked because their address still carries a
    // tombstone key. Returned to service only at reset() — ASTArena::reset()
    // clears last_object_remap_ in the same pass.
    [[nodiscard]] std::size_t quarantined_slot_count() const noexcept {
        return quarantined_.size();
    }

    [[nodiscard]] bool owns(const void* p) const noexcept {
        if (p == nullptr || buffer_.empty())
            return false;
        auto* bp = static_cast<const std::byte*>(p);
        return bp >= buffer_.data() && bp < buffer_.data() + buffer_.size();
    }

    // Reset all tier bump pointers (but keep buffer allocated)
    void reset() {
        for (auto& c : classes_) {
            c.bump = c.start;
        }
        allocated_from_small_ = 0;
        clear_freelist_();
        quarantined_.clear(); // Issue #4242: tombstones clear with the table
    }

    // Issue #6316: return untouched/unused tail pages of each tier back to OS.
    std::size_t release_unused_pages() noexcept {
#if defined(__unix__) || defined(__APPLE__)
        if (buffer_.empty())
            return 0;
        long page_size = ::sysconf(_SC_PAGESIZE);
        if (page_size <= 0)
            page_size = ::aura::scale::kFourK;
        const auto page = static_cast<std::uintptr_t>(page_size);
        const auto mask = ~(page - 1);
        std::size_t released = 0;
        for (const auto& c : classes_) {
            if (c.bump == nullptr || c.end == nullptr || c.bump >= c.end)
                continue;
            const auto bump_addr = reinterpret_cast<std::uintptr_t>(c.bump);
            const auto end_addr = reinterpret_cast<std::uintptr_t>(c.end);
            const auto first_page = (bump_addr + page - 1) & mask;
            const auto last_page = end_addr & mask;
            if (last_page > first_page) {
                released += aura::region_heap::platform::return_pages_thp_safe(
                    reinterpret_cast<void*>(first_page),
                    static_cast<std::size_t>(last_page - first_page));
            }
        }
        return released;
#else
        return 0;
#endif
    }

    // Issue #974 / #1242: re-bind tier start/end after buffer reallocation
    // or shrink. Clamps end to buffer_.size() so try_allocate cannot race
    // past the real allocation. If used exceeds tier region, bump is
    // clamped to end (tier treated exhausted until reset).
    void rebind_tiers() noexcept {
        if (buffer_.empty())
            return;
        // Issue #1518: freelist pointers are absolute; clear if buffer base
        // may have moved (vector reallocation). Same buffer_ keeps freelist.
        const auto* old_base = classes_[0].start;
        const auto buf_bytes = buffer_.size();
        for (std::size_t i = 0; i < kNumTiers; ++i) {
            const auto tier_off = i * kPerTierSize;
            auto* start = buffer_.data() + tier_off;
            // Tier span cannot exceed remaining buffer bytes.
            const auto tier_cap =
                std::min(kPerTierSize, buf_bytes > tier_off ? buf_bytes - tier_off : 0);
            std::size_t used = 0;
            if (classes_[i].start != nullptr && classes_[i].bump >= classes_[i].start)
                used = static_cast<std::size_t>(classes_[i].bump - classes_[i].start);
            if (used > tier_cap)
                used = tier_cap;
            classes_[i].start = start;
            classes_[i].end = start + tier_cap;
            classes_[i].bump = start + used;
            classes_[i].obj_sz = kTierSizes[i];
        }
        if (old_base != buffer_.data())
            clear_freelist_();
    }

    // Issue #1242: after shrink, zero bumps so subsequent allocs re-evaluate
    // cleanly against rebinding (acceptable: loses in-pool live data on shrink path).
    void reset_small_pool_tiers() noexcept {
        rebind_tiers();
        reset();
    }

    // Total bytes consumed from the small pool
    [[nodiscard]] std::size_t allocated() const { return allocated_from_small_; }

    // Capacity of the small pool
    [[nodiscard]] std::size_t capacity() const { return kSmallPoolSize; }

    // Issue #5636: the slab allocation, including pages shrink did not
    // return to the OS. size() is the logical window; cap_ is the block.
    [[nodiscard]] const std::byte* slab_data() const noexcept { return buffer_.data(); }
    [[nodiscard]] std::size_t slab_bytes() const noexcept { return buffer_.cap_; }

    // Issue #685: fraction of small-pool bytes in use [0,1].
    [[nodiscard]] double utilization() const noexcept {
        return static_cast<double>(allocated_from_small_) / static_cast<double>(kSmallPoolSize);
    }

    // Issue #1518: freelist / recycle observability for live-relocate.
    [[nodiscard]] std::size_t free_slot_count() const noexcept { return free_count_; }
    [[nodiscard]] std::size_t recycle_hits() const noexcept { return recycle_hits_; }
    [[nodiscard]] std::size_t recycle_puts() const noexcept { return recycle_puts_; }

private:
    struct Tier {
        std::byte* start = nullptr;
        std::byte* bump = nullptr;
        std::byte* end = nullptr;
        std::size_t obj_sz = 0;
    };

    void clear_freelist_() noexcept {
        for (std::size_t i = 0; i < kNumTiers; ++i)
            free_heads_[i] = nullptr;
        free_count_ = 0;
    }

    UninitByteBuf buffer_;
    Tier classes_[kNumTiers];
    std::size_t allocated_from_small_ = 0;
    // Issue #1518: per-tier freelist (singly linked via first void* of free block).
    void* free_heads_[kNumTiers] = {nullptr, nullptr, nullptr};
    std::size_t free_count_ = 0;
    std::size_t recycle_hits_ = 0;
    std::size_t recycle_puts_ = 0;
    // Issue #4242: tombstone-key quarantine (see set_quarantine_pred).
    QuarantinePred quarantine_pred_ = nullptr;
    void* quarantine_ctx_ = nullptr;
    std::vector<void*> quarantined_;

    // Issue #4415: per-pool exclusion for production Moving. Soft / Off
    // never lock these. depth_ is touched only by the owning thread.
    enum class FreelistAdmit : std::uint8_t { Open, Nested, Locked, Denied };

    [[nodiscard]] FreelistAdmit admit_moving_freelist_() noexcept {
        if (!production_moving_freelist_exclusive_active())
            return FreelistAdmit::Open;
        const auto me = moving_freelist_thread_tag();
        if (moving_freelist_owner_.load(std::memory_order_acquire) == me) {
            ++moving_freelist_depth_;
            return FreelistAdmit::Nested;
        }
        g_moving_freelist_lock_attempts.fetch_add(1, std::memory_order_relaxed);
        if (g_moving_freelist_lock_fail_inject_remaining.load(std::memory_order_relaxed) > 0) {
            g_moving_freelist_lock_fail_inject_remaining.fetch_sub(1, std::memory_order_relaxed);
            return FreelistAdmit::Denied;
        }
        if (!moving_freelist_mu_.try_lock())
            return FreelistAdmit::Denied;
        moving_freelist_owner_.store(me, std::memory_order_release);
        moving_freelist_depth_ = 1;
        return FreelistAdmit::Locked;
    }

    void release_moving_freelist_(FreelistAdmit kind) noexcept {
        if (kind != FreelistAdmit::Nested && kind != FreelistAdmit::Locked)
            return;
        if (--moving_freelist_depth_ == 0) {
            moving_freelist_owner_.store(0, std::memory_order_release);
            moving_freelist_mu_.unlock();
        }
    }

    std::mutex moving_freelist_mu_;
    std::atomic<std::uint64_t> moving_freelist_owner_{0};
    int moving_freelist_depth_ = 0;

public:
    // RAII admit. Denied: caller must not recycle and must not hand a
    // freelist slot to a second object.
    class MovingFreelistGuard {
    public:
        explicit MovingFreelistGuard(SmallObjectPool& pool) noexcept
            : pool_(&pool)
            , kind_(pool.admit_moving_freelist_()) {}
        ~MovingFreelistGuard() { pool_->release_moving_freelist_(kind_); }
        MovingFreelistGuard(const MovingFreelistGuard&) = delete;
        MovingFreelistGuard& operator=(const MovingFreelistGuard&) = delete;
        MovingFreelistGuard(MovingFreelistGuard&&) = delete;
        MovingFreelistGuard& operator=(MovingFreelistGuard&&) = delete;
        [[nodiscard]] bool denied() const noexcept { return kind_ == FreelistAdmit::Denied; }
        [[nodiscard]] bool exclusive() const noexcept {
            return kind_ == FreelistAdmit::Locked || kind_ == FreelistAdmit::Nested;
        }

    private:
        SmallObjectPool* pool_;
        FreelistAdmit kind_;
    };
};

// ── ASTArena — tiered pmr bump allocator ─────────────────────────
//
// v1: single pmr monotonic_buffer_resource
// v2: ArenaStats + ArenaGroup
// v3: SmallObjectPool for objects <= 64 bytes (3 tiers: 16/32/64)
// v4: Dtor tracking (issue #67 / #131 follow-up) — every create<T>
//     call records a type-erased destructor thunk; reset() and
//     ~ASTArena() invoke them in reverse construction order before
//     bulk-freeing the chunks. Without this, pmr containers inside
//     arena-allocated T (e.g. FlatAST's 18+ pmr vectors, StringPool's
//     buf_/hash_tbl_) leak their monotonic_buffer_resource fallback
//     chunks (new_delete_resource) because monotonic_buffer_resource's
//     deallocate is a no-op, and the T's own destructor never runs.
//
// Allocation path:
//   create<T>() → sizeof(T) <= 64 → SmallObjectPool
//               → else             → pmr monotonic_buffer_resource
//
// Issue #2004: explicit live_compact + freelist path coordinated with
// MutationBoundary soft-gate + GC safepoint. live_compact(LiveCompactMode)
// returns a struct (bytes_reclaimed / slots_recycled / new_gen / soft_gated /
// invalidates_pins) so Agents, MutationBoundary probe, and compact_sweep body
// can observe the outcome — replacing the prior std::size_t return.
//
// Issue #2089: Soft/Force non-moving contract — freelist holes + gen restamp
// + pin invalidate only. Issue #2166: opt-in LiveCompactMode::Moving densifies
// tracked create<T> objects with an object_remap_ table (default OFF via
// AURA_ARENA_MOVING_COMPACT / set_moving_compact_enabled). Consumers MUST
// re-resolve via gen / LifetimePin / resolve_object_remap after Moving.
//
// Issue #2157: Force hard-mutex with live LifetimePin + EnvFrameLifetimeGuard.
// Soft already gates on MutationBoundary / render hotpath. Force must NOT
// bump generation_ or invalidate pins while live_pin_count()>0 or
// envframe_lifetime::active_guard_depth()>0 — post-facto restamp is not a
// hold-time guarantee under fiber-steal + concurrent Force.
export enum class LiveCompactMode : std::uint8_t {
    Soft = 0,   // Soft-gates under render hotpath / MutationBoundary
    Force = 1,  // Force path — STW-friendly, used by explicit Agent calls
    Moving = 2, // Issue #2166: opt-in pointer densify + object_remap_
};

export inline constexpr int kForceCompactHardMutexIssue = 2157;
export inline constexpr int kMovingCompactIssue = 2166;

// Process-wide Force-block metrics (Agents query via arena-live-compact-stats).
export inline std::atomic<std::uint64_t> g_force_compact_blocked_by_pin_total{0};
export inline std::atomic<std::uint64_t> g_force_compact_blocked_by_envframe_guard_total{0};
// Issue #2166: Moving compact process-wide metrics.
export inline std::atomic<std::uint64_t> g_live_compact_moving_count{0};
export inline std::atomic<std::uint64_t> g_objects_moved_total{0};
export inline std::atomic<std::uint64_t> g_moving_blocked_precondition_total{0};
// Issue #2664: production-default hard-fail counter (Agent-visible).
// Bumped when g_moving_untracked_hard_abort_pref > 0 (already encodes
// production-default + explicit env=hard via #2596) AND untracked external
// roots exist after Moving densify. Agent dashboards observe this to
// distinguish production-hard from Soft observe-only. Mirrors the #2495
// untracked counter.
export inline std::atomic<std::uint64_t> g_moving_incomplete_remap_densify_hard_fail_total{0};
// Issue #3435: test-only alloc-fail injection for the relocate
// try_allocate phase. When > 0, relocate_tracked_objects_for_moving_
// treats the next allocation as failed (after recycle already removed
// the old slot) so the restore-to-old fail-closed path is exercised.
// Production / uninjected: one relaxed load per pending, no behavior
// change (AC4). Not a metrics counter — test seam only.
export inline std::atomic<std::uint32_t> g_relocate_alloc_fail_inject_remaining{0};
// Issue #4329: index-targeted alloc-fail injection — fail the K-th pending
// (stable-sorted order) instead of the first N. Needed because with the
// first-failure-only hook above the collision arm's precondition (loser.old
// already handed to an earlier winner) is structurally unreachable: LIFO
// freelist reuse always leaves the first pending's old slot unpopped, so
// its collision check sees empty kept/remap and takes the restore-at-old
// arm. Failing a middle pending whose old slot an earlier winner committed
// reaches the collision arm deterministically. -1 = disabled. Production:
// one relaxed load per pending, zero behavior change. Test seam only.
export inline std::atomic<std::int32_t> g_relocate_alloc_fail_inject_index_for_test{-1};
// Issue #4329: test-only fresh-slot failure INSIDE the collision arm —
// exercises the no-slot fail-closed sub-arm (mirror destroy, no alias
// DtorEntry). Production / uninjected: zero behavior change.
export inline std::atomic<std::uint32_t> g_relocate_collision_fresh_fail_inject_remaining{0};
export inline void reset_relocate_alloc_fail_inject_for_test() noexcept {
    g_relocate_alloc_fail_inject_remaining.store(0, std::memory_order_relaxed);
    // Issue #4329: reset the two additional test seams below.
    g_relocate_alloc_fail_inject_index_for_test.store(-1, std::memory_order_relaxed);
    g_relocate_collision_fresh_fail_inject_remaining.store(0, std::memory_order_relaxed);
}
// Issue #4243: defensive observability for the same-window collision arm of
// relocate_tracked_objects_for_moving_. Under the recycle-after-success
// invariant the arm is structurally unreachable (a failing pending's old
// slot was never handed out), so a nonzero value flags an invariant
// violation — the loser was restored to a fresh tracked slot instead of
// being dropped. Observability only; no new query key / mid-struct counter.
export inline std::atomic<std::uint64_t> g_relocate_collision_restore_total{0};
// Issue #4066: test seam. Invoked on the densify thread while the #3210
// inventory mutex is held and before small_pool_.recycle. Production:
// nullptr, one relaxed load. The hook must not take that mutex.
using MovingCanaryBeforeRecycleHook = void (*)() noexcept;
export inline std::atomic<MovingCanaryBeforeRecycleHook> g_moving_canary_before_recycle_hook{
    nullptr};
// Bumped only while the hook is armed, so a peer bind can show it is
// waiting on the inventory mutex. Production hook==nullptr: never touched.
export inline std::atomic<std::uint32_t> g_moving_canary_lock_waiters{0};
// Feature flag: default OFF (env AURA_ARENA_MOVING_COMPACT=1 enables).
export inline std::atomic<int> g_moving_compact_enabled_pref{-1}; // -1 = env/default
// Issue #2495: process-wide counter for Moving densify windows where the
// remap walk observed untracked external / non-small-pool candidates
// (raw pointers not registered as LifetimePin or RootRemap root). Bumped
// when objects_moved > 0 && untracked_kept_count > 0. Agent dashboards
// surface untracked-buffer accumulation.
export inline std::atomic<std::uint64_t> g_moving_untracked_external_roots_total{0};
// Issue #3633: window-exit moved-vs-covered reconciliation — count of
// relocated objects with NO cover in any rewrite family (external-root
// slot / LifetimePin remap / RootRemapPass). Appended at end per #3633
// non-goals (counters append; no mid-struct inserts, no query-key change).
export inline std::atomic<std::uint64_t> g_moving_uncovered_relocation_total{0};

// Issue #2682: unified Moving success / fail totals. Bumped by Phase-5
// outermost exit after computing the single unified predicate
// (compute_moving_unified_success in moving_densify_health.hh). Success
// total counts densify windows where all 5 conditions hold; fail total
// counts windows where any condition fails (any single failure source:
// moving_blocked_precondition / pin_contract_held / root_remap fails /
// untracked_kept_count > 0 with objects_moved > 0). Additive only — no
// schema break for the existing g_moving_untracked_external_roots_total.
export inline std::atomic<std::uint64_t> g_moving_unified_success_total{0};
export inline std::atomic<std::uint64_t> g_moving_unified_fail_total{0};
inline constexpr int kMovingUnifiedSuccessGateIssue = 2682;

// Issue #4242: bind must not chase a #3469 tombstone onto a recycled live
// address (apply UAF). Guarded-chase observability, append-only schema —
// Soft/Off never bump (the paths are Moving/table-gated). The matching
// quarantine counter is declared before SmallObjectPool (its try_allocate
// bumps it).
export inline std::atomic<std::uint64_t> g_moving_remap_bind_live_key_keep_total{0};
export inline std::atomic<std::uint64_t> g_moving_remap_bind_dead_dest_keep_total{0};
inline constexpr int kMovingRemapTombstoneQuarantineIssue = 4242;

// Issue #2775: process-wide counter for external roots registered via
// ASTArena::register_external_root_for_densify(void*) / batch span.
// Bumped on each unique-pointer insert into the per-arena set (one bump
// per pointer, not per call). Additive only — no schema break for the
// existing g_moving_unified_success_total / _fail_total / untracked_
// external_roots_total surfaces. Agent dashboards use this to verify
// caller compliance with "register all external roots before Moving"
// contract; live_compact(Moving) consumes the per-arena set on each
// Moving densify window (last-call semantics #2376 pattern).
export inline std::atomic<std::uint64_t> g_moving_external_root_prep_register_total{0};
inline constexpr int kMovingExternalRootPrepRegisterIssue = 2775;

// Issue #2837: external-root *slot* remaps after Moving densify. Bumped
// once per void** slot whose *slot value was rewritten via this_window_remap
// (#3781 — this-window relocate pairs only, not #3469 tombstones).
// Distinct from prep-register (#2775 value-only observability).
export inline std::atomic<std::uint64_t> g_moving_external_root_slot_remap_total{0};
// Issue #2837 / #2905: sticky force densify-off after production hard
// incomplete-remap. When set, moving_compact_enabled() returns 0 until
// clear (Agent re-registers roots, or a clean Moving densify / Phase-5
// aggregated green auto-clears — #2905). Soft observe-only never arms sticky.
// Never clear while residual untracked / incomplete remain (fail-closed).
export inline std::atomic<std::uint8_t> g_moving_incomplete_remap_sticky_densify_off{0};
export inline std::atomic<std::uint64_t> g_moving_incomplete_remap_sticky_densify_off_total{0};
inline constexpr int kMovingExternalRootRemapIssue = 2837;
inline constexpr int kMovingStickyDensifyOffAutoClearIssue = 2905;

// Issue #3093: cover-aware intermediate create counter. Bumped once per
// cover-aware call (slot OR pin OR EXEMPT triad). Production paths should
// hit this counter; value-only fallback (g_intermediate_create_value_only_total)
// should be 0 in production. Agent dashboards surface the cover-vs-value-only
// ratio to verify caller compliance with the slot/pin/EXEMPT triad.
export inline std::atomic<std::uint64_t> g_intermediate_create_with_cover_total{0};

inline constexpr int kIntermediateCreateWithCoverIssue = 3093;

// Issue #3093: value-only auto-wire counter. Bumped when a caller falls
// through to note_intermediate_create_auto_wire_ (value-only prep per #3017
// — observability only, not safe cover). Production paths should NOT hit
// this counter; if it grows, the caller is missing the cover declaration
// (slot / pin / EXEMPT). has_unpinned_intermediate_creates_() still
// fail-closes correctly (safety preserved), but the caller has no remap
// path — recovery is sticky-off + Agent re-registration.
export inline std::atomic<std::uint64_t> g_intermediate_create_value_only_total{0};

inline constexpr int kIntermediateCreateValueOnlyIssue = 3093;

// Issue #3156: uncovered-under-required counter (residual #3017 / #3093).
// Bumped when a densify-tracked intermediate create hits required_active +
// slot==null + reason==null path under note_intermediate_create_with_cover_
// (or maybe_note_allocate_intermediate_ via the same helper). NOT safe
// cover — caller has neither slot rewrite, pin, nor EXEMPT declaration.
// Inventory still records into intermediate_creates_ so the existing
// pre-densify has_unpinned_intermediate_creates_() scan fail-closes
// (block + sticky-off) per #3017. Production invariant:
// g_intermediate_create_value_only_total_v_read() == 0 in production soak
// (Soft / Off / render-hotpath still observability-only, single atomic load).
// Issue #3214: the bump is no longer small-pool-only — pmr fallback and
// size > kMaxSmallSize allocate paths join the same uncovered metric.
export inline std::atomic<std::uint64_t> g_intermediate_create_uncovered_under_required_total{0};

inline constexpr int kIntermediateCreateUncoveredUnderRequiredIssue = 3156;
// Issue #3214: densify-tracked allocate (all sizes / pmr fallback, not
// only small-pool owns) must join the same cover triad. Soft is the
// existing required-active load. Reuses with_cover_ inventory.
inline constexpr int kDensifyTrackedAllocateCoverIssue = 3214;
// Issue #3326: factory-default create<T> / try_allocate still note
// uncovered (both-null) under required. Cover-compliant sites must
// declare slot / EXEMPT at the allocate call (create_with_cover /
// try_allocate cover args) so uncovered_under_required does not grow
// and sticky densify-off is not armed solely by that allocate.
inline constexpr int kFactoryDefaultCoverIssue = 3326;
// Issue #3420: residual of #3326 — production required + densify-tracked
// + both-null must refuse the allocate (nullptr) instead of inventory +
// proceed. Soft/Off/compat keep default create. Reuses
// g_intermediate_create_uncovered_under_required_total (no new key).
inline constexpr int kFactoryRefuseUncoveredIssue = 3420;
// Issue #3456: destroy() indexes ptr→dtors_ slot (swap-remove). Linear
// scan is miss-only belt. dtors_ stays the Moving size/align table.
inline constexpr int kDestroyDtorIndexIssue = 3456;

[[nodiscard]] inline std::uint64_t intermediate_create_with_cover_total_v_read() noexcept {
    return g_intermediate_create_with_cover_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t intermediate_create_value_only_total_v_read() noexcept {
    return g_intermediate_create_value_only_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
intermediate_create_uncovered_under_required_total_v_read() noexcept {
    return g_intermediate_create_uncovered_under_required_total.load(std::memory_order_relaxed);
}

inline void reset_intermediate_create_with_cover_for_test() noexcept {
    g_intermediate_create_with_cover_total.store(0, std::memory_order_relaxed);
    g_intermediate_create_value_only_total.store(0, std::memory_order_relaxed);
    g_intermediate_create_uncovered_under_required_total.store(0, std::memory_order_relaxed);
}

// Issue #3123: last sticky-clear reason (0=none). Production auto-clear
// records HealthyWindow / ZeroMoveClean after a complete Moving window
// (RootRemap + stale + untracked all green). Recovery / Phase-5 green
// record their own codes. Test reset uses the no-reason helper.
export inline constexpr std::uint8_t kStickyClearNone = 0;
export inline constexpr std::uint8_t kStickyClearHealthyWindow = 1;
export inline constexpr std::uint8_t kStickyClearZeroMoveClean = 2;
export inline constexpr std::uint8_t kStickyClearRecovery = 3;
export inline constexpr std::uint8_t kStickyClearPhase5Green = 4;
export inline constexpr int kProductionAutoArmMovingIssue = 3123;
// Issue #3200: production pin/EnvFrame Soft-gate → sticky densify-off.
// Issue #5151: the agent throttle stays down. Nothing moved.
export inline constexpr int kMovingPinGuardSoftGateIssue = 3200;

export inline void clear_moving_incomplete_remap_sticky_densify_off() noexcept {
    g_moving_incomplete_remap_sticky_densify_off.store(0, std::memory_order_release);
}

export inline void
clear_moving_incomplete_remap_sticky_densify_off_reason(std::uint8_t reason) noexcept {
    const auto prev =
        g_moving_incomplete_remap_sticky_densify_off.exchange(0, std::memory_order_acq_rel);
    if (prev != 0) {
        aura::core::moving_densify_health::note_sticky_last_clear_reason(reason);
    }
}

export [[nodiscard]] inline bool moving_incomplete_remap_sticky_densify_off() noexcept {
    return g_moving_incomplete_remap_sticky_densify_off.load(std::memory_order_acquire) != 0;
}

// Issue #2495/#2596: g_moving_untracked_hard_abort_pref defined in
// arena_auto_policy_stats.h (header form for security_defaults.hh).
// Visible here via #include in global fragment (namespace aura::ast).

export inline void set_moving_compact_enabled(int enabled) noexcept {
    g_moving_compact_enabled_pref.store(enabled ? 1 : 0, std::memory_order_release);
}
// Pref/env only — sticky does not hide the feature flag. live_compact(Moving)
// uses this so a healthy window can still run and clear sticky (#3123 AC3).
// Agents / auto-arm use moving_compact_enabled() (sticky-gated).
export [[nodiscard]] inline int moving_compact_feature_enabled() noexcept {
    const int pref = g_moving_compact_enabled_pref.load(std::memory_order_acquire);
    if (pref == 0 || pref == 1)
        return pref;
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_ARENA_MOVING_COMPACT)) {
        if (e[0] == '1')
            return 1;
        if (e[0] == '0')
            return 0;
    }
    // Issue #2256: production default ON. Long-running AI multi-round
    // self-mod sustained mutation workloads need Moving compaction to
    // bound fragmentation. Tests can force OFF via
    // AURA_ARENA_MOVING_COMPACT=0.
    return 1;
}
export inline int moving_compact_enabled() noexcept {
    // Issue #2837: sticky densify-off after production incomplete-remap
    // hard-fail. Overrides pref/env until clear_moving_incomplete_remap_
    // sticky_densify_off() (or a clean Moving densify clears it).
    if (g_moving_incomplete_remap_sticky_densify_off.load(std::memory_order_acquire) != 0)
        return 0;
    return moving_compact_feature_enabled();
}

// Issue #3210: process-wide temporary live-ptr canary inventory.
// Not a second pin/remap registry — observe-only values drained into
// post_moving_live_canaries_ at Moving densify entry (live_compact +
// register_known_moving_densify_root_slots). Mutex + vector (not TLS)
// so aarch64 SHARED aura_test_objects does not TLSLE-fail. Soft / Off /
// !moving_compact_enabled: note is one atomic + return (zero mutex).
namespace moving_temp_canary_detail {
    struct Inventory {
        std::mutex mtx;
        std::vector<void*> ptrs;
        std::atomic<std::uint32_t> live{0};
    };
    inline Inventory g_inventory{};
} // namespace moving_temp_canary_detail

export inline void note_temporary_moving_live_ptr(void* p) noexcept {
    if (!p)
        return;
    if (!moving_compact_enabled())
        return;
    auto& inv = moving_temp_canary_detail::g_inventory;
    {
        std::scoped_lock<std::mutex> lock(inv.mtx);
        inv.ptrs.push_back(p);
        inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
    }
    aura::core::densify_consistency::g_moving_temporary_canary_noted_total.fetch_add(
        1, std::memory_order_relaxed);
}

export inline void unnote_temporary_moving_live_ptr(void* p) noexcept {
    if (!p)
        return;
    auto& inv = moving_temp_canary_detail::g_inventory;
    if (inv.live.load(std::memory_order_acquire) == 0)
        return;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    auto it = std::find(inv.ptrs.begin(), inv.ptrs.end(), p);
    if (it != inv.ptrs.end()) {
        *it = inv.ptrs.back();
        inv.ptrs.pop_back();
    }
    inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
}

// Issue #5520: apply_closure binds a closure's flat + pool and unnotes both
// on return. The single-pointer forms take the process-wide inventory mutex
// four times with two O(n) finds; the pair form does both under one lock.
export inline void unnote_temporary_moving_live_ptr2(void* a, void* b) noexcept {
    if (a == nullptr && b == nullptr)
        return;
    auto& inv = moving_temp_canary_detail::g_inventory;
    if (inv.live.load(std::memory_order_acquire) == 0)
        return;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    for (void* p : {a, b}) {
        if (p == nullptr)
            continue;
        auto it = std::find(inv.ptrs.begin(), inv.ptrs.end(), p);
        if (it != inv.ptrs.end()) {
            *it = inv.ptrs.back();
            inv.ptrs.pop_back();
        }
    }
    inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
}

// Issue #5871: cheap probe for the boundary densify gate. A live temp
// canary means Moving must take its normal soft-gate path (which records
// the clean refuse), not be skipped as an out-of-window no-op.
export inline bool moving_temp_canary_live_probe() noexcept {
    return moving_temp_canary_detail::g_inventory.live.load(std::memory_order_acquire) > 0;
}

export inline std::size_t snapshot_temporary_moving_live_ptrs(std::vector<void*>& out) noexcept {
    auto& inv = moving_temp_canary_detail::g_inventory;
    if (inv.live.load(std::memory_order_acquire) == 0) {
        out.clear();
        return 0;
    }
    std::scoped_lock<std::mutex> lock(inv.mtx);
    out.assign(inv.ptrs.begin(), inv.ptrs.end());
    return out.size();
}

// Issue #3473: process-level slot queue for note_ffi_opaque_alias_densify_cover.
// Not a pin/canary registry — drained into each arena's existing
// external_root_slots_for_densify_ at Moving live_compact (same shape as
// #3210 canary drain). Soft / !moving_compact_enabled: note is one load.
namespace moving_ffi_alias_slot_detail {
    struct Inventory {
        std::mutex mtx;
        std::vector<void**> slots;
        // Issue #4068: c-struct-set! interior void** (libc-heap base+offset).
        // The base is stable across Moving windows, unlike &opaque_heap_[i].
        // Same inventory — not a second pin table. consume does not drop these.
        std::vector<void**> durable;
        std::atomic<std::uint32_t> live{0};
    };
    inline void store_live(Inventory& inv) noexcept {
        const auto n = inv.slots.size() + inv.durable.size();
        inv.live.store(n > 0xffffffffu ? 0xffffffffu : static_cast<std::uint32_t>(n),
                       std::memory_order_release);
    }
    inline Inventory g_inventory{};
} // namespace moving_ffi_alias_slot_detail

export inline void reset_ffi_alias_slots_for_densify_for_test() noexcept {
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    inv.slots.clear();
    inv.durable.clear();
    inv.live.store(0, std::memory_order_release);
}

export inline std::size_t snapshot_ffi_alias_slots_for_densify(std::vector<void**>& out) noexcept {
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    if (inv.live.load(std::memory_order_acquire) == 0) {
        out.clear();
        return 0;
    }
    std::scoped_lock<std::mutex> lock(inv.mtx);
    out.clear();
    out.reserve(inv.slots.size() + inv.durable.size());
    out.insert(out.end(), inv.slots.begin(), inv.slots.end());
    out.insert(out.end(), inv.durable.begin(), inv.durable.end());
    return out.size();
}

// Issue #3569: snapshot-scoped consume of the process-level FFI alias slot
// queue. live_compact(Moving) snapshots the queue before relocate and erases
// exactly the snapshotted entries at window end, so no entry survives across
// Moving windows: registered slots are &opaque_heap_[i] / &modules_[i],
// stable only within the densify window — an entry that persisted past a
// vector realloc / aot:reload swap would dangle, and the next window's
// rewrite walk would UAF-read `*slot` / UAF-write `*slot = it->second`.
// Entries registered after the snapshot (mid-window, cross-evaluator) are
// NOT in `consumed` and stay queued; their owner re-registers fresh at its
// own densify entry (register_known_moving_densify_root_slots covers
// opaque_heap_ / modules_ as a superset of create-time slots), and a
// foreign slot can never match this arena's last_object_remap_ keys
// (addresses disjoint while both arenas are live). All occurrences of a
// consumed slot value are erased (re-registration is per-window). Soft /
// Off / windows that never drained: no call, queue untouched, zero work.
export inline std::size_t
consume_ffi_alias_slots_for_densify(const std::vector<void**>& consumed) noexcept {
    if (consumed.empty())
        return 0;
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    std::size_t n = 0;
    {
        std::scoped_lock<std::mutex> lock(inv.mtx);
        if (!inv.slots.empty()) {
            const std::unordered_set<void**> drop(consumed.begin(), consumed.end());
            std::vector<void**> kept;
            kept.reserve(inv.slots.size());
            for (void** s : inv.slots) {
                if (drop.count(s) != 0) {
                    ++n;
                    continue;
                }
                kept.push_back(s);
            }
            if (n > 0) {
                inv.slots.swap(kept);
                moving_ffi_alias_slot_detail::store_live(inv);
            }
        }
    }
    if (n > 0) {
        aura::core::densify_consistency::g_ffi_alias_slots_consumed_total.fetch_add(
            n, std::memory_order_relaxed);
    }
    return n;
}

// Process-level slot register. live_compact drains into the arena slot list
// so *slot is rewritten when it is a last_object_remap_ key.
export inline void register_external_root_slot_for_densify(void** slot) noexcept {
    if (slot == nullptr || *slot == nullptr)
        return;
    if (!moving_compact_enabled())
        return;
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    {
        std::scoped_lock<std::mutex> lock(inv.mtx);
        inv.slots.push_back(slot);
        moving_ffi_alias_slot_detail::store_live(inv);
    }
}

// Issue #4068: keep a struct-interior void** across Moving windows.
// c-struct-set! writes an arena pointer at libc-heap base+offset. The
// ephemeral alias queue is consumed at window end (#3569) and
// register_known only re-walks &opaque_heap_[i] / &modules_[i], so the
// interior word stayed on the previous generation. Durable entries live
// in the same FFI-alias inventory and are snapshotted every window.
// Soft / Off / !moving_compact_enabled: no insert.
export inline void register_struct_interior_slot_for_densify(void** slot) noexcept {
    if (slot == nullptr || *slot == nullptr || !moving_compact_enabled())
        return;
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    for (void** existing : inv.durable) {
        if (existing == slot)
            return;
    }
    inv.durable.push_back(slot);
    moving_ffi_alias_slot_detail::store_live(inv);
}

// Issue #4068: c-free drops interior slots whose address sits in the
// freed libc block. Ephemeral queue entries are unaffected.
export inline void forget_struct_interior_slots_covering(void* base, std::size_t nbytes) noexcept {
    if (base == nullptr || nbytes == 0)
        return;
    const auto begin = reinterpret_cast<std::uintptr_t>(base);
    const auto end = begin + static_cast<std::uintptr_t>(nbytes);
    auto& inv = moving_ffi_alias_slot_detail::g_inventory;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    if (inv.durable.empty())
        return;
    std::vector<void**> kept;
    kept.reserve(inv.durable.size());
    for (void** slot : inv.durable) {
        const auto addr = reinterpret_cast<std::uintptr_t>(slot);
        if (addr >= begin && addr < end)
            continue;
        kept.push_back(slot);
    }
    if (kept.size() != inv.durable.size()) {
        inv.durable.swap(kept);
        moving_ffi_alias_slot_detail::store_live(inv);
    }
}

export inline void reset_temporary_moving_live_ptrs_for_test() noexcept {
    auto& inv = moving_temp_canary_detail::g_inventory;
    std::scoped_lock<std::mutex> lock(inv.mtx);
    inv.ptrs.clear();
    inv.live.store(0, std::memory_order_release);
    reset_ffi_alias_slots_for_densify_for_test();
}

// RAII for stack/temp EnvFrame/Closure/JIT/FFI live ptrs that cannot be
// lasting void** slots (unordered_map rehash / vector realloc). Ctor
// no-op when !moving_compact_enabled (Soft / Off / sticky).
export struct TemporaryMovingLivePtrCanary {
    void* p_ = nullptr;
    TemporaryMovingLivePtrCanary() noexcept = default;
    explicit TemporaryMovingLivePtrCanary(void* p) noexcept {
        if (!p || !moving_compact_enabled())
            return;
        p_ = p;
        note_temporary_moving_live_ptr(p_);
    }
    ~TemporaryMovingLivePtrCanary() noexcept {
        if (p_)
            unnote_temporary_moving_live_ptr(p_);
    }
    // Issue #4066: inventory entry was pushed by bind_temporary_moving_live_ptr
    // (resolve + note under one lock). Dtor still unnotes p_.
    void own_noted(void* p) noexcept { p_ = p; }
    // Issue #4124: Soft-only observe. Under production Moving an unresolved
    // note is a densify-old address that can land in the #3210 inventory /
    // on the caller's stack after densify has already relocated (the late
    // drain does not re-resolve it — UAF / stale EnvFrame·Closure). Every
    // production Moving observe channel must use the bind contract instead
    // (ASTArena::bind_temporary_moving_live_ptr or
    // bind_temporary_moving_live_ptr_any_arena): inventory mutex +
    // last_object_remap_ resolve + note, caller rewrites its copy from the
    // bound return and unnotes that address. Soft / !moving_compact_enabled:
    // one flag load, zero inventory traffic (the note itself is
    // feature-gated — same one-load no-op as before).
    void arm_observe(void* p) noexcept {
        if (!p || moving_compact_enabled())
            return;
        p_ = p;
        note_temporary_moving_live_ptr(p_); // Soft: feature-gated no-op
    }
    TemporaryMovingLivePtrCanary(const TemporaryMovingLivePtrCanary&) = delete;
    TemporaryMovingLivePtrCanary& operator=(const TemporaryMovingLivePtrCanary&) = delete;
    TemporaryMovingLivePtrCanary(TemporaryMovingLivePtrCanary&&) = delete;
    TemporaryMovingLivePtrCanary& operator=(TemporaryMovingLivePtrCanary&&) = delete;
};

// Issue #5520: pair form of TemporaryMovingLivePtrCanary (flat + pool under
// one inventory lock on both bind and unnote).
export struct TemporaryMovingLivePtrCanary2 {
    void* a_ = nullptr;
    void* b_ = nullptr;
    TemporaryMovingLivePtrCanary2() noexcept = default;
    ~TemporaryMovingLivePtrCanary2() noexcept {
        if (a_ != nullptr || b_ != nullptr)
            unnote_temporary_moving_live_ptr2(a_, b_);
    }
    void own_noted_pair(void* a, void* b) noexcept {
        a_ = a;
        b_ = b;
    }
    TemporaryMovingLivePtrCanary2(const TemporaryMovingLivePtrCanary2&) = delete;
    TemporaryMovingLivePtrCanary2& operator=(const TemporaryMovingLivePtrCanary2&) = delete;
    TemporaryMovingLivePtrCanary2(TemporaryMovingLivePtrCanary2&&) = delete;
    TemporaryMovingLivePtrCanary2& operator=(TemporaryMovingLivePtrCanary2&&) = delete;
};

// Issue #3274: densify-tracked FFI opaque / native alias create must join
// the pin / slot / EXEMPT triad — create-point observe
// (note_ffi_opaque_create_exempt) is NOT remap cover. Under production
// Moving, the alias either gets slot-rewrite cover (caller has a stable
// void** — the opaque_heap_ element) or, when no stable slot exists, is
// noted into the process-wide temporary canary inventory (#3210) so ANY
// Moving densify (boundary walk OR arena auto-arm at live_compact(Moving))
// drains it and fail-closes if the object moved (stale canary →
// incomplete_remap / sticky / pin_contract_held=false) before any consumer
// can observe the old address. Slot and canary are EXCLUSIVE for the same
// pointer — a canary on a slotted pointer would false-positive the
// post-Moving stale gate after a successful rewrite (canary holds the old
// address, which is a last_object_remap_ key). Soft / Off / unset: falls
// back to note_ffi_opaque_create_exempt(reason) — zero extra pin cost
// (AC3). No extra pin registry; no new query:* (AC4).
export inline void note_ffi_opaque_alias_densify_cover(void* p, void** slot,
                                                       const char* reason) noexcept {
    if (!p)
        return;
    if (!moving_compact_enabled()) {
        aura::core::lifetime::note_ffi_opaque_create_exempt(reason);
        return;
    }
    if (slot != nullptr && *slot != nullptr) {
        // Issue #3473: register-or-canary. Slot path must actually
        // register for rewrite (metric-only left *slot densify-old).
        // No canary — #3368 XOR (canary on the same pointer would
        // false-positive stale after a successful rewrite).
        register_external_root_slot_for_densify(slot);
        aura::core::densify_consistency::g_ffi_opaque_alias_slot_cover_total.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    // No stable void** — fail-closed canary backstop (#3210 inventory).
    note_temporary_moving_live_ptr(p);
}

// Issue #3533: opaque_heap_ create-time pin/slot/EXEMPT. Reuses
// note_ffi_opaque_alias_densify_cover (LifetimePin SSOT). Production
// required without a live void** slot fail-closes (no live untracked
// ptr). Soft / pref<=0: existing cover helper (one required-pref load).
// Issue #4386: enqueue_slot=false skips registering `slot` (and skips the
// canary). Callers that pass false keep a stable value-slot copy instead
// of the vector element address, which realloc would free under *slot.
// Default true preserves every existing 3-arg caller.
export inline bool opaque_heap_element_cover_or_required_fail(void* p, void** slot,
                                                              const char* reason,
                                                              bool enqueue_slot = true) noexcept {
    if (!p)
        return true;
    if (!aura::core::lifetime::general_object_pin_required_active()) {
        if (enqueue_slot)
            note_ffi_opaque_alias_densify_cover(p, slot, reason);
        return true;
    }
    if (slot == nullptr || *slot == nullptr) {
        aura::core::densify_consistency::g_opaque_heap_pin_required_fail_total.fetch_add(
            1, std::memory_order_relaxed);
        aura::core::lifetime::g_general_object_pin_required_enforced_total.fetch_add(
            1, std::memory_order_relaxed);
        aura::core::lifetime::g_general_object_pin_required_breach.store(1,
                                                                         std::memory_order_release);
        return false;
    }
    if (!enqueue_slot)
        return true;
    note_ffi_opaque_alias_densify_cover(p, slot, reason);
    return true;
}

// Issue #3443: EXEMPT is legal only when would_move==false (libc-heap /
// external-native-addr — reason-only, no arena pointer). A live pointer
// under production required + Moving is treated as maybe-arena-tracked:
// drain into the existing #3210 temp canary so objects_moved>0 ∧
// last_object_remap_ key fail-closes (reuse post-moving stale /
// pin_contract_held=false / g_moving_untracked_*). Soft / Off / !Moving:
// one exempt bump, no canary (AC5). Reuse LifetimePin SSOT (no extra
// pin table). Do not dual-note a slotted pointer (#3368).
export inline void note_ffi_opaque_create_exempt(void* p, const char* reason) noexcept {
    if (!p || !moving_compact_enabled() ||
        !aura::core::lifetime::general_object_pin_required_active()) {
        aura::core::lifetime::note_ffi_opaque_create_exempt(reason);
        return;
    }
    note_temporary_moving_live_ptr(p);
}

// Issue #2256: Adaptive-on-threshold policy. When fragmentation
// ratio crosses kAutoMovingCompactThreshold and no compact has
// run in the last kAdaptiveCompactCooldownMs, Moving compact is
// auto-triggered. Bounds fragmentation under sustained mutation
// without paying the Moving compact cost every compact cycle.
inline constexpr double kAutoMovingCompactThreshold = 0.40; // 40% fragmentation
export inline std::atomic<std::uint64_t> g_last_moving_compact_ms{0};
// Issue #5918: the recovery path enters with sticky armed, and
// moving_compact_enabled() is false in that state by design. A recovery
// still needs the feature + fragmentation + cooldown decision, so this
// variant ignores only the sticky trap (never the feature flag).
export inline bool
should_auto_moving_compact_ignoring_sticky(double current_fragmentation) noexcept {
    if (current_fragmentation < kAutoMovingCompactThreshold)
        return false;
    if (!moving_compact_feature_enabled())
        return false;
    const auto now_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    const auto last_ms = g_last_moving_compact_ms.load(std::memory_order_acquire);
    constexpr std::uint64_t kCooldownMs = 100; // at most 10 Hz
    return (now_ms - last_ms) >= kCooldownMs;
}
export inline bool should_auto_moving_compact(double current_fragmentation) noexcept {
    if (!moving_compact_enabled())
        return false;
    return should_auto_moving_compact_ignoring_sticky(current_fragmentation);
}

// Issue #3123: production pack auto-arm for live_compact(Moving).
// Soft/sandbox never auto-arms (even if the test pref is on).
// -1 = derive from production_defaults_active C probe (Full pack applies
// those defaults); 0 = force off; 1 = force on (tests).
export inline std::atomic<int> g_production_auto_arm_moving_pref{-1};

extern "C" int aura_production_defaults_active_probe() noexcept __attribute__((weak));

[[nodiscard]] inline bool sandbox_dev_off_for_auto_arm() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX))
        return e[0] == 'o' && e[1] == 'f' && e[2] == 'f' && e[3] == '\0';
    return false;
}

export [[nodiscard]] inline bool production_auto_arm_pack_active() noexcept {
    const int pref = g_production_auto_arm_moving_pref.load(std::memory_order_acquire);
    if (pref == 0)
        return false;
    if (pref == 1)
        return true; // test force-on, independent of AURA_SANDBOX
    // Derive path: Soft / AURA_SANDBOX=off never auto-arms.
    if (sandbox_dev_off_for_auto_arm())
        return false;
    if (aura_production_defaults_active_probe == nullptr)
        return false;
    return aura_production_defaults_active_probe() != 0;
}

// Issue #4415: freelist recycle / try_allocate exclude peer allocate_raw
// only on the production Moving face. Soft / Off / feature-off: the pin
// load is false and callers take no mutex.
[[nodiscard]] inline bool production_moving_freelist_exclusive_active() noexcept {
    if (!aura::core::lifetime::general_object_pin_required_active())
        return false;
    if (moving_compact_feature_enabled() == 0)
        return false;
    return production_auto_arm_pack_active();
}

// Once per quiet window: production pack + frag ≥ threshold + Moving on
// + zero live pins + zero EnvFrame guards + MutationBoundary depth 0.
// Soft/sandbox returns false. Existing should_auto_moving_compact owns
// the cooldown / flag / threshold checks.
export [[nodiscard]] inline bool
should_production_auto_arm_moving(double current_fragmentation) noexcept {
    if (!production_auto_arm_pack_active())
        return false;
    if (!should_auto_moving_compact(current_fragmentation))
        return false;
    if (aura::core::lifetime::live_pin_count() != 0)
        return false;
    if (aura::core::envframe_lifetime::active_guard_depth() != 0)
        return false;
    if (arena_mutation_boundary_depth() != 0)
        return false;
    // Issue #3909: honor Agent densify throttle on quiet-window auto-arm
    // (pin/guard soft-gate already notes it; auto-arm previously ignored).
    // #3884 LCP consult is unchanged — this is an additional skip.
    if (aura::core::moving_densify_health::agent_throttle_for_moving_densify())
        return false;
    return true;
}

// Issue #3200: production pack wanted Moving (high frag + feature on) but
// live pins / EnvFrame guards Soft-gate. MutationBoundary / render stay
// Soft-gate without sticky (non-goal). Quiet residual==0 never calls this.
export [[nodiscard]] inline bool
production_moving_wanted_but_pin_or_guard(double current_fragmentation) noexcept {
    if (!production_auto_arm_pack_active())
        return false;
    if (current_fragmentation < kAutoMovingCompactThreshold)
        return false;
    if (!moving_compact_feature_enabled())
        return false;
    if (arena_mutation_boundary_depth() != 0)
        return false;
    return aura::core::lifetime::live_pin_count() != 0 ||
           aura::core::envframe_lifetime::active_guard_depth() != 0;
}

// Arm sticky densify-off so the outer loop cannot pretend Moving
// amortisation occurred. Soft pack never calls.
// Issue #5151: do not arm the agent throttle. Pins or an EnvFrame guard
// refused the relocate before it touched the heap. The next admit's
// recover retries this same gate, so a throttle set here never clears
// and every later mutate is AdmissionRejected: densify-throttle. Publish
// as a clean refused relocation (#4928): would_allow stays false (pin
// not held) but apply does not treat the unchanged heap as stale, and
// publish does not set the throttle under production-hard.
export inline void arm_production_pin_guard_soft_gate() noexcept {
    const auto prev_sticky =
        g_moving_incomplete_remap_sticky_densify_off.exchange(1, std::memory_order_acq_rel);
    if (prev_sticky == 0) {
        g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(1, std::memory_order_relaxed);
    }
    aura::core::moving_densify_health::note_production_pin_guard_soft_gate();
    aura::core::moving_densify_health::publish_last_moving_densify_window(
        /*had_moving_densify=*/true, /*pin_contract_held=*/false,
        /*moving_incomplete_remap=*/false, /*objects_moved=*/0, /*untracked_kept=*/0,
        /*root_remap_fail_total=*/0, /*external_roots_prep_registered_cleared=*/0,
        /*relocate_refused_no_move=*/true);
}

// Issue #4386: arm sticky densify-off only. No publish and no throttle.
// The exchange stays in this TU so recovery source stays free of it.
export inline void arm_moving_incomplete_remap_sticky() noexcept {
    const auto prev =
        g_moving_incomplete_remap_sticky_densify_off.exchange(1, std::memory_order_acq_rel);
    if (prev == 0) {
        g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(1, std::memory_order_relaxed);
    }
}

export inline void stamp_last_moving_compact_now() noexcept {
    const auto now_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    g_last_moving_compact_ms.store(now_ms, std::memory_order_release);
}

export struct LiveCompactResult {
    std::size_t bytes_reclaimed = 0; // bytes saved by defrag_impl (buffer resize)
    std::size_t slots_recycled = 0;  // this-window freelist (#3810: delta hits + holes closed)
    std::uint64_t new_gen = 0;       // generation after restamp (0 = no restamp)
    LiveCompactMode mode = LiveCompactMode::Soft;
    bool soft_gated = false;       // true if Soft mode skipped (render hotpath / boundary held)
    bool invalidates_pins = false; // true if new_gen bumped (LifetimePins invalidated)
    // Issue #2089 / #2166: Soft/Force always false; Moving may set true.
    bool moved_live_objects = false;
    std::size_t objects_moved = 0; // #2166: count of tracked objects remapped
    // Issue #2157: Force hard-mutex outcomes (no gen bump when true).
    bool force_blocked_by_pin = false;
    bool force_blocked_by_envframe_guard = false;
    // Issue #2166: Moving preconditions failed or feature flag off.
    bool moving_blocked_precondition = false;
    // Issue #2265: # pins remapped during Moving densify (0 on Soft/Force).
    std::size_t remapped_pins = 0;
    // Issue #2266: #2266 AC2 — Moving pin-or-remap contract verification result.
    // true = all live pins for arena_id_ were honored (remapped or invalidated);
    // false = at least one pin still points at an old densified address (the
    // remap walk missed it). Driver (Phase 5 in evaluator_mutation_boundary.cpp)
    // bumps moving_compact_pin_contract_fail_total + suppresses success metrics
    // when this is false. Default true (no Moving = contract trivially held).
    bool pin_contract_held = true;
    // Issue #2495: incomplete-remap flag for untracked external roots.
    // True when relocate_tracked_objects_for_moving_ moved live objects but
    // also left candidates untracked (non-small-pool / non-aligned size /
    // not registered as a pin or root). Failure mode = false safety under
    // production Moving default; Agents can otherwise treat Moving success
    // + pin_contract_held as full pointer safety. Aggregated into
    // LiveCompactResultAggregated.moving_incomplete_remap_any() so Phase 5
    // in evaluator_mutation_boundary.cpp fails outermost_exit_phase5_unlock
    // when any arena reports incomplete remap. Distinct from
    // pin_contract_held so observability can separate "tracked-but-unpin"
    // vs "untracked-external" failures.
    bool moving_incomplete_remap = false;
    // Issue #2495: count of untracked external candidates the densify
    // walk observed but could not remap (non-small-pool / oversized /
    // unaligned / no remap walk entry). When objects_moved > 0 AND
    // untracked_kept_count > 0, moving_incomplete_remap is set. Visible
    // to Agent dashboards so untracked-buffer accumulation is observable.
    std::size_t untracked_kept_count = 0;
    // Issue #2775: per-call count of external roots registered via
    // ASTArena::register_external_root_for_densify(void*) / batch span
    // that were cleared during this Moving densify window. Consumed after
    // relocate + #2837 slot rewrite (prep values used for stale detection).
    // Per-call (last-window semantics #2376); Agent dashboards observe via
    // moving_densify_health::snapshot().external_roots_prep_registered_last.
    // zero = no caller registered external roots before this Moving.
    std::size_t external_roots_prep_registered_cleared = 0;
    // Issue #2837 / #3781: count of void** slots rewritten via
    // this_window_remap during this Moving densify window.
    std::size_t external_roots_remapped_count = 0;
    // Issue #2837: prep-registered values that were densify old addresses
    // but no slot rewrite covered them (stale external root residual).
    std::size_t external_roots_stale_unremapped_count = 0;
    // Issue #3055 / #3781: post-Moving live ptrs on known residual paths
    // (EnvFrame/Closure/FFI/JIT canary) that still hold a this-window
    // densify-old key after slot + pin + RootRemapPass. Observe-only —
    // not a remap. Tombstone keys do not count.
    std::size_t post_moving_stale_count = 0;
    // Issue #2267: RootRemapPass counters (StableNodeRef + Closure captures).
    std::size_t root_remap_stable_ref_total = 0;
    std::size_t root_remap_stable_ref_fail_total = 0;
    std::size_t root_remap_closure_capture_total = 0;
    std::size_t root_remap_closure_capture_fail_total = 0;
    // Issue #3633: objects relocated this window with no cover in any
    // rewrite family (external-root slot / LifetimePin remap / RootRemapPass).
    // > 0 forces moving_incomplete_remap + pin_contract_held=false at the
    // window-exit reconciliation. Appended at end — no mid-struct insert.
    std::size_t uncovered_moved_count = 0;

    [[nodiscard]] bool empty() const noexcept {
        return bytes_reclaimed == 0 && slots_recycled == 0 && !soft_gated &&
               !force_blocked_by_pin && !force_blocked_by_envframe_guard &&
               !moving_blocked_precondition && objects_moved == 0 && pin_contract_held &&
               !moving_incomplete_remap && untracked_kept_count == 0 && uncovered_moved_count == 0;
    }
    [[nodiscard]] bool force_blocked() const noexcept {
        return force_blocked_by_pin || force_blocked_by_envframe_guard;
    }
};

// Issue #2266: aggregated result of ArenaGroup::compact_all_moving_pinned().
// Aggregates bytes_reclaimed_total + pin_contract_held across all module
// arenas so the driver (Phase 5 in evaluator_mutation_boundary.cpp) can
// inspect the pin contract in one place. Aggregated contract is the
// logical AND of all per-arena pin_contract_held flags (any failure fails
// the whole result).
export struct AdaptiveCompactResult {
    std::size_t bytes_reclaimed_total = 0;
    // true = every per-arena Moving compact honored all its live pins (each
    // arena's remap walk succeeded, or no pins existed for that arena).
    // false = at least one arena had a pin still pointing at an old densified
    // address after the remap walk (the remap missed it). The driver bumps
    // moving_compact_pin_contract_fail_total + suppresses success metrics
    // when this is false. Default true (no Moving = contract trivially held).
    bool pin_contract_held = true;
    // Issue #2353: any arena actually moved live objects (densify work).
    // Used by post-densify linear+type revalidate to skip AC3 zero-cost path
    // when densify was empty (no objects moved).
    bool moved_live_objects = false;
    // Issue #2499: per-call aggregate of RootRemapPass fail totals across
    // all arenas in this densify window. Each arena's LiveCompactResult
    // populates these from invoke_root_remap_callback_ out-params (per-call,
    // NOT process-cumulative). last-call semantics (#2376 pattern) — zero
    // on clean densify (default true), > 0 if any arena's RootRemap
    // encountered an unmapped root or capture cell. Phase 5 in
    // evaluator_mutation_boundary.cpp ANDs (fail_total == 0) into
    // pin_contract_held so the unified gate surfaces "pin ok +
    // root_remap fail cumulative" mixed-signal gap.
    std::size_t root_remap_stable_ref_fail_total = 0;
    std::size_t root_remap_closure_capture_fail_total = 0;
    // Issue #2619: last densify window aggregate for Agent health surface.
    std::size_t objects_moved_total = 0;
    std::size_t untracked_kept_total = 0;
    bool moving_incomplete_remap_any = false;
    // Issue #3783: any arena reported moving_blocked_precondition this window.
    // Phase-5 feeds compute_moving_unified_success so blocked Moving cannot
    // publish vacuous-green unified success (hardcoded false was the hole).
    bool moving_blocked_precondition_any = false;
    // Issue #3182: aggregate of LiveCompactResult::post_moving_stale_count
    // (EnvFrame / Closure / FFI / JIT live ptr residual on known
    // root paths — #3055 canary axis) across all arenas in this
    // densify window. Per-call (not process-cumulative). When
    // objects_moved_total > 0 AND post_moving_stale_count_total > 0,
    // pin_contract_held is forced false below — unified success gate
    // surfaces the stale EnvFrame/Closure residual (AC2). Soft / no
    // Moving never reaches here so this is observe + gate, not extra
    // walk (AC3).
    std::size_t post_moving_stale_count_total = 0;
    // Issue #2775: aggregate of LiveCompactResult::external_roots_prep_registered_cleared
    // across all arenas in this densify window. Pure observability for
    // Agent dashboards (caller compliance with "register all external
    // roots before Moving" contract). Does NOT gate any success / fail
    // predicate (per AC4 — additive only, surfaces preserved). Phase 5
    // reads this into a local and passes it to
    // publish_last_moving_densify_window so
    // moving_densify_health::snapshot().external_roots_prep_registered_last
    // reflects the last window's caller compliance.
    std::size_t external_roots_prep_registered_total = 0;

    [[nodiscard]] bool empty() const noexcept {
        return bytes_reclaimed_total == 0 && pin_contract_held && !moved_live_objects &&
               root_remap_stable_ref_fail_total == 0 &&
               root_remap_closure_capture_fail_total == 0 && !moving_incomplete_remap_any &&
               !moving_blocked_precondition_any && untracked_kept_total == 0 &&
               post_moving_stale_count_total == 0;
    }
};

// Issue #3124: non-allocating compact / layout / root-remap hooks.
// Replaces type-erased std::function (heap + re-entry opacity) with
// {fn, ctx} function pointers. Compact keeps a fixed 4-slot array so
// Evaluator re_pin + CompilerService Shape inval install independently
// without take+chain lambdas. Layout / root_remap stay single-slot
// (one production listener each). set(fn=nullptr) clears the family.
inline constexpr std::size_t kArenaCompactHookSlots = 4;
inline constexpr int kNonAllocatingArenaHooksIssue = 3124;

export using CompactHookFn = void (*)(void* ctx) noexcept;
export using LayoutChangeHookFn =
    void (*)(void* ctx, std::uint64_t arena_id, std::uint64_t new_gen) noexcept;
export using RootRemapHookFn = void (*)(
    void* ctx, std::uint64_t arena_id, std::uint64_t new_gen,
    std::unordered_map<void*, void*> const& object_remap, std::size_t& out_stable_ref_total,
    std::size_t& out_stable_ref_fail_total, std::size_t& out_closure_capture_total,
    std::size_t& out_closure_capture_fail_total) noexcept;
// Issue #3370: known-roots hook (single inventory for live_compact(Moving)).
// The owning Evaluator binds a function that walks its known-root slot
// inventory (workspace_flat_ / workspace_pool_ / mutate-target / current
// flat+pool / WorkspaceTree / RootRemap stable+closure-capture / opaque_heap_
// aliases) and registers them for the next Moving window. Arena auto-arm
// refuses to call live_compact(Moving) without this hook (Soft fallback).
// C-style function pointer (no std::function); ctx is the Evaluator.
// Reuses the same fn / ctx + mutex pattern as CompactHook / LayoutChangeHook /
// RootRemapHook so the existing set_arena switch / clear path covers it.
export using KnownRootsHookFn = void (*)(void* ctx) noexcept;
// Issue #4386: after Moving relocate, rewrite Evaluator containers whose
// element addresses are not stable. Null hook is success (no containers).
export using UnstableRemapCommitFn = bool (*)(void* ctx, bool relocated) noexcept;
// Issue #4396: rewrite live opaque_heap_ / modules_ / closure flat·pool
// from THIS arena's inflight moved-old list. Called while the #3210
// canary mutex is still held, before unlock. Does not release the
// #4386 value-slot arm. Null hook is success (arenas with no Evaluator).
export using LiveContainerRewriteFn = bool (*)(void* ctx, void* arena) noexcept;

export struct CompactHook {
    CompactHookFn fn = nullptr;
    void* ctx = nullptr;
    [[nodiscard]] explicit operator bool() const noexcept { return fn != nullptr; }
    void operator()() const noexcept {
        if (fn)
            fn(ctx);
    }
    [[nodiscard]] friend bool operator==(const CompactHook& h, std::nullptr_t) noexcept {
        return h.fn == nullptr;
    }
    [[nodiscard]] friend bool operator!=(const CompactHook& h, std::nullptr_t) noexcept {
        return h.fn != nullptr;
    }
};

export struct LayoutChangeHook {
    LayoutChangeHookFn fn = nullptr;
    void* ctx = nullptr;
    [[nodiscard]] explicit operator bool() const noexcept { return fn != nullptr; }
    void operator()(std::uint64_t arena_id, std::uint64_t new_gen) const noexcept {
        if (fn)
            fn(ctx, arena_id, new_gen);
    }
    [[nodiscard]] friend bool operator==(const LayoutChangeHook& h, std::nullptr_t) noexcept {
        return h.fn == nullptr;
    }
    [[nodiscard]] friend bool operator!=(const LayoutChangeHook& h, std::nullptr_t) noexcept {
        return h.fn != nullptr;
    }
};

export struct RootRemapHook {
    RootRemapHookFn fn = nullptr;
    void* ctx = nullptr;
    [[nodiscard]] explicit operator bool() const noexcept { return fn != nullptr; }
    void operator()(std::uint64_t arena_id, std::uint64_t new_gen,
                    std::unordered_map<void*, void*> const& object_remap, std::size_t& sr,
                    std::size_t& sr_fail, std::size_t& cc, std::size_t& cc_fail) const noexcept {
        if (fn)
            fn(ctx, arena_id, new_gen, object_remap, sr, sr_fail, cc, cc_fail);
    }
    [[nodiscard]] friend bool operator==(const RootRemapHook& h, std::nullptr_t) noexcept {
        return h.fn == nullptr;
    }
    [[nodiscard]] friend bool operator!=(const RootRemapHook& h, std::nullptr_t) noexcept {
        return h.fn != nullptr;
    }
};

// Issue #3370: known-roots hook struct. Same fn / ctx + mutex pattern
// as CompactHook / LayoutChangeHook / RootRemapHook. Operator() copies
// the {fn, ctx} under lock then invokes outside the lock (same as
// invoke_root_remap_callback_ / invoke_layout_change_ pattern) so the
// lock window stays short.
export struct KnownRootsHook {
    KnownRootsHookFn fn = nullptr;
    void* ctx = nullptr;
    [[nodiscard]] explicit operator bool() const noexcept { return fn != nullptr; }
    void operator()() const noexcept {
        if (fn)
            fn(ctx);
    }
    [[nodiscard]] friend bool operator==(const KnownRootsHook& h, std::nullptr_t) noexcept {
        return h.fn == nullptr;
    }
    [[nodiscard]] friend bool operator!=(const KnownRootsHook& h, std::nullptr_t) noexcept {
        return h.fn != nullptr;
    }
};

// Issue #2089: optional layout-change callback hook. Fires on each
// successful live_compact that actually bumps the generation counter (i.e.
// saved_bytes > 0 || this_window_relocated > 0 — #3810) — never on soft-gated no-ops or on the
// initial zero-gen state. Default-wired to pin invalidate (already in-path
// via invalidate_all_pins_for_arena) — HotUpdate / Shape hooks can install
// their own observer here without assuming any pointer rewrite happened.
// Issue #3124: function-pointer form (no std::function).
using LiveCompactLayoutChangeCallback = LayoutChangeHookFn;

// Issue #2267 / #2294: RootRemapPass — non-pin root rewrite (stable-object
// slots + Closure capture cells) after Moving densify. Receives densify
// old→new object_remap + new_gen + out-params for per-call stats that
// live_compact writes into LiveCompactResult / ArenaStats. The pass lives
// in src/compiler/ (needs Evaluator / capture layout) with a type-erased
// entry to avoid core→compiler cycle (same pattern as PanicCheckpointHost
// / EnvFrameLifetimeHost). Out-params keep the typedef free of compiler types.
// Issue #3124: function-pointer form (ctx first; production ctx is unused).
using RootRemapCallback = RootRemapHookFn;

// Module-internal counter used by ASTArena constructors to mint stable per-arena
// ids. LifetimePin::invalidate_all_pins_for_arena(arena_id_) keys pin
// invalidation to the specific arena that bumped its generation, instead of
// over-invalidating pins tied to other arenas.
inline std::atomic<std::uint64_t> g_arena_id_counter{0};

export class ASTArena;
// Issue #4046: live arenas so native refuse can resolve a cell against
// every last_object_remap_ (one table per arena, not a second map).
namespace live_arena_remap_detail {
    inline void note(ASTArena* arena) noexcept;
    inline void unnote(ASTArena* arena) noexcept;
} // namespace live_arena_remap_detail

export class ASTArena {
public:
    // Default upstream is the system allocator. Tests can pass a
    // counting memory_resource to verify that destructors run
    // before resource_.release() (see Issue #1382 contract test).
    explicit ASTArena(std::size_t initial_size = 8uz * ::aura::scale::kOneK * ::aura::scale::kOneK,
                      std::pmr::memory_resource* upstream = std::pmr::new_delete_resource())
        : initial_size_(initial_size)
        , buffer_(initial_size)
        , resource_(buffer_.data(), buffer_.cap_, upstream)
        // Issue #2004: mint a stable per-arena id at construction so
        // LifetimePin::invalidate_all_pins_for_arena(arena_id_) keys pin
        // invalidation to THIS arena (not all arenas).
        , arena_id_(g_arena_id_counter.fetch_add(1, std::memory_order_relaxed) + 1)
        , generation_(0) {
        live_arena_remap_detail::note(this);
        // Issue #4242: refuse to hand a #3469 tombstone-keyed slot to a new
        // object (see SmallObjectPool::set_quarantine_pred).
        small_pool_.set_quarantine_pred(&ASTArena::remap_tombstone_quarantine_pred_, this);
    }

    // Issue #4242: quarantine predicate — true when candidate is still a
    // last_object_remap_ key. A recycled address a stale consumer can still
    // chase must never host a new tracked object (apply UAF). One
    // empty()-load fast path while the table is empty.
    [[nodiscard]] static bool remap_tombstone_quarantine_pred_(void* ctx,
                                                               void* candidate) noexcept {
        const auto* self = static_cast<const ASTArena*>(ctx);
        return !self->last_object_remap_.empty() && self->last_object_remap_.contains(candidate);
    }

    // Issue #4242: tombstone-keyed slots parked by the pool quarantine —
    // test/observability surface for the freelist-park arm.
    [[nodiscard]] std::size_t small_pool_quarantined_slot_count() const noexcept {
        return small_pool_.quarantined_slot_count();
    }

    // Issue #300 (P1) Phase 3: defrag request flag. Set by
    // (mutate :arena-request-defrag) primitive to signal that a defrag is
    // desired. The main thread or a fiber coordinator can then
    // decide when to actually run the defrag. Reset by the
    // primitive that observes it (or by defrag() itself when it
    // runs the requested work). Foundation for the full
    // stop-the-world coordination that the pool-backed defrag
    // path will require.
    //
    // The flag is read by the safepoint check on every allocation
    // (when the fiber subsystem has registered a safepoint check
    // function). See gc_hooks.h for the safepoint protocol.
    //
    // Thread-safe: std::atomic<bool> with relaxed ordering for the
    // request / clear, acquire-release for the read in the
    // safepoint check (so the fiber sees the most recent flag
    // state across threads).
    // Issue #1390 + #1397: request_defrag() returns whether THIS
    // call transitioned the defrag_requested flag from false to
    // true (newly_set semantics, atomic compare_exchange_strong).
    // Returns true on the call that actually set the flag; every
    // subsequent call returns false until either (arena:defrag)
    // resets the flag via clear_defrag_request() (cycle reset)
    // or the operator manually clears it.
    //
    // Side effects:
    //   - Sets the defrag_requested flag to true (idempotent — a
    //     subsequent call while the flag is already set still
    //     leaves it true; only the return value changes).
    //   - Emits a one-shot stderr warning the first time it's
    //     called with no safepoint registered. See
    //     warn_no_safepoint_once() below. The warning fires
    //     once per process regardless of how many calls happen
    //     afterward — it's a misconfiguration signal, not a
    //     per-call nag.
    //
    // To check safepoint registration status independently of
    // the request's newly-set state, use
    // ASTArena::safepoint_registered() (returns the static
    // registration check) or call `(arena:safepoint-registered?)`
    // from Aura. The CAS return value here is specifically the
    // transition signal — use it to decide whether to clear the
    // flag via `(arena:defrag)` or to keep it for later.
    [[nodiscard]] bool request_defrag() noexcept {
        // Issue #1397: atomic compare-exchange so the return value
        // distinguishes "newly set this call" from "already set by
        // a prior call". test_issue_300 AC5 encodes this semantics:
        // the first (mutate :arena-request-defrag) returns #t, every
        // subsequent call (regardless of whether defrag has run
        // and reset the flag via clear_defrag_request()) observes
        // the already-true state and returns #f. Returning the
        // `registered` state alone (the prior behavior) conflated
        // two distinct concerns — whether a safepoint is wired up
        // vs whether this call actually transitioned the flag.
        // Atomic CAS preserves the always-set side effect (the flag
        // is true after call returns regardless of who won the
        // race) while letting callers distinguish first-call from
        // duplicate-call. The "no safepoint" warning continues to
        // fire only on the first call per process (one-shot via
        // warn_no_safepoint_once()).
        bool expected = false;
        const bool newly_set = defrag_requested_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel, std::memory_order_relaxed);
        if (!aura::gc_hooks::safepoint_registered()) {
            warn_no_safepoint_once();
        }
        return newly_set;
    }
    [[nodiscard]] bool safepoint_registered() const noexcept {
        return aura::gc_hooks::safepoint_registered();
    }
    [[nodiscard]] bool defrag_requested() const noexcept {
        return defrag_requested_.load(std::memory_order_acquire);
    }
    void clear_defrag_request() noexcept {
        defrag_requested_.store(false, std::memory_order_release);
    }

    // Issue #685 / #1666 / #3124: optional hook after compact()/defrag()
    // (ShapeProfiler invalidate, Evaluator re_pin). fn==nullptr clears
    // every slot. Otherwise installs into the first empty slot (or is a
    // no-op if fn+ctx is already present). Full table replaces slot 0.
    // Production listeners install independently — no take+chain, no heap.
    void set_on_compact_hook(CompactHookFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(hook_mtx_);
        if (!fn) {
            for (auto& slot : on_compact_hooks_) {
                slot.fn = nullptr;
                slot.ctx = nullptr;
            }
            return;
        }
        for (auto& slot : on_compact_hooks_) {
            if (slot.fn == fn && slot.ctx == ctx)
                return;
        }
        for (auto& slot : on_compact_hooks_) {
            if (slot.fn == nullptr) {
                slot.fn = fn;
                slot.ctx = ctx;
                return;
            }
        }
        on_compact_hooks_[0].fn = fn;
        on_compact_hooks_[0].ctx = ctx;
    }
    // Move out the last occupied slot (leaves that slot empty).
    [[nodiscard]] CompactHook take_on_compact_hook() noexcept {
        std::scoped_lock<std::mutex> lock(hook_mtx_);
        for (std::size_t i = kArenaCompactHookSlots; i-- > 0;) {
            if (on_compact_hooks_[i].fn != nullptr) {
                CompactHook out = on_compact_hooks_[i];
                on_compact_hooks_[i].fn = nullptr;
                on_compact_hooks_[i].ctx = nullptr;
                return out;
            }
        }
        return {};
    }
    [[nodiscard]] bool has_on_compact_hook() const noexcept {
        // Issue #2383 / #2382: observe under hook_mtx_ — same lock pattern as
        // has_on_layout_change / has_root_remap_callback (set/take/invoke copy).
        std::scoped_lock<std::mutex> lock(hook_mtx_);
        for (const auto& slot : on_compact_hooks_) {
            if (slot.fn != nullptr)
                return true;
        }
        return false;
    }

    // Issue #2089 / #3124: optional layout-change callback. Fires exactly when
    // live_compact(Soft|Force) actually bumps the generation counter
    // (saved_bytes > 0 || this_window_relocated > 0 — #3810) — NEVER on soft-gated
    // no-ops or on the initial zero-gen state. Allows HotUpdate / Shape / Fiber
    // hooks to react to layout shifts without assuming any pointer
    // rewrite happened (live_compact Soft/Force is non-moving — see
    // LiveCompactResult::moved_live_objects and the module-level
    // contract comment). Default null; callers opt in via this setter.
    // Concurrent set/take is serialized via on_layout_change_mtx_; the
    // invoke path copies fn/ctx under the lock and fires outside
    // it so re-entrant set calls from inside the callback do not
    // deadlock (same pattern as #1989's on_compact_hook_).
    void set_on_layout_change(LayoutChangeHookFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(on_layout_change_mtx_);
        on_layout_change_.fn = fn;
        on_layout_change_.ctx = ctx;
    }
    // Move out the current callback (leaves arena with no callback).
    [[nodiscard]] LayoutChangeHook take_on_layout_change() noexcept {
        std::scoped_lock<std::mutex> lock(on_layout_change_mtx_);
        LayoutChangeHook out = on_layout_change_;
        on_layout_change_.fn = nullptr;
        on_layout_change_.ctx = nullptr;
        return out;
    }
    [[nodiscard]] bool has_on_layout_change() const noexcept {
        std::scoped_lock<std::mutex> lock(on_layout_change_mtx_);
        return on_layout_change_.fn != nullptr;
    }
    // Issue #2267 / #3124: RootRemapPass install + invoke. The compiler
    // installs a function-pointer that scans StableNodeRef live set +
    // Closure capture cells and rewrites them via the old→new object_remap.
    // Concurrent set/take is serialized via root_remap_mtx_.
    void set_root_remap_callback(RootRemapHookFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(root_remap_mtx_);
        root_remap_.fn = fn;
        root_remap_.ctx = ctx;
    }
    [[nodiscard]] RootRemapHook take_root_remap_callback() noexcept {
        std::scoped_lock<std::mutex> lock(root_remap_mtx_);
        RootRemapHook out = root_remap_;
        root_remap_.fn = nullptr;
        root_remap_.ctx = nullptr;
        return out;
    }
    [[nodiscard]] bool has_root_remap_callback() const noexcept {
        std::scoped_lock<std::mutex> lock(root_remap_mtx_);
        return root_remap_.fn != nullptr;
    }

    // Issue #3370: known-roots hook (single inventory for
    // live_compact(Moving)). Same {fn, ctx} + mutex + setter pattern as
    // set_root_remap_callback / set_on_compact_hook. The owning Evaluator
    // binds this once on set_arena (when the owning relationship is
    // established) and the hook walks its known-root slot inventory
    // (workspace_flat_ / workspace_pool_ / mutate-target / current
    // flat+pool / WorkspaceTree / RootRemap stable+closure-capture /
    // opaque_heap_ aliases) so the next live_compact(Moving) can
    // safely relocate. Arena auto-arm refuses to call live_compact(Moving)
    // when this hook is null (Soft fallback) — see maybe_auto_compact_on_alloc.
    void set_known_roots_hook(KnownRootsHookFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(known_roots_mtx_);
        known_roots_hook_.fn = fn;
        known_roots_hook_.ctx = ctx;
    }
    [[nodiscard]] KnownRootsHook take_known_roots_hook() noexcept {
        std::scoped_lock<std::mutex> lock(known_roots_mtx_);
        KnownRootsHook out = known_roots_hook_;
        known_roots_hook_.fn = nullptr;
        known_roots_hook_.ctx = nullptr;
        return out;
    }
    [[nodiscard]] bool has_known_roots_hook() const noexcept {
        std::scoped_lock<std::mutex> lock(known_roots_mtx_);
        return known_roots_hook_.fn != nullptr;
    }
    // Issue #3370: copy the hook under lock then invoke outside the lock
    // (same pattern as invoke_root_remap_callback_ / invoke_layout_change_).
    // Quiet-path: hook null → no-op, single atomic load + branch.
    void invoke_known_roots_hook() noexcept {
        KnownRootsHook copy;
        {
            std::scoped_lock<std::mutex> lock(known_roots_mtx_);
            if (!known_roots_hook_.fn)
                return;
            copy = known_roots_hook_;
        }
        copy();
    }

    // Issue #4386: post-relocate container rewrite. Copied under the mutex
    // and invoked outside it. No hook → true (module arenas).
    void set_unstable_remap_commit_hook(UnstableRemapCommitFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(unstable_remap_commit_mtx_);
        unstable_remap_commit_fn_ = fn;
        unstable_remap_commit_ctx_ = ctx;
    }
    [[nodiscard]] bool has_unstable_remap_commit_hook() const noexcept {
        std::scoped_lock<std::mutex> lock(unstable_remap_commit_mtx_);
        return unstable_remap_commit_fn_ != nullptr;
    }
    [[nodiscard]] bool invoke_unstable_remap_commit(bool relocated) noexcept {
        UnstableRemapCommitFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::scoped_lock<std::mutex> lock(unstable_remap_commit_mtx_);
            fn = unstable_remap_commit_fn_;
            ctx = unstable_remap_commit_ctx_;
        }
        if (!fn)
            return true;
        return fn(ctx, relocated);
    }

    // Issue #4396: same mutex as the commit hook. Copied under the lock,
    // invoked outside it. Issue #4662: Null → fail-closed on move. The only
    // caller gates on objects_moved > 0, so a hookless Moving window that
    // moved objects reports an incomplete remap (pin contract not held)
    // instead of an unverifiable green: with no hook, the Evaluator-side
    // opaque_heap_ / modules_ / closure flat+pool were not rewritten.
    void set_live_container_rewrite_hook(LiveContainerRewriteFn fn, void* ctx = nullptr) noexcept {
        std::scoped_lock<std::mutex> lock(unstable_remap_commit_mtx_);
        live_container_rewrite_fn_ = fn;
        live_container_rewrite_ctx_ = ctx;
    }
    [[nodiscard]] bool invoke_live_container_rewrite() noexcept {
        LiveContainerRewriteFn fn = nullptr;
        void* ctx = nullptr;
        {
            std::scoped_lock<std::mutex> lock(unstable_remap_commit_mtx_);
            fn = live_container_rewrite_fn_;
            ctx = live_container_rewrite_ctx_;
        }
        // Issue #4662: fail closed. No hook means the live containers
        // outside this arena (opaque_heap_ / modules_ / closure flat+pool)
        // were not rewritten, so a window that moved objects must not
        // report rewrite success — the caller marks the remap incomplete.
        if (!fn)
            return false;
        return fn(ctx, this);
    }

    // Issue #2775: register an external pointer that the caller holds and
    // wants declared for the next live_compact(Moving) densify. Single-
    // pointer overload. Bumps g_moving_external_root_prep_register_total
    // exactly once per unique pointer (set semantics; duplicate register
    // is a no-op for the counter). The per-arena set is cleared at the
    // start of each live_compact(Moving) work (consumed for that window)
    // and never cleared by Soft / Force / blocked-Moving calls — caller
    // must re-register for each Moving window they want covered.
    // No-op when p == nullptr (callers may pass nullptr from nullable
    // external captures; those don't need densify coverage).
    // Issue #3017: value-only prep is observability only, not safe cover.
    // Callers that must survive Moving need LifetimePin or
    // register_external_root_slot_for_densify (or GENERAL_OBJECT_PIN_EXEMPT).
    void register_external_root_for_densify(void* p) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (p == nullptr)
            return;
        const bool inserted = external_roots_for_densify_.insert(p).second;
        if (inserted)
            g_moving_external_root_prep_register_total.fetch_add(1, std::memory_order_relaxed);
    }

    // Batch span overload — bumps counter by count of newly-inserted
    // pointers (set dedup). nullptr entries are skipped (mirrors the
    // single-pointer overload contract). Span may be empty (no-op).
    void register_external_root_for_densify(std::span<void* const> ptrs) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        for (void* p : ptrs) {
            if (p == nullptr)
                continue;
            const bool inserted = external_roots_for_densify_.insert(p).second;
            if (inserted)
                g_moving_external_root_prep_register_total.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Read-only accessor for caller-side observability (tests, Agent
    // dashboards, soft pre-Moving introspection).
    [[nodiscard]] std::size_t external_roots_for_densify_count() const noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        return external_roots_for_densify_.size();
    }

    // Slot vector (void**), not the value set. Issue #4070: a stack
    // address must not still be here after the frame that registered
    // it has returned.
    [[nodiscard]] std::size_t external_root_slots_for_densify_count() const noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        return external_root_slots_for_densify_.size();
    }

    // Explicit clear (also called automatically at the end of each
    // live_compact(Moving) work after slot rewrite — see live_compact()).
    // Exposed for callers that want to reset prep state without running a
    // Moving densify (e.g. test teardown, error recovery after caller knows
    // the next Moving won't happen on this arena).
    void clear_external_roots_for_densify() noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        external_roots_for_densify_.clear();
        external_root_slot_set_for_densify_.clear();
        external_root_slots_for_densify_.clear();
    }

    // Issue #2971 / #3053: live auto-wired intermediate creates under
    // required (create / try_allocate / allocate_checked via
    // allocate_raw_impl). Soft / unset leaves this 0. Tests + Agent
    // soak use this to prove zero residual unpinned intermediates after
    // a blocked densify (objects still live, just not moved).
    [[nodiscard]] std::size_t intermediate_create_auto_wire_count() const noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        return intermediate_creates_.size();
    }

    // Issue #2971: EXEMPT a previously auto-wired create (stable-handle /
    // RootRemap-registered / hot-path-bypass). Removes it from the
    // pre-move inventory so densify is not blocked by this pointer.
    void mark_intermediate_create_exempt(void* p) noexcept {
        if (!p)
            return;
        erase_intermediate_create_(p);
        ++aura::core::lifetime::g_lifetime_pin_stats.general_object_pin_exempt_total;
    }

    // Issue #2837 / #3781: register a *slot* (void**) holding a pointer that
    // may reference a densify-tracked object. After live_compact(Moving)
    // relocates tracked objects, *slot is rewritten to the new address
    // when *slot is a key in this_window_remap (this-window pairs only;
    // #3469 tombstones stay resolve/refuse-only). Also value-registers
    // *slot via #2775 prep set (observability + stale detection).
    // No-op when slot == nullptr or *slot == nullptr.
    void register_external_root_slot_for_densify(void** slot) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (slot == nullptr || *slot == nullptr)
            return;
        // Issue #4737: membership-dedupe the slot list. Every mutation
        // boundary re-registers the whole known-root inventory (closure
        // flat/pool slots, live EnvFrame pool slots, workspace covers), so
        // without a membership test the vector grew by that inventory on
        // every boundary — and the per-commit forget of the (few) value
        // slots then walked the ever-longer list with std::erase. That made
        // ast:snapshot / ast:restore / mutate:rebind cost grow linearly with
        // the number of mutating calls made from a closure frame. The
        // value-side companion (external_roots_for_densify_) has always been
        // a set; the slot side is deduped the same way now (#3017).
        if (!external_root_slot_set_for_densify_.insert(slot).second)
            return;
        external_root_slots_for_densify_.push_back(slot);
        register_external_root_for_densify(*slot);
    }

    // Issue #6094 (P1): batch slot registration with upfront hash/vector reserve
    // to eliminate repeated rehash + malloc/free spikes during Moving densify.
    void register_external_root_slot_for_densify(std::span<void** const> slots) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (slots.empty())
            return;
        const std::size_t slot_count = slots.size();
        external_root_slot_set_for_densify_.reserve(external_root_slot_set_for_densify_.size() +
                                                    slot_count);
        external_root_slots_for_densify_.reserve(external_root_slots_for_densify_.size() +
                                                 slot_count);
        external_roots_for_densify_.reserve(external_roots_for_densify_.size() + slot_count);
        for (void** slot : slots) {
            if (slot == nullptr || *slot == nullptr)
                continue;
            if (!external_root_slot_set_for_densify_.insert(slot).second)
                continue;
            external_root_slots_for_densify_.push_back(slot);
            register_external_root_for_densify(*slot);
        }
    }

    // Issue #4386: drop a void** from the slot list only. The value stays in
    // external_roots_for_densify_ (observability). Used when a stable
    // value-slot vector is about to be cleared while other arenas may still
    // hold the address.
    void forget_external_root_slot_for_densify(void** slot) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (slot == nullptr)
            return;
        external_root_slot_set_for_densify_.erase(slot);
        std::erase(external_root_slots_for_densify_, slot);
    }

    // Issue #4915: batch form of the forget above. One linear pass over the
    // slot list for the whole batch. The per-slot form walked the full list
    // once per forgotten slot (closure count x registered slots per densify
    // commit), so mutate:rebind under force-soa grew superlinearly with the
    // number of closures/frames allocated between rebinds.
    void forget_external_root_slots_for_densify(const std::unordered_set<void**>& slots) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (slots.empty() || external_root_slots_for_densify_.empty())
            return;
        std::erase_if(external_root_slots_for_densify_, [&](void** s) {
            if (!slots.contains(s))
                return false;
            external_root_slot_set_for_densify_.erase(s);
            return true;
        });
    }

    // Issue #3055 / #3781: observe-only live pointer for the post-Moving
    // stale scan. Not a slot (no rewrite) and not cover (#3017). After
    // objects_moved>0, if `p` is still a this-window densify-old key the
    // window fail-closes. Soft / no-move never walks this list.
    void note_post_moving_live_ptr_canary(void* p) noexcept {
        if (!p)
            return;
        post_moving_live_canaries_.push_back(p);
    }

    // Issue #3210: drain the process-wide temporary live-ptr inventory
    // into this arena's observe-only canary list. Empty inventory /
    // Soft callers: one atomic load, no vector. Not a slot rewrite
    // (no cover #3017); stay on LifetimePin SSOT + existing canary list.
    void note_temporary_moving_live_canaries() noexcept {
        auto& inv = moving_temp_canary_detail::g_inventory;
        if (inv.live.load(std::memory_order_acquire) == 0)
            return;
        std::vector<void*> temps;
        if (snapshot_temporary_moving_live_ptrs(temps) == 0)
            return;
        for (void* p : temps)
            note_post_moving_live_ptr_canary(p); // observe-only; LifetimePin SSOT unchanged
    }

    // Issue #4066: under the #3210 inventory mutex, rewrite p through this
    // arena's last_object_remap_ and note that address before releasing.
    // Densify holds the same mutex from the live==0 re-check through
    // recycle, so a peer either notes the pre-move address (the window
    // then soft-gates and does not relocate) or blocks until the new
    // address is published and notes that. LifetimePin stays the pin table.
    // Soft / Off / !moving_compact_enabled: no lock, no note, *noted stays
    // false. noted may be nullptr.
    void* bind_temporary_moving_live_ptr(void* p, bool* noted) noexcept {
        if (noted)
            *noted = false;
        if (!p || !moving_compact_enabled())
            return p;
        auto& inv = moving_temp_canary_detail::g_inventory;
        const bool watch =
            g_moving_canary_before_recycle_hook.load(std::memory_order_relaxed) != nullptr;
        if (watch)
            g_moving_canary_lock_waiters.fetch_add(1, std::memory_order_acq_rel);
        std::scoped_lock<std::mutex> lock(inv.mtx);
        if (watch)
            g_moving_canary_lock_waiters.fetch_sub(1, std::memory_order_acq_rel);
        // Issue #4242: guarded chase (live-key / dead-destination refusals).
        if (void* neu = resolve_object_remap_for_bind(p))
            p = neu;
        inv.ptrs.push_back(p);
        inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
        aura::core::densify_consistency::g_moving_temporary_canary_noted_total.fetch_add(
            1, std::memory_order_relaxed);
        if (noted)
            *noted = true;
        return p;
    }

    // Issue #5520: one inventory lock for a closure's flat + pool. Same
    // #4066 resolve+note contract as the single-pointer form.
    void bind_temporary_moving_live_ptr2(void* a, void* b, void** out_a, bool* noted_a,
                                         void** out_b, bool* noted_b) noexcept {
        if (out_a)
            *out_a = a;
        if (out_b)
            *out_b = b;
        if (noted_a)
            *noted_a = false;
        if (noted_b)
            *noted_b = false;
        if ((!a && !b) || !moving_compact_enabled())
            return;
        auto& inv = moving_temp_canary_detail::g_inventory;
        const bool watch =
            g_moving_canary_before_recycle_hook.load(std::memory_order_relaxed) != nullptr;
        if (watch)
            g_moving_canary_lock_waiters.fetch_add(1, std::memory_order_acq_rel);
        std::scoped_lock<std::mutex> lock(inv.mtx);
        if (watch)
            g_moving_canary_lock_waiters.fetch_sub(1, std::memory_order_acq_rel);
        std::uint32_t noted = 0;
        if (a != nullptr) {
            if (void* neu = resolve_object_remap_for_bind(a))
                a = neu;
            inv.ptrs.push_back(a);
            ++noted;
            if (noted_a)
                *noted_a = true;
            if (out_a)
                *out_a = a;
        }
        if (b != nullptr) {
            if (void* neu = resolve_object_remap_for_bind(b))
                b = neu;
            inv.ptrs.push_back(b);
            ++noted;
            if (noted_b)
                *noted_b = true;
            if (out_b)
                *out_b = b;
        }
        inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
        aura::core::densify_consistency::g_moving_temporary_canary_noted_total.fetch_add(
            noted, std::memory_order_relaxed);
    }

    // Issue #1546 / #1481: optional resource-quota owner for allocate_raw.
    // When set, allocate_raw consults allow_fn(owner, size) before
    // allocating; false → return nullptr (no allocation). Orphan arenas
    // (owner unset) keep the unlimited path. Callback is C-style so
    // aura.core.arena never imports the compiler Evaluator module.
    // allow_fn returns true if the allocation is permitted.
    //
    // Issue #1663: owner + allow_fn are a dual-word critical section —
    // concurrent set/clear vs allocate_raw must not observe a torn pair
    // (owner set, fn null → silent quota bypass). Updates take
    // unique_lock; allocate holds shared_lock across the allow_fn call
    // so ~Evaluator cannot clear+destroy owner mid-callback (UAF).
    // allow_fn must not re-enter set/clear_arena_owner (would deadlock).
    using ArenaQuotaAllowFn = bool (*)(void* owner, std::size_t size) noexcept;
    void set_arena_owner(void* owner, ArenaQuotaAllowFn allow_fn) noexcept {
        std::unique_lock lock(owner_mtx_);
        arena_owner_ = owner;
        quota_allow_fn_ = allow_fn;
        // Publish only after both words are written. An alloc that loads
        // false still sees "no quota", which matches a not-yet-published pair.
        has_quota_.store(owner != nullptr && allow_fn != nullptr, std::memory_order_release);
    }
    void clear_arena_owner() noexcept {
        std::unique_lock lock(owner_mtx_);
        arena_owner_ = nullptr;
        quota_allow_fn_ = nullptr;
        has_quota_.store(false, std::memory_order_release);
    }
    [[nodiscard]] void* arena_owner() const noexcept {
        std::shared_lock lock(owner_mtx_);
        return arena_owner_;
    }
    [[nodiscard]] bool has_arena_owner() const noexcept {
        if (!has_quota_.load(std::memory_order_acquire))
            return false;
        std::shared_lock lock(owner_mtx_);
        return arena_owner_ != nullptr && quota_allow_fn_ != nullptr;
    }
    // Issue #1663 test/observability seam: under one lock, owner and
    // allow_fn are both non-null or both null (no torn half-state).
    [[nodiscard]] bool owner_pair_consistent() const noexcept {
        std::shared_lock lock(owner_mtx_);
        return (arena_owner_ != nullptr) == (quota_allow_fn_ != nullptr);
    }

    ASTArena(const ASTArena&) = delete;
    ASTArena& operator=(const ASTArena&) = delete;
    ASTArena(ASTArena&&) = delete;
    ASTArena& operator=(ASTArena&&) = delete;
    ~ASTArena() {
        live_arena_remap_detail::unnote(this);
        // Issue #2382 / #3124: clear installed hooks under their mutexes
        // BEFORE run_destructors() / member teardown. Concurrent invoke_*_
        // paths copy fn/ctx under the same locks and early-return when
        // empty, so they never call into a destroyed Evaluator / Service.
        // Lock release is a release barrier for observers of the cleared
        // slots. Contract: callers should not destroy an arena mid-live_compact.
        {
            std::scoped_lock<std::mutex> lock(hook_mtx_);
            for (auto& slot : on_compact_hooks_) {
                slot.fn = nullptr;
                slot.ctx = nullptr;
            }
        }
        {
            std::scoped_lock<std::mutex> lock(on_layout_change_mtx_);
            on_layout_change_.fn = nullptr;
            on_layout_change_.ctx = nullptr;
        }
        {
            std::scoped_lock<std::mutex> lock(root_remap_mtx_);
            root_remap_.fn = nullptr;
            root_remap_.ctx = nullptr;
        }
        // Call all registered destructors in reverse construction
        // order so each T's owned resources (pmr vector fallback
        // chunks, heap-allocated children) are released BEFORE the
        // arena's underlying bytes are freed.
        run_destructors();
    }

    // Allocate and construct an object of type T. The arena records
    // a type-erased destructor thunk so reset() and ~ASTArena can
    // destroy the object properly even though placement-new was used
    // on raw bytes.
    //
    // Phase C3: `requires std::constructible_from<T, Args...>` locks
    // the contract — T must be constructible from the supplied args
    // (otherwise placement-new is undefined). Zero runtime cost.
    template <typename T, typename... Args>
        requires std::constructible_from<T, Args...>
    [[nodiscard]] T* create(Args&&... args) pre(sizeof(T) > 0)
        pre(alignof(T) > 0 && (alignof(T) & (alignof(T) - 1)) == 0) {
        void* raw = allocate_raw(sizeof(T), alignof(T));
        // Issue #1546: quota reject → nullptr (no construct).
        if (!raw)
            return nullptr;
        {
            std::scoped_lock<std::mutex> lock(stats_mu_);
            ++stats_.allocation_count;
        }
        auto* result = std::construct_at(static_cast<T*>(raw), std::forward<Args>(args)...);
        // Issue #2166: record size/align for opt-in Moving densify remap.
        // Issue #3456: index ptr→slot so destroy is O(1) not O(live).
        note_dtor_entry_(result, +[](void* p) { static_cast<T*>(p)->~T(); }, sizeof(T), alignof(T));
        // Issue #2971 / #3053: auto-wire happens in allocate_raw_impl
        // (create / try_allocate / allocate_checked share that path).
        // Issue #3326: default cover is both-null (Soft/compat).
        // Issue #3420: production required refuses both-null at
        // allocate_raw_impl (nullptr, uncovered metric, no live object).
        return result;
    }

    // Issue #3326 / #3420: cover-aware create. Pass a real void** slot
    // (rewritten by densify) or an EXEMPT cover_reason for true
    // non-surviving temps. Default create<T> stays both-null for
    // Soft/compat. Production required refuses both-null at
    // allocate_raw_impl. After construct, *slot is written so
    // register_external_root_slot_for_densify sees a live pointer.
    template <typename T, typename... Args>
        requires std::constructible_from<T, Args...>
    [[nodiscard]] T* create_with_cover(void** cover_slot, const char* cover_reason, Args&&... args)
        pre(sizeof(T) > 0) pre(alignof(T) > 0 && (alignof(T) & (alignof(T) - 1)) == 0) {
        void* raw = allocate_raw(sizeof(T), alignof(T), cover_slot, cover_reason);
        if (!raw)
            return nullptr;
        {
            std::scoped_lock<std::mutex> lock(stats_mu_);
            ++stats_.allocation_count;
        }
        auto* result = std::construct_at(static_cast<T*>(raw), std::forward<Args>(args)...);
        note_dtor_entry_(result, +[](void* p) { static_cast<T*>(p)->~T(); }, sizeof(T), alignof(T));
        if (cover_slot != nullptr) {
            *cover_slot = result;
            if (aura::core::lifetime::general_object_pin_required_active() &&
                !aura::core::arena_policy::in_render_hotpath())
                register_external_root_slot_for_densify(cover_slot);
        }
        return result;
    }

    // Destroy a single object: call its destructor AND unregister the
    // entry so the bulk-dtor pass at reset/~ASTArena doesn't double-
    // destroy. If `ptr` wasn't tracked (caller's responsibility) the
    // dtor still runs as a best-effort fallback.
    //
    // Phase C3: `requires std::is_nothrow_destructible_v<T>` — the
    // arena invokes destructors during reset() which propagates
    // through fiber / COW chains. A throwing destructor would
    // abort the process; constraining to nothrow-destructible makes
    // that contract explicit at compile time. Zero runtime cost.
    template <typename T>
        requires std::is_nothrow_destructible_v<T>
    void destroy(T* ptr) {
        // Issue #1519: nullptr is a documented no-op (safe for Guard cleanup).
        if (!ptr)
            return;
        AURA_HOT_RECORD(); // Issue #2142
        // Issue #3456: ptr→slot index (happy path). Linear begin() walk
        // only on miss (stale index / untracked).
        if (auto idx_it = dtor_index_.find(ptr); idx_it != dtor_index_.end()) {
            const std::size_t i = idx_it->second;
            if (i < dtors_.size() && dtors_[i].ptr == ptr) {
                ptr->~T();
                swap_remove_dtor_at_(i);
                (void)small_pool_.recycle(ptr, sizeof(T));
                erase_intermediate_create_(ptr);
                return;
            }
        }
        for (std::size_t i = 0; i < dtors_.size(); ++i) {
            if (dtors_[i].ptr != ptr)
                continue;
            ptr->~T();
            swap_remove_dtor_at_(i);
            (void)small_pool_.recycle(ptr, sizeof(T));
            erase_intermediate_create_(ptr);
            return;
        }
        // Not tracked (e.g. allocated by an upstream helper, or
        // ownership already moved). Best-effort dtor call.
        ptr->~T();
        (void)small_pool_.recycle(ptr, sizeof(T));
        erase_intermediate_create_(ptr);
    }

    // Release all allocated memory in one shot. Destructors run in
    // reverse construction order, then the underlying pmr buffer is
    // released (which frees in-buffer allocations) and the small-
    // object pool bump pointers are reset.
    void reset() post(used() == 0) post(stats_.allocation_count == 0) {
        run_destructors();
        small_pool_.reset();
        resource_.release();
        used_bytes_.store(0, std::memory_order_relaxed);
        {
            std::scoped_lock<std::mutex> lock(stats_mu_);
            stats_.used = 0;
            stats_.allocation_count = 0;
            stats_.wasted = 0;
        }
        last_object_remap_.clear(); // Issue #2166
    }

    // Get a pmr-compatible allocator for std::pmr containers
    [[nodiscard]] std::pmr::polymorphic_allocator<std::byte> allocator() noexcept {
        return {&resource_};
    }

    // Snapshot of current memory statistics
    [[nodiscard]] ArenaStats stats() const noexcept {
        // Serialize POD accounting snapshot vs compact/alloc bumps of stats_
        // (used_bytes_ is atomic and overlaid below). Fiber-transition probes
        // call stats() while another fiber may compact the same arena.
        ArenaStats s;
        {
            std::scoped_lock<std::mutex> lock(stats_mu_);
            s = stats_;
        }
        s.capacity = buffer_.size() + small_pool_.capacity();
        s.used = used_bytes_.load(std::memory_order_relaxed) + small_pool_.allocated();
        s.peak_used = std::max(s.peak_used, s.used);
        // Issue #2381: concurrent-safe counters live as atomics; snapshot here.
        s.shape_inval_on_compact = shape_inval_on_compact_.load(std::memory_order_relaxed);
        s.root_remap_stable_ref_total =
            root_remap_stable_ref_total_.load(std::memory_order_relaxed);
        s.root_remap_stable_ref_fail_total =
            root_remap_stable_ref_fail_total_.load(std::memory_order_relaxed);
        s.root_remap_closure_capture_total =
            root_remap_closure_capture_total_.load(std::memory_order_relaxed);
        s.root_remap_closure_capture_fail_total =
            root_remap_closure_capture_fail_total_.load(std::memory_order_relaxed);
        return s;
    }

    // Issue #2381: stress-only path — invoke installed compact hook + bump
    // shape_inval_on_compact without buffer mutation. Used by concurrent
    // TSAN tests (N-thread hook stress); production uses compact()/live_compact().
    void invoke_on_compact_hook_for_test() noexcept { invoke_compact_hook_(); }

    // Bytes consumed so far
    [[nodiscard]] std::size_t used() const noexcept {
        return used_bytes_.load(std::memory_order_relaxed) + small_pool_.allocated();
    }

    // Total buffer capacity
    [[nodiscard]] std::size_t capacity() const noexcept {
        return buffer_.size() + small_pool_.capacity();
    }

    // Issue #5636: bytes of this arena's slabs that are resident. The
    // logical size() drops to 1024 on an empty compact, and cap_ stays
    // mapped, but untouched operator-new pages are not RSS. Snapshot
    // only — not called from allocate_checked.
    [[nodiscard]] std::size_t resident_bytes() const {
        const auto pages = [](const void* ptr, std::size_t span) noexcept -> std::size_t {
#if defined(__linux__)
            if (ptr == nullptr || span == 0)
                return 0;
            long psz = ::sysconf(_SC_PAGESIZE);
            if (psz <= 0)
                psz = ::aura::scale::kFourK;
            const auto page = static_cast<std::size_t>(psz);
            const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
            const auto base = addr & ~(static_cast<std::uintptr_t>(page) - 1);
            const auto end =
                (addr + static_cast<std::uintptr_t>(span) + static_cast<std::uintptr_t>(page) - 1) &
                ~(static_cast<std::uintptr_t>(page) - 1);
            const auto bytes = static_cast<std::size_t>(end - base);
            const auto page_count = bytes / page;
            if (page_count == 0 || page_count > (8uz << 20u))
                return 0;
            std::vector<unsigned char> vec(page_count);
            if (::mincore(reinterpret_cast<void*>(base), bytes, vec.data()) != 0)
                return 0;
            std::size_t hit = 0;
            for (unsigned char byte : vec)
                if ((static_cast<unsigned>(byte) & 1u) != 0)
                    ++hit;
            return hit * page;
#else
            (void)ptr;
            (void)span;
            return 0;
#endif
        };
        return pages(buffer_.data(), buffer_.cap_) +
               pages(small_pool_.slab_data(), small_pool_.slab_bytes());
    }

    [[nodiscard]] std::size_t virtual_slab_bytes() const noexcept {
        return buffer_.cap_ + small_pool_.slab_bytes();
    }

    // Issue #1621: SmallObjectPool utilization for smart auto-compact policy.
    [[nodiscard]] double small_pool_utilization() const noexcept {
        return small_pool_.utilization();
    }

    // Issue #187 (P0): estimate how many bytes could be reclaimed
    // by a compaction. This is a cheap, side-effect-free check that
    // callers (auto-compact trigger, observability) can use to decide
    // whether a full compact() is worth the cost.
    //
    // The current implementation reports the gap between used bytes
    // and total buffer capacity (i.e. unused capacity). This is the
    // upper bound on what a buffer-shrinking compact could save.
    // For a full live-object-moving compact, savings would be less
    // (depends on actual fragmentation), but that variant isn't
    // implemented yet — see `compact()` below for the conservative
    // buffer-shrinking variant.
    [[nodiscard]] std::size_t compact_estimate() const noexcept {
        std::size_t cap = buffer_.size();
        std::size_t u = used_bytes_.load(std::memory_order_relaxed);
        return cap > u ? cap - u : 0;
    }

    // Issue #187 (P0): conservative compact() that shrinks the
    // underlying pmr buffer to the smallest size that still holds
    // the live allocations. This is NOT a full live-object-moving
    // defragmentation pass — that would require either:
    //   (a) moving live objects in-place and patching all pointers
    //       (unsupported: arena objects are referenced by raw
    //        pointers from outside, e.g. closures_ cl_flat), or
    //   (b) a stop-the-world mark phase that identifies dead
    //       objects and compacts only those (would need a GC
    //       integration; tracked as a separate follow-up).
    //
    // What this does: grow-shrink the buffer to the used-size +
    // safety margin so the unused tail can be reclaimed by
    // std::vector<std::byte>'s allocator. Safe because the pmr
    // resource's existing in-buffer allocations are preserved
    // (monotonic_buffer_resource::release() doesn't free in-buffer
    // memory; we replace buffer_ with a fresh one and remap).
    //
    // Returns the number of bytes reclaimed.
    // Issue #1519: post(r == 0 || buffer shrank) via contract_assert at end
    // (strict post on size_t return is vacuous; assert encodes the invariant).
    [[nodiscard]] std::size_t compact() noexcept {
        aura::core::cpp26::record_hotpath_invariant_hit();
        // Issue #1466 contracts were too strict for production
        // compact (post(r <= buffer_.size()) used post-shrink size;
        // post(compaction_count > 0) failed on no-op). Removed.
        //
        // Heal used()>size drift before shrink (can appear after
        // remaps / dual-resource paths); better than aborting the
        // self-modify loop (#1457 unblock).
        {
            auto u_now = used_bytes_.load(std::memory_order_relaxed);
            if (u_now > buffer_.size()) {
                used_bytes_.store(buffer_.size(), std::memory_order_relaxed);
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.used = buffer_.size();
            }
        }
        // Issue #604: fiber-context coordination. When compact()
        // runs inside a scheduled fiber, bump the yield-check
        // counter and hit the GC safepoint so a long compaction
        // cooperates with the scheduler/GC instead of trimming
        // the buffer with no chance for the collector to run.
        if (aura::gc_hooks::fiber_active()) {
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_yield_checks++;
            }
            aura::gc_hooks::safepoint_check();
            aura::core::arena_policy::record_defrag_fiber_safe_hit();
            aura::gc_hooks::notify_fiber_safe_compact();
        }
        std::size_t before = buffer_.size();
        std::size_t u = used_bytes_.load(std::memory_order_relaxed);
        if (u == 0) {
            // Empty arena: shrink to 1KB (preserve some headroom for
            // future small allocations).
            buffer_.resize(::aura::scale::kOneK);
            rebuild_resource_();
        } else if (u < before) {
            // Issue #2059: adaptive headroom (default 25%) instead of fixed
            // u/4. Under AI mutation + high frag → tighter (lower peak RSS);
            // under deopt storm → looser (fewer compact→deopt waves).
            const double hr = aura::core::arena_policy::current_adaptive_headroom();
            const std::size_t headroom_bytes =
                static_cast<std::size_t>(static_cast<double>(u) * hr);
            std::size_t target = ::aura::scale::kOneK;
            while (target < u + headroom_bytes)
                target *= 2;
            if (target < before) {
                buffer_.resize(target);
                // Rebuild resource on new buffer. Live allocations
                // in the buffer below `target` are still valid
                // (monotonic_buffer_resource is a bump allocator;
                // all live ptrs are below `stats_.used` which is
                // < `target`).
                rebuild_resource_();
            }
        }
        resource_.release_free_pages();
        std::size_t after = buffer_.size();
        std::size_t saved = (before > after) ? (before - after) : 0;
        // Issue #1519: compact never grows the buffer.
        contract_assert(after <= before);
        if (saved > 0) {
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_count++;
                stats_.last_compaction_saved = saved;
                stats_.total_compaction_saved += saved;
            }
            invoke_compact_hook_();
        }
        return saved;
    }

    // Issue #300 (P1): defrag() — sliding-reclaim the unused tail
    // of the arena's buffer without moving live objects. The same
    // underlying mechanism as compact() (trim buffer_ to
    // stats_.used + 25% headroom), but counted separately as a
    // "defrag attempt" rather than a compaction. This is the
    // foundation for the full live-object-moving defrag path
    // (which would require either pool-backed resource with free()
    // or stop-the-world mark + GC integration — both tracked as
    // separate follow-ups).
    //
    // Why a separate counter: in production, (mutate :arena-compact) is
    // called periodically as part of normal maintenance, while
    // (arena:defrag) is a heavier operation that the Aura-HV
    // self-evolution loop triggers when fragmentation ratio
    // exceeds a threshold. Tracking them separately lets
    // dashboards / auto-tuners see how often each is exercised
    // and how much each saves.
    //
    // Returns the number of bytes reclaimed (same as compact()).
    [[nodiscard]] std::size_t defrag() noexcept {
        // Public entry point: caller wants the flag cleared
        // regardless of whether defrag actually reclaims bytes.
        return defrag_impl(true, /*invoke_hook=*/true);
    }

    [[nodiscard]] std::size_t defrag_no_clear_request() noexcept {
        // Internal entry point: used by maybe_auto_compact_on_alloc
        // so a transient no-op defrag doesn't lose the user's
        // pending request flag.
        return defrag_impl(false, /*invoke_hook=*/true);
    }

    // invoke_hook=false: live_compact runs its own single deopt-coord hook.
    [[nodiscard]] std::size_t defrag_impl(bool clear_request_flag,
                                          bool invoke_hook = true) noexcept {
        AURA_HOT_RECORD(); // Issue #1519 / #2142
        // Issue #604: same fiber-context coordination as compact().
        if (aura::gc_hooks::fiber_active()) {
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_yield_checks++;
            }
            aura::gc_hooks::safepoint_check();
            aura::core::arena_policy::record_defrag_fiber_safe_hit();
            aura::gc_hooks::notify_fiber_safe_compact();
        }
        // Issue #300 Phase 3 + Issue #300 AC5 follow-up: the
        // request flag is cleared ONLY when defrag actually
        // reclaims bytes. A no-op defrag (arena already
        // compacted) leaves the flag set so the user's
        // pending request isn't silently lost by transient
        // auto-alloc defrags. Explicit `(arena:defrag)`
        // calls (see below) override this and always clear
        // the flag — the user invoked it explicitly.
        const bool caller_wants_clear = clear_request_flag;
        if (clear_request_flag) {
            defrag_requested_.store(false, std::memory_order_release);
        }
        std::size_t before = buffer_.size();
        std::size_t u = used_bytes_.load(std::memory_order_relaxed);
        if (u == 0) {
            buffer_.resize(::aura::scale::kOneK);
            rebuild_resource_();
        } else if (u < before) {
            // Issue #2059: same adaptive headroom as compact() (shared policy).
            const double hr = aura::core::arena_policy::current_adaptive_headroom();
            const std::size_t headroom_bytes =
                static_cast<std::size_t>(static_cast<double>(u) * hr);
            std::size_t target = ::aura::scale::kOneK;
            while (target < u + headroom_bytes)
                target *= 2;
            if (target < before) {
                buffer_.resize(target);
                rebuild_resource_();
            }
        }
        resource_.release_free_pages();
        std::size_t after = buffer_.size();
        std::size_t saved = (before > after) ? (before - after) : 0;
        // Issue #300: always increment the defrag attempt
        // counter on every (arena:defrag) call, regardless of
        // whether bytes were saved. This matches the test
        // contract from test_issue_300 AC4: a no-op defrag
        // (arena already compacted) still counts as an
        // attempt. The `saved > 0` gate is preserved for
        // last_defrag_saved (so a no-op defrag doesn't reset
        // the last-saved value to 0).
        stats_.defrag_attempted_count++;
        // Issue #1320: mirror to process-wide policy stats so Agents can
        // observe live defrag attempts even when arena-local stats are not
        // queried directly.
        aura::core::arena_policy::record_defrag_attempt(saved);
        if (saved > 0) {
            if (!caller_wants_clear) {
                // Auto-alloc path: clear the flag now that we
                // actually did work. (Caller-explicit path
                // already cleared at start.)
                defrag_requested_.store(false, std::memory_order_release);
            }
            stats_.last_defrag_saved = saved;
            if (invoke_hook)
                invoke_compact_hook_();
        }
        // Note: NOT touching stats_.compaction_count /
        // last_compaction_saved. This is intentionally a separate
        // counter from compact().
        return saved;
    }

    // Issue #1467 Phase 1 + #1518: live-object compact with mark +
    // freelist relocate protocol + Shape/JIT deopt coordination.
    //
    // Phase model:
    //   1. Mark: count live tracked objects (dtors_) + small-pool live bytes
    //   2. Relocate: freelist holes are reuse-slots (lazy relocate on next
    //      alloc); count free slots as relocate-ready. External root *slots*
    //      registered via register_external_root_slot_for_densify (Issue
    //      #2837) are rewritten after densify; unregistered external raw
    //      pointers remain fail-closed (#2495/#2664) + sticky densify-off
    //      under production hard incomplete-remap (#2837 option 3).
    //   3. Compact: conservative buffer trim (defrag_impl)
    //   4. Coordinate: compact hook + deopt throttle (no deopt storm)
    //
    // Returns number of freelist slots recycled (Issue #2004: the new
    // LiveCompactResult::slots_recycled is the closest analogue to the prior
    // total_marked semantics; Force mode bypasses MutationBoundary soft-gate).
    [[nodiscard]] std::size_t live_defrag() noexcept {
        return live_compact(LiveCompactMode::Force).slots_recycled;
    }

    // Issue #5871: the mutation-boundary exit used to force a Moving
    // window on every boundary, even when no arena had enough
    // fragmentation to justify one. The window's known-root registration
    // (thousands of closure/EnvFrame slots) then dominated mw:restore /
    // mutate:rebind. Expose the same fragmentation + cooldown decision
    // the arena auto-arm uses, so the boundary can skip the whole window.
    // Issue #6094 (P0): real densify fragmentation signal. A fresh or lightly
    // populated arena has (capacity - used) / capacity ≈ 0.99 simply because
    // its initial monotonic buffer is mostly unused, not because it holds dead
    // fragmented holes. Require actual recycled holes in small_pool_ or
    // substantial live/reclaimable volume before auto-triggering Moving compact.
    [[nodiscard]] double densify_fragmentation_ratio() const noexcept {
        const std::size_t holes = small_pool_.free_slot_count();
        const std::size_t used_now =
            used_bytes_.load(std::memory_order_relaxed) + small_pool_.allocated();
        if (holes == 0 && used_now < 65536u)
            return 0.0;
        if (holes > 0) {
            const std::size_t pool_cap = small_pool_.capacity();
            const std::size_t pool_used = small_pool_.allocated();
            if (pool_cap > 0 && pool_cap >= pool_used)
                return static_cast<double>(pool_cap - pool_used) / static_cast<double>(pool_cap);
        }
        return stats().fragmentation_ratio();
    }

    [[nodiscard]] bool moving_compact_due() const noexcept {
        return moving_compact_enabled() &&
               should_auto_moving_compact(densify_fragmentation_ratio());
    }

    // Issue #1518 + #2004 + #2157 + #2166: live_compact Soft / Force / Moving.
    // Soft gates on render / MutationBoundary. Force (#2157) hard-mutexes on
    // live LifetimePin or EnvFrameLifetimeGuard. Moving (#2166) is opt-in densify
    // of tracked create objects + object_remap_ (default OFF).
    [[nodiscard]] LiveCompactResult
    live_compact(LiveCompactMode mode = LiveCompactMode::Soft) noexcept {
        aura::core::cpp26::record_hotpath_invariant_hit(); // Issue #1519
        LiveCompactResult result;
        result.mode = mode;
        result.new_gen = generation_.load(std::memory_order_acquire);
        // Issue #3633: slot-rewrite covered old addresses — populated in
        // the Moving branch, consumed by the window-exit moved-vs-covered
        // reconciliation in the common tail (dedup key = old address).
        std::unordered_set<void*> slot_covered_old;
        // Issue #3781: this-window relocate pairs for rewrite / mutation
        // consumers (slot / pin / linear / RootRemap). Built from
        // last_moving_relocated_old_ after relocate; never fold the full
        // #3469 last_object_remap_ tombstone table into these paths.
        // resolve_object_remap / densify-stale refuse keep the full map.
        std::unordered_map<void*, void*> this_window_remap;
        // Issue #4663: old → moved-size side table arming the pin remap
        // walk's interior range face. Missing entry → 0 → exact-match-only
        // walk for that pair (legacy face).
        std::unordered_map<void*, std::size_t> this_window_remap_size;

        // Soft-gate the auto path during render / active MutationBoundary
        // so fiber yield / Guard pins stay coherent.
        if (mode == LiveCompactMode::Soft) {
            if (aura::core::arena_policy::in_render_hotpath()) {
                aura::core::arena_policy::record_compact_soft_gated_render();
                result.soft_gated = true;
                ++stats_.compact_soft_gated_boundary;
                return result;
            }
            if (arena_mutation_boundary_depth() > 0) {
                ++stats_.compact_soft_gated_boundary;
                aura::core::arena_policy::record_compact_soft_gated_boundary();
                result.soft_gated = true;
                return result;
            }
            ++stats_.live_compact_soft_count;
        } else if (mode == LiveCompactMode::Moving) {
            // Issue #2166: Moving requires feature flag + Force-level preconditions.
            // Issue #3123: use feature flag (not sticky-gated moving_compact_
            // enabled) so a healthy window can still enter and clear sticky.
            // Auto-arm / Agents stay sticky-gated via moving_compact_enabled().
            if (!moving_compact_feature_enabled()) {
                result.moving_blocked_precondition = true;
                result.soft_gated = true;
                ++stats_.moving_blocked_precondition_total;
                g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            const bool pin_block = aura::core::lifetime::live_pin_count() > 0;
            const bool guard_block = aura::core::envframe_lifetime::active_guard_depth() > 0;
            // Issue #3850: align with compact_sweep — also block when a live
            // PanicCheckpoint remains after steal cleared orphan defer
            // (should_defer_destructive_gc alone is insufficient). Soft
            // leftover (defer cleared, CP kept) stays observe-only for Soft
            // vulnerability scoring; Moving still soft-gates.
            if (aura::core::arena_policy::in_render_hotpath() ||
                arena_mutation_boundary_depth() > 0 ||
                aura::gc_hooks::should_defer_destructive_gc() ||
                aura::gc_hooks::evaluator_has_panic_checkpoint_probe() || pin_block ||
                guard_block) {
                result.moving_blocked_precondition = true;
                result.soft_gated = true;
                if (pin_block) {
                    result.force_blocked_by_pin = true;
                    ++stats_.force_compact_blocked_by_pin;
                    g_force_compact_blocked_by_pin_total.fetch_add(1, std::memory_order_relaxed);
                }
                if (guard_block) {
                    result.force_blocked_by_envframe_guard = true;
                    ++stats_.force_compact_blocked_by_envframe_guard;
                    g_force_compact_blocked_by_envframe_guard_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Issue #3571: commit-time envframe hold-pin re-check
                    // face. This entry gate IS the relocate-time check (the
                    // TOCTOU is closed here — nothing below runs when
                    // guard_block is true). Fold the unified gate so a
                    // blocked window can never publish pin-ok (#3372
                    // vacuous-green shape) and give the Moving guard-block
                    // face its own additive counter. Soft / depth==0:
                    // unchanged.
                    result.pin_contract_held = false;
                    aura::core::densify_consistency::g_moving_envframe_guard_commit_block_total
                        .fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #3200: production pack + pins/EnvFrame must not leave
                // a silent amortisation gap. Soft/sandbox observe-only.
                // Render / MutationBoundary stay Soft-gate (no sticky).
                if ((pin_block || guard_block) && production_auto_arm_pack_active())
                    arm_production_pin_guard_soft_gate();
                ++stats_.moving_blocked_precondition_total;
                g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            // Issue #3857: soft-gate Moving while the process-wide #3210
            // temporary live-ptr canary inventory is live. The
            // boundary-depth gate above is TLS-only and the apply thread
            // never enters MutationBoundary, so a peer fiber's
            // apply_closure window (cl_copy.flat / cl_copy.pool stack
            // copies registered as observe-only canaries) is invisible to
            // it — Moving could relocate while the peer is mid-eval_flat
            // on densify-old pointers (UAF). One acquire load; the
            // empty-inventory common case is a predicted branch. Soft /
            // Off: note is gated on moving_compact_enabled so the
            // inventory stays empty and this gate never fires. The peer
            // unnotes at apply exit → the next window proceeds; the apply
            // thread's own #3848/#3849 refuse still handles post-move
            // staleness for subsequent applies.
            if (moving_temp_canary_detail::g_inventory.live.load(std::memory_order_acquire) > 0) {
                result.moving_blocked_precondition = true;
                result.soft_gated = true;
                aura::core::densify_consistency::g_moving_blocked_temp_canary_total.fetch_add(
                    1, std::memory_order_relaxed);
                ++stats_.moving_blocked_precondition_total;
                g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            // Issue #2973 / #3017: production hard pre-densify external-root
            // completeness. Soft / hard_pref<=0 is a single atomic load
            // (AC2 / AC6 — no walk, no extra pin work). When hard, walk
            // declared external roots (#2775/#2935 inventory) and require
            // every densify-tracked candidate that would move is covered
            // by a registered slot or LifetimePin. Value-only
            // register_external_root_for_densify is not safe cover (#3017).
            // Uncovered → block BEFORE relocate (no UAF window) + sticky-off.
            // Clean densify later clears sticky (#2905). Post-move
            // incomplete-remap stays defense-in-depth.
            if (g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed) > 0) {
                const auto untracked = count_pre_densify_untracked_external_roots_();
                if (untracked > 0) {
                    result.pin_contract_held = false;
                    result.moving_incomplete_remap = true;
                    result.moving_blocked_precondition = true;
                    result.soft_gated = true;
                    result.untracked_kept_count = untracked;
                    aura::core::densify_consistency::g_moving_pre_densify_reject_total.fetch_add(
                        1, std::memory_order_relaxed);
                    aura::core::densify_consistency::g_moving_pre_densify_untracked_total.fetch_add(
                        untracked, std::memory_order_relaxed);
                    aura::core::densify_consistency::g_moving_value_only_not_cover_total.fetch_add(
                        untracked, std::memory_order_relaxed);
                    g_moving_incomplete_remap_densify_hard_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
                    const auto prev_sticky = g_moving_incomplete_remap_sticky_densify_off.exchange(
                        1, std::memory_order_acq_rel);
                    if (prev_sticky == 0) {
                        g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    ++stats_.moving_blocked_precondition_total;
                    g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
                    return result;
                }
            }
            // Issue #2971: production-required unpinned-intermediate gate.
            // MUST run before relocate_tracked_objects_for_moving_ so
            // address movement cannot create a dangling raw pointer
            // window. Soft / pref<=0 skips (single atomic load).
            // Covered == pinned in the existing LifetimePin registry OR
            // registered as a #2837/#2935 external-root slot. Uncovered
            // live creates fail-closed: pin_contract_held=false + sticky
            // densify-off + no relocate.
            // Issue #3306: defense-in-depth — also fail-close if
            // intermediate_create_value_only_total > 0 under required.
            // note_intermediate_create_with_cover_ already routes
            // required+both-null through the inventory path (no
            // value-only bump per #3156), but older call sites that
            // still hit note_intermediate_create_auto_wire_ under
            // required densify-tracked allocates leave a value-only
            // intermediate. The has_unpinned_intermediate_creates_()
            // scan should already catch it via push_back, but this OR
            // clause belt-and-suspenders the soak invariant
            // (intermediate_create_value_only_total_v_read() == 0
            // under production required, per AC2). Single atomic load
            // (Soft / pref<=0 short-circuit before this block).
            if (aura::core::lifetime::general_object_pin_required_active() &&
                (has_unpinned_intermediate_creates_() ||
                 intermediate_create_value_only_total_v_read() > 0)) {
                result.pin_contract_held = false;
                result.moving_incomplete_remap = true;
                result.moving_blocked_precondition = true;
                result.soft_gated = true;
                aura::core::lifetime::g_general_object_pin_required_breach.store(
                    1, std::memory_order_release);
                aura::core::lifetime::g_general_object_pin_required_breach_densify_fail_total
                    .fetch_add(1, std::memory_order_relaxed);
                aura::core::lifetime::g_general_object_pin_pre_move_unpinned_block_total.fetch_add(
                    1, std::memory_order_relaxed);
                const auto prev_sticky = g_moving_incomplete_remap_sticky_densify_off.exchange(
                    1, std::memory_order_acq_rel);
                if (prev_sticky == 0) {
                    g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
                ++stats_.moving_blocked_precondition_total;
                g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            // Issue #2775 / #2837: prep-registered external roots + slots
            // are retained through relocate so #2837 can rewrite slots
            // and detect stale unremapped prep values. Captured into the
            // result after remapping; then cleared so the next Moving
            // window starts fresh. Survives blocked-Moving early-returns
            // above (caller intent not lost on soft-gate / pin-count gate).
            // Densify tracked create objects before freelist/tail compact.
            // Issue #2495: pass out_untracked_kept_count so we can detect
            // densify windows where Moving dropped an external identity
            // (alloc-fail restore / same-window collision). Issue #3600:
            // kept-large tracked entries no longer count — they stay on
            // dtors_ at the old address. failure-closed → set
            // moving_incomplete_remap + clear pin_contract_held.
            std::size_t untracked_kept_local = 0;
            // Issue #3473: drain process-level FFI/JIT alias slots into this
            // arena's rewrite list before relocate. Empty inventory: one load.
            // Issue #3569: `alias_slots` outlives the drain block — the same
            // snapshot is consumed (erased from the process queue) at window
            // end so no entry survives across Moving windows. Slots are
            // &opaque_heap_[i] / &modules_[i], stable only within the window;
            // an entry that persisted past a realloc / aot:reload swap would
            // dangle and UAF the next window's rewrite walk. Mid-window
            // registrations (not in this snapshot) stay queued for the next
            // window, whose densify entry re-registers fresh.
            // Snapshot BEFORE the #4066 canary hold so a live>0 re-read can
            // skip relocate without returning early (consume below still runs).
            std::vector<void**> alias_slots;
            if (snapshot_ffi_alias_slots_for_densify(alias_slots) > 0) {
                for (void** s : alias_slots)
                    this->register_external_root_slot_for_densify(s);
            }
            // Issue #4066: #3857's entry load is check-then-act. Re-read
            // live under the inventory mutex. live>0 → same soft-gate, no
            // recycle. live==0 → hold the mutex across recycle so a peer
            // note cannot land on an address this window is about to free.
            // Unlock before the late re-drain (that path takes the same
            // mutex). Late drain stays defense, not the only remedy.
            std::unique_lock<std::mutex> canary_quiescent(
                moving_temp_canary_detail::g_inventory.mtx);
            if (moving_temp_canary_detail::g_inventory.live.load(std::memory_order_acquire) > 0) {
                canary_quiescent.unlock();
                result.moving_blocked_precondition = true;
                result.soft_gated = true;
                aura::core::densify_consistency::g_moving_blocked_temp_canary_total.fetch_add(
                    1, std::memory_order_relaxed);
                ++stats_.moving_blocked_precondition_total;
                g_moving_blocked_precondition_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (auto* hook =
                        g_moving_canary_before_recycle_hook.load(std::memory_order_relaxed))
                    hook();
                ++stats_.live_compact_moving_count;
                g_live_compact_moving_count.fetch_add(1, std::memory_order_relaxed);
                // Issue #3210: drain stack/temp EnvFrame/Closure/JIT/FFI live
                // ptrs into post_moving_live_canaries_ BEFORE relocate so
                // objects_moved>0 ∧ canary still a last_object_remap_ key
                // fail-closes (existing #3055/#3182 gate). Empty inventory:
                // one atomic load (no mutex — this thread already holds it).
                note_temporary_moving_live_canaries();
                result.objects_moved = relocate_tracked_objects_for_moving_(&untracked_kept_local);
                // Issue #4396: recycle already returned the old block.
                // Rewrite opaque_heap_ / modules_ / closure flat·pool
                // before this mutex drops. c-struct does not take it.
                // No hook → false (Issue #4662 fail-closed on move). The
                // #4386 arm stays armed.
                if (result.objects_moved > 0 && !invoke_live_container_rewrite()) {
                    result.pin_contract_held = false;
                    result.moving_incomplete_remap = true;
                }
                canary_quiescent.unlock();
            }
            result.untracked_kept_count = untracked_kept_local;
            result.moved_live_objects = result.objects_moved > 0;
            stats_.objects_moved_total += result.objects_moved;
            g_objects_moved_total.fetch_add(result.objects_moved, std::memory_order_relaxed);
            // Issue #3857: late-window canary re-drain — a peer fiber may
            // have noted its apply_closure temporary between the entry
            // soft-gate and relocate completion (apply start racing the
            // Moving window). Re-draining now feeds the existing
            // #3055/#3182 post-move stale gate below: a late canary whose
            // object was relocated fail-closes this window instead of
            // leaving the peer fiber holding a densify-old stack copy
            // (silent UAF). Empty inventory: one acquire load (common case
            // — the entry gate already blocks windows entered under live
            // canaries).
            if (moving_temp_canary_detail::g_inventory.live.load(std::memory_order_acquire) > 0) {
                aura::core::densify_consistency::g_moving_late_temp_canary_total.fetch_add(
                    1, std::memory_order_relaxed);
                note_temporary_moving_live_canaries();
            }

            // Issue #3781: materialize this-window relocate pairs for every
            // rewrite path below. Iterate last_moving_relocated_old_ and
            // resolve the current new via last_object_remap_ (this-window
            // entries only — tombstones are other keys). Soft / no-move:
            // leave this_window_remap empty (zero rewrite work).
            this_window_remap.clear();
            this_window_remap_size.clear();
            if (result.objects_moved > 0 && !last_moving_relocated_old_.empty()) {
                this_window_remap.reserve(last_moving_relocated_old_.size());
                this_window_remap_size.reserve(last_moving_relocated_old_.size());
                for (void* old_ptr : last_moving_relocated_old_) {
                    auto it = last_object_remap_.find(old_ptr);
                    if (it != last_object_remap_.end() && it->second) {
                        this_window_remap.emplace(old_ptr, it->second);
                        // Issue #4663: moved size resolves via dtor_index_ on
                        // the NEW address (post-relocate DtorEntry keys are
                        // the moved identities). 0 → exact-match-only walk.
                        std::size_t moved_size = 0;
                        if (const auto idx_it = dtor_index_.find(it->second);
                            idx_it != dtor_index_.end())
                            moved_size = dtors_[idx_it->second].size;
                        this_window_remap_size.emplace(old_ptr, moved_size);
                    }
                }
            }

            // Issue #2837 / #3781: rewrite registered external-root slots via
            // this_window_remap only (not #3469 multi-window tombstones).
            // Soft / no-move: slot walk is O(registered) only when
            // objects_moved > 0 (zero extra work on no-move). Track which
            // densify-old values were covered by a slot rewrite.
            std::size_t slots_remapped = 0;
            const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
                densify_external_roots_mtx_);
            if (result.objects_moved > 0 && !external_root_slots_for_densify_.empty() &&
                !this_window_remap.empty()) {
                slot_covered_old.reserve(external_root_slots_for_densify_.size());
                std::unordered_set<void**> slot_seen;
                for (void** slot : external_root_slots_for_densify_) {
                    if (slot == nullptr || *slot == nullptr)
                        continue;
                    // Issue #3473: helper drain + known-root walk may
                    // register the same void** twice. A second rewrite
                    // would look up the already-new address in the remap
                    // table and clobber *slot.
                    if (!slot_seen.insert(slot).second)
                        continue;
                    auto it = this_window_remap.find(*slot);
                    if (it == this_window_remap.end())
                        continue;
                    slot_covered_old.insert(it->first);
                    *slot = it->second;
                    ++slots_remapped;
                }
            }
            result.external_roots_remapped_count = slots_remapped;
            if (slots_remapped > 0) {
                g_moving_external_root_slot_remap_total.fetch_add(slots_remapped,
                                                                  std::memory_order_relaxed);
            }

            // Issue #2837 / #3781: prep-registered values that densify moved
            // this window but no slot rewrite covered → stale external
            // residual. Tombstone keys from prior windows must not count
            // (recycled addr holding a new unmoved object is not stale).
            std::size_t stale_unremapped = 0;
            if (result.objects_moved > 0 && !external_roots_for_densify_.empty() &&
                !this_window_remap.empty()) {
                // #4936: a count. Pointer-key order does not change the total.
                for (void* p : external_roots_for_densify_ | std::views::all) {
                    if (p == nullptr)
                        continue;
                    if (this_window_remap.find(p) == this_window_remap.end())
                        continue;
                    if (slot_covered_old.find(p) == slot_covered_old.end())
                        ++stale_unremapped;
                }
            }
            result.external_roots_stale_unremapped_count = stale_unremapped;

            // Consume prep registration for this window (Agent observability).
            result.external_roots_prep_registered_cleared = external_roots_for_densify_.size();
            external_roots_for_densify_.clear();
            external_root_slot_set_for_densify_.clear();
            external_root_slots_for_densify_.clear();
            // Issue #3569: window-end consume of the snapshot-scoped process
            // queue entries. Runs on every path that took the snapshot (the
            // Moving branch has no early return between the drain block and
            // here), so the queue stays bounded and a later window can never
            // dereference a stale void** left over from this one.
            (void)consume_ffi_alias_slots_for_densify(alias_slots);

            // Issue #2495: fail-closed against false safety under Moving default.
            // When densify moved objects AND untracked candidates existed, the
            // remap walk missed at least one potential live root (external raw
            // pointer not registered as pin or root). Issue #3600: the count
            // no longer aliases kept-large tracked entries — the gate fires
            // only on true external identity-drops (alloc-fail restore /
            // collision) and stale_unremapped slots. Pin-or-remap contract
            // cannot be claimed; bump the untracked counter and mark both
            // moving_incomplete_remap (observability) and pin_contract_held
            // (the unified failure flag the Phase 5 driver checks).
            // Issue #2837: also fail-closed when prep-registered values
            // densified without a covering slot rewrite (stale_unremapped).
            if (result.objects_moved > 0 &&
                (result.untracked_kept_count > 0 || stale_unremapped > 0)) {
                result.moving_incomplete_remap = true;
                result.pin_contract_held = false;
                ++stats_.moving_untracked_external_roots_total;
                g_moving_untracked_external_roots_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #2495 AC3: AURA_MOVING_UNTRACKED=hard abort under
                // production security defaults. Off / unset keeps the Soft
                // semantics (success metrics suppressed but no abort) so
                // unit Soft path stays unchanged.
                // Issue #2664: Agent-visible hard-fail counter. The existing
                // #2596 path (g_moving_untracked_hard_abort_pref > 0) already
                // fires under production defaults (env unset locks pref to 1
                // via apply_production_security_defaults — see #2596 AC11).
                // This counter gives Agents dashboard visibility into the
                // hard-fail branch firing, distinguishing production-hard from
                // Soft observe-only. Soft / dev_off / tests retain observe-only
                // (gated on hard_pref <= 0 — covers env=off under production,
                // Soft+unset, Soft+env=hard overrides, etc.).
                const int hard_pref =
                    g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
                if (hard_pref > 0) {
                    result.moving_blocked_precondition = true;
                    result.soft_gated = true;
                    // Issue #2664: Agent-visible hard-fail counter.
                    g_moving_incomplete_remap_densify_hard_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Issue #2837: sticky force densify-off until roots are
                    // re-registered / sticky cleared. Agents see
                    // would_allow_mutate=false + moving_compact_enabled=0.
                    // Soft (hard_pref <= 0) does not arm sticky densify-off
                    // (this branch is hard_pref > 0 only).
                    const auto prev_sticky = g_moving_incomplete_remap_sticky_densify_off.exchange(
                        1, std::memory_order_acq_rel);
                    if (prev_sticky == 0) {
                        g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
            // Issue #2840: production GeneralObjectPin required breach
            // (unpinned intermediate create under required mode) fail-closes
            // Moving densify — pin_contract_held=false so Phase-5 cannot
            // claim pin-or-remap success. Soft / pref<=0 never sets breach.
            if (aura::core::lifetime::general_object_pin_required_active() &&
                aura::core::lifetime::general_object_pin_required_breach_active()) {
                result.pin_contract_held = false;
                result.moving_incomplete_remap = true;
                aura::core::lifetime::g_general_object_pin_required_breach_densify_fail_total
                    .fetch_add(1, std::memory_order_relaxed);
                // Align with untracked hard face under production: block
                // Moving precondition so success metrics stay suppressed.
                if (g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed) > 0 ||
                    aura::core::lifetime::general_object_pin_required_active()) {
                    result.moving_blocked_precondition = true;
                    result.soft_gated = true;
                }
            }

            // Issue #3123: sticky auto-clear moved to after RootRemapPass +
            // post-Moving stale so incomplete / root-remap-fail windows
            // cannot clear sticky. Early objects_moved>0 && pin_held was
            // too early (#2905 site) — RootRemap can still fail after it.
        } else {
            // Force path (#2160 / #2157).
            if (aura::gc_hooks::should_defer_destructive_gc()) {
                result.soft_gated = true;
                if (aura::gc_hooks::render_pin_defer_active())
                    aura::gc_hooks::note_gc_sweep_skipped_render();
                return result;
            }
            if (aura::core::lifetime::live_pin_count() > 0) {
                result.force_blocked_by_pin = true;
                result.soft_gated = true;
                ++stats_.force_compact_blocked_by_pin;
                g_force_compact_blocked_by_pin_total.fetch_add(1, std::memory_order_relaxed);
                return result;
            }
            if (aura::core::envframe_lifetime::active_guard_depth() > 0) {
                result.force_blocked_by_envframe_guard = true;
                result.soft_gated = true;
                ++stats_.force_compact_blocked_by_envframe_guard;
                g_force_compact_blocked_by_envframe_guard_total.fetch_add(
                    1, std::memory_order_relaxed);
                return result;
            }
            ++stats_.live_compact_force_count;
        }

        // ── Mark ──
        const std::size_t marked_objs = dtors_.size();
        const std::size_t marked_bytes = small_pool_.allocated();
        const std::size_t pool_slot_proxy = marked_bytes / SmallObjectPool::kTierSizes[0];
        const std::size_t total_marked = marked_objs + pool_slot_proxy;
        stats_.live_defrag_attempted_count++;
        stats_.live_objects_marked_total += total_marked;

        // ── Relocate (freelist protocol) ──
        // Issue #3810: Soft/Force gen-bump must use this-window freelist
        // activity (delta recycle hits since last Soft/Force account /
        // holes closed this call / saved_bytes), NOT lifetime recycle_hits_
        // (never reset → perpetual Soft gen bump + wipe-all pins after the
        // first freelist hit ever). Soft stays non-Moving. Lifetime
        // recycle_hits_ remains a metrics counter via recycle_hits().
        const std::size_t holes_at_entry = small_pool_.free_slot_count();
        const std::size_t recycle_hits_at_entry = small_pool_.recycle_hits(); // snapshot
        const std::size_t recycle_delta =
            recycle_hits_at_entry >= live_compact_recycle_hits_baseline_
                ? recycle_hits_at_entry - live_compact_recycle_hits_baseline_
                : recycle_hits_at_entry;

        // ── Compact tail ──
        const auto frag_before = stats().fragmentation_ratio();
        const std::size_t saved_bytes =
            defrag_impl(/*clear_request_flag=*/false, /*invoke_hook=*/false);
        small_pool_.rebind_tiers();
        stats_.live_compact_reclaimed_bytes_total += saved_bytes;
        result.bytes_reclaimed = saved_bytes;

        const auto frag_after = stats().fragmentation_ratio();
        stats_.frag_post_compact_bp = static_cast<std::size_t>(frag_after * 10000.0);
        aura::core::arena_policy::record_frag_post_compact(frag_after);
        if (frag_before > frag_after) {
            stats_.frag_reduced_bp +=
                static_cast<std::size_t>((frag_before - frag_after) * 10000.0);
        }

        // Holes closed this Soft/Force call (defrag/rebind may clear freelist).
        const std::size_t holes_after = small_pool_.free_slot_count();
        const std::size_t holes_closed =
            holes_at_entry > holes_after ? (holes_at_entry - holes_after) : 0;
        // Mid-Soft recycle (rare) folds into the same this-window total.
        const std::size_t recycle_delta_mid =
            small_pool_.recycle_hits() >= recycle_hits_at_entry
                ? small_pool_.recycle_hits() - recycle_hits_at_entry
                : 0;
        const std::size_t this_window_relocated = recycle_delta + recycle_delta_mid + holes_closed;
        stats_.live_relocate_count += this_window_relocated;
        stats_.live_compact_freelist_hits_total += this_window_relocated;
        aura::core::arena_policy::record_live_relocate(this_window_relocated);
        result.slots_recycled = this_window_relocated;
        // Advance baseline so quiet Softs do not re-see prior lifetime hits.
        live_compact_recycle_hits_baseline_ = small_pool_.recycle_hits();

        // ── Generation restamp + LifetimePin remap + invalidation ──
        // Moving always restamps when any object moved (even if freelist quiet).
        // Issue #2265 Phase 3: remap live pins to follow densified addresses
        // BEFORE layout-change callbacks. Remapped pins keep valid; non-remapped
        // pins are still invalidated (existing fail-closed policy). The remap
        // pass is Moving-only — Soft/Force paths skip it (AC3 zero-cost).
        // Issue #3810: predicate uses this_window_relocated / saved_bytes —
        // never raw lifetime recycle_hits_.
        if (saved_bytes > 0 || this_window_relocated > 0 || result.moved_live_objects) {
            // Issue #3633: cover sets for the window-exit moved-vs-covered
            // reconciliation (dedup by old address at the reconciliation
            // site; canaries are observe-only #3017/#3055 — not a family).
            std::unordered_set<void*> pins_honoring_old;
            // Issue #4243: destinations whose pins were actually rewritten
            // this window. invalidate may skip a pin ONLY when remap actually
            // rewrote it — membership of ptr() in the raw remap-value set is
            // not proof (the #4243 loser-alias: a pin on loser.old that was
            // never remapped must not survive just because loser.old equals
            // some winner's neu).
            std::unordered_set<void*> pins_rewritten_new;
            std::vector<void*> root_remap_covered_old;
            std::vector<void*> linear_roots_covered_old;
            result.new_gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
            result.invalidates_pins = true;
            ++stats_.live_compact_gen_restamps_total;
            std::size_t remapped_pins = 0;
            // Issue #3781: pin remap walks this-window pairs only — a
            // recycled small-pool addr holding a new unmoved object must
            // not be rewritten via a prior-window tombstone.
            if (result.moved_live_objects && !this_window_remap.empty()) {
                for (const auto& [old_ptr, new_ptr] : this_window_remap) {
                    // Issue #4663: pass the moved object's size so the walk
                    // range-matches interior pins (base <= ptr < base + size)
                    // and rebases them onto the new block.
                    std::size_t moved_size = 0;
                    if (const auto sz_it = this_window_remap_size.find(old_ptr);
                        sz_it != this_window_remap_size.end())
                        moved_size = sz_it->second;
                    const auto rr = aura::core::lifetime::remap_pins_pointing_to(
                        old_ptr, new_ptr, result.new_gen, arena_id_, moved_size);
                    remapped_pins += rr.remapped;
                    // Issue #3633: a pin actually remapped onto this old
                    // address = the object had pin cover (dedup key = old addr).
                    if (rr.remapped > 0) {
                        pins_honoring_old.insert(old_ptr);
                        pins_rewritten_new.insert(new_ptr);
                    }
                }
                stats_.live_compact_remapped_pins_total += remapped_pins;
                result.remapped_pins = remapped_pins;
            }
            // Issue #4243: invalidate skip set = pins_rewritten_new, NOT the
            // raw set of this-window remap values. A pin may be skipped only
            // if remap_pins_pointing_to actually rewrote it this window; a
            // pin whose ptr() merely equals some winner's neu (e.g. aliased
            // loser.old) is fail-closed invalidated here instead of being
            // silently kept live.
            // Issue #2266 AC1 — verify pin-or-remap hard contract. After the
            // remap walk + selective invalidate, every live pin for arena_id_
            // must either: (a) have been remapped to a new address (ptr_ no
            // longer in this-window old keys), or (b) been invalidated
            // (ptr_ == nullptr). If any pin still has ptr_ in this-window
            // old keys (= densified addresses this window), the remap missed
            // it → fail closed. #3781: tombstone keys must not enter the
            // verify miss set (would false-fail a pin on a recycled addr).
            // This is the #2266 fail-closed change (previously always-true observe-only).
            if (result.moved_live_objects && !this_window_remap.empty()) {
                // Issue #3350 / #3781: rewrite linear_roots identities via
                // this_window_remap AFTER slot/pin remap, BEFORE
                // verify_linear_pins_under_moving_compact (called from
                // verify_pins_under_moving_compact below). Prefer rewrite
                // when the object moved this window; verify stays
                // belt-and-suspenders. Empty registry: one lock + empty
                // check (Soft / quiet). Abort/join drain still uses
                // unpin_* (#3249 stays closed).
                // Issue #3356: pin rewrite is densify-success address remap
                // (moved set). IR/JIT cone-limited restamp is the compact-hook
                // sibling (on_arena_compact_notify) — dirty mask only, no
                // wholesale mark_all_blocks_dirty.
                // Issue #3633: linear roots are a rewrite channel — capture
                // covered old addresses as a reconciliation family.
                (void)aura::core::lifetime::remap_linear_roots_under_moving(
                    this_window_remap, &linear_roots_covered_old);
                std::unordered_set<void*> old_addrs;
                old_addrs.reserve(this_window_remap.size());
                old_addrs.insert_range(this_window_remap | std::views::keys); // #4936
                // Issue #3350: densify packing reuses vacated slots, so a
                // this-window remap value can equal another this-window key.
                // After remap_linear_roots those destinations are live
                // post-move identities, not stale. Exclude them from the
                // verify miss set (linear_roots do not block Moving the way
                // live_pin_count does).
                for (void* new_ptr : this_window_remap | std::views::values) // #4936
                    old_addrs.erase(new_ptr);
                const bool contract_held =
                    aura::core::lifetime::verify_pins_under_moving_compact(arena_id_, old_addrs);
                // Issue #3435 / #2266: pin verify is one conjunct of the
                // unified Moving success gate. Vacuous pin-ok must not
                // overwrite fail-closed from untracked restore-to-old.
                result.pin_contract_held = result.pin_contract_held && contract_held;
                // Note: verify_pins_under_moving_compact already bumps
                // g_moving_compact_pin_contract_fail_total on failure (single
                // counter source-of-truth in lifetime_pin.ixx).
            }
            // Issue #2374: selective invalidate via sharded registry (not the
            // legacy pin_registry() which was always empty post-#2342).
            // invalidate_pins_not_in_new_addrs walks all shards and unpins
            // non-remapped pins for this arena; skipped are ONLY the pins
            // actually rewritten this window (#4243: the skip set is
            // pins_rewritten_new — rewritten destinations — not the raw
            // remap-value set). verify_pins_under_moving_compact above
            // is fail-closed for pins still on *old* densified addresses —
            // this pass is the complementary "null non-remapped / non-arena
            // pins" path (e.g. AC_M5 local-buffer pins).
            const std::size_t invalidated = aura::core::lifetime::invalidate_pins_not_in_new_addrs(
                arena_id_, pins_rewritten_new);
            stats_.live_compact_invalidated_pins_total += invalidated;
            invoke_layout_change_(result.new_gen);
            // Issue #2267 / #2294: RootRemapPass — fires AFTER
            // LiveCompactLayoutChangeCallback (pin invalidate). Reads densify
            // old→new object_remap_ + new_gen. Compiler-installed callback
            // rewrites registered stable-object + closure-capture slots.
            // Fail-closed: unmapped densify candidates bump *_fail_total.
            // Only fires for Moving densify (moved_live_objects + non-empty
            // remap). Stats write back into LiveCompactResult + ArenaStats.
            // Issue #3781: RootRemap mutates pointers — pass this-window
            // pairs only (tombstones remain resolve/refuse-only).
            if (result.moved_live_objects && !this_window_remap.empty()) {
                invoke_root_remap_callback_(result, &root_remap_covered_old, this_window_remap);
                // Issue #2499: unify RootRemapPass fail into pin_contract_held at
                // the densify source so every driver (Phase 5, ArenaGroup
                // compact_all_moving_pinned, GC Soft path metrics) shares one
                // Moving success gate. Fail totals are per densify call
                // (last-call / #2376) — not process-cumulative. Soft / empty
                // remap leaves totals 0 → pin_contract_held unchanged.
                if (result.root_remap_stable_ref_fail_total +
                        result.root_remap_closure_capture_fail_total >
                    0) {
                    result.pin_contract_held = false;
                }
            }
            // Issue #3055: post-Moving residual — known-path live ptrs
            // (EnvFrame/Closure/FFI/JIT canary) still holding a densify-old
            // address after slot rewrite + pin remap + RootRemapPass.
            // Soft / no-move: canary empty or this branch not taken.
            // Issue #3781: stale canary scan uses this-window densify-old
            // keys only (a canary on a recycled addr must not false-stale).
            if (result.moved_live_objects && !this_window_remap.empty()) {
                const auto stale = count_post_moving_stale_known_ptrs_(this_window_remap);
                result.post_moving_stale_count = stale;
                if (stale > 0) {
                    result.pin_contract_held = false;
                    result.moving_incomplete_remap = true;
                    aura::core::densify_consistency::g_moving_post_moving_stale_total.fetch_add(
                        stale, std::memory_order_relaxed);
                    const int hard_pref =
                        g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
                    if (hard_pref > 0) {
                        result.moving_blocked_precondition = true;
                        result.soft_gated = true;
                        g_moving_incomplete_remap_densify_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        const auto prev_sticky =
                            g_moving_incomplete_remap_sticky_densify_off.exchange(
                                1, std::memory_order_acq_rel);
                        if (prev_sticky == 0) {
                            g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }
            }
            // Issue #3633: window-exit moved-vs-covered reconciliation —
            // the last line before publish consumption (the #3308 proof
            // stamp below reads these flags; #3123 healthy auto-clear
            // requires them clean; Phase 5 publishes from them). Every
            // object physically relocated this window must be covered by
            // at least one rewrite family: external-root slot rewrite,
            // LifetimePin remap, or RootRemapPass. A moved object in NO
            // family has an unregistered raw alias as its only possible
            // referent — pre-#3633 such windows stayed green until the
            // alias dangled. Dedup by old address (pin+slot double cover
            // counts once, AC3). Canaries are observe-only (#3017/#3055,
            // not a rewrite channel) — a canary-held referent already
            // fail-closes via the stale check above. Reuses the
            // #2495/#2664 fail face: observe flags always; hard face
            // (g_moving_untracked_hard_abort_pref > 0, production default
            // #2596) blocks the window + arms the existing #2837 sticky
            // densify-off. Soft / Off never reach here (inside the
            // moved_live_objects block — AC4 zero-cost when no Moving).
            if (result.objects_moved > 0 && !last_moving_relocated_old_.empty()) {
                const std::unordered_set<void*> root_remap_covered_set(
                    root_remap_covered_old.begin(), root_remap_covered_old.end());
                const std::unordered_set<void*> linear_roots_covered_set(
                    linear_roots_covered_old.begin(), linear_roots_covered_old.end());
                std::size_t covered = 0;
                for (void* moved_old : last_moving_relocated_old_) {
                    const bool covered_anywhere = slot_covered_old.count(moved_old) != 0 ||
                                                  pins_honoring_old.count(moved_old) != 0 ||
                                                  root_remap_covered_set.count(moved_old) != 0 ||
                                                  linear_roots_covered_set.count(moved_old) != 0;
                    if (covered_anywhere)
                        ++covered;
                }
                const std::size_t moved_count = last_moving_relocated_old_.size();
                const std::size_t uncovered = moved_count > covered ? moved_count - covered : 0;
                if (uncovered > 0) {
                    result.moving_incomplete_remap = true;
                    result.pin_contract_held = false;
                    result.uncovered_moved_count = uncovered;
                    stats_.moving_uncovered_relocation_total += uncovered;
                    g_moving_uncovered_relocation_total.fetch_add(uncovered,
                                                                  std::memory_order_relaxed);
                    const int hard_pref =
                        g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed);
                    if (hard_pref > 0) {
                        result.moving_blocked_precondition = true;
                        result.soft_gated = true;
                        g_moving_incomplete_remap_densify_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        const auto prev_sticky =
                            g_moving_incomplete_remap_sticky_densify_off.exchange(
                                1, std::memory_order_acq_rel);
                        if (prev_sticky == 0) {
                            g_moving_incomplete_remap_sticky_densify_off_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }
            }
            // Issue #4386: publish this window's moved-old addresses before
            // the scratch clear. A later zero-move entry that reaches here
            // swaps an empty vector; callers apply the publish only when
            // THIS compact relocated.
            last_window_moved_old_published_.swap(last_moving_relocated_old_);
            // Issue #3633: per-window scratch — consumed; no retention.
            last_moving_relocated_old_.clear();
            // Issue #3308: stamp unified LifetimeConsistencyProof BEFORE
            // post_moving_live_canaries_.clear() so steal-complete paths
            // (aura_evaluator_on_steal_complete in evaluator_fiber_mutation.cpp
            // + worker.cpp call_steal_complete) can observe a would_allow
            // signal that reflects the post-canary stale check. Without
            // this, the clear() releases the canary inventory before steal
            // reads g_lcp_last_would_allow_commit, opening a window where
            // steal can observe the old address between rewrite and clear
            // (the interleaving residual after #3210/#3182/#3055).
            //
            // The proof mirrors the local result state — when stale > 0,
            // would_allow_commit=false + force_reason carries the residual
            // reason; when stale == 0, would_allow_commit=true (healthy
            // Moving window). steal-complete then re-consults
            // g_lcp_last_would_allow_commit().load() and refuses/soft-degrades
            // publish when last densify had objects_moved > 0 AND LCP says deny.
            // Pure atomics on the existing LCP face SSOT — no new model,
            // no new counter, no new query key.
            {
                auto proof =
                    aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof();
                proof.would_allow_commit =
                    !result.moving_incomplete_remap && result.pin_contract_held &&
                    result.untracked_kept_count == 0 && result.post_moving_stale_count == 0;
                if (!proof.would_allow_commit) {
                    proof.force_reason_code |=
                        aura::core::lifetime_consistency_proof::kProofReasonResidualDefer;
                }
                if (result.objects_moved > 0) {
                    proof.mutation_epoch = aura::core::current_mutation_epoch();
                }
                // Issue #3617: key the Moving-window proof on the densifying
                // evaluator's identity (Guard-enter TLS, same thread).
                aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(
                    aura::gc_hooks::current_eval_identity(), proof);
            }
            post_moving_live_canaries_.clear();
        }

        // Issue #3123 AC3: production path is the only auto-clear site.
        // Clear sticky only after the full Moving window is known:
        // !incomplete, pin held, zero untracked, no RootRemap fail.
        // Zero-move clean also clears (healthy quiet window). Incomplete
        // / blocked / stale windows leave sticky set. Soft/Force never
        // reach this block (mode != Moving).
        if (mode == LiveCompactMode::Moving && !result.moving_blocked_precondition) {
            const bool healthy = !result.moving_incomplete_remap && result.pin_contract_held &&
                                 result.untracked_kept_count == 0 &&
                                 result.root_remap_stable_ref_fail_total == 0 &&
                                 result.root_remap_closure_capture_fail_total == 0;
            if (healthy) {
                const auto reason = result.objects_moved > 0 ? kStickyClearHealthyWindow
                                                             : kStickyClearZeroMoveClean;
                clear_moving_incomplete_remap_sticky_densify_off_reason(reason);
                aura::core::lifetime::clear_general_object_pin_required_breach();
            }
        }

        invoke_compact_hook_with_deopt_();
        return result;
    }

    // Issue #2166: resolve old create-object address after Moving densify.
    // Returns nullptr if unknown (not remapped / Soft-Force path).
    // Issue #3469: previous-window keys stay (A after A→B then B→C).
    [[nodiscard]] void* resolve_object_remap(void* old_ptr) const noexcept {
        if (!old_ptr)
            return nullptr;
        auto it = last_object_remap_.find(old_ptr);
        return it == last_object_remap_.end() ? nullptr : it->second;
    }
    [[nodiscard]] void* resolve_object_remap_ro(const void* old_ptr) const noexcept {
        return resolve_object_remap(const_cast<void*>(old_ptr));
    }
    [[nodiscard]] std::size_t object_remap_size() const noexcept {
        return last_object_remap_.size();
    }
    // Issue #4244: live-tracked oracle — p currently hosts a tracked object
    // (dtors_ ptr→slot index; rebuilt post-Moving so a moved-away address
    // drops out). Complements last_object_remap_, which only holds keys for
    // addresses that relocated at least once: a never-moved live object is
    // invisible to the tombstone table.
    [[nodiscard]] bool tracks_live_object(void* p) const noexcept {
        return p != nullptr && dtor_index_.contains(p);
    }
    // Issue #4242: chase contract for bind — a tombstone may be followed
    // only when the key is NOT a current tracked identity (a live Y at a
    // recycled tombstone address: #4046 test seam / same-window collision
    // only; quarantine keeps production tables key-exclusive) AND the
    // destination is still tracked (a destroyed destination would UAF the
    // caller's copy — leave the key address in place so the #3421 refuse
    // face still resolves it and refuses the apply; quarantine keeps that
    // address un-reused for Soft). Single guarded-chase SSOT for
    // ASTArena::bind_temporary_moving_live_ptr and the any-arena walk;
    // resolve_object_remap (refuse face) is unchanged.
    [[nodiscard]] void* resolve_object_remap_for_bind(void* old_ptr) const noexcept {
        void* neu = resolve_object_remap(old_ptr);
        if (neu == nullptr)
            return nullptr;
        if (dtor_index_.contains(old_ptr)) {
            g_moving_remap_bind_live_key_keep_total.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        if (!dtor_index_.contains(neu)) {
            g_moving_remap_bind_dead_dest_keep_total.fetch_add(1, std::memory_order_relaxed);
            return nullptr;
        }
        return neu;
    }
    // Issue #4386: moved-old addresses from the latest window that reached
    // the scratch clear. Empty after a zero-move publish.
    [[nodiscard]] const std::vector<void*>& last_window_moved_old_published() const noexcept {
        return last_window_moved_old_published_;
    }
    // Issue #4396: this-window scratch, valid from relocate return until
    // the window-exit swap. The pre-unlock container rewrite reads it;
    // the published vector is still the previous window at that point.
    void copy_inflight_moved_old(std::vector<void*>& out) const noexcept {
        out.insert(out.end(), last_moving_relocated_old_.begin(), last_moving_relocated_old_.end());
    }
    // Issue #4046 test seam: one tombstone in this arena's existing
    // last_object_remap_ (the table resolve_object_remap reads).
    void note_remap_tombstone_for_test(void* old_ptr, void* new_ptr) noexcept {
        if (!old_ptr)
            return;
        last_object_remap_[old_ptr] = new_ptr;
    }
    [[nodiscard]] std::uint64_t live_compact_moving_count_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_moving_count);
    }
    [[nodiscard]] std::uint64_t objects_moved_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.objects_moved_total);
    }
    [[nodiscard]] std::uint64_t moving_blocked_precondition_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.moving_blocked_precondition_total);
    }

    // Issue #2004: backwards-compat bool wrapper. New callers should use the
    // LiveCompactMode overload above to observe the full LiveCompactResult
    // struct (bytes_reclaimed / slots_recycled / new_gen / soft_gated /
    // invalidates_pins). This wrapper returns slots_recycled (the closest
    // analogue to the prior total_marked std::size_t semantics).
    [[nodiscard]] std::size_t live_compact(bool force) noexcept {
        return live_compact(force ? LiveCompactMode::Force : LiveCompactMode::Soft).slots_recycled;
    }

    // Issue #2004: per-arena stable id (minted at construction from
    // g_arena_id_counter). Used by LifetimePin::pin(p, g, arena_id_) so
    // invalidate_all_pins_for_arena can target THIS arena's pins without
    // over-invalidating pins tied to other arenas.
    [[nodiscard]] std::uint64_t arena_id() const noexcept { return arena_id_; }

    // Issue #2004: current arena generation counter (0 initially; bumped on
    // each successful live_compact that actually changes layout). External
    // references (LifetimePin, StableNodeRef) check this to detect stale
    // post-compact pointers.
    [[nodiscard]] std::uint64_t generation() const noexcept {
        return generation_.load(std::memory_order_acquire);
    }

    // Issue #1467 / #1518: live-defrag counters (from ArenaStats).
    [[nodiscard]] std::uint64_t live_defrag_attempted_count_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_defrag_attempted_count);
    }
    [[nodiscard]] std::uint64_t live_objects_marked_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_objects_marked_total);
    }
    [[nodiscard]] std::uint64_t live_relocate_count_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_relocate_count);
    }
    [[nodiscard]] std::uint64_t compact_deopt_triggered_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.compact_deopt_triggered);
    }
    [[nodiscard]] std::uint64_t frag_post_compact_bp_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.frag_post_compact_bp);
    }

    // Issue #2004: explicit live_compact observability accessors (mirror
    // stats_.live_compact_* fields; _relaxed suffix matches the pattern used
    // by the live_defrag_* accessors above). Used by (query:arena-live-
    // compact-stats) primitive to surface the metrics to Aura Agents.
    [[nodiscard]] std::uint64_t live_compact_soft_count_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_soft_count);
    }
    [[nodiscard]] std::uint64_t live_compact_force_count_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_force_count);
    }
    [[nodiscard]] std::uint64_t live_compact_reclaimed_bytes_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_reclaimed_bytes_total);
    }
    [[nodiscard]] std::uint64_t live_compact_freelist_hits_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_freelist_hits_total);
    }
    [[nodiscard]] std::uint64_t live_compact_gen_restamps_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_gen_restamps_total);
    }
    [[nodiscard]] std::uint64_t live_compact_invalidated_pins_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_invalidated_pins_total);
    }
    // Issue #2265 Phase 3: per-arena LifetimePin remap counter (mirrors
    // process-wide g_lifetime_pin_remap_total for per-arena observability).
    [[nodiscard]] std::uint64_t live_compact_remapped_pins_total_relaxed() const noexcept {
        return static_cast<std::uint64_t>(stats_.live_compact_remapped_pins_total);
    }
    // Issue #2267: per-arena RootRemapPass counters (mirrors process atomics).
    // Issue #2381: load concurrent-safe atomics (not plain stats_ size_t).
    [[nodiscard]] std::uint64_t root_remap_stable_ref_total_relaxed() const noexcept {
        return root_remap_stable_ref_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t root_remap_stable_ref_fail_total_relaxed() const noexcept {
        return root_remap_stable_ref_fail_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t root_remap_closure_capture_total_relaxed() const noexcept {
        return root_remap_closure_capture_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t root_remap_closure_capture_fail_total_relaxed() const noexcept {
        return root_remap_closure_capture_fail_total_.load(std::memory_order_relaxed);
    }

    // Issue #2381: concurrent-safe shape_inval counter (hook invoke total).
    [[nodiscard]] std::uint64_t shape_inval_on_compact_relaxed() const noexcept {
        return shape_inval_on_compact_.load(std::memory_order_relaxed);
    }

    // Issue #187 (P0): shrink_to_fit() — convenience wrapper that
    // returns the buffer to its initial allocation size. Useful
    // after a long batch of mutations to reclaim any growth from
    // geometric buffer expansion. No-op if buffer is already at
    // initial size.
    void shrink_to_fit() noexcept {
        if (buffer_.size() > initial_size_ &&
            used_bytes_.load(std::memory_order_relaxed) < initial_size_) {
            std::size_t before = buffer_.size();
            buffer_.resize(initial_size_);
            rebuild_resource_();
            // Issue #974/#1242: rebind + clamp tier ends to current buffer size.
            // SmallObjectPool owns its own buffer — rebind still required if
            // its buffer moved; clamp hardens try_allocate against stale ends.
            small_pool_.rebind_tiers();
            std::size_t saved = before - initial_size_;
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_count++;
                stats_.last_compaction_saved = saved;
                stats_.total_compaction_saved += saved;
            }
        }
        resource_.release_free_pages();
        (void)small_pool_.release_unused_pages();
    }

    // Issue #6316: release free slab pages and unused small-pool tail pages to OS.
    std::size_t release_free_pages() noexcept {
        return resource_.release_free_pages() + small_pool_.release_unused_pages();
    }

    // Number of live tracked objects (for tests / diagnostics)
    [[nodiscard]] std::size_t live_count() const noexcept { return dtors_.size(); }

    // Issue #1518 / test seam: raw allocate without dtor tracking
    // (SmallObjectPool path when size <= 64). Used by live-compact
    // stress tests and legacy #1467 harness.
    // Issue #1546/#1554: quota-bound when arena_owner_ is set (via set_arena).
    // Issue #3326 / #3420: optional cover_slot / cover_reason pass-through
    // (same triad as allocate_checked / create_with_cover). Default
    // nullptr is Soft/compat; production required refuses both-null.
    // When slot is provided, *slot is written after allocate so densify
    // rewrite sees a live pointer.
    [[nodiscard]] void* try_allocate(std::size_t size, void** cover_slot = nullptr,
                                     const char* cover_reason = nullptr) noexcept {
        if (size == 0)
            return nullptr;
        void* ptr = allocate_raw(size, alignof(std::max_align_t), cover_slot, cover_reason);
        if (ptr && cover_slot != nullptr) {
            *cover_slot = ptr;
            if (aura::core::lifetime::general_object_pin_required_active() &&
                !aura::core::arena_policy::in_render_hotpath())
                register_external_root_slot_for_densify(cover_slot);
        }
        return ptr;
    }

    // Issue #1554: typed factory — quota check once, then allocate_raw_impl.
    // Prefer this (or Evaluator::allocate_checked) over bare try_allocate when
    // the caller needs ResourceQuotaExceeded as AuraError rather than nullptr.
    // Orphan arenas (no owner): still allocates; no ResourceQuotaExceeded.
    [[nodiscard]] aura::core::AuraResult<void*>
    allocate_checked(std::size_t size, std::size_t alignment = alignof(std::max_align_t),
                     void** cover_slot = nullptr, const char* cover_reason = nullptr) noexcept {
        if (size == 0) {
            return std::unexpected(
                aura::core::AuraError{aura::core::AuraErrorKind::InternalInvariantViolation,
                                      std::string("ASTArena::allocate_checked size==0")});
        }
        if (void* out = nullptr; quiet_small_alloc_(size, alignment, cover_slot, cover_reason, out))
            return out;
        // Issue #1663: hold shared_lock across allow_fn so clear cannot
        // destroy owner mid-callback (snapshot-then-call would UAF).
        if (has_quota_.load(std::memory_order_acquire)) {
            std::shared_lock lock(owner_mtx_);
            if (quota_allow_fn_ && arena_owner_) {
                if (!quota_allow_fn_(arena_owner_, size)) {
                    return std::unexpected(aura::core::AuraError{
                        aura::core::AuraErrorKind::ResourceQuotaExceeded,
                        std::string("ASTArena::allocate_checked: resource quota exceeded (") +
                            std::to_string(size) + " bytes)"});
                }
            }
        }
        // Quota already enforced (or unbound) — do not re-enter allow_fn.
        // Issue #3180: forward cover_slot/cover_reason to allocate_raw_impl so
        // hot-path callers (Evaluator / CompilerService) can declare cover at
        // the allocate site and skip the implicit uncovered bump.
        // Issue #4021: after success, write *cover_slot and re-register like
        // try_allocate / create_with_cover so mid-window densify sees a live
        // pointer (API parity; no-cover callers unchanged).
        void* ptr = allocate_raw_impl(size, alignment, cover_slot, cover_reason);
        if (!ptr) {
            return std::unexpected(
                aura::core::AuraError{aura::core::AuraErrorKind::ArenaOutOfMemory,
                                      std::string("ASTArena::allocate_checked: OOM")});
        }
        if (cover_slot != nullptr) {
            *cover_slot = ptr;
            if (aura::core::lifetime::general_object_pin_required_active() &&
                !aura::core::arena_policy::in_render_hotpath())
                register_external_root_slot_for_densify(cover_slot);
        }
        return ptr;
    }

private:
    // Type-erased destructor pair. The thunk is bound at the create<T>
    // call site to call ~T() on the specific type, so a single
    // vector<DtorEntry> can host heterogeneous Ts.
    // Issue #2166: size/align enable opt-in Moving densify + object_remap_.
    struct DtorEntry {
        void* ptr = nullptr;
        void (*dtor)(void*) = nullptr;
        std::size_t size = 0;
        std::size_t align = 0;
    };

    // Issue #2166: densify tracked small-pool create objects for Moving.
    // Snapshot → freelist recycle (no dtor) → reallocate → memcpy → remap.
    // Non-small-pool / untracked slots stay put. Avoids allocate_raw_impl
    // auto-compact re-entry. Returns count of objects whose address changed.
    // Issue #2495: returns the count of external identity-drops via the
    // out-parameter (alloc-fail restore / same-window collision) so
    // LiveCompactResult can set moving_incomplete_remap when
    // objects_moved > 0 && untracked_kept_count > 0 (failure-closed
    // against false safety under production Moving default).
    // Issue #3600: kept-large / degenerate dtor entries are tracked and
    // address-stable — they are NOT external-root misses and no longer
    // increment the count (a mixed-size arena publishes a green Moving
    // window when every moved referent has slot/pin/RootRemap cover).
    [[nodiscard]] std::size_t
    relocate_tracked_objects_for_moving_(std::size_t* out_untracked_kept_count = nullptr) noexcept {
        // Issue #3469: keep previous-window keys across relocate so
        // resolve_object_remap(A) still hits after A→B then B→C.
        // Same map type — not a second pin/GC registry. Empty dtors
        // still preserve tombstones (no extra Soft walk).
        auto prev_remap = std::move(last_object_remap_);
        last_object_remap_.clear();
        // Issue #3633: per-window scratch reset — holds ONLY this
        // window's physically-relocated old addresses (neu != old).
        last_moving_relocated_old_.clear();
        if (dtors_.empty()) {
            last_object_remap_ = std::move(prev_remap);
            return 0;
        }
        // Issue #4415: one exclusion across every recycle and the later
        // try_allocate. Missed lock → recycle nothing; old addresses stay.
        SmallObjectPool::MovingFreelistGuard freelist_guard(small_pool_);
        if (freelist_guard.denied()) {
            last_object_remap_ = std::move(prev_remap);
            return 0;
        }

        struct Pending {
            void* old = nullptr;
            void (*dtor)(void*) = nullptr;
            std::size_t size = 0;
            std::size_t align = 0;
            std::vector<std::byte> bytes;
        };
        std::vector<Pending> pending;
        pending.reserve(dtors_.size());
        std::vector<DtorEntry> kept;
        kept.reserve(dtors_.size());

        // Issue #3600: no local untracked counter. Kept-large / degenerate
        // dtor entries stay on dtors_ at the old address (tracked, address
        // stable) and are NOT external-root misses; the out-parameter now
        // carries only alloc-fail restore / same-window collision drops.
        // Pre-densify count_pre_densify_untracked_external_roots_ remains
        // the SSOT signal for uncovered external roots (#2973/#3017).

        for (auto& e : dtors_) {
            if (!e.ptr || e.size == 0 || e.dtor == nullptr) {
                kept.push_back(e);
                continue;
            }
            // Only densify freelist-reclaimable small-pool objects.
            // Issue #3600: kept-large is a tracked, address-stable dtor
            // entry — NOT an untracked external root. Do not feed the
            // incomplete gate: a mixed-size arena (small + >kMaxSmallSize
            // tracked) must still publish a green Moving window when every
            // moved referent has slot/pin/RootRemap cover.
            if (!small_pool_.owns(e.ptr) || e.size > SmallObjectPool::kMaxSmallSize) {
                kept.push_back(e);
                continue;
            }
            Pending p;
            p.old = e.ptr;
            p.dtor = e.dtor;
            p.size = e.size;
            p.align = e.align != 0 ? e.align : alignof(std::max_align_t);
            p.bytes.resize(e.size);
            std::memcpy(p.bytes.data(), e.ptr, e.size);
            // Recycle WITHOUT dtor — object remains logically live at new addr.
            if (!small_pool_.recycle(e.ptr, e.size)) {
                kept.push_back(e);
                continue;
            }
            pending.push_back(std::move(p));
        }

        // Ascending size → denser tier packing after freelist reverse LIFO.
        std::stable_sort(
            pending.begin(), pending.end(),
            [](const Pending& a, const Pending& b) noexcept { return a.size < b.size; });

        // Issue #4415: slots are on the freelist and not yet reused.
        // The hook runs while this thread still holds the exclusion.
        if (freelist_guard.exclusive()) {
            if (auto* hook = g_moving_freelist_held_hook.load(std::memory_order_relaxed))
                hook(g_moving_freelist_held_hook_ctx.load(std::memory_order_relaxed));
        }

        std::size_t moved = 0;
        std::size_t pending_index = 0; // Issue #4329: index-targeted inject
        for (auto& p : pending) {
            // Issue #4329: capture and advance the stable-sorted index once
            // (the !neu path continues early — keep a single increment).
            const std::size_t this_index = pending_index++;
            // Issue #3435: test-only alloc-fail injection (AC5). When armed,
            // treat the post-recycle allocation as failed (skip try_allocate
            // + pmr fallback) so the restore-to-old fail-closed path runs.
            // Issue #4329: index-targeted variant — fail exactly the K-th
            // pending (see g_relocate_alloc_fail_inject_index_for_test).
            // Production: one or two relaxed loads per pending, zero
            // behavior change.
            void* neu = nullptr;
            const auto fail_idx =
                g_relocate_alloc_fail_inject_index_for_test.load(std::memory_order_relaxed);
            const bool injected_fail =
                (fail_idx >= 0 && static_cast<std::size_t>(fail_idx) == this_index) ||
                (fail_idx < 0 &&
                 g_relocate_alloc_fail_inject_remaining.load(std::memory_order_relaxed) != 0);
            if (injected_fail) {
                if (fail_idx < 0)
                    g_relocate_alloc_fail_inject_remaining.fetch_sub(1, std::memory_order_relaxed);
            } else {
                // Prefer freelist; skip allocate_raw_impl (auto-compact re-entry).
                neu = small_pool_.try_allocate(p.size);
                if (!neu) {
                    // Should be rare: freelist held recycled slots. Fall back pmr.
                    try {
                        neu = resource_.allocate(p.size, p.align);
                        used_bytes_.fetch_add(p.size, std::memory_order_relaxed);
                        {
                            std::scoped_lock<std::mutex> lock(stats_mu_);
                            stats_.used += p.size;
                        }
                    } catch (...) {
                        neu = nullptr;
                    }
                }
            }
            if (!neu) {
                // Issue #3435: the object already left its old slot (recycled
                // above). Do NOT drop it from dtors_ — restore tracking at the
                // old address so no hole is committed (UAF / lost-object
                // bypass: external pin / slot / canary may still hold old).
                // Issue #3464: but if a *different* pending already reused
                // p.old (small_pool_.try_allocate returned another pending's
                // old), adding a second DtorEntry at the colliding address
                // would alias the arena table — two live objects sharing one
                // pointer. Detect same-window collision: p.old is already
                // owned by `kept` (a prior pending's committed neu) or
                // remapped in last_object_remap_.
                // Issue #4243: when the collision is real the identity must
                // NOT be dropped (the #3464 arm's old behavior) — the loser's
                // storage was recycled and reused, so dropping its DtorEntry
                // leaked the object (no dtor) while a pin / linear root that
                // still held p.old silently named the winner. Restore the
                // loser to a fresh tracked slot instead; the identity is
                // NEVER dropped and no dtor is skipped. The caller folds
                // untracked_kept_count > 0 into moving_incomplete_remap +
                // pin_contract_held=false + production sticky-off (#2495
                // face), so Phase-5 cannot publish a green Moving window
                // after a partial relocate.
                bool collided = false;
                for (const auto& ke : kept) {
                    if (ke.ptr == p.old) {
                        collided = true;
                        break;
                    }
                }
                if (!collided && last_object_remap_.find(p.old) != last_object_remap_.end()) {
                    collided = true;
                }
                if (!collided) {
                    kept.push_back(DtorEntry{p.old, p.dtor, p.size, p.align});
                } else {
                    // Issue #4329: the loser's payload exists ONLY in the
                    // entry mirror (p.bytes) — its old slot was recycled and
                    // is now owned by the winner. A bare DtorEntry{fresh}
                    // without a memcpy left the identity on uninitialized
                    // bytes, and a missing last_object_remap_[p.old] left
                    // external pointers naming the winner.
                    void* fresh = nullptr;
                    if (g_relocate_collision_fresh_fail_inject_remaining.load(
                            std::memory_order_relaxed) != 0) {
                        g_relocate_collision_fresh_fail_inject_remaining.fetch_sub(
                            1, std::memory_order_relaxed);
                    } else {
                        fresh = small_pool_.try_allocate(p.size);
                        if (!fresh) {
                            try {
                                fresh = resource_.allocate(p.size, p.align);
                                used_bytes_.fetch_add(p.size, std::memory_order_relaxed);
                                {
                                    std::scoped_lock<std::mutex> lock(stats_mu_);
                                    stats_.used += p.size;
                                }
                            } catch (...) {
                                fresh = nullptr;
                            }
                        }
                    }
                    g_relocate_collision_restore_total.fetch_add(1, std::memory_order_relaxed);
                    if (fresh) {
                        // Issue #4329: restore the payload from the entry
                        // mirror, publish the chase (p.old is the winner's
                        // committed slot — pointers that name the loser
                        // resolve to fresh, pointers that name the winner
                        // keep resolving to p.old), then track the identity
                        // at fresh. The window stays red via
                        // untracked_kept_count — a partial relocate is never
                        // a green publish.
                        std::memcpy(fresh, p.bytes.data(), p.size);
                        last_object_remap_[p.old] = fresh;
                        kept.push_back(DtorEntry{fresh, p.dtor, p.size, p.align});
                    } else {
                        // Issue #4329: no slot anywhere — fail closed on the
                        // mirror instead of pushing an alias DtorEntry on
                        // p.old (two entries sharing the winner's address:
                        // double dtor / dtor on foreign bytes). The
                        // byte-exact mirror is a valid object image; destroy
                        // it now and consume the identity (dtor fires once,
                        // not zero, not twice). Window stays red.
                        p.dtor(p.bytes.data());
                    }
                }
                if (out_untracked_kept_count)
                    ++*out_untracked_kept_count;
                continue;
            }
            std::memcpy(neu, p.bytes.data(), p.size);
            kept.push_back(DtorEntry{neu, p.dtor, p.size, p.align});
            last_object_remap_[p.old] = neu;
            if (neu != p.old) {
                ++moved;
                // Issue #3633: track the relocation for the window-exit
                // moved-vs-covered reconciliation (denominator = objects
                // that actually changed address this window).
                last_moving_relocated_old_.push_back(p.old);
            }
        }
        dtors_ = std::move(kept);
        rebuild_dtor_index_(); // Issue #3456: pointers moved; rebuild ptr→slot
        // Issue #3469: fold previous-window keys. Skip addresses that
        // are live this window (new-map key or value) — those are
        // post-move identities, not tombstones. Chase one hop through
        // the current map so A→B then B→C becomes A→C.
        if (!prev_remap.empty()) {
            std::unordered_set<void*> live_new;
            live_new.reserve(last_object_remap_.size() * 2);
            // #4936: membership only. Pointer-key order must not change the set.
            for (void* old_ptr : last_object_remap_ | std::views::keys) {
                if (old_ptr)
                    live_new.insert(old_ptr);
            }
            for (void* new_ptr : last_object_remap_ | std::views::values) {
                if (new_ptr)
                    live_new.insert(new_ptr);
            }
            for (const auto& [old_ptr, dest] : prev_remap) {
                if (!old_ptr || live_new.contains(old_ptr))
                    continue;
                void* latest = dest;
                if (latest) {
                    auto it = last_object_remap_.find(latest);
                    if (it != last_object_remap_.end() && it->second)
                        latest = it->second;
                }
                last_object_remap_[old_ptr] = latest;
            }
        }
        return moved;
    }

    void note_dtor_entry_(void* p, void (*dtor)(void*), std::size_t sz, std::size_t al) noexcept {
        dtors_.push_back({p, dtor, sz, al});
        if (p)
            dtor_index_[p] = dtors_.size() - 1;
    }

    void swap_remove_dtor_at_(std::size_t i) noexcept {
        if (i >= dtors_.size())
            return;
        void* p = dtors_[i].ptr;
        const std::size_t last = dtors_.size() - 1;
        if (i != last) {
            dtors_[i] = dtors_[last];
            if (dtors_[i].ptr)
                dtor_index_[dtors_[i].ptr] = i;
        }
        dtors_.pop_back();
        if (p)
            dtor_index_.erase(p);
    }

    void rebuild_dtor_index_() noexcept {
        dtor_index_.clear();
        dtor_index_.reserve(dtors_.size());
        for (std::size_t i = 0; i < dtors_.size(); ++i) {
            if (void* p = dtors_[i].ptr)
                dtor_index_[p] = i;
        }
    }

    void run_destructors() noexcept {
        // Reverse order: last-constructed destroyed first, matching
        // LIFO stack discipline and the C++ standard library's
        // destroy(deallocate, alloc, ...) semantics.
        for (auto it = dtors_.rbegin(); it != dtors_.rend(); ++it) {
            it->dtor(it->ptr);
        }
        dtors_.clear();
        dtor_index_.clear(); // Issue #3456
        // Issue #2971: drop auto-wired inventory with the objects. Soft
        // path: vector is empty → no extra work beyond the empty check.
        if (!intermediate_creates_.empty()) {
            const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
                densify_external_roots_mtx_);
            for (void* p : intermediate_creates_)
                external_roots_for_densify_.erase(p);
            intermediate_creates_.clear();
        }
    }

    // Issue #2971: record a required-regime create. Extends the existing
    // wire_general_object_create_pair* adoption surface (auto_wire_total)
    // plus #2775 prep-root set so #2935 known-root inventory can see the
    // intermediate as densify-visible. Not a LifetimePin — live pins
    // would trip live_pin_count() and block all Moving.
    //
    // Issue #3093: value-only prep is OBSERVABILITY only, not safe cover
    // (#3017). Callers that allocate intermediate buffers and stash the
    // raw `void*` in a non-registered location (stack local, non-slot field,
    // temporary) should declare cover via `note_intermediate_create_with_cover_`
    // (slot / pin / EXEMPT triad). This fallback is kept for backward compat
    // but bumps `g_intermediate_create_value_only_total` so #3093 linter can
    // flag production call sites that don't declare cover.
    void note_intermediate_create_auto_wire_(void* p) noexcept {
        if (!p)
            return;
        {
            const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
                densify_external_roots_mtx_);
            intermediate_creates_.push_back(p);
        }
        // Issue #4145: the value-only dual-track (dual of the #3156
        // with_cover_ both-null arm) is unreachable under production
        // required. A new allocate/create site, a gate bypass, or a
        // Soft/required latch race that reached this helper under
        // required previously left a value-only densify root — soak
        // invariant value_only_total==0 broken and sticky-off until
        // recovery. Fail-closed into the same #3156 inventory arm:
        // the push_back above feeds has_unpinned_intermediate_creates_()
        // so the next pre-move gate blocks (sticky-off, no relocate)
        // and the uncovered counter names the residual caller.
        // register_external_root_for_densify / note_general_object_create_auto_wire
        // / value-only bump stay required-face unreachable (AC1); Soft /
        // Off keeps the zero-cost auto-wire contract below (single
        // required-active relaxed load + branch, AC2).
        if (aura::core::lifetime::general_object_pin_required_active()) {
            g_intermediate_create_uncovered_under_required_total.fetch_add(
                1, std::memory_order_relaxed);
            return;
        }
        aura::core::lifetime::note_general_object_create_auto_wire();
        register_external_root_for_densify(p);
        g_intermediate_create_value_only_total.fetch_add(1, std::memory_order_relaxed);
    }

public:
    // Issue #3180: cover-aware intermediate create helper is public so
    // production allocate call sites (Evaluator / CompilerService / etc.)
    // can declare cover at the allocate site. See comment block above
    // private note_intermediate_create_auto_wire_ for the slot /
    // pin / EXEMPT triad semantics.
    // Issue #3093: cover-aware intermediate create. Caller declares the
    // cover path explicitly per the slot / pin / EXEMPT triad:
    //   - slot != null → register_external_root_slot_for_densify(slot)
    //     (rewrite path: densify updates *slot alongside the canary list).
    //     Still observes the intermediate as densify-visible (#2935
    //     known-root inventory).
    //   - reason != null → caller EXEMPTs with a stable reason string
    //     (`GENERAL_OBJECT_PIN_EXEMPT(reason)` at the call site + this
    //     helper marks the intermediate as exempt so inventory does not
    //     false-block densify).
    //   - both null + production required (Issue #3156) → inventory
    //     intermediate_creates_ for pre-densify fail-closed scan + bump
    //     g_intermediate_create_uncovered_under_required_total (additive
    //     migration metric, NOT value-only). Soft / Off / render-hotpath
    //     fallback remains value-only auto-wire (backward compat).
    // Quiet path: required-off / Soft / null p → no extra work.
    void note_intermediate_create_with_cover_(void* p, void** slot, const char* reason) noexcept {
        if (!p)
            return;
        if (slot != nullptr) {
            // Slot rewrite path: densify will rewrite *slot when the
            // intermediate moves. Observe as densify-visible (#2935).
            register_external_root_slot_for_densify(slot);
            {
                const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
                    densify_external_roots_mtx_);
                intermediate_creates_.push_back(p);
            }
            aura::core::lifetime::note_general_object_create_auto_wire();
            g_intermediate_create_with_cover_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (reason != nullptr) {
            // EXEMPT path: caller declares the intermediate will not
            // survive a densify window. Remove from intermediate_creates_
            // so has_unpinned_intermediate_creates_() does not false-block.
            (void)reason; // reason is documented at the call site via
            // GENERAL_OBJECT_PIN_EXEMPT(reason) macro (linter-enforced).
            erase_intermediate_create_(p);
            g_intermediate_create_with_cover_total.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // Issue #3156 / #3420: required + both null. Factory allocate
        // refuses this case in allocate_raw_impl (no live object). Direct
        // leftover notes still inventory so pre-densify
        // has_unpinned_intermediate_creates_() fail-closes. NEVER call
        // note_intermediate_create_auto_wire_ here under required.
        if (aura::core::lifetime::general_object_pin_required_active()) {
            {
                const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
                    densify_external_roots_mtx_);
                intermediate_creates_.push_back(p);
            }
            g_intermediate_create_uncovered_under_required_total.fetch_add(
                1, std::memory_order_relaxed);
            return;
        }
        // Soft / Off / render-hotpath: backward-compat value-only fallback
        // (value-only prep per #3017 — observability only, not safe cover).
        // Bumped to value-only counter so the #3093 linter can flag
        // production call sites that don't declare cover (AC3 zero-cost
        // contract — single load + branch + atomic bump on Soft path).
        note_intermediate_create_auto_wire_(p);
    }

    // Issue #3053: try_allocate / allocate_checked / create share
    // allocate_raw_impl. Soft / unset / render is a single
    // required-active load (AC3).
    // Issue #3156: under production required, route through
    // note_intermediate_create_with_cover_(ptr, nullptr, nullptr) instead
    // of the legacy note_intermediate_create_auto_wire_ (value-only).
    // with_cover_ under required + both null now fail-closes via the
    // new uncovered metric + intermediate_creates_ inventory
    // (has_unpinned_intermediate_creates_() → block + sticky-off).
    // Soft / Off / render-hotpath unchanged (single required load + branch).
    // Issue #3180: optional slot/reason pass-through so hot-path callers
    // can declare cover at the allocate site. Default nullptr/nullptr
    // preserves legacy behavior (uncovered metric bump under required).
    // Issue #3326: create_with_cover / try_allocate cover args thread
    // through this same path so cover-compliant factories skip the
    // both-null uncovered bump.
    // Issue #3214: small-pool identity (kMaxSmallSize / owns) remains
    // the densify-relocate set, but pmr fallback and size > kMaxSmallSize
    // still note — required + uncovered cannot bypass inventory /
    // last_object_remap_ cover triad. Reuses with_cover_ inventory.
    void maybe_note_allocate_intermediate_(void* ptr, std::size_t size, void** slot = nullptr,
                                           const char* reason = nullptr) noexcept {
        if (!ptr)
            return;
        if (!aura::core::lifetime::general_object_pin_required_active())
            return;
        if (aura::core::arena_policy::in_render_hotpath())
            return;
        if (size <= SmallObjectPool::kMaxSmallSize && small_pool_.owns(ptr)) {
            note_intermediate_create_with_cover_(ptr, slot, reason);
            return;
        }
        // Issue #3214: non-small / pmr-fallback densify-tracked allocate.
        note_intermediate_create_with_cover_(ptr, slot, reason);
    }

    void erase_intermediate_create_(void* p) noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (!p || intermediate_creates_.empty())
            return;
        auto it = std::find(intermediate_creates_.begin(), intermediate_creates_.end(), p);
        if (it != intermediate_creates_.end()) {
            *it = intermediate_creates_.back();
            intermediate_creates_.pop_back();
        }
        external_roots_for_densify_.erase(p);
    }

    [[nodiscard]] bool has_unpinned_intermediate_creates_() const noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (intermediate_creates_.empty())
            return false;
        std::unordered_set<void*> covered;
        aura::core::lifetime::collect_pinned_ptrs_for_arena(arena_id_, covered);
        for (void** slot : external_root_slots_for_densify_) {
            if (slot && *slot)
                covered.insert(*slot);
        }
        for (void* p : intermediate_creates_) {
            if (p && covered.find(p) == covered.end())
                return true;
        }
        return false;
    }

    // Issue #2973 / #3017: declared external roots (#2775 value-only /
    // #2935 inventory) that would actually move and are not covered by a
    // registered slot or LifetimePin. Value-only prep is observability
    // only — it does not count as safe cover. Empty prep set → 0 without
    // a dtors_ walk (Soft/no-registration stays cheap even if called).
    [[nodiscard]] std::size_t count_pre_densify_untracked_external_roots_() const noexcept {
        const std::scoped_lock<std::recursive_mutex> densify_roots_lock(
            densify_external_roots_mtx_);
        if (external_roots_for_densify_.empty())
            return 0;
        std::unordered_set<void*> covered;
        aura::core::lifetime::collect_pinned_ptrs_for_arena(arena_id_, covered);
        for (void** slot : external_root_slots_for_densify_) {
            if (slot && *slot)
                covered.insert(*slot);
        }
        std::size_t untracked = 0;
        // #4936: a count. Pointer-key order does not change the total.
        for (void* p : external_roots_for_densify_ | std::views::all) {
            if (!p || covered.count(p))
                continue;
            bool would_move = false;
            for (const auto& e : dtors_) {
                if (e.ptr != p)
                    continue;
                if (e.size == 0 || e.dtor == nullptr)
                    break;
                if (small_pool_.owns(e.ptr) && e.size <= SmallObjectPool::kMaxSmallSize)
                    would_move = true;
                break;
            }
            if (would_move)
                ++untracked;
        }
        return untracked;
    }

    // Issue #187 (P0) + Issue #300 follow-up #3 (real root
    // cause of the heap-use-after-free on FlatAST::binding_gens_):
    // after compact()/defrag() shrinks buffer_, the resource_'s
    // internal bump pointer is still pointing somewhere in the
    // (old) buffer. The OLD release()-to-start behavior allowed
    // the next allocation to overlap the live prefix where
    // earlier FlatASTs were still alive (dtors_ still held
    // pointers to them) — heap-use-after-free when the arena
    // was destroyed.
    //
    // Fix: don't reset the bump pointer at all. Just leave it
    // wherever the previous allocations left it (which equals
    // the start of the buffer + stats_.used, i.e., right past
    // the live data). The next allocation lands there, no
    // overlap. This is also what compact()/defrag() want
    // semantically: reclaim the unused tail without disturbing
    // live objects.
    //
    // Note: this only works if the bump pointer is still
    // pointing into the original block. UninitByteBuf::resize
    // with n <= cap_ keeps the allocation and the data pointer,
    // so the bump stays valid even though buffer_.size() shrank.
    // The bump might point past the new size, but those bytes
    // are still allocated, so accessing them is safe (the
    // resource just treats the bytes as allocatable). Shrinking
    // size() does not return pages to the OS.
    void rebuild_resource_() noexcept {
        // Intentionally empty: don't reset the bump pointer.
        // See the comment above for why this is the correct
        // behavior post-#300 follow-up #3.
        // (Previously called resource_.release() which reset
        // to buffer_.data() — that triggered the UAF.)
    }

    // Issue #1519: post(ptr != nullptr) on success path — pmr allocate
    // throws on OOM rather than returning null; small-pool path returns
    // non-null on hit.
    // Issue #1546 / #1554: when arena_owner_ + quota_allow_fn_ reject,
    // returns nullptr without allocating. Typed path:
    // ASTArena::allocate_checked / Evaluator::allocate_checked.
    void* allocate_raw(std::size_t size, std::size_t alignment, void** cover_slot = nullptr,
                       const char* cover_reason = nullptr) pre(size > 0)
        pre(alignment > 0 && (alignment & (alignment - 1)) == 0) {
        // ── Resource quota (Issue #1546 / #1481 / #1554 / #1663) ──
        // Owner-threaded Evaluator::check_arena_quota (or equivalent).
        // Orphan arenas skip this branch entirely.
        // Issue #1663: hold shared_lock across allow_fn so concurrent
        // set/clear cannot tear the pair AND ~Evaluator cannot destroy
        // owner mid-callback (unique_lock waits for shared_lock release).
        // allow_fn must not call set/clear_arena_owner (deadlock).
        // Issue #5536: one acquire load when no quota is published.
        if (has_quota_.load(std::memory_order_acquire)) {
            std::shared_lock lock(owner_mtx_);
            if (quota_allow_fn_ && arena_owner_) {
                if (!quota_allow_fn_(arena_owner_, size)) {
                    // Rejected — no allocation, no stats bump.
                    return nullptr;
                }
            }
        }
        return allocate_raw_impl(size, alignment, cover_slot, cover_reason);
    }

    // Body of allocate_raw after quota gate (Issue #1554 split).
    // Issue #3180: optional cover_slot/cover_reason pass-through so hot-path
    // callers (Evaluator / CompilerService) can declare cover at the
    // allocate site and skip the implicit uncovered bump under required.
    // Issue #3420: production required + both-null densify-tracked
    // allocate refuses (nullptr) and bumps the existing uncovered
    // metric. Soft / render: one required_active load, no pin atomics.
    [[nodiscard]] bool factory_uncovered_refused_(void** cover_slot,
                                                  const char* cover_reason) noexcept {
        if (!aura::core::lifetime::general_object_pin_required_active())
            return false;
        if (aura::core::arena_policy::in_render_hotpath())
            return false;
        if (cover_slot != nullptr || cover_reason != nullptr)
            return false;
        g_intermediate_create_uncovered_under_required_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
        return true;
    }

    void* allocate_raw_impl(std::size_t size, std::size_t alignment, void** cover_slot = nullptr,
                            const char* cover_reason = nullptr) {
        if (factory_uncovered_refused_(cover_slot, cover_reason))
            return nullptr;
        // ── GC integration (Issue #113 Phase 4) ──────────
        // Check the safepoint before allocating. This lets a
        // compute-heavy fiber that doesn't yield for long
        // stretches be interrupted by the GC. The check is
        // an atomic load + branch — ~1 ns in the hot path.
        // When the GC subsystem is not initialized (stdin mode
        // or pre-scheduler), g_arena_safepoint_check is null
        // and this is a no-op.
        aura::gc_hooks::safepoint_check();

        // ── Alloc accounting (Issue #113 Phase 4) ─────────
        // Optional: bump the GC's alloc counter so it can
        // decide when to trigger a collection cycle. No-op
        // when the collector is not wired up.
        aura::gc_hooks::record_alloc();

        // Try small-object pool first (for objects <= 64 bytes)
        if (size <= SmallObjectPool::kMaxSmallSize) {
            void* ptr = small_pool_.try_allocate(size);
            if (ptr) {
                aura::core::cpp26::record_hotpath_invariant_hit_sampled();
                contract_assert(ptr != nullptr);
                // Issue #3053: required-regime allocate paths join the
                // same intermediate inventory as create<T> (AC1). Soft /
                // unset is a single atomic load (AC3).
                maybe_note_allocate_intermediate_(ptr, size, cover_slot, cover_reason);
                maybe_auto_compact_on_alloc();
                return ptr;
            }
            // Issue #658: tier exhausted — fall through to main pmr arena.
            arena_small_tier_fallback_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #743: tier pressure → defer live defrag at next safe point.
            (void)request_defrag();
            aura::core::cpp26::record_hotpath_invariant_hit_sampled();
        }

        // Allocate from main pmr buffer
        void* ptr = resource_.allocate(size, alignment);
        contract_assert(ptr != nullptr); // Issue #1519
        used_bytes_.fetch_add(size, std::memory_order_relaxed);
        // Issue #5536: stats().used is overlaid from used_bytes_ plus the
        // small pool. Do not take stats_mu_ on this path.
        // Issue #3214: pmr / large / small-pool-fallback allocate joins
        // the same cover triad as the small-pool hit path (maybe_note
        // is a single required-active load on Soft / Off).
        maybe_note_allocate_intermediate_(ptr, size, cover_slot, cover_reason);
        maybe_auto_compact_on_alloc();
        return ptr;
    }

    // Issue #685: auto-compact / defrag when fragmentation or
    // small-pool pressure exceeds thresholds (alloc-path policy).
    //
    // Issue #300 follow-up: respect the defrag-requested flag
    // ONLY when there's actual fragmentation to fix. Calling
    // defrag() on a low-frag arena (when want_defrag is set)
    // would clear the request flag without doing useful work,
    // losing the user's pending request. The fix: also
    // require frag_high to act on want_defrag. small_high
    // still triggers compact() (no flag interaction).
    // Same ratio as ArenaStats::fragmentation_ratio, without the stats copy.
    [[nodiscard]] double fragmentation_ratio_now() const noexcept {
        const std::size_t cap = buffer_.size() + small_pool_.capacity();
        if (cap == 0)
            return 0.0;
        const std::size_t used_now =
            used_bytes_.load(std::memory_order_relaxed) + small_pool_.allocated();
        if (used_now >= cap)
            return 0.0;
        return static_cast<double>(cap - used_now) / static_cast<double>(cap);
    }

    // True when compact() would lower buffer_.size(). Matches compact()'s
    // empty-arena floor and adaptive-headroom target. A high published
    // frag ratio can be the untouched 3 MiB small-pool reservation; that
    // ratio alone must not force a stats() copy when the main buffer
    // cannot shrink.
    [[nodiscard]] bool main_buffer_can_shrink() const noexcept {
        const std::size_t before = buffer_.size();
        const std::size_t used_now = used_bytes_.load(std::memory_order_relaxed);
        if (used_now == 0)
            return before > ::aura::scale::kOneK;
        if (used_now >= before)
            return false;
        const double headroom_ratio = aura::core::arena_policy::current_adaptive_headroom();
        const std::size_t headroom_bytes =
            static_cast<std::size_t>(static_cast<double>(used_now) * headroom_ratio);
        std::size_t target = ::aura::scale::kOneK;
        while (target < used_now + headroom_bytes)
            target *= 2;
        return target < before;
    }

    // Issue #5536: true when this alloc must run the compact policy.
    // Small-pool pressure matches utilization() >= 0.85 with an integer
    // compare so the quiet path does not divide two doubles. Every signal
    // is loaded on each call: a one-alloc test after request_defrag, dirty
    // cascade, or fiber install still enters the policy.
    [[nodiscard]] bool alloc_policy_signal_() const noexcept {
        if (main_buffer_can_shrink())
            return true;
        const std::size_t used = small_pool_.allocated();
        if (used * ::aura::scale::kHundred >= SmallObjectPool::kSmallPoolSize * 85)
            return true;
        if (defrag_requested())
            return true;
        if (aura::core::arena_policy::dirty_cascade_pending.load(std::memory_order_acquire))
            return true;
        if (aura::core::arena_policy::peek_shape_churn())
            return true;
        if (aura::core::arena_policy::peek_mutation_pressure())
            return true;
        if (aura::core::arena_policy::peek_jit_deopt_pressure())
            return true;
        if (aura::gc_hooks::fiber_active())
            return true;
        if (aura::core::arena_policy::peek_live_pressure())
            return true;
        return false;
    }

    // Issue #5536: unbound allocate_checked of a small object with no cover.
    // Returns true only when *out is the new pointer. A tier miss returns
    // false with nothing consumed so allocate_raw_impl can request_defrag.
    // Pin-required stays on allocate_raw_impl (factory refuse + maybe_note).
    [[nodiscard]] bool quiet_small_alloc_(std::size_t size, std::size_t alignment,
                                          void** cover_slot, const char* cover_reason,
                                          void*& out) noexcept {
        if (cover_slot != nullptr || cover_reason != nullptr)
            return false;
        if (size == 0 || size > SmallObjectPool::kMaxSmallSize)
            return false;
        if (alignment != alignof(std::max_align_t))
            return false;
        if (has_quota_.load(std::memory_order_acquire))
            return false;
        if (aura::core::lifetime::general_object_pin_required_active())
            return false;
        // Same order as allocate_raw_impl: safepoint, then accounting, then bump.
        aura::gc_hooks::safepoint_check();
        aura::gc_hooks::record_alloc();
        void* ptr = small_pool_.try_allocate(size);
        if (!ptr)
            return false;
        if (alloc_policy_signal_())
            maybe_auto_compact_on_alloc();
        out = ptr;
        return true;
    }

    void maybe_auto_compact_on_alloc() noexcept {
        // Issue #685 / #743 / #1621: smart auto-compact policy —
        // frag + small-pool util + dirty cascade + Shape churn +
        // defrag_req, soft-gated on render hot path, fiber-safe
        // safepoint when a fiber is active.
        //
        // Issue #5536: a quiet arena (main buffer cannot shrink, small
        // pool under 85%, no pending signal) cannot compact. Skip stats()
        // and evaluate_auto_compact_policy, and do not divide utilization()
        // on that path. The dynamic frag threshold never drops below
        // kFragThresholdMin; soft-frag still needs mutation, live pressure,
        // or a defrag request, all of which alloc_policy_signal_ loads.
        //
        // Issue #3404: `auto_alloc_trigger_count` (and the
        // `saved = 1` amortisation bookkeeping) only increments on
        // REAL Moving success (objects_moved > 0 || bytes_reclaimed
        // > 0) OR a non-auto-arm `compact()` path OR a real defrag
        // (freelist holes reclaimed). Soft fallback paths
        // (no-hook / moving_blocked_precondition / pin-guard) must
        // NOT bump `auto_alloc_trigger_count` — Agent dashboards
        // would otherwise read the counter as "auto-arm worked" when
        // it only Soft-marked and frag stayed. Source-cite anchor
        // for AC1; the Soft fallback paths branch around
        // `auto_alloc_trigger_count++` below.
        // Published frag stays high while the small pool's 3 MiB
        // reservation is empty; compact() is a no-op in that state.
        if (!alloc_policy_signal_())
            return;
        const bool render_hp = aura::core::arena_policy::in_render_hotpath();
        const double small_now = small_pool_.utilization();
        const bool dirty_pending =
            aura::core::arena_policy::dirty_cascade_pending.load(std::memory_order_acquire);
        const bool shape_pending = aura::core::arena_policy::peek_shape_churn();
        const bool want_defrag = defrag_requested();
        const bool fiber = aura::gc_hooks::fiber_active();
        if (render_hp) {
            aura::core::arena_policy::record_compact_soft_gated_render();
            // Still evaluate for metrics (soft-gate count).
            (void)aura::core::arena_policy::evaluate_auto_compact_policy(
                fragmentation_ratio_now(), want_defrag, dirty_pending, shape_pending, fiber,
                /*render_hotpath=*/true, small_now);
            return;
        }
        const auto snap = stats();
        // Peek then consume so a no-trigger path does not drop signals
        // that boundary-exit / fiber probes still need.
        const auto decision = aura::core::arena_policy::evaluate_auto_compact_policy(
            snap.fragmentation_ratio(), want_defrag, dirty_pending, shape_pending, fiber,
            /*render_hotpath=*/false, small_pool_.utilization());
        if (!decision.should_compact)
            return;
        // Consume signals only when we act (avoid lost wakeups).
        (void)aura::core::arena_policy::consume_dirty_cascade();
        (void)aura::core::arena_policy::consume_shape_churn();
        // Issue #1919: clear AI/JIT pressure after acting so thresholds re-settle.
        (void)aura::core::arena_policy::consume_mutation_pressure();
        (void)aura::core::arena_policy::consume_jit_deopt_pressure();

        if (fiber) {
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_yield_checks++;
            }
            aura::gc_hooks::safepoint_check();
            aura::core::arena_policy::record_defrag_fiber_safe_hit();
            aura::gc_hooks::notify_fiber_safe_compact();
        } else {
            {
                std::scoped_lock<std::mutex> lock(stats_mu_);
                stats_.compaction_yield_checks++;
            }
        }
        const double frag_before = snap.fragmentation_ratio();
        std::size_t saved = 0;
        // Issue #3404 AC1: track whether Moving actually relocated
        // (or another non-Soft path reclaimed real bytes). Only paths
        // that produced a real reclaim set this flag; Soft fallback
        // paths leave it false so the unconditional
        // `auto_alloc_trigger_count++` at the bottom of this function
        // is guarded by `real_reclaim`. Agent dashboards distinguish
        // `auto_arm_moving_success` (g_production_auto_arm_moving_
        // success_total) vs the Soft fallback counters.
        bool real_reclaim = false;
        if (decision.prefer_live_defrag || want_defrag) {
            // Issue #1518 / #1621: prefer live_compact (mark + freelist
            // relocate + deopt coord) when freelist holes or tracked
            // live objs exist; fall back to defrag_no_clear_request.
            // Issue #3123: production pack + high frag + quiet pin/guard
            // window may request live_compact(Moving) once per cooldown.
            // Soft/sandbox never takes this arm. Blocked Moving falls
            // back to Soft so the compact is not dropped.
            if (small_pool_.free_slot_count() > 0 || live_count() > 0) {
                if (should_production_auto_arm_moving(frag_before)) {
                    aura::core::moving_densify_health::note_production_auto_arm();
                    stamp_last_moving_compact_now();
                    // Issue #3370: single known-root inventory. The owning
                    // Evaluator must bind a known-roots hook before auto-
                    // arm can call live_compact(Moving). No hook → Soft
                    // fallback (mark-only) — refuse to relocate objects the
                    // Evaluator still holds in unregistered void** slots.
                    if (has_known_roots_hook()) {
                        // Issue #4396: arm before relocate; clear after publish.
                        // Issue #4576: arm before the hook publishes pool_ slots.
                        void* inflight_owner = arena_owner();
                        struct AutoArmInFlight : ::aura::core::NoCopy {
                            void*& owner;
                            ~AutoArmInFlight() {
                                if (owner)
                                    aura::core::densify_consistency::clear_densify_in_flight(owner);
                            }
                        } auto_arm_inflight{{}, inflight_owner};
                        if (inflight_owner)
                            aura::core::densify_consistency::arm_densify_in_flight(inflight_owner);
                        invoke_known_roots_hook();
                        // Issue #3884: densify-entry LCP consult before Moving.
                        LiveCompactResult r{};
                        auto poll = aura::core::lifetime_consistency_proof::
                            consult_last_lcp_for_densify_entry(arena_owner());
                        if (poll.present && !poll.would_allow_commit) {
                            aura::core::lifetime_consistency_proof::
                                g_densify_entry_lcp_blocked_total()
                                    .fetch_add(1, std::memory_order_relaxed);
                            r.moving_blocked_precondition = true;
                            r.pin_contract_held = false;
                        } else {
                            r = live_compact(LiveCompactMode::Moving);
                        }
                        // Issue #4386: rewrite unstable containers before publish.
                        if (!invoke_unstable_remap_commit(r.objects_moved > 0 ||
                                                          r.moved_live_objects)) {
                            r.pin_contract_held = false;
                            r.moving_incomplete_remap = true;
                        }
                        // Issue #3783: publish densify health before Soft fallback.
                        {
                            const auto root_fail =
                                static_cast<std::uint64_t>(r.root_remap_stable_ref_fail_total +
                                                           r.root_remap_closure_capture_fail_total);
                            const bool pin_for_publish =
                                r.pin_contract_held && !r.moving_blocked_precondition;
                            // Issue #4928 / #5151: a soft-gated auto-arm that
                            // moved nothing is no stale-ref evidence for apply.
                            // The EnvFrame gate forces pin_contract_held false
                            // before any relocate; requiring it here republished
                            // an apply-red window and armed the throttle.
                            // Issue #5151: the pre-move unpinned / untracked gates set
                            // moving_incomplete_remap before any relocate. That bit
                            // is not stale-ref evidence when objects_moved stays 0.
                            const bool relocate_refused_no_move =
                                r.moving_blocked_precondition && r.objects_moved == 0 &&
                                !r.moved_live_objects && root_fail == 0;
                            aura::core::moving_densify_health::publish_last_moving_densify_window(
                                /*had_moving_densify=*/true, pin_for_publish,
                                r.moving_incomplete_remap,
                                static_cast<std::uint64_t>(r.objects_moved),
                                static_cast<std::uint64_t>(r.untracked_kept_count), root_fail,
                                static_cast<std::uint64_t>(
                                    r.external_roots_prep_registered_cleared),
                                relocate_refused_no_move);
                            // Relocated objects still need Densify restamp
                            // even when the window later soft-gates hard.
                            if (r.objects_moved > 0 || r.moved_live_objects) {
                                if (void* owner = arena_owner()) {
                                    if (auto* restamp = g_arena_unified_restamp_densify_fn.load(
                                            std::memory_order_relaxed))
                                        restamp(owner);
                                }
                            }
                        }
                        if (r.moving_blocked_precondition || r.soft_gated) {
                            // Issue #3404 AC1: Soft fallback is not a real reclaim.
                            const auto marked = live_compact(/*force=*/false);
                            if (marked > 0) {
                                // Mark-only still frees holes; treat as a
                                // real reclaim (not auto-arm Moving
                                // success — just non-zero Soft mark).
                                real_reclaim = true;
                                saved = 1;
                            } else if (small_pool_.free_slot_count() == 0) {
                                saved = 1;
                            }
                        } else {
                            if (r.slots_recycled > 0 || r.objects_moved > 0 ||
                                r.bytes_reclaimed > 0) {
                                // Issue #3404 AC1: real Moving success.
                                aura::core::moving_densify_health::
                                    note_production_auto_arm_moving_success();
                                real_reclaim = true;
                                saved = 1;
                            }
                        }
                    } else {
                        // No inventory bound — do not move. Soft fallback only.
                        // Issue #3370 AC2: production auto-arm must not call
                        // live_compact(Moving) when no hook is bound.
                        aura::core::moving_densify_health::
                            note_production_auto_arm_no_hook_fallback();
                        // Issue #3404 AC1: Soft fallback path — do NOT
                        // count as auto-arm success even if the mark-only
                        // pass frees holes (it's the Soft pass, not Moving).
                        const auto marked = live_compact(/*force=*/false);
                        if (marked > 0 || small_pool_.free_slot_count() == 0)
                            saved = 1;
                    }
                } else {
                    // Issue #3200: production wanted Moving but pins/guards
                    // blocked auto-arm — arm sticky so Soft fallback is not
                    // a silent amortisation win.
                    if (production_moving_wanted_but_pin_or_guard(frag_before))
                        arm_production_pin_guard_soft_gate();
                    // Issue #3404 AC1: pin/guard Soft fallback — do NOT
                    // count as auto-arm success even if the mark-only
                    // pass frees holes (it's the Soft pass, not Moving).
                    const auto marked = live_compact(/*force=*/false);
                    if (marked > 0 || small_pool_.free_slot_count() == 0)
                        saved = 1;
                }
            } else {
                saved = defrag_no_clear_request();
                // defrag_no_clear_request is a real reclaim path (reclaims
                // freelist holes / deopts); count it. Issue #3404 AC1.
                if (saved > 0)
                    real_reclaim = true;
            }
            if (saved > 0)
                stats_.defrag_savings_alloc += saved;
        } else {
            saved = compact();
            // Explicit compact() call is a real reclaim path; count it.
            // Issue #3404 AC1.
            if (saved > 0)
                real_reclaim = true;
        }
        // Issue #3404 AC1: gate auto_alloc_trigger_count on real
        // reclaim. Soft fallback paths (no hook / pin / soft-gated)
        // no longer bump the counter — Agent dashboards would
        // otherwise see "auto-arm worked" when it only Soft-marked.
        if (real_reclaim)
            stats_.auto_alloc_trigger_count++;
        aura::core::arena_policy::record_auto_compact_trigger();
        aura::gc_hooks::notify_auto_compact_trigger();
        // Issue #1919: false-positive gate — reclaimed 0 bytes ⇒ FP sample.
        aura::core::arena_policy::record_auto_compact_outcome(saved > 0);
        const double frag_after = stats().fragmentation_ratio();
        aura::core::arena_policy::record_fragmentation_post_mutate(frag_after);
        if (frag_before > frag_after) {
            stats_.frag_reduced_bp +=
                static_cast<std::size_t>((frag_before - frag_after) * 10000.0);
        }
        // Issue #2059: publish decision snapshot (reason + headroom + deopt rate).
        aura::core::arena_policy::record_last_decision(
            decision.reason_ext, decision.headroom_used,
            aura::core::arena_policy::shape_deopt_rate_bp.load(std::memory_order_relaxed));
        (void)decision.frag_threshold_used;
    }

    // Issue #2267 / #2294: RootRemapPass invoker — copies the root_remap_
    // callback under root_remap_mtx_ and invokes outside the lock (same
    // pattern as invoke_layout_change_). Passes densify old→new object_remap
    // + new gen; writes per-call stats into result + ArenaStats.
    // Issue #3781: rewrite_remap is this-window pairs (mutation consumer).
    // Callers must not pass the full #3469 tombstone table.
    void invoke_root_remap_callback_(
        LiveCompactResult& result, std::vector<void*>* covered_old_out = nullptr,
        const std::unordered_map<void*, void*>& rewrite_remap = {}) noexcept {
        RootRemapHook cb_copy;
        {
            std::scoped_lock<std::mutex> lock(root_remap_mtx_);
            if (!root_remap_.fn)
                return;
            cb_copy = root_remap_;
        }
        if (!cb_copy)
            return;
        std::size_t sr = 0, sr_fail = 0, cc = 0, cc_fail = 0;
        cb_copy(arena_id_, generation_.load(std::memory_order_relaxed), rewrite_remap, sr, sr_fail,
                cc, cc_fail);
        result.root_remap_stable_ref_total += sr;
        result.root_remap_stable_ref_fail_total += sr_fail;
        result.root_remap_closure_capture_total += cc;
        result.root_remap_closure_capture_fail_total += cc_fail;
        // Issue #2381: concurrent-safe RMW (plain size_t += was a data race
        // if two densify paths ever overlapped on the same arena).
        root_remap_stable_ref_total_.fetch_add(sr, std::memory_order_relaxed);
        root_remap_stable_ref_fail_total_.fetch_add(sr_fail, std::memory_order_relaxed);
        root_remap_closure_capture_total_.fetch_add(cc, std::memory_order_relaxed);
        root_remap_closure_capture_fail_total_.fetch_add(cc_fail, std::memory_order_relaxed);
        // Issue #3633: drain the pass's covered-old probe (thread_local,
        // same-thread as this window) for the moved-vs-covered
        // reconciliation. Last-call semantics — scratch, not a registry.
        if (covered_old_out != nullptr)
            *covered_old_out = aura::core::moving_cover_probe::drain();
    }

    // Issue #3055 / #3781: observe-only. Count canaries that still hold a
    // this-window densify-old key. Does not rewrite. Caller passes
    // this_window_remap so #3469 tombstones cannot false-stale a recycled
    // address that now holds a new unmoved object.
    [[nodiscard]] std::size_t count_post_moving_stale_known_ptrs_(
        const std::unordered_map<void*, void*>& rewrite_remap) const noexcept {
        if (post_moving_live_canaries_.empty() || rewrite_remap.empty())
            return 0;
        std::size_t stale = 0;
        for (void* p : post_moving_live_canaries_) {
            if (p && rewrite_remap.find(p) != rewrite_remap.end())
                ++stale;
        }
        return stale;
    }

    void invoke_compact_hook_() {
        CompactHook copies[kArenaCompactHookSlots];
        std::size_t n = 0;
        {
            // Issue #1989 / #3124: copy fn/ctx under hook_mtx_, invoke
            // outside the lock so a hook that re-enters ASTArena doesn't
            // deadlock. set/take serialized against this copy. No heap.
            std::scoped_lock<std::mutex> lock(hook_mtx_);
            for (const auto& slot : on_compact_hooks_) {
                if (slot.fn)
                    copies[n++] = slot;
            }
            if (n == 0)
                return;
        }
        for (std::size_t i = 0; i < n; ++i)
            copies[i]();
        // Issue #2381: relaxed atomic RMW — concurrent compact_hook invokers
        // must not data-race the per-arena counter (TSAN + no lost updates).
        // Process-wide arena_policy::record_shape_inval_on_compact() is
        // already atomic; keep per-arena count consistent under N-thread stress.
        shape_inval_on_compact_.fetch_add(1, std::memory_order_relaxed);
        aura::core::arena_policy::record_shape_inval_on_compact();
    }

    // Issue #1518: compact hook path for live_compact. Shape/JIT deopt
    // storm throttle lives in the service on_compact_hook (where
    // ShapeProfiler is); here we always run pin restamp + shape_inval
    // counter, then mirror process-wide deopt totals into ArenaStats.
    void invoke_compact_hook_with_deopt_() {
        invoke_compact_hook_();
        // Mirror policy totals (updated by CompilerService hook).
        const auto trig =
            aura::core::arena_policy::compact_deopt_triggered_total.load(std::memory_order_relaxed);
        const auto thr =
            aura::core::arena_policy::compact_deopt_throttled_total.load(std::memory_order_relaxed);
        // Store absolute totals so format/merge stay useful.
        stats_.compact_deopt_triggered = static_cast<std::size_t>(trig);
        stats_.compact_deopt_throttled = static_cast<std::size_t>(thr);
    }

    // Issue #2089: optional layout-change callback path. Called from
    // live_compact immediately after the generation restamp +
    // invalidate_all_pins_for_arena block (so the callback observes the
    // same new_gen as the result struct). Copy fn/ctx under
    // on_layout_change_mtx_ and invoke outside the lock so re-entrant
    // set_on_layout_change / take_on_layout_change calls from inside the
    // callback do not deadlock — same pattern as #1989's
    // invoke_compact_hook_().
    void invoke_layout_change_(std::uint64_t new_gen) noexcept {
        LayoutChangeHook cb_copy;
        {
            std::scoped_lock<std::mutex> lock(on_layout_change_mtx_);
            if (!on_layout_change_.fn)
                return;
            cb_copy = on_layout_change_;
        }
        cb_copy(arena_id_, new_gen);
    }

    std::size_t initial_size_ = 0; // Issue #187: for shrink_to_fit()
    UninitByteBuf buffer_;         // Issue #5536: not value-initialized
    ArenaSlabResource resource_;
    SmallObjectPool small_pool_;
    // GUARDED_BY(per-arena compact serial) — see ArenaStats #2381 contract.
    ArenaStats stats_;
    // Concurrent-safe used-bytes (fiber steal probes stats() while another
    // fiber allocate/compact mutates). Snapshotted into ArenaStats::used.
    // Keeps the #2381 POD snapshot contract for the returned struct.
    std::atomic<std::size_t> used_bytes_{0};
    mutable std::mutex stats_mu_; // POD stats_ snapshot vs alloc/compact bumps
    // Issue #2381: concurrent-safe counters (Option B). Snapshotted into
    // ArenaStats by stats(); never plain-++ under concurrent hook invoke.
    std::atomic<std::size_t> shape_inval_on_compact_{0};
    std::atomic<std::size_t> root_remap_stable_ref_total_{0};
    std::atomic<std::size_t> root_remap_stable_ref_fail_total_{0};
    std::atomic<std::size_t> root_remap_closure_capture_total_{0};
    std::atomic<std::size_t> root_remap_closure_capture_fail_total_{0};
    std::vector<DtorEntry> dtors_;
    // Issue #3456: ptr → index in dtors_. destroy swap-removes; miss
    // falls back to a one-shot linear walk. Rebuilt after Moving remap.
    std::unordered_map<void*, std::size_t> dtor_index_;
    // Issue #2166: old→new create-object addresses from last Moving densify.
    // Issue #3469: previous-window keys are folded (A→B then B→C keeps A)
    // so resolve_object_remap(A) still hits. Soft/Force leave it empty.
    // Issue #3781: rewrite / mutation consumers must NOT walk this full
    // table — use this_window_remap (from last_moving_relocated_old_) so
    // recycled addresses holding new unmoved objects are not rewritten
    // via tombstones. This map remains resolve/refuse-only for apply_closure.
    std::unordered_map<void*, void*> last_object_remap_;
    // Issue #2775 / #3017: external roots registered by callers via
    // register_external_root_for_densify(void*) / batch span before a
    // Moving densify. Value-only observability + #2837 stale detection.
    // Not safe cover — slot or LifetimePin required to survive move.
    // Consumed (captured + cleared) after relocate + slot rewrite on each
    // live_compact(Moving) work. Survives Soft / Force / blocked-Moving
    // early-returns — caller re-registers per window they want covered.
    std::unordered_set<void*> external_roots_for_densify_;
    // Issue #2837: void** slots registered via
    // register_external_root_slot_for_densify. Rewritten after densify when
    // *slot is a key in this_window_remap (#3781 — not multi-window
    // tombstones). Cleared with the prep set.
    std::vector<void**> external_root_slots_for_densify_;
    // Issue #4737: membership for the slot vector above (unique slots only).
    // The vector is the rewrite walk; the set makes register/forget O(1) so
    // a repeated known-root registration of the same slot is a no-op instead
    // of an unbounded append.
    std::unordered_set<void*> external_root_slot_set_for_densify_;
    // Concurrent fibers reach mutation boundaries on one Evaluator, so
    // registration, forget, the Moving slot rewrite and the window-end clear
    // of the three containers above race. Recursive: live_compact registers
    // alias slots and runs the pre-move cover scans while it holds this.
    mutable std::recursive_mutex densify_external_roots_mtx_;
    // Issue #2971: live intermediate creates auto-wired under production
    // required (pref > 0). Soft / unset never inserts (zero hot-path
    // work). Pre-move densify gate walks this vs pin registry + slots.
    std::vector<void*> intermediate_creates_;
    // Issue #300 Phase 3: see request_defrag() / defrag_requested()
    // / clear_defrag_request() for semantics.
    std::atomic<bool> defrag_requested_{false};
    // Issue #1989 / #3124: protect on_compact_hooks_ from concurrent
    // assign+invoke. Mutex serializes set/take/copy; invoke is outside.
    mutable std::mutex hook_mtx_;
    CompactHook on_compact_hooks_[kArenaCompactHookSlots]{};
    // Issue #2089 / #3124: layout-change callback (see set_on_layout_change).
    // Same mutex-guarded {fn,ctx} pattern; invoke copies under lock.
    mutable std::mutex on_layout_change_mtx_;
    LayoutChangeHook on_layout_change_{};
    // Issue #2267 / #3124: RootRemapPass callback (StableNodeRef + Closure).
    mutable std::mutex root_remap_mtx_;
    RootRemapHook root_remap_{};
    // Issue #3370: known-roots hook (single inventory for
    // live_compact(Moving)). Owned by the binding Evaluator (set on
    // Evaluator::set_arena, cleared on switch). Arena auto-arm refuses to
    // call live_compact(Moving) when this is null (Soft fallback) — see
    // maybe_auto_compact_on_alloc + maybe_try_auto_compact_.
    mutable std::mutex known_roots_mtx_;
    KnownRootsHook known_roots_hook_{};
    // Issue #4386: Evaluator post-pass. Not part of the known-roots hook so
    // a null commit hook stays success on module arenas.
    mutable std::mutex unstable_remap_commit_mtx_;
    UnstableRemapCommitFn unstable_remap_commit_fn_ = nullptr;
    void* unstable_remap_commit_ctx_ = nullptr;
    // Issue #4396: pre-unlock live-container rewrite. Same mutex as the
    // commit hook. Not a pin inventory.
    LiveContainerRewriteFn live_container_rewrite_fn_ = nullptr;
    void* live_container_rewrite_ctx_ = nullptr;
    // Issue #3055: observe-only residual live ptrs (not a remap registry).
    std::vector<void*> post_moving_live_canaries_;
    // Issue #3633: old addresses physically relocated THIS window (neu !=
    // old; excludes in-place relands + #3600 kept-large stable entries).
    // Filled by relocate_tracked_objects_for_moving_, consumed + cleared
    // by the window-exit moved-vs-covered reconciliation in
    // live_compact(Moving). Per-window scratch — cleared at relocate
    // entry and after consumption (no cross-window retention; the
    // last_object_remap_ tombstone fold (#3469) must NOT widen the
    // reconciliation denominator).
    // Issue #3781: also the source of this_window_remap for slot/pin/
    // linear/RootRemap rewrite paths (resolve keeps the full #3469 table).
    std::vector<void*> last_moving_relocated_old_;
    // Issue #4386: swapped from last_moving_relocated_old_ at window exit.
    std::vector<void*> last_window_moved_old_published_;
    // Issue #1546: optional Evaluator* (void*) + quota allow callback.
    // Issue #1663: owner_mtx_ protects the dual-word owner pair.
    mutable std::shared_mutex owner_mtx_;
    void* arena_owner_ = nullptr;
    ArenaQuotaAllowFn quota_allow_fn_ = nullptr;
    // Issue #5536: true only while a quota pair is published. Alloc skips
    // owner_mtx_ when this is false.
    std::atomic<bool> has_quota_{false};
    // Issue #2004: per-arena stable id (minted from g_arena_id_counter in
    // the constructor) + generation counter (atomic, bumped on successful
    // live_compact). arena_id_ keys LifetimePin invalidation to THIS arena.
    std::uint64_t arena_id_ = 0;
    std::atomic<std::uint64_t> generation_{0};
    // Issue #3810: last Soft/Force-accounted small-pool recycle_hits_ so
    // gen-bump sees this-window delta only (lifetime counter never resets).
    std::size_t live_compact_recycle_hits_baseline_ = 0;
};

namespace live_arena_remap_detail {
    struct Live {
        std::mutex mtx;
        std::vector<ASTArena*> arenas;
    };
    inline Live& live() noexcept {
        static Live l;
        return l;
    }
    inline void note(ASTArena* arena) noexcept {
        if (!arena)
            return;
        std::scoped_lock<std::mutex> lock(live().mtx);
        live().arenas.push_back(arena);
    }
    inline void unnote(ASTArena* arena) noexcept {
        if (!arena)
            return;
        std::scoped_lock<std::mutex> lock(live().mtx);
        std::erase(live().arenas, arena);
    }
    // Issue #4124: resolve through every live arena and return the remap
    // target (nullptr when no arena tracks p). resolves() keeps the bool
    // shape the #4046 callers pin; the bind contract below needs the ptr.
    inline void* resolve_ptr(void* p) noexcept {
        if (!p)
            return nullptr;
        std::scoped_lock<std::mutex> lock(live().mtx);
        for (ASTArena* arena : live().arenas) {
            if (!arena)
                continue;
            if (void* neu = arena->resolve_object_remap(p))
                return neu;
        }
        return nullptr;
    }
    // Issue #4242: chase-validated walk for bind_temporary_moving_live_ptr_
    // any_arena — the same guard as the member bind, evaluated in the arena
    // that owns the key (relocate is intra-arena, so the destination lives
    // there too). First key wins (same semantics as resolve_ptr); a refused
    // chase returns nullptr so the caller keeps the key address (the #3421
    // refuse face still resolves it via resolves()).
    inline void* resolve_ptr_for_chase(void* p) noexcept {
        if (!p)
            return nullptr;
        std::scoped_lock<std::mutex> lock(live().mtx);
        for (ASTArena* arena : live().arenas) {
            if (!arena)
                continue;
            if (arena->resolve_object_remap(p) == nullptr)
                continue;
            return arena->resolve_object_remap_for_bind(p);
        }
        return nullptr;
    }
    inline bool resolves(void* p) noexcept {
        return resolve_ptr(p) != nullptr;
    }
    // Issue #4244: never-moved live tracked objects — dtor_index_ walk.
    // last_object_remap_ only holds keys for addresses that relocated at
    // least once; a fresh create+alias pattern must still resolve. Same
    // inventory-mutex contract as resolve_ptr: densify holds this mutex
    // from the live==0 re-check through recycle, so the query either lands
    // before the window or blocks until the relocated address publishes.
    inline bool live_tracked(void* p) noexcept {
        if (!p)
            return false;
        std::scoped_lock<std::mutex> lock(live().mtx);
        for (ASTArena* arena : live().arenas) {
            if (!arena)
                continue;
            if (arena->tracks_live_object(p))
                return true;
        }
        return false;
    }
} // namespace live_arena_remap_detail

// Issue #5636: resident bytes of every live ASTArena. Holds the arena
// list lock across mincore so a destructor cannot free a slab mid-walk.
export struct LiveArenaAccount {
    std::uint64_t arenas = 0;
    std::uint64_t resident = 0;
    std::uint64_t used = 0;
    std::uint64_t alloc_calls = 0;
    std::uint64_t virtual_bytes = 0;
};

export [[nodiscard]] inline LiveArenaAccount live_arena_account() {
    LiveArenaAccount out;
    auto& reg = live_arena_remap_detail::live();
    std::scoped_lock<std::mutex> lock(reg.mtx);
    out.arenas = reg.arenas.size();
    for (ASTArena* arena : reg.arenas) {
        if (arena == nullptr)
            continue;
        out.resident += arena->resident_bytes();
        out.used += arena->used();
        out.virtual_bytes += arena->virtual_slab_bytes();
        out.alloc_calls += arena->stats().allocation_count;
    }
    return out;
}

// Issue #4046: native dispatch (other TU) asks every live arena.
extern "C" int aura_any_live_arena_resolves_object(void* p) noexcept {
    return live_arena_remap_detail::resolves(p) ? 1 : 0;
}

// Issue #4244: c-struct-set! int/float interior words. A stored pointer-sized
// pattern can BE a live arena address (the "pointer-sized int" FFI pattern);
// the int/float arms memcpy'd raw bits and never registered the interior
// word, so the next Moving densify left it densify-old (UAF / wrong object
// on the native read). Query half: does this pattern resolve in any live
// arena — last_object_remap_ key (relocated ≥ once, #3469 tombstones kept)
// or dtor_index_ (live tracked, never moved)? Off / !moving_compact_enabled:
// one load, false — the memcpy face keeps zero extra remap.
export inline bool interior_int_pattern_is_live_arena_object(std::uintptr_t pattern) noexcept {
    if (pattern == 0)
        return false;
    if (!moving_compact_enabled())
        return false;
    void* p = reinterpret_cast<void*>(pattern);
    return live_arena_remap_detail::resolves(p) || live_arena_remap_detail::live_tracked(p);
}

// Issue #4244: cover half — under a live pattern, register the stable libc
// interior word (base+offset) with the SAME durable inventory as the opaque
// arm (#4068 re-arm) so the next window's rewrite walk rewrites *slot via
// this_window_remap, and bump the cover counter. Returns true when the
// pattern was live and the slot registered. A non-arena pattern (the pinned
// Soft/Off case) stays a plain memcpy: no register, no counter, no canary.
export inline bool cover_interior_int_pattern_for_densify(void** slot,
                                                          std::uintptr_t pattern) noexcept {
    if (slot == nullptr || *slot == nullptr)
        return false;
    if (!interior_int_pattern_is_live_arena_object(pattern))
        return false;
    register_struct_interior_slot_for_densify(slot);
    aura::core::densify_consistency::g_ffi_interior_int_slot_cover_total.fetch_add(
        1, std::memory_order_relaxed);
    return true;
}

// Issue #4124: bind contract for TUs that never hold an ASTArena* (JIT
// NativeMovingCanary env cells; TW apply with no owning arena). Identical
// #4066 mutex+remap+note contract to ASTArena::bind_temporary_moving_live_ptr,
// but the resolve walks every live arena's last_object_remap_ (same #4046
// walk as resolves()). Densify holds this same inventory mutex from the
// live==0 re-check through recycle, so the binder either lands before the
// window (the entry re-check drains / soft-gates on it) or blocks until the
// relocated address is published and notes THAT — a non-bind note after
// unlock would pin a densify-old address in the inventory and on the
// caller's stack (UAF; the late drain does not re-resolve). The caller
// rewrites its copy from the bound return and unnotes that address.
// Soft / Off / !moving_compact_enabled: no lock, no note, *noted stays
// false. noted may be nullptr.
export inline void* bind_temporary_moving_live_ptr_any_arena(void* p, bool* noted) noexcept {
    if (noted)
        *noted = false;
    if (!p || !moving_compact_enabled())
        return p;
    auto& inv = moving_temp_canary_detail::g_inventory;
    const bool watch =
        g_moving_canary_before_recycle_hook.load(std::memory_order_relaxed) != nullptr;
    if (watch)
        g_moving_canary_lock_waiters.fetch_add(1, std::memory_order_acq_rel);
    std::scoped_lock<std::mutex> lock(inv.mtx);
    if (watch)
        g_moving_canary_lock_waiters.fetch_sub(1, std::memory_order_acq_rel);
    // Issue #4242: guarded chase — live-key / dead-destination refusals.
    if (void* neu = live_arena_remap_detail::resolve_ptr_for_chase(p))
        p = neu;
    inv.ptrs.push_back(p);
    inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
    aura::core::densify_consistency::g_moving_temporary_canary_noted_total.fetch_add(
        1, std::memory_order_relaxed);
    if (noted)
        *noted = true;
    return p;
}

// Issue #5520: pair form of the any-arena bind (one inventory lock).
export inline void bind_temporary_moving_live_ptr_any_arena2(void* a, void* b, void** out_a,
                                                             bool* noted_a, void** out_b,
                                                             bool* noted_b) noexcept {
    if (out_a)
        *out_a = a;
    if (out_b)
        *out_b = b;
    if (noted_a)
        *noted_a = false;
    if (noted_b)
        *noted_b = false;
    if ((!a && !b) || !moving_compact_enabled())
        return;
    auto& inv = moving_temp_canary_detail::g_inventory;
    const bool watch =
        g_moving_canary_before_recycle_hook.load(std::memory_order_relaxed) != nullptr;
    if (watch)
        g_moving_canary_lock_waiters.fetch_add(1, std::memory_order_acq_rel);
    std::scoped_lock<std::mutex> lock(inv.mtx);
    if (watch)
        g_moving_canary_lock_waiters.fetch_sub(1, std::memory_order_acq_rel);
    std::uint32_t noted = 0;
    if (a != nullptr) {
        if (void* neu = live_arena_remap_detail::resolve_ptr_for_chase(a))
            a = neu;
        inv.ptrs.push_back(a);
        ++noted;
        if (noted_a)
            *noted_a = true;
        if (out_a)
            *out_a = a;
    }
    if (b != nullptr) {
        if (void* neu = live_arena_remap_detail::resolve_ptr_for_chase(b))
            b = neu;
        inv.ptrs.push_back(b);
        ++noted;
        if (noted_b)
            *noted_b = true;
        if (out_b)
            *out_b = b;
    }
    inv.live.store(static_cast<std::uint32_t>(inv.ptrs.size()), std::memory_order_release);
    aura::core::densify_consistency::g_moving_temporary_canary_noted_total.fetch_add(
        noted, std::memory_order_relaxed);
}

// Issue #4124: C bridge for the JIT TU (never imports the arena module).
// Returns the bound address, or nullptr when not noted (disabled / null p).
extern "C" void* aura_bind_temporary_moving_live_ptr_any_arena(void* p) noexcept {
    bool noted = false;
    void* bound = bind_temporary_moving_live_ptr_any_arena(p, &noted);
    return noted ? bound : nullptr;
}

// Issue #685: aggregate auto-compact policy stats for observability.
export struct ArenaAutoCompactPolicyStats {
    std::uint64_t auto_triggers = 0;
    std::uint64_t frag_reduced = 0;
    std::uint64_t shape_inval_on_compact = 0;
    std::uint64_t defrag_savings = 0;
    std::uint64_t yield_checks_hit = 0;
};

// ── ArenaGroup — multi-arena manager ─────────────────────────────
//
// Manages a collection of named arenas, each representing a module
// or compilation unit. Enables fine-grained reset and memory reporting.
//
export class ArenaGroup {
public:
    // Issue #187: compaction policy. When the fragmentation ratio
    // (capacity - used) / capacity exceeds this threshold (0.0-1.0),
    // auto_compact() will trigger a compact() on that arena. Default
    // 0.50 = compact when half the buffer is unused.
    void set_compact_threshold(double ratio) noexcept {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        compact_threshold_ = std::clamp(ratio, 0.0, 0.95);
    }
    [[nodiscard]] double compact_threshold() const noexcept { return compact_threshold_; }

    // Issue #1554: propagate default quota owner to every module arena
    // (existing + future module_arena creates). Same C-style callback
    // pattern as ASTArena::set_arena_owner — no Evaluator import.
    // Issue #4396: pre-unlock live-container rewrite for every module
    // arena (existing + future). Not a pin registry. Null clears.
    void set_default_live_container_rewrite_hook(LiveContainerRewriteFn fn,
                                                 void* ctx = nullptr) noexcept {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        default_live_rewrite_fn_ = fn;
        default_live_rewrite_ctx_ = ctx;
        for (auto& [_, arena] : arenas_) {
            if (arena)
                arena->set_live_container_rewrite_hook(fn, ctx);
        }
    }

    void set_default_arena_owner(void* owner, ASTArena::ArenaQuotaAllowFn allow_fn) noexcept {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        default_owner_ = owner;
        default_allow_fn_ = allow_fn;
        for (auto& [_, arena] : arenas_) {
            if (owner && allow_fn)
                arena->set_arena_owner(owner, allow_fn);
            else
                arena->clear_arena_owner();
        }
    }
    void clear_default_arena_owner() noexcept {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        default_owner_ = nullptr;
        default_allow_fn_ = nullptr;
        for (auto& [_, arena] : arenas_)
            arena->clear_arena_owner();
    }
    [[nodiscard]] bool has_default_arena_owner() const noexcept {
        return default_owner_ != nullptr && default_allow_fn_ != nullptr;
    }

    // Issue #6113: get or create the immutable epoch arena for one module
    // revision. Sealing happens after module load; reset_module drops the
    // module reference while outstanding snapshots keep the old epoch alive.
    ModuleEpochArena& module_epoch(std::string_view name) {
        const std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = module_epochs_.find(name);
        if (found != module_epochs_.end())
            return *found->second;
        auto arena = ModuleEpochArenaPtr(
            ModuleEpochArena::create(std::string(name), next_module_epoch_id_++));
        if (::aura::core::startup_phase_active())
            arena->mark_startup_origin();
        const auto inserted = module_epochs_.emplace(std::string(name), std::move(arena)).first;
        return *inserted->second;
    }

    [[nodiscard]] std::uint32_t begin_module_epoch(std::string_view name) {
        return module_epoch(name).epoch();
    }

    // Issue #6113: record a small immutable revision descriptor in the
    // module epoch arena before seal (one RegionHeap-backed metadata bump).
    void note_module_epoch_source(std::string_view name, std::size_t source_bytes) {
        ModuleEpochArena& arena = module_epoch(name);
        if (arena.sealed())
            return;
        void* slot = arena.allocate(sizeof(std::uint64_t), alignof(std::uint64_t));
        if (slot != nullptr) {
            const auto value = static_cast<std::uint64_t>(source_bytes);
            std::memcpy(slot, &value, sizeof(value));
        }
    }

    void seal_module_epoch(std::string_view name) noexcept {
        const std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = module_epochs_.find(name);
        if (found != module_epochs_.end() && found->second)
            found->second->seal();
    }

    // Issue #6107: promote every sealed module epoch created during the
    // startup phase to the persistent generation in one zero-copy pass.
    std::size_t promote_startup_epochs() noexcept {
        const std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        std::size_t promoted = 0;
        for (const auto& entry : module_epochs_) {
            if (!entry.second || !entry.second->startup_origin() || !entry.second->sealed() ||
                entry.second->persistent())
                continue;
            entry.second->promote_persistent();
            ++promoted;
        }
        return promoted;
    }

    [[nodiscard]] ModuleEpochArena* module_epoch_arena(std::string_view name) const noexcept {
        const std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = module_epochs_.find(name);
        if (found == module_epochs_.end())
            return nullptr;
        return found->second.get();
    }

    [[nodiscard]] bool module_epoch_is_persistent(std::string_view name) const noexcept {
        const std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = module_epochs_.find(name);
        return found != module_epochs_.end() && found->second && found->second->persistent();
    }

    [[nodiscard]] std::uint32_t module_epoch_id(std::string_view name) const noexcept {
        const std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = module_epochs_.find(name);
        if (found == module_epochs_.end() || !found->second)
            return 0;
        return found->second->epoch();
    }

    // Get or create an arena for a module
    ASTArena& module_arena(std::string_view name, std::size_t initial_size = 8uz *
                                                                             ::aura::scale::kOneK *
                                                                             ::aura::scale::kOneK)
        pre(!name.empty()) pre(initial_size >= ::aura::scale::kOneK) {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        auto it = arenas_.find(name);
        if (it != arenas_.end())
            return *it->second;
        // The map key owns its characters. string(string_view) is explicit.
        auto [inserted, ok] =
            arenas_.emplace(std::string(name), std::make_unique<ASTArena>(initial_size));
        // #1554: new module arenas inherit group default quota owner.
        if (default_owner_ && default_allow_fn_)
            inserted->second->set_arena_owner(default_owner_, default_allow_fn_);
        // Issue #4396: module arenas compact in Phase-5 without the
        // primary arena's known-roots hook. Copy the pre-unlock rewrite.
        if (default_live_rewrite_fn_)
            inserted->second->set_live_container_rewrite_hook(default_live_rewrite_fn_,
                                                              default_live_rewrite_ctx_);
        return *inserted->second;
    }

    // Reset a specific module's arena + epoch reference. Old snapshots keep
    // their epoch alive through ModuleEpochArena's reference count.
    void reset_module(std::string_view name) {
        const std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        const auto found = arenas_.find(name);
        if (found != arenas_.end())
            found->second->reset();
        module_epochs_.erase(name);
    }

    // Reset all arenas
    void reset_all() {
        const std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [unused_name, arena] : arenas_)
            arena->reset();
        module_epochs_.clear();
    }

    // Issue #2170: expose primary arena's id + generation for the unified
    // LayoutStamp capture (boundary / compact / AOT emit publishers).
    // Returns false if the group is empty (caller treats as "no arena",
    // the LayoutStamp field stays 0 = unset sentinel matching the
    // lifetime_pin.hh / workspace_epoch.hh convention). Uses shared_lock
    // (concurrent reads; primary-lookup is a cheap map walk).
    [[nodiscard]] bool primary_arena_id_and_gen(std::uint64_t& out_id,
                                                std::uint64_t& out_gen) const noexcept {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        if (arenas_.empty())
            return false;
        const auto& arena = arenas_.begin()->second;
        out_id = arena->arena_id();
        out_gen = arena->generation();
        return true;
    }

    // Issue #2889: register a known intermediate slot (void**) on EVERY
    // arena in the group so the next Moving densify rewrites it via
    // last_object_remap_ regardless of which arena owns the referent.
    // Safe on all arenas: each arena's live_compact only rewrites slots
    // whose *slot is a key in ITS last_object_remap_ (cross-arena
    // registration is a no-op rewrite). No-op when slot == nullptr or
    // *slot == nullptr. Soft / no Moving: callers only invoke this inside
    // the moving_compact_enabled() block → zero extra work otherwise (AC3).
    void register_external_root_slot_for_densify_all(void** slot) noexcept {
        if (slot == nullptr || *slot == nullptr)
            return;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [_, arena] : arenas_) {
            if (arena)
                arena->register_external_root_slot_for_densify(slot);
        }
    }

    // Issue #6094 (P1): batch form — acquires arenas_mtx_ once per window
    // instead of once per registered root slot.
    void register_external_root_slot_for_densify_all(std::span<void** const> slots) noexcept {
        if (slots.empty())
            return;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [arena_id, arena] : arenas_) {
            (void)arena_id;
            if (arena)
                arena->register_external_root_slot_for_densify(slots);
        }
    }

    // Issue #4386: erase slot from every arena's rewrite list. Leaves the
    // value-only prep set alone. Shared arenas_mtx_, same as register_all.
    void forget_external_root_slot_all(void** slot) noexcept {
        if (slot == nullptr)
            return;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [_, arena] : arenas_) {
            if (arena)
                arena->forget_external_root_slot_for_densify(slot);
        }
    }

    // Issue #4915: batch forget across the group (one pass per arena).
    void forget_external_root_slots_all(const std::unordered_set<void**>& slots) noexcept {
        if (slots.empty())
            return;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [_, arena] : arenas_) {
            if (arena)
                arena->forget_external_root_slots_for_densify(slots);
        }
    }

    // Issue #4386: this-window moved-old addresses across the group.
    // Unlocked walk, same shape as compact_all_moving_pinned.
    void collect_last_window_moved_old(std::vector<void*>& out) const noexcept {
        out.clear();
        for (const auto& [_, arena] : arenas_) {
            if (!arena)
                continue;
            const auto& published = arena->last_window_moved_old_published();
            out.insert(out.end(), published.begin(), published.end());
        }
    }

    // Issue #4386: this-window container rewrite. A reused old address is
    // still chased when the destination is live — the container stored the
    // pre-move address. A dead destination is left unmapped. Not the #4242
    // bind chase (that one refuses a live key). Compact thread only.
    void fill_published_moved_rewrite(std::unordered_map<void*, void*>& remap) const noexcept {
        for (const auto& [_, arena] : arenas_) {
            if (!arena)
                continue;
            for (void* old : arena->last_window_moved_old_published()) {
                if (!old || remap.find(old) != remap.end())
                    continue;
                void* neu = arena->resolve_object_remap(old);
                if (!neu || !arena->tracks_live_object(neu))
                    continue;
                remap.emplace(old, neu);
            }
        }
    }

    // Issue #4386: bind-chase across every arena. Compact thread only —
    // last_object_remap_ is not synchronized for foreign readers.
    [[nodiscard]] void* resolve_object_remap_for_bind_any(void* old_ptr) const noexcept {
        if (!old_ptr)
            return nullptr;
        for (const auto& [_, arena] : arenas_) {
            if (!arena)
                continue;
            if (void* neu = arena->resolve_object_remap_for_bind(old_ptr))
                return neu;
        }
        return nullptr;
    }

    // Issue #3092: parallel to register_external_root_slot_for_densify_all —
    // observe-only post-Moving live-ptr canary injection (#3055 gate) for
    // production slots that already walk via the slot-rewrite path above.
    // Observe-only (no rewrite, not cover #3017); quiet path (no slots /
    // Soft / no densify) early-returns on null + zero extra atomics.
    void note_post_moving_live_ptr_canary_all(void* p) noexcept {
        if (!p)
            return;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (auto& [_, arena] : arenas_) {
            if (arena)
                arena->note_post_moving_live_ptr_canary(p);
        }
    }

    // Issue #3210: drain process-wide temporary live ptrs onto every
    // arena in the group (Evaluator densify-entry inventory). Empty
    // list: one atomic, no arenas_mtx_ walk.
    void note_temporary_moving_live_canaries_all() noexcept {
        auto& inv = moving_temp_canary_detail::g_inventory;
        if (inv.live.load(std::memory_order_acquire) == 0)
            return;
        std::vector<void*> temps;
        if (snapshot_temporary_moving_live_ptrs(temps) == 0)
            return;
        for (void* p : temps)
            note_post_moving_live_ptr_canary_all(p);
    }

    // Issue #187 (P0): compact a specific module's arena. Returns
    // bytes reclaimed, or 0 if the module isn't found.
    [[nodiscard]] std::size_t compact_module(std::string_view name) {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        auto it = arenas_.find(name);
        if (it == arenas_.end())
            return 0;
        return it->second->compact();
    }

    // Issue #187 (P0): compact every arena whose fragmentation ratio
    // exceeds the configured threshold. Returns total bytes reclaimed.
    // Issue #1988: lock arenas_mtx_ for the map walk (was unprotected).
    [[nodiscard]] std::size_t auto_compact() {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        return auto_compact_unlocked_();
    }

    // Issue #335: lightweight probe — should_auto_compact(name)?
    // Returns true when the per-module fragmentation ratio
    // is at or above the adaptive threshold. Cheap O(1)
    // check (just reads stats + a map lookup). Used by
    // the evaluator's memory_pressure sampling loop to
    // decide whether to call compact() before the
    // critical threshold.
    [[nodiscard]] bool should_auto_compact(const std::string& name) const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        auto it = arenas_.find(name);
        if (it == arenas_.end())
            return false;
        const double frag = it->second->stats().fragmentation_ratio();
        // Adaptive threshold: lower the base threshold when
        // recent compactions saved a lot (the previous
        // compact was productive → trigger sooner); raise
        // it (toward base) when recent compactions saved
        // little (the previous compact was wasteful →
        // trigger later).
        const double ema = savings_ema_for(name);
        const double adjusted =
            std::clamp(compact_threshold_ - ema * kEmaGain, kMinThreshold, kMaxThreshold);
        return frag >= adjusted;
    }

    // Issue #335: adaptive_compact(name) — compact a single
    // module's arena, update the savings EMA, and bump
    // the trigger counter. Returns bytes reclaimed.
    // Public entry: take unique_lock, then call the unlocked
    // body. Nested callers (adaptive_compact_all /
    // compact_with_policy Auto / auto_compact_with_safety)
    // must use adaptive_compact_unlocked_ to avoid
    // std::system_error "Resource deadlock avoided" on the
    // non-recursive shared_mutex (#1988 regression).
    [[nodiscard]] std::size_t adaptive_compact(const std::string& name) {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        return adaptive_compact_unlocked_(name);
    }

    // Issue #335: adaptive_compact_all() — adaptive variant
    // of auto_compact() that uses should_auto_compact() per
    // module. Returns total bytes reclaimed across all
    // managed arenas.
    [[nodiscard]] std::size_t adaptive_compact_all() {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        return adaptive_compact_all_unlocked_();
    }

    // Issue #464: auto_compact_with_safety() — the
    // production-grade auto-compaction entry point for
    // the fiber scheduler + MutationBoundaryGuard
    // integration. Combines:
    //   1. The adaptive threshold (should_auto_compact
    //      considers per-module EMA savings)
    //   2. The fiber-safety check (compaction_safe_
    //      counter bumps when called in a fiber context
    //      where yielding would have been appropriate;
    //      the actual yield is a follow-up, the counter
    //      is in place so the AI Agent can monitor it)
    //   3. The closed-loop signal: bumps
    //      auto_compact_guard_call_count_ on every
    //      call (regardless of trigger outcome) so the
    //      AI Agent can see the call rate from
    //      MutationBoundaryGuard dtor.
    // Returns bytes reclaimed (0 if no arena triggered).
    //
    // Must call adaptive_compact_all_unlocked_ (not the
    // public adaptive_compact_all) — we already hold
    // arenas_mtx_ here.
    [[nodiscard]] std::size_t auto_compact_with_safety() {
        // Issue #6040: this is called from Fiber::resume / boundary exits.
        // A blocking exclusive lock + safepoint_check here piled workers up
        // behind a parked reader; opportunistic compaction may skip when
        // another transition is already compacting.
        const bool fiber_active = aura::gc_hooks::fiber_active();
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_, std::try_to_lock);
        if (!lock.owns_lock())
            return 0;
        auto_compact_guard_call_count_.fetch_add(1, std::memory_order_relaxed);
        if (fiber_active) {
            compaction_yield_checks_.fetch_add(1, std::memory_order_relaxed);
            aura::core::arena_policy::record_defrag_fiber_safe_hit();
            aura::gc_hooks::notify_fiber_safe_compact();
        } else {
            compaction_yield_checks_.fetch_add(1, std::memory_order_relaxed);
        }
        return adaptive_compact_all_unlocked_();
    }

    // Issue #2004: live_compact — iterate every managed arena, invoke
    // ASTArena::live_compact(mode) under the shared mutex, aggregate the
    // LiveCompactResult fields across the call. Soft-gating happens per
    // arena (render hotpath / MutationBoundary check is inside
    // ASTArena::live_compact). Returns aggregated result.
    [[nodiscard]] LiveCompactResult live_compact(LiveCompactMode mode) noexcept {
        // Issue #5476: compact mutates each arena's stats (capacity/used/
        // compaction counters), so it must not run under a shared group
        // lock: module_stats()/auto_compact_policy_stats() take the same
        // shared lock and read those plain size_t fields. Unique here
        // serializes compaction against every group stats reader; the
        // per-arena compact serial is still inside ASTArena.
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        LiveCompactResult agg;
        agg.mode = mode;
        for (auto& [_, arena] : arenas_) {
            LiveCompactResult r = arena->live_compact(mode);
            agg.bytes_reclaimed += r.bytes_reclaimed;
            agg.slots_recycled += r.slots_recycled;
            agg.new_gen = std::max(agg.new_gen, r.new_gen);
            agg.soft_gated = agg.soft_gated || r.soft_gated;
            agg.invalidates_pins = agg.invalidates_pins || r.invalidates_pins;
            // Issue #3742: remapped_pins was dropped on ArenaGroup aggregate
            // so compact_sweep's remapped_pins restamp arm was dead.
            agg.remapped_pins += r.remapped_pins;
            // Issue #2089 / #2166: aggregate Moving + non-moving flags.
            agg.moved_live_objects = agg.moved_live_objects || r.moved_live_objects;
            agg.objects_moved += r.objects_moved;
            agg.moving_blocked_precondition =
                agg.moving_blocked_precondition || r.moving_blocked_precondition;
            // Issue #2157: OR Force hard-mutex flags across arenas.
            agg.force_blocked_by_pin = agg.force_blocked_by_pin || r.force_blocked_by_pin;
            agg.force_blocked_by_envframe_guard =
                agg.force_blocked_by_envframe_guard || r.force_blocked_by_envframe_guard;
        }
        return agg;
    }

    // Issue #464: bump_auto_compact_guard_call() — called
    // by MutationBoundaryGuard dtor on the outermost +
    // success path. Pure counter bump (no actual compact
    // call yet — the auto_compact_with_safety() path is
    // invoked explicitly by the scheduler or the
    // follow-up #464 commit). Provides the closed-loop
    // signal that the agent is making mutation calls.
    void bump_auto_compact_guard_call() noexcept {
        auto_compact_guard_call_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_compaction_yield_check() noexcept {
        compaction_yield_checks_.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue #464: guard-call counter accessor.
    [[nodiscard]] std::uint64_t auto_compact_guard_call_count() const noexcept {
        return auto_compact_guard_call_count_.load(std::memory_order_relaxed);
    }
    // Issue #464: yield-check counter accessor (separate
    // from per-arena compaction_yield_checks_ in
    // ArenaStats; this is the group-level total for
    // monitoring long AI sessions).
    [[nodiscard]] std::uint64_t compaction_yield_checks_group() const noexcept {
        return compaction_yield_checks_.load(std::memory_order_relaxed);
    }

    // Issue #430: compact_with_policy(name, policy) —
    // manual policy override for callers that want to
    // compact a specific arena regardless of (or stricter
    // than) the adaptive threshold. The 3 policies are:
    //   - "force":  always compact (no threshold check)
    //   - "auto":   use the adaptive threshold (default
    //               behavior of adaptive_compact)
    //   - "skip":   never compact (returns 0)
    //
    // Returns bytes reclaimed (0 if the policy was
    // "skip" or the module wasn't found, or 0 if "auto"
    // was below the threshold). Bumps the trigger /
    // skip counters in the same way as adaptive_compact
    // so the observability surface (query:arena-compaction-stats
    // + arena:adaptive-stats) treats manual and automatic
    // compactions uniformly.
    //
    // The "force" path is the only safe way to compact
    // an arena during a long AI session when the
    // adaptive threshold would otherwise skip. Use it
    // sparingly — compaction is O(capacity) and can
    // stall the worker thread.
    enum class CompactPolicy {
        Force, // always compact
        Auto,  // consult adaptive threshold
        Skip,  // never compact
    };
    [[nodiscard]] std::size_t compact_with_policy(const std::string& name, CompactPolicy policy) {
        std::unique_lock<std::shared_mutex> lock(arenas_mtx_);
        auto it = arenas_.find(name);
        if (it == arenas_.end())
            return 0;
        switch (policy) {
            case CompactPolicy::Skip: {
                auto_compact_skip_count_.fetch_add(1, std::memory_order_relaxed);
                return 0;
            }
            case CompactPolicy::Auto:
                // Already hold arenas_mtx_ — use unlocked body.
                return adaptive_compact_unlocked_(name);
            case CompactPolicy::Force: {
                // No threshold check; just compact and
                // update the EMA + trigger counter.
                const std::size_t saved = it->second->compact();
                const double& ema_ref = savings_ema_[name];
                const double new_ema = (ema_ref == 0.0) ? static_cast<double>(saved)
                                                        : kEmaAlpha * static_cast<double>(saved) +
                                                              (1.0 - kEmaAlpha) * ema_ref;
                savings_ema_[name] = new_ema;
                auto_compact_trigger_count_.fetch_add(1, std::memory_order_relaxed);
                return saved;
            }
        }
        return 0; // unreachable
    }

    // Issue #335: observability accessors.
    [[nodiscard]] std::uint64_t auto_compact_trigger_count() const noexcept {
        return auto_compact_trigger_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t auto_compact_skip_count() const noexcept {
        return auto_compact_skip_count_.load(std::memory_order_relaxed);
    }
    // The current per-module savings EMA (for diagnostics).
    [[nodiscard]] double savings_ema_for(std::string_view name) const {
        auto it = savings_ema_.find(name);
        return (it == savings_ema_.end()) ? 0.0 : it->second;
    }
    // Issue #335: per-module fragmentation history (last
    // N samples). Bounded ring buffer (default N=8) so
    // the history has bounded memory. Returns the
    // history in chronological order (oldest first).
    [[nodiscard]] std::vector<double> module_frag_history(const std::string& name,
                                                          std::size_t max_samples = 8) const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        auto it = arenas_.find(name);
        if (it == arenas_.end())
            return {};
        // The history lives on the ASTArena's per-arena
        // fragmentation log (we record a sample every
        // adaptive_compact() call). For now we just return
        // the current value N times (a single sample) so
        // the public API exists; the ring buffer is
        // populated on subsequent compact calls.
        std::vector<double> out;
        const double cur = it->second->stats().fragmentation_ratio();
        for (std::size_t i = 0; i < max_samples; ++i)
            out.push_back(cur);
        return out;
    }

    // Aggregate stats across all managed arenas
    [[nodiscard]] ArenaStats total_stats() const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        ArenaStats total;
        for (auto& [_, arena] : arenas_) {
            total.merge(arena->stats());
        }
        return total;
    }

    // Per-module stats breakdown
    [[nodiscard]] std::vector<std::pair<std::string, ArenaStats>> module_stats() const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        std::vector<std::pair<std::string, ArenaStats>> result;
        for (auto& [name, arena] : arenas_) {
            result.emplace_back(name, arena->stats());
        }
        return result;
    }

    // Number of managed arenas
    [[nodiscard]] std::size_t count() const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        return arenas_.size();
    }

    // Issue #685: sum alloc-path + group-level auto-compact policy stats.
    [[nodiscard]] ArenaAutoCompactPolicyStats auto_compact_policy_stats() const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        ArenaAutoCompactPolicyStats out;
        for (auto& [_, arena] : arenas_) {
            const auto s = arena->stats();
            out.auto_triggers += s.auto_alloc_trigger_count;
            out.frag_reduced += s.frag_reduced_bp;
            out.shape_inval_on_compact += s.shape_inval_on_compact;
            out.defrag_savings += s.defrag_savings_alloc;
            out.yield_checks_hit += s.compaction_yield_checks;
        }
        out.auto_triggers += auto_compact_trigger_count();
        out.yield_checks_hit += compaction_yield_checks_group();
        return out;
    }

    // Issue #187 (P0): JSON snapshot of all managed arenas for
    // observability (the `observability_json` primitive surfaces
    // this to Aura code via the (arena:stats) primitive).
    [[nodiscard]] std::string stats_json() const {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        std::string out = "{\"arenas\":[";
        bool first = true;
        for (auto& [name, arena] : arenas_) {
            if (!first)
                out += ",";
            first = false;
            auto s = arena->stats();
            std::string esc_name;
            for (char c : name) {
                if (c == '"' || c == '\\')
                    esc_name += '\\';
                esc_name += c;
            }
            out +=
                std::format("{{\"name\":\"{}\",\"used\":{},\"capacity\":{},"
                            "\"peak_used\":{},\"allocs\":{},\"compaction_count\":{},"
                            "\"last_compaction_saved\":{},\"total_compaction_saved\":{},"
                            "\"fragmentation_ratio\":{:.3f},"
                            "\"defrag_attempted_count\":{},\"last_defrag_saved\":{},"
                            "\"live_defrag_attempted_count\":{},\"live_objects_marked_total\":{}}}",
                            esc_name, s.used, s.capacity, s.peak_used, s.allocation_count,
                            s.compaction_count, s.last_compaction_saved, s.total_compaction_saved,
                            s.fragmentation_ratio(), s.defrag_attempted_count, s.last_defrag_saved,
                            s.live_defrag_attempted_count, s.live_objects_marked_total);
        }
        out += "],\"compact_threshold\":" + std::to_string(compact_threshold_) + "}";
        return out;
    }

private:
    // Issue #1988: protect arenas_ map from concurrent read+mutate (UB iterator invalidation).
    // Writers take unique_lock; readers take shared_lock. Existing compact_env_frames_lock_
    // and friends only serialize arena→frame sequences, not the map itself.
    mutable std::shared_mutex arenas_mtx_;
    std::unordered_map<std::string, std::unique_ptr<ASTArena>, aura::core::TransparentStringHash,
                       std::equal_to<>>
        arenas_;
    std::unordered_map<std::string, ModuleEpochArenaPtr, aura::core::TransparentStringHash,
                       std::equal_to<>>
        module_epochs_;
    std::uint32_t next_module_epoch_id_ = 1;
    double compact_threshold_ = 0.50; // Issue #187: default 50% fragmentation triggers compact
    // Issue #1554: default quota owner for module arenas.
    void* default_owner_ = nullptr;
    ASTArena::ArenaQuotaAllowFn default_allow_fn_ = nullptr;
    // Issue #4396: copied onto module arenas at create and on set.
    LiveContainerRewriteFn default_live_rewrite_fn_ = nullptr;
    void* default_live_rewrite_ctx_ = nullptr;

    // Issue #335: adaptive auto-compact heuristics.
    //
    // Track the last compaction savings per module so the
    // next call can decide whether to compact "sooner"
    // (when recent compactions saved a lot) or "later"
    // (when recent compactions saved little). The metric
    // is the byte-savings EMA (exponential moving average
    // with alpha = 0.3) so a single huge compaction shifts
    // the trigger threshold down for the next few calls.
    //
    // The per-module threshold adjustment is
    //   adjusted = base - ema_savings * gain
    // where gain is a small constant. Clamped to [0.05,
    // 0.95] so we never compact on every call (which
    // would defeat the point) and never miss the base
    // threshold (which would defeat the safety net).
    std::unordered_map<std::string, double, aura::core::TransparentStringHash, std::equal_to<>>
        savings_ema_;
    static constexpr double kEmaAlpha = 0.3;
    static constexpr double kEmaGain = 0.0001; // 0.01% per saved byte per module
    static constexpr double kMinThreshold = 0.05;
    static constexpr double kMaxThreshold = 0.95;
    // Counters for the adaptive path. atomic so the
    // evaluator's memory_pressure sampling can read them
    // without taking the lock.
    std::atomic<std::uint64_t> auto_compact_trigger_count_{0};
    std::atomic<std::uint64_t> auto_compact_skip_count_{0};
    // Issue #464: group-level counters for the
    // auto_compact_with_safety() entry point.
    //   - auto_compact_guard_call_count_: # of times
    //     the guard called auto_compact_with_safety()
    //     (regardless of trigger outcome)
    //   - compaction_yield_checks_: # of times the
    //     safety check observed g_current_fiber !=
    //     nullptr (i.e. compaction was requested from
    //     a fiber context where yielding would have
    //     been appropriate)
    std::atomic<std::uint64_t> auto_compact_guard_call_count_{0};
    std::atomic<std::uint64_t> compaction_yield_checks_{0};
    // Issue #1467 Phase 1: live-defrag foundation counters (atomic
    // mirrors so the per-arena stats and the process-wide policy
    // sampler see consistent values without taking the lock).
    std::atomic<std::uint64_t> live_defrag_attempted_count_{0};
    std::atomic<std::uint64_t> live_objects_marked_total_{0};

    // Issue #335: helper — compute the adaptive threshold
    // for a specific module. Mirrors should_auto_compact's
    // formula so the two stay in sync.
    [[nodiscard]] double threshold_for(std::string_view name) const {
        const double ema = savings_ema_for(name);
        return std::clamp(compact_threshold_ - ema * kEmaGain, kMinThreshold, kMaxThreshold);
    }

    // ── unlocked bodies (caller must hold unique_lock on arenas_mtx_) ──
    // std::shared_mutex is non-recursive. Public entry points take the
    // lock once; nested compact paths must call these helpers so they
    // do not re-lock and throw std::system_error "Resource deadlock
    // avoided" (CI regression after #1988).

    [[nodiscard]] std::size_t auto_compact_unlocked_() {
        std::size_t total = 0;
        for (auto& [_, arena] : arenas_) {
            if (arena->stats().fragmentation_ratio() >= compact_threshold_) {
                total += arena->compact();
            }
        }
        return total;
    }

    [[nodiscard]] std::size_t adaptive_compact_unlocked_(std::string_view name) {
        auto it = arenas_.find(name);
        if (it == arenas_.end())
            return 0;
        // Pre-snapshot so we can compute savings without
        // recomputing stats from scratch.
        const auto before = it->second->stats();
        if (before.fragmentation_ratio() < threshold_for(name)) {
            auto_compact_skip_count_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        const std::size_t saved = it->second->compact();
        // Update the per-module savings EMA. Newer savings
        // weight more (alpha = 0.3) so a single large
        // compaction shifts the next trigger sooner but
        // the effect decays over time. operator[] would
        // need an owning key; a missing entry is still
        // seeded from 0 and an existing entry is updated.
        auto ema_it = savings_ema_.find(name);
        const double ema_ref = ema_it == savings_ema_.end() ? 0.0 : ema_it->second;
        const double new_ema =
            (ema_ref == 0.0) ? static_cast<double>(saved)
                             : kEmaAlpha * static_cast<double>(saved) + (1.0 - kEmaAlpha) * ema_ref;
        if (ema_it == savings_ema_.end())
            savings_ema_.emplace(std::string(name), new_ema);
        else
            ema_it->second = new_ema;
        auto_compact_trigger_count_.fetch_add(1, std::memory_order_relaxed);
        return saved;
    }

    [[nodiscard]] std::size_t adaptive_compact_all_unlocked_() {
        std::size_t total = 0;
        // Snapshot keys first: compact() may re-enter ArenaGroup via
        // on_compact_hook_ (e.g. Evaluator re_pin). Iterating the live
        // map while compact can also invalidate iteration if a nested
        // path emplaces a new module arena.
        std::vector<std::string> names;
        names.reserve(arenas_.size());
        for (const auto& [name, _] : arenas_)
            names.push_back(name);
        for (const auto& name : names)
            total += adaptive_compact_unlocked_(name);
        return total;
    }

public:
    // Issue #2266: per-arena Moving densify + pin-contract verification.
    // Returns aggregated result across all module arenas so the driver
    // (evaluator_mutation_boundary.cpp Phase 5) can check pin_contract_held
    // + suppress success metrics on contract failure. Same per-arena
    // pre-snapshot as adaptive_compact_all_unlocked_ to avoid map
    // re-entry invalidation during live_compact.
    // Issue #5871: true when at least one arena reaches the adaptive
    // Moving threshold (and the shared cooldown allows a window). The
    // boundary consults this before registering the full known-root
    // inventory; registration and relocate are equally skippable.
    [[nodiscard]] bool moving_compact_due() const noexcept {
        if (!moving_compact_enabled())
            return false;
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (const auto& [_, arena] : arenas_) {
            if (arena && should_auto_moving_compact(arena->densify_fragmentation_ratio()))
                return true;
        }
        return false;
    }

    // Issue #5918: sticky-recovery entry point. The sticky trap closes
    // moving_compact_enabled(), so recovery asks the same fragmentation +
    // cooldown question without the trap.
    [[nodiscard]] bool moving_compact_due_under_recovery() const noexcept {
        std::shared_lock<std::shared_mutex> lock(arenas_mtx_);
        for (const auto& [_, arena] : arenas_) {
            if (arena &&
                should_auto_moving_compact_ignoring_sticky(arena->stats().fragmentation_ratio()))
                return true;
        }
        return false;
    }

    [[nodiscard]] AdaptiveCompactResult compact_all_moving_pinned() noexcept {
        AdaptiveCompactResult out;
        std::vector<std::string> names;
        names.reserve(arenas_.size());
        for (const auto& [name, _] : arenas_)
            names.push_back(name);
        for (const auto& name : names) {
            auto it = arenas_.find(name);
            if (it == arenas_.end())
                continue;
            const auto r = it->second->live_compact(LiveCompactMode::Moving);
            out.bytes_reclaimed_total += r.bytes_reclaimed;
            out.pin_contract_held = out.pin_contract_held && r.pin_contract_held;
            out.moved_live_objects = out.moved_live_objects || r.moved_live_objects;
            // Issue #2499: aggregate per-arena RootRemapPass fail totals
            // (per-call out-params from invoke_root_remap_callback_ — last-call
            // semantics, NOT process-cumulative). live_compact already folds
            // non-zero fails into r.pin_contract_held; re-AND here so the
            // AdaptiveCompactResult gate is fail-closed even if a future path
            // populates fail totals without the fold.
            out.root_remap_stable_ref_fail_total += r.root_remap_stable_ref_fail_total;
            out.root_remap_closure_capture_fail_total += r.root_remap_closure_capture_fail_total;
            // Issue #2619: Agent densify-health window aggregates.
            out.objects_moved_total += r.objects_moved;
            out.untracked_kept_total += r.untracked_kept_count;
            out.moving_incomplete_remap_any =
                out.moving_incomplete_remap_any || r.moving_incomplete_remap;
            // Issue #3783: fold blocked-Moving so Phase-5 unified success
            // sees the real precondition (not hardcoded false).
            out.moving_blocked_precondition_any =
                out.moving_blocked_precondition_any || r.moving_blocked_precondition;
            // Issue #2775: aggregate prep-registered external roots count
            // across all arenas. Pure observability — does not gate any
            // success / fail predicate. Phase 5 reads this into a local and
            // passes it to publish_last_moving_densify_window so Agent
            // dashboards see caller compliance with the prep-API contract.
            out.external_roots_prep_registered_total += r.external_roots_prep_registered_cleared;
            // Issue #3182: aggregate post_moving_stale_count (#3055 canary
            // axis — EnvFrame / Closure / FFI / JIT residual on known
            // root paths). Per-call (not process-cumulative).
            out.post_moving_stale_count_total += r.post_moving_stale_count;
        }
        if (out.root_remap_stable_ref_fail_total + out.root_remap_closure_capture_fail_total > 0)
            out.pin_contract_held = false;
        // Issue #3182 AC2: post_moving_stale residual + objects_moved >
        // 0 → unified success gate failure. Same level as untracked /
        // RootRemap fail (pin_contract_held = false, sticky path,
        // Agent dashboard visible). Empty Soft / no-Moving window
        // short-circuits via objects_moved_total == 0 (AC3 zero-cost).
        if (out.objects_moved_total > 0 && out.post_moving_stale_count_total > 0)
            out.pin_contract_held = false;
        return out;
    }
};

} // namespace aura::ast
