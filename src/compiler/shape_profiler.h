#include "core/scale_constants.hh"
// shape_profiler.h — Shape profiling infrastructure
//
// Tracks value shapes per function, detects stability,
// and records shape change metrics for the auto-evolution engine.
//
// Phase 1: Shape infrastructure (#53 Shape-based Speculative JIT)
//
#ifndef AURA_COMPILER_SHAPE_PROFILER_H
#define AURA_COMPILER_SHAPE_PROFILER_H

#include "core/runtime_config.hh"
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
// Issue #337: std::flat_map (C++23) for per-shard
// profiles. Better cache locality than
// std::unordered_map for the small-to-medium
// profile sets typical in shape-stable code. The
// flat_map keeps entries in sorted order (small
// overhead vs hash) but avoids the per-lookup
// cache miss pattern of unordered_map's
// hash-bucket traversal. Issue #2937: one map
// per shard under its own shared_mutex.
#include <flat_map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <concepts>
#include <type_traits>
#include <vector>
#include "shape.h"

namespace aura::compiler::shape {

// ── ShapeProfiler ─────────────────────────────────────────────
// Records shape observations per function and determines shape stability.
//
// Issue #2141 — concurrency model A (reader/writer shared_mutex).
// Issue #2937 — sharded by FnKey so disjoint functions do not serialize
// on a single unique lock under multi-fiber AI mutate+eval:
//   - Per-shard shared_mutex + flat_map (kShapeProfilerShardCount shards).
//   - Shared lock on shard(fn): is_stable / dominant_shape / current_snapshot /
//     metrics (read-only walk of that function's profile).
//   - Unique lock on shard(fn): record_shape / invalidate for that FnKey.
//   - on_arena_compact: unique_lock_shard_ one shard at a time (#3199);
//     never unique_lock_all_shards_ (that re-serializes disjoint record_shape).
//   - Ordered multi-shard unique locks (0..N-1): invalidate_all / reset /
//     tracked_fns / shape_stable_ratio / deopt_rate_per_fn / profile_count
//     (cross-function walks that must observe a consistent set).
//   - Config knobs under config_mtx_ (rare writers; not on hot record path).
//   - Deopt-storm ring under meta_mtx_ (mutation-only; never from compact).
//   - dirty_hook_ is std::atomic<DirtyHookFn> (#3271) — no std::function;
//     load after shard unlock so the callback stays allocation-free.
//   - Issue #3357: record_shape TLS histogram / last-shape sample per FnKey
//     (bounded slots). Same-fiber repeats coalesce; merge into the shard
//     under one unique_lock at kShapeTlsMergeBatch. is_stable / dominant
//     remain shard-shared reads. ≤1 observation per merge window takes
//     the existing unique_lock path (no extra atomics). No std::function;
//     no process-wide lock.
//   - Issue #4166: the merge-flush critical section is O(n) ring pushes +
//     an O(bucket) dominant scan — never a history.for_each. The ring
//     keeps a running shape histogram (exact multiset of the live
//     window), and the TLS (fn, shape, count) triples are stack-snapped
//     before the unique_lock; the old two O(window) walks under the lock
//     serialized same-FnKey fibers for the whole walk on every flush.
//   - External deopt/dirty hooks fire *after* releasing locks so
//     callbacks may re-enter without deadlock.
//   - Metrics atomics remain lock-free for publish. Contention counted in
//     shape_profiler_lock_contended_total (any shard / config try_lock miss).
// Multi-fiber mutate + eval + compact is production-supported under this model.
// Compact≠storm (#2617) and PerEval storm default (#2683) unchanged.
inline constexpr int kShapeProfilerConcurrencyIssue = 2141;
inline constexpr int kShapeProfilerShardIssue = 2937;
// Issue #3199: on_arena_compact must not unique_lock_all_shards_.
inline constexpr int kShapeCompactNoAllShardsLockIssue = 3199;
// Issue #3455: compact versions dirty ∪ relocated FnKeys only — not every
// tracked profile. Storm isolation (#2617) and per-shard unique (#3199)
// stay. Empty cone is the existing touched==0 no-op.
inline constexpr int kShapeCompactDirtyFnkeyIssue = 3455;
// Issue #3628: on_arena_compact's unique-lock set is the shard cone of
// dirty_or_relocated — only shards owning a span key take unique (u64
// bitmask dedupe). #3199 per-shard unique + #3455 span filter stay; the
// empty cone is still the touched==0 no-op; #2617/#2908 isolation is
// unchanged; invalidate_all keeps its cold all-shard shared walk.
inline constexpr int kShapeCompactShardConeLockIssue = 3628;
// Issue #3271: dirty hook is a trivially-copyable fn ptr (no std::function).
inline constexpr int kShapeDirtyHookNoStdFunctionIssue = 3271;
// Issue #3357: TLS record_shape merge (hot-FnKey unique_lock amortisation).
inline constexpr int kShapeTlsRecordMergeIssue = 3357;
inline constexpr std::size_t kShapeTlsRecordSlots = 8;
inline constexpr std::uint32_t kShapeTlsMergeBatch = 8;
// Issue #4090: hot reads (is_stable / dominant_shape / current_snapshot)
// answer from the shard when fn's TLS slot holds pending same-shape
// observations on an already-stable profile — no flush (unique_lock +
// compute_dominant heap walk) per eval result. record_shape's hotpath
// tick is sampled instead of a process-wide fetch_add per call.
inline constexpr int kShapeHotReadNoFlushIssue = 4090;
// Issue #4166: merge-flush lock scope — the shard profile keeps a running
// shape histogram; no history.for_each runs under the shard unique_lock.
inline constexpr int kShapeMergeHistogramIssue = 4166;
// Fixed shard count — power-of-two friendly; FnKey hash selects shard.
inline constexpr std::size_t kShapeProfilerShardCount = 16;
// Production IR/cascade callback. Unset (nullptr) is zero extra (#3271).
using DirtyHookFn = void (*)(FnKey, std::uint32_t) noexcept;
static_assert(std::is_trivially_copyable_v<DirtyHookFn>,
              "DirtyHookFn must be inlineable (no std::function) (#3271)");

// Issue #2255: process-wide shape version accessor for
// LayoutStamp.shape_version capture in
// Evaluator::current_layout_stamp(). Reads the file-scope
// shape_version_bump_count atomic so all instances share a
// single monotonic counter (Arena compact / invalidate bump it
// globally; this is the source of truth for resume fence).
[[nodiscard]] inline std::uint64_t current_global_shape_version() noexcept {
    extern std::atomic<std::uint64_t> shape_version_bump_count;
    return shape_version_bump_count.load(std::memory_order_acquire);
}

// Issue #2257: bump the file-scope shape_version on deopt-storm
// enter (Global isolation only). AC1: under Global, shape_version
// advances on storm enter. AC2: high-frequency mutation + storm enter
// keeps deopt rate bounded because every storm enter isolates the
// speculative opt (next observation cycle must re-profile under the
// new version).
// Issue #2370 / #2683 / #2908: under StormIsolation::PerEval this must
// NOT be called from ShapeProfiler storm enter — use per-eval SpecJIT
// isolation epoch instead so concurrent evals are not cross-invalidated.
// Issue #2908: on_arena_compact also must not call this under PerEval
// (compact-only pressure is soft; process-global version stays put).
inline void bump_shape_version_on_storm_enter() noexcept {
    extern std::atomic<std::uint64_t> shape_version_bump_count;
    shape_version_bump_count.fetch_add(1, std::memory_order_acq_rel);
}

// Issue #2257: process-atomic deopt-storm-isolations counter
// (mirrors the per-CompilerMetrics field for pure unit tests).
inline std::atomic<std::uint64_t>& g_deopt_storm_isolations_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2257 / #2433: production-default HighMutation preset. Off for
// unit tests via AURA_SHAPE_HIGH_MUTATION=0 env override (test
// harness sets this in main()). Production builds always apply
// kHighMutationPreset knobs (window/threshold) unless env=0.
inline int shape_high_mutation_default_enabled() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_SHAPE_HIGH_MUTATION)) {
        if (e[0] == '0')
            return 0;
        if (e[0] == '1')
            return 1;
    }
    return 1; // production default ON
}

// Issue #2433: shape_version captured at last deopt-storm enter
// (process-global). LayoutStamp / Agents read this for closed-loop
// throttle; soft path never writes it (only storm-enter transition).
inline std::atomic<std::uint64_t>& g_shape_version_at_storm_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
[[nodiscard]] inline std::uint64_t shape_version_at_last_storm() noexcept {
    return g_shape_version_at_storm_atomic().load(std::memory_order_acquire);
}

// Issue #2433 / #2526: force-reason codes for query:shape-storm-health.
// 0 = none / quiet
// 1 = deopt-ring threshold trip (mutation-induced storm enter) — HARD LayoutStamp fence
// 2 = reserved / legacy
// 3 = adaptive path last suppressed compact-dominated candidate (#2526 soft)
inline constexpr std::uint32_t kShapeStormForceReasonNone = 0;
inline constexpr std::uint32_t kShapeStormForceReasonThreshold = 1;
inline constexpr std::uint32_t kShapeStormForceReasonAdaptiveSuppress = 3;
inline constexpr int kShapeStormAdaptiveIssue = 2526;
// Issue #2617: hard coverage — compact path must never feed deopt-storm ring.
// Issue #2773: pure IR dirty must not force shape_version bump either;
// compact-driven version bumps are expected pressure, not mutation churn.
// note_logical_invalidation_epoch(kInvSrcIrSoa*) never touches Shape.
inline constexpr int kShapeCompactStormIsolationIssue = 2617;
inline std::atomic<std::uint64_t>& g_shape_compact_storm_isolation_wired_atomic() noexcept {
    static std::atomic<std::uint64_t> v{1};
    return v;
}
[[nodiscard]] inline std::uint64_t shape_compact_storm_isolation_wired() noexcept {
    return g_shape_compact_storm_isolation_wired_atomic().load(std::memory_order_acquire);
}
inline std::atomic<std::uint32_t>& g_shape_storm_force_reason_atomic() noexcept {
    static std::atomic<std::uint32_t> v{kShapeStormForceReasonNone};
    return v;
}
[[nodiscard]] inline std::uint32_t shape_storm_force_reason() noexcept {
    return g_shape_storm_force_reason_atomic().load(std::memory_order_acquire);
}
// Issue #2526: LayoutStamp consumers treat force-reason==Threshold as hard
// fence (must re-specialize). AdaptiveSuppress / None are soft (compact-only
// version noise may soft-miss without process-global storm isolation).
[[nodiscard]] inline bool shape_storm_fence_hard() noexcept {
    return shape_storm_force_reason() == kShapeStormForceReasonThreshold;
}
// Live adaptive threshold published for Agents (process-global snapshot).
inline std::atomic<std::uint32_t>& g_deopt_storm_adaptive_threshold_atomic() noexcept {
    static std::atomic<std::uint32_t> v{0};
    return v;
}
[[nodiscard]] inline std::uint32_t deopt_storm_adaptive_threshold_live() noexcept {
    return g_deopt_storm_adaptive_threshold_atomic().load(std::memory_order_acquire);
}
inline std::atomic<std::uint64_t>& g_deopt_storm_adaptive_suppress_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& g_deopt_storm_adaptive_enter_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2683: per-eval isolations counter. Bumped on storm enter under
// production default StormIsolation::PerEval (no process-global shape_version
// bump; concurrent evals keep their own LayoutStamp.shape_version + SpecJIT
// isolation epoch).
inline std::atomic<std::uint64_t>& g_shape_storm_per_eval_isolations_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2683: process-global shape_version bump counter (storm enter
// path only). Stays 0 under production default (PerEval). Only bumps
// when AURA_SHAPE_STORM_ISOLATION=global restores the legacy process-
// global bump path for experiments / soak tests.
// Documented allow-list call sites must keep this 0 in production.
inline std::atomic<std::uint64_t>& g_shape_storm_global_bump_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}

// Issue #2683: production default PerEval sentinel + env override path.
inline constexpr int kShapeStormPerEvalDefaultIssue = 2683;

// Issue #2908: harden PerEval — compact-only pressure must never advance
// process-global shape_version under production. Per-profile version still
// bumps for local dirty hooks; LayoutStamp / SpecJIT process fence stays put
// unless AURA_SHAPE_STORM_ISOLATION=global. Mutation-induced storm enter
// remains the hard Threshold fence (#2433 / #2526).
inline constexpr int kShapeCompactNoGlobalBumpIssue = 2908;
// Compact path skipped process-global version under PerEval (expected).
inline std::atomic<std::uint64_t>& g_shape_compact_global_version_skipped_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
// Compact path advanced process-global version (only under Global isolation).
inline std::atomic<std::uint64_t>& g_shape_compact_global_version_bump_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& g_shape_compact_no_global_bump_wired_atomic() noexcept {
    static std::atomic<std::uint64_t> v{1};
    return v;
}
[[nodiscard]] inline std::uint64_t shape_compact_no_global_bump_wired() noexcept {
    return g_shape_compact_no_global_bump_wired_atomic().load(std::memory_order_acquire);
}

class ShapeProfiler {
public:
    ShapeProfiler();
    ~ShapeProfiler();
    ShapeProfiler(const ShapeProfiler&) = delete;
    ShapeProfiler& operator=(const ShapeProfiler&) = delete;
    ShapeProfiler(ShapeProfiler&&) = delete;
    ShapeProfiler& operator=(ShapeProfiler&&) = delete;

    // ── Record a shape observation ─────────────────────────────
    // Called after each eval of function `fn` with the observed shape ID.
    // Returns true if the shape is now considered stable.
    bool record_shape(FnKey fn, ShapeID shape_id) pre(shape_id != 0);

    // ── Check stability ────────────────────────────────────────
    bool is_stable(FnKey fn) const;

    // Issue #4510: presence probe for the invalidate arm — a define whose
    // shape was never tracked (tier-JIT faces never call record_shape) must
    // still demote its native when invalidate_shape runs.
    [[nodiscard]] bool has_profile(FnKey fn) const;

    // Issue #4600 §4: JIT deopt-storm megamorphic mark — sticky for the
    // session: clears stability, bumps the profile version (shape-specialized
    // cache entries stamped with the old version miss on the next probe), and
    // blocks record_shape from re-stabilizing the profile.
    void mark_megamorphic(FnKey fn);
    ShapeID dominant_shape(FnKey fn) const;

    // ── Snapshot for guard comparison ──────────────────────────
    // Returns the current shape snapshot for a function.
    // The version increases monotonically and is bumped by invalidate().
    ShapeSnapshot current_snapshot(FnKey fn) const;

    // ── Invalidate after mutate:* ──────────────────────────────
    // Called when mutate:* modifies function `fn`.
    // Resets stability state, increments version, fires deopt hook.
    // Returns true when the profile was stable (needs deopt/refresh).
    bool invalidate(FnKey fn) pre(fn != 0);

    // Issue #570: invalidate every tracked profile (mutation path).
    // Unlike reset(), preserves profiles and bumps version per fn.
    void invalidate_all() noexcept;

    // Issue #1521 / #2617 / #3455: Arena compact / defrag coordination.
    // Soft path for multi-round AI mutation under GC pressure:
    //   - Versions only dirty ∪ relocated FnKeys (span view — not a parallel
    //     index). Untouched profiles keep version + is_stable (#3455).
    //   - Empty span → no-op on profiles (existing touched==0 path).
    //   - Fires deopt hook with kShapeDirtyScopeArenaCompact for the cone
    //   - Preserves is_stable + history on touched stables
    //   - Does NOT feed the deopt-storm ring (compact is expected pressure)
    //   - Does NOT bump mutation_induced_invalidations_ (#2617 hard contract)
    //   - Does NOT unique_lock_all_shards_ (#3199: per-shard unique only;
    //     #3628: lock set = the span's shard cone, one unique per hit shard)
    // Gate: scripts/coverage/modules/shape_compact_storm_isolation.py
    //       scripts/coverage/modules/shape_compact_no_all_shards_lock.py
    //       scripts/coverage/modules/shape_compact_dirty_fnkey.py
    // Returns number of profiles touched.
    std::uint32_t on_arena_compact(std::span<const FnKey> dirty_or_relocated = {}) noexcept;

    // Issue #1521: MutationBoundary / fiber-steal exit check.
    // After compact during an active boundary, re-assert stability ratio
    // and optionally soft-clear deopt_storm when only compact pressure
    // was observed (no mutation-induced churn). Returns shape_stable_ratio.
    double on_boundary_or_fiber_sync(bool clear_compact_only_storm = true) noexcept;

    // ── Metrics ────────────────────────────────────────────────
    ShapeFnMetrics metrics(FnKey fn) const;

    // Issue #1521: per-instance compact coordination counters.
    [[nodiscard]] std::uint64_t arena_compact_calls() const noexcept {
        return arena_compact_calls_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t arena_compact_stable_preserved() const noexcept {
        return arena_compact_stable_preserved_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t arena_compact_deopt_hooks() const noexcept {
        return arena_compact_deopt_hooks_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t boundary_fiber_sync_calls() const noexcept {
        return boundary_fiber_sync_calls_.load(std::memory_order_relaxed);
    }

    // ── Reset all state ───────────────────────────────────────
    void reset();

    // ── Access all tracked keys ───────────────────────────────
    std::vector<FnKey> tracked_fns() const;

    // ── Configuration ─────────────────────────────────────────
    static constexpr std::uint32_t kDefaultWindowSize = 1000;
    static constexpr double kDefaultStabilityRatio = 0.90;
    static constexpr std::uint32_t kStableThreshold = 100;

    void set_window_size(std::uint32_t n);
    void set_stability_ratio(double r);
    [[nodiscard]] std::uint32_t window_size() const noexcept;
    [[nodiscard]] double stability_ratio() const noexcept;

    // Issue #1468: AI high-mutation-rate preset. More conservative
    // stability judgement (larger window, lower dominant ratio, more
    // samples required) — designed for long-running self-modifying
    // workloads where shape churn is normal, not pathological.
    //
    // To activate:
    //   shape::ShapeProfiler sp;
    //   sp.apply_preset(ShapeProfiler::Preset::kHighMutation);
    // Or via env var AURA_SHAPE_PRESET=high_mutation in (serve).
    struct Preset {
        std::uint32_t window_size;
        double stability_ratio;
        std::uint32_t min_samples_for_stable;
        std::uint32_t deopt_storm_window;    // # of last mutations to consider
        std::uint32_t deopt_storm_threshold; // # deopts in window → storm
    };
    static constexpr Preset kDefaultPreset = {1000, 0.90, 100, 256, 4};
    static constexpr Preset kHighMutationPreset = {2000, 0.95, 250, 512, 6};
    static constexpr Preset kLowMutationPreset = {500, 0.85, 50, 128, 3};

    void apply_preset(Preset p);
    [[nodiscard]] Preset active_preset() const noexcept;
    [[nodiscard]] std::uint32_t min_samples_for_stable() const noexcept;
    [[nodiscard]] std::uint32_t deopt_storm_window() const noexcept;
    [[nodiscard]] std::uint32_t deopt_storm_threshold() const noexcept;

    // Issue #992: hard cap on tracked profiles (long-running serve).
    void set_max_profiles(std::size_t n);
    [[nodiscard]] std::size_t max_profiles() const noexcept;
    [[nodiscard]] std::size_t profile_count() const noexcept;
    [[nodiscard]] std::uint64_t profile_evictions() const noexcept;

    // Issue #1468: AI workload metrics. Atomic counters for the
    // (compile:shape-stability-stats) primitive + agent decision
    // metrics. Lifetime totals since ShapeProfiler ctor.
    [[nodiscard]] std::uint64_t mutation_induced_invalidations() const noexcept {
        return mutation_induced_invalidations_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t deopt_storm_total() const noexcept {
        return deopt_storm_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t history_hit_count() const noexcept {
        return history_hit_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t history_miss_count() const noexcept {
        return history_miss_count_.load(std::memory_order_relaxed);
    }

    // Issue #1468: deopt-storm detector. Returns true if the
    // last `deopt_storm_window_` deopts exceeded `deopt_storm_threshold_`.
    // Once true, callers (SpecJITController, GuardShape) should
    // down-shift to generic / raise threshold / drop the function.
    // Issue #2526: threshold may be raised adaptively under compact-
    // dominated + high stable-ratio pressure (avoids over-isolation).
    [[nodiscard]] bool deopt_storm_active() const noexcept {
        return deopt_storm_active_.load(std::memory_order_acquire);
    }

    // Issue #2526: adaptive closed-loop knobs / observability.
    // effective threshold used on last storm decision (base or raised).
    [[nodiscard]] std::uint32_t deopt_storm_adaptive_threshold() const noexcept {
        return adaptive_threshold_live_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t deopt_storm_adaptive_suppress_total() const noexcept {
        return adaptive_suppress_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t deopt_storm_adaptive_enter_total() const noexcept {
        return adaptive_enter_total_.load(std::memory_order_relaxed);
    }
    // Pressure classification helpers (lifetime counters).
    // compact-dominated when compact_calls >= mutation_invalidations (and compact>0).
    [[nodiscard]] bool pressure_compact_dominated() const noexcept {
        const auto c = arena_compact_calls_.load(std::memory_order_relaxed);
        const auto m = mutation_induced_invalidations_.load(std::memory_order_relaxed);
        return c > 0 && c >= m;
    }
    // Boost applied to threshold under compact-dominated + stable profiles.
    // Default = base threshold (so adaptive thr = 2× base). Env:
    // AURA_SHAPE_STORM_ADAPTIVE_BOOST=N (0 disables adaptive raise).
    void set_adaptive_threshold_boost(std::uint32_t boost) noexcept {
        adaptive_threshold_boost_.store(boost, std::memory_order_release);
    }
    [[nodiscard]] std::uint32_t adaptive_threshold_boost() const noexcept {
        return adaptive_threshold_boost_.load(std::memory_order_acquire);
    }

    // Issue #1468: shape_stable_ratio = (# fns in profiles_ with
    // is_stable=true) / total profiles_. 0 if no profiles yet.
    [[nodiscard]] double shape_stable_ratio() const noexcept;

    // Issue #1468: deopt_rate_per_fn = total deopt_count across
    // all profiles / total profile count. 0 if no profiles.
    [[nodiscard]] double deopt_rate_per_fn() const noexcept;

    // Issue #1468: history_hit_rate = history_hit_count / (hit+miss).
    // 0 if no history lookups yet.
    [[nodiscard]] double history_hit_rate() const noexcept;

    // Issue #686 / #3271: optional dirty-scope callback (IRSoA / block_dirty_).
    // Function pointer — no std::function heap / type erasure. nullptr clears.
    void set_dirty_hook(DirtyHookFn hook) noexcept;

    // Issue #2141 / #2937: how often exclusive/shared lock had to wait
    // (try_lock miss on any shard or config mutex).
    [[nodiscard]] std::uint64_t lock_contended_total() const noexcept {
        return lock_contended_total_.load(std::memory_order_relaxed);
    }
    // Issue #3357: shard unique_lock acquisitions. try_lock misses are not
    // the amortisation oracle — a longer merge section loses the CPU more
    // often, so one sample can show more misses with fewer acquisitions.
    [[nodiscard]] std::uint64_t shard_unique_lock_total() const noexcept {
        return shard_unique_lock_total_.load(std::memory_order_relaxed);
    }
    // Issue #3357: TLS merge batches (unique_lock amortisation). 0 when
    // TLS merge disabled / ≤1 observation per window (no extra atomic).
    [[nodiscard]] std::uint64_t tls_merge_batches_total() const noexcept {
        return tls_merge_batches_total_.load(std::memory_order_relaxed);
    }
    void set_tls_merge_enabled(bool on) noexcept { tls_merge_enabled_ = on; }
    [[nodiscard]] bool tls_merge_enabled() const noexcept { return tls_merge_enabled_; }
    // Same-thread: apply pending TLS observations into the shard.
    void flush_tls_records() noexcept;
    // Issue #2937: public shard count for tests / Agents.
    [[nodiscard]] static constexpr std::size_t shard_count() noexcept {
        return kShapeProfilerShardCount;
    }
    // Issue #2937: which shard owns `fn` (stable hash).
    [[nodiscard]] static std::size_t shard_index(FnKey fn) noexcept;

private:
    // Issue #2141 / #2937: per-shard lock helpers (try → contended++ → block).
    [[nodiscard]] std::unique_lock<std::shared_mutex> unique_lock_shard_(std::size_t i) const;
    [[nodiscard]] std::shared_lock<std::shared_mutex> shared_lock_shard_(std::size_t i) const;
    // Ordered multi-shard locks (indices 0..N-1) for cross-function walks
    // (reset / invalidate_all collect / ratio). Always acquire in ascending
    // index order to avoid deadlock. on_arena_compact must not use these
    // (#3199 — per-shard unique_lock_shard_ only).
    using ShardUniqueLocks =
        std::array<std::unique_lock<std::shared_mutex>, kShapeProfilerShardCount>;
    using ShardSharedLocks =
        std::array<std::shared_lock<std::shared_mutex>, kShapeProfilerShardCount>;
    [[nodiscard]] ShardUniqueLocks unique_lock_all_shards_() const;
    [[nodiscard]] ShardSharedLocks shared_lock_all_shards_() const;
    // Config knobs (window / threshold / max_profiles) — rare writers.
    [[nodiscard]] std::unique_lock<std::shared_mutex> unique_lock_config_() const;
    [[nodiscard]] std::shared_lock<std::shared_mutex> shared_lock_config_() const;
    // Invalidate body without taking locks (caller holds unique lock on
    // the owning shard for `fn`).
    bool invalidate_unlocked_(FnKey fn);
    // Issue #3357: apply `n` same-shape observations under one unique_lock.
    bool record_shape_apply_locked_(FnKey fn, ShapeID shape_id, std::uint32_t n);
    void tls_bind_owner_();
    void tls_drop_owner_() noexcept;
    void tls_drop_fn_(FnKey fn) noexcept;
    bool tls_record_(FnKey fn, ShapeID shape_id, bool& out_stable);
    // Issue #4090: caller holds the shared_lock on shard si. True when fn's
    // TLS slot has pending same-shape observations and the shard profile is
    // already stable on that shape — pending observations cannot change
    // stability, so the hot reads answer from the profile without
    // flush_tls_records() (no unique_lock, no compute_dominant heap walk).
    [[nodiscard]] bool tls_pending_stable_read_(FnKey fn, std::size_t si) const;
    struct ShapeRecord {
        ShapeID shape_id;
        std::uint64_t timestamp;
    };

    // Issue #686: fixed-capacity ring buffer — O(1) push vs vector erase(begin).
    // Issue #4166: the ring also maintains a RUNNING shape histogram — the
    // exact multiset a for_each walk would count, in the same bucket layout
    // as the #4090 stack array (0..SHAPE_REF inline ids plus one residual
    // bucket keeping out-of-set ids dominant-eligible). record_shape's TLS
    // merge flush used to run two O(window) history.for_each walks
    // (dominant + dominant count) under the shard unique_lock; same-FnKey
    // fibers serialized on that hold. With the histogram the merge critical
    // section is n O(1) pushes + an O(bucket) dominant scan.
    struct ShapeHistoryRing {
        static constexpr std::size_t kHistogramBuckets = static_cast<std::size_t>(SHAPE_REF) + 2;
        std::vector<ShapeRecord> slots;
        std::uint32_t head = 0;
        std::uint32_t count = 0;
        std::uint32_t counts[kHistogramBuckets] = {};
        // Last out-of-set id observed (#4090 residual-bucket semantics).
        ShapeID residual_last = SHAPE_UNKNOWN;

        void note_inc(ShapeID id) noexcept {
            if (id <= SHAPE_REF) {
                counts[static_cast<std::size_t>(id)]++;
            } else {
                counts[kHistogramBuckets - 1]++;
                residual_last = id;
            }
        }
        void note_dec(ShapeID id) noexcept {
            auto& c =
                counts[id <= SHAPE_REF ? static_cast<std::size_t>(id) : kHistogramBuckets - 1];
            if (c > 0)
                c--;
        }

        void clear() noexcept {
            head = 0;
            count = 0;
            for (auto& c : counts)
                c = 0;
            residual_last = SHAPE_UNKNOWN;
        }

        void ensure_capacity(std::uint32_t cap) {
            if (slots.size() == cap)
                return;
            if (slots.size() < cap) {
                slots.resize(cap);
                return;
            }
            // Issue #4166: shrink must trim the records the new window can
            // no longer hold so the histogram stays the exact multiset of
            // live slots. The old shrink path left zombie slots (count >
            // capacity) that a later for_each walk would miscount; clamp
            // count so the ring stays consistent.
            const auto live = count < static_cast<std::uint32_t>(slots.size())
                                  ? count
                                  : static_cast<std::uint32_t>(slots.size());
            for (std::uint32_t i = cap; i < live; ++i)
                note_dec(slots[i].shape_id);
            if (count > cap)
                count = cap;
            slots.resize(cap);
        }

        void push(const ShapeRecord& rec, std::uint32_t window_size);

        [[nodiscard]] std::uint32_t size() const noexcept { return count; }

        // Issue #4166: count of `id` in the live window in O(bucket) — the
        // merge path reads this instead of re-walking history under the
        // shard unique_lock. Out-of-set ids share the residual bucket.
        [[nodiscard]] std::uint32_t count_of(ShapeID id) const noexcept {
            return counts[id <= SHAPE_REF ? static_cast<std::size_t>(id) : kHistogramBuckets - 1];
        }

        template <std::invocable<const ShapeRecord&> F> void for_each(F&& f) const {
            if (count == 0)
                return;
            if (count < slots.size()) {
                for (std::uint32_t i = 0; i < count; ++i)
                    f(slots[i]);
                return;
            }
            const auto cap = static_cast<std::uint32_t>(slots.size());
            for (std::uint32_t i = 0; i < cap; ++i) {
                const auto idx = (head + i) % cap;
                f(slots[idx]);
            }
        }
    };

    struct FnProfile {
        ShapeHistoryRing history;
        std::uint64_t total_calls = 0;
        std::uint64_t version = 0;
        std::uint64_t deopt_count = 0;
        bool is_stable = false;
        ShapeID stable_shape = SHAPE_UNKNOWN;
        bool mega = false; // Issue #4600 §4: deopt-storm megamorphic mark (sticky)
        std::uint64_t last_metric_time = 0;
        std::uint64_t last_used = 0; // Issue #992

        // Dominant shape in the window
        ShapeID compute_dominant() const;
    };

    // Evict within one shard (caller holds unique on that shard).
    // Cap ≈ max_profiles_ / shard_count so total stays near max_profiles_.
    void maybe_evict_profiles_(std::size_t shard_i);
    // Issue #1468 / #2617: update deopt-storm ring + active flag.
    // MUTATION-ONLY callers: invalidate_unlocked_ / record_shape stability-loss.
    // Forbidden from on_arena_compact (gate + runtime ring-count contract).
    // Caller holds unique on the owning shard; this takes meta_mtx_ for the ring.
    void update_deopt_storm_state_(FnKey fn) noexcept;

    // Issue #2937: per-FnKey profile shard (map + mutex).
    struct ProfileShard {
        mutable std::shared_mutex mtx;
        std::flat_map<FnKey, FnProfile> profiles;
    };
    std::array<ProfileShard, kShapeProfilerShardCount> shards_{};
    // Issue #2141 / #2937: process-wide contention counter (any shard/config).
    mutable std::atomic<std::uint64_t> lock_contended_total_{0};
    // Issue #3357: one increment per unique_lock_shard_ call (try miss or not).
    mutable std::atomic<std::uint64_t> shard_unique_lock_total_{0};
    // Issue #3357: TLS merge batch counter (bumped only on merge, not on
    // the ≤1 unique_lock path).
    std::atomic<std::uint64_t> tls_merge_batches_total_{0};
    bool tls_merge_enabled_ = true;
    // Config knobs (not on hot record_shape path for distinct FnKeys).
    mutable std::shared_mutex config_mtx_;
    // Deopt-storm ring (mutation-only meta; never compact). Hook is atomic.
    mutable std::mutex meta_mtx_;

    std::uint32_t window_size_ = kDefaultWindowSize;
    double stability_ratio_ = kDefaultStabilityRatio;
    // Issue #2937: global_time is atomic so concurrent shards can stamp
    // history without a process-wide unique lock.
    std::atomic<std::uint64_t> global_time_{0};
    // Issue #992 / #2937: atomic so per-shard eviction can read without
    // nesting config_mtx_ under a shard unique lock.
    std::atomic<std::size_t> max_profiles_{::aura::scale::kFourK};
    std::atomic<std::uint64_t> profile_evictions_{0};
    // Issue #1468: per-instance deopt-event ring for storm detection.
    // Stores (timestamp, fn) for the last deopt_storm_window_ events.
    // Guarded by meta_mtx_ (#2937).
    struct DeoptEvent {
        std::uint64_t time;
        FnKey fn;
    };
    std::vector<DeoptEvent> deopt_ring_;
    std::uint32_t deopt_ring_head_ = 0;
    std::uint32_t deopt_ring_count_ = 0;
    // Issue #1468: atomic counters for the metrics API.
    std::atomic<std::uint64_t> mutation_induced_invalidations_{0};
    std::atomic<std::uint64_t> deopt_storm_total_{0};
    std::atomic<std::uint64_t> history_hit_count_{0};
    std::atomic<std::uint64_t> history_miss_count_{0};
    std::atomic<bool> deopt_storm_active_{false};
    // Issue #1521: arena compact soft-path counters (per profiler).
    std::atomic<std::uint64_t> arena_compact_calls_{0};
    std::atomic<std::uint64_t> arena_compact_stable_preserved_{0};
    std::atomic<std::uint64_t> arena_compact_deopt_hooks_{0};
    std::atomic<std::uint64_t> boundary_fiber_sync_calls_{0};
    // True if last deopt-storm activation was driven only by compact
    // (should never happen — compact skips the ring; kept for API symmetry).
    std::atomic<bool> last_storm_from_compact_{false};
    // Issue #1468: configurable knobs (now driven by Preset).
    // Issue #2937: storm knobs atomic so update_deopt_storm_state_ can
    // read them under shard unique without nesting config_mtx_.
    std::uint32_t min_samples_for_stable_ = ::aura::scale::kHundred;
    std::atomic<std::uint32_t> deopt_storm_window_{::aura::scale::kTwoHundredFiftySix};
    std::atomic<std::uint32_t> deopt_storm_threshold_{4};
    // Issue #2526: adaptive boost (0 = disable adaptive raise).
    std::atomic<std::uint32_t> adaptive_threshold_boost_{0}; // set in ctor to match base thr
    std::atomic<std::uint32_t> adaptive_threshold_live_{0};
    std::atomic<std::uint64_t> adaptive_suppress_total_{0};
    std::atomic<std::uint64_t> adaptive_enter_total_{0};
    Preset active_preset_ = kDefaultPreset;
    // Issue #3271: atomic fn ptr (no std::function). Unset = nullptr.
    std::atomic<DirtyHookFn> dirty_hook_{nullptr};
};

// Issue #570 / #686: deopt hook fired on version bump / stable→unstable.
// dirty_scope: 0 = advisory, 1 = stability loss, 2 = explicit invalidate.
using ShapeDeoptHook = void (*)(FnKey fn, std::uint64_t version, std::uint32_t dirty_scope);

inline constexpr std::uint32_t kShapeDirtyScopeStabilityLoss = 1;
inline constexpr std::uint32_t kShapeDirtyScopeInvalidate = 2;
// Issue #1521: Arena compact version bump / selective deopt (not mutation churn).
inline constexpr std::uint32_t kShapeDirtyScopeArenaCompact = 3;

void set_shape_deopt_hook(ShapeDeoptHook hook) noexcept;
[[nodiscard]] ShapeDeoptHook shape_deopt_hook() noexcept;

} // namespace aura::compiler::shape

#endif // AURA_COMPILER_SHAPE_PROFILER_H
