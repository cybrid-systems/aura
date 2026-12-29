#include "core/scale_constants.hh"
// core/gc_hooks.h — Cross-module function pointers for the GC subsystem.
//
// Why this exists: the GC coordinator (aura::serve) needs to be
// observable from base-level allocators (aura::core) without a
// circular module dependency. We use plain C function pointers
// (not std::function) so the header has no STL dependency and can
// be included from any TU, including C++20 module global fragments.
//
// Conventions:
//   - All function pointers default to nullptr.
//   - Each pointer is `noexcept` (the GC never throws).
//   - Each pointer is set by the relevant subsystem at startup
//     (Fiber subsystem for safepoint, GC collector for the
//     others) and cleared at shutdown.
//
// Thread-safety: setting is single-threaded (during startup /
// shutdown); reading is the hot path and is lock-free. We use
// `std::atomic<void(*)(...)>` to make the data-race clearly
// defined; reads see either the old or new value.

#ifndef AURA_CORE_GC_HOOKS_H
#define AURA_CORE_GC_HOOKS_H

#include "core/runtime_config.hh"
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>
#include <thread> // Issue #2438: this_thread::yield in clear_arena_compact_notify_hooks

// Issue #3824: process-wide live outermost Guard count (strong def in
// evaluator_fiber_mutation.cpp; weak stub returns 0 in fiber_bridge.cpp).
// Declared at file scope so force_clear can refuse foreign MutationHold
// release while another Guard still holds.
extern "C" std::uint32_t aura_process_mutation_boundary_held_count() noexcept;

namespace aura::gc_hooks {

// Full-cycle finalize JIT-pair sweep is sliced across STW slices. While
// sweeping/finalizing is in progress the mutator runs between slices and may
// publish JIT pair ids (fresh or recycled). Those ids are recorded in a
// lock-free chunked atomic bitset so a later finalize chunk never reclaims a
// pair allocated after Remark, with zero mutex contention on aura_alloc_pair.
inline constexpr std::size_t kJitNewbornChunkShift = 16;
inline constexpr std::size_t kJitNewbornChunkWords = std::size_t{1} << (kJitNewbornChunkShift - 6);
inline constexpr std::size_t kJitNewbornMaxChunks = 1024; // 65536 * 1024 = 2^26 pairs

struct JitNewbornChunk {
    std::array<std::atomic<std::uint64_t>, kJitNewbornChunkWords> words{};
};

inline std::atomic<bool> g_jit_finalize_track{false};
inline std::atomic<bool> g_jit_finalize_newborn_nonempty{false};
inline std::atomic<std::uint64_t> g_jit_finalize_newborn_base{0};
inline std::atomic<std::uint64_t> g_jit_finalize_newborn_max_id{0};
inline std::atomic<std::size_t> g_jit_finalize_newborn_max_chunk{0};
inline std::array<std::atomic<JitNewbornChunk*>, kJitNewbornMaxChunks> g_jit_newborn_dir{};
inline std::mutex g_jit_finalize_newborn_mu;
inline std::vector<std::unique_ptr<JitNewbornChunk>> g_jit_newborn_owned;

inline JitNewbornChunk* jit_newborn_ensure_chunk(std::size_t chunk_idx) noexcept {
    try {
        std::scoped_lock lock(g_jit_finalize_newborn_mu);
        if (JitNewbornChunk* existing =
                g_jit_newborn_dir.at(chunk_idx).load(std::memory_order_acquire))
            return existing;
        auto fresh = std::make_unique<JitNewbornChunk>();
        JitNewbornChunk* ptr = fresh.get();
        g_jit_newborn_owned.push_back(std::move(fresh));
        g_jit_newborn_dir.at(chunk_idx).store(ptr, std::memory_order_release);
        return ptr;
    } catch (...) {
        return nullptr;
    }
}

inline void jit_newborn_clear_chunks(std::size_t limit) noexcept {
    const std::size_t n = limit < kJitNewbornMaxChunks ? limit : kJitNewbornMaxChunks;
    for (std::size_t ci = 0; ci < n; ++ci) {
        if (JitNewbornChunk* chunk = g_jit_newborn_dir.at(ci).load(std::memory_order_acquire)) {
            for (auto& w : chunk->words) {
                if (w.load(std::memory_order_relaxed) != 0)
                    w.store(0, std::memory_order_relaxed);
            }
        }
    }
}

inline void note_jit_pair_published(std::uint64_t id) noexcept {
    if (!g_jit_finalize_track.load(std::memory_order_acquire))
        return;
    const std::uint64_t base = g_jit_finalize_newborn_base.load(std::memory_order_relaxed);
    if (id < base)
        return;
    const auto off = static_cast<std::size_t>(id - base);
    const std::size_t chunk_idx = off >> kJitNewbornChunkShift;
    if (chunk_idx >= kJitNewbornMaxChunks)
        return;
    JitNewbornChunk* chunk = g_jit_newborn_dir.at(chunk_idx).load(std::memory_order_acquire);
    if (chunk == nullptr) {
        chunk = jit_newborn_ensure_chunk(chunk_idx);
        if (chunk == nullptr)
            return;
    }
    const std::size_t word = (off >> 6) & (kJitNewbornChunkWords - 1);
    const std::uint64_t bit = std::uint64_t{1} << (off & 63u);
    auto& cell = chunk->words.at(word);
    if ((cell.load(std::memory_order_relaxed) & bit) == 0)
        cell.fetch_or(bit, std::memory_order_release);
    std::size_t cur_mc = g_jit_finalize_newborn_max_chunk.load(std::memory_order_relaxed);
    while (chunk_idx + 1 > cur_mc &&
           !g_jit_finalize_newborn_max_chunk.compare_exchange_weak(
               cur_mc, chunk_idx + 1, std::memory_order_release, std::memory_order_relaxed)) {
    }
    std::uint64_t cur_max = g_jit_finalize_newborn_max_id.load(std::memory_order_relaxed);
    while (id + 1 > cur_max &&
           !g_jit_finalize_newborn_max_id.compare_exchange_weak(
               cur_max, id + 1, std::memory_order_release, std::memory_order_relaxed)) {
    }
    if (!g_jit_finalize_newborn_nonempty.load(std::memory_order_relaxed))
        g_jit_finalize_newborn_nonempty.store(true, std::memory_order_release);
}

class JitFinalizeNewbornSliceView {
public:
    JitFinalizeNewbornSliceView() noexcept {
        if (g_jit_finalize_newborn_nonempty.load(std::memory_order_acquire)) {
            base_ = g_jit_finalize_newborn_base.load(std::memory_order_relaxed);
            max_chunk_ = g_jit_finalize_newborn_max_chunk.load(std::memory_order_acquire);
            active_ = max_chunk_ > 0;
        }
    }
    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool contains(std::uint64_t id) const noexcept {
        if (!active_ || id < base_)
            return false;
        const auto off = static_cast<std::size_t>(id - base_);
        const std::size_t chunk_idx = off >> kJitNewbornChunkShift;
        if (chunk_idx >= max_chunk_ || chunk_idx >= kJitNewbornMaxChunks)
            return false;
        const JitNewbornChunk* chunk =
            g_jit_newborn_dir.at(chunk_idx).load(std::memory_order_acquire);
        if (chunk == nullptr)
            return false;
        const std::size_t word = (off >> 6) & (kJitNewbornChunkWords - 1);
        return ((chunk->words.at(word).load(std::memory_order_acquire) >> (off & 63u)) & 1u) != 0;
    }

private:
    std::uint64_t base_ = 0;
    std::size_t max_chunk_ = 0;
    bool active_ = false;
};

inline void jit_finalize_track_begin(std::uint64_t jit_base) noexcept {
    const std::size_t prev_mc =
        g_jit_finalize_newborn_max_chunk.exchange(0, std::memory_order_acq_rel);
    if (prev_mc > 0)
        jit_newborn_clear_chunks(prev_mc);
    g_jit_finalize_newborn_base.store(jit_base, std::memory_order_relaxed);
    g_jit_finalize_newborn_max_id.store(0, std::memory_order_relaxed);
    g_jit_finalize_newborn_nonempty.store(false, std::memory_order_release);
    g_jit_finalize_track.store(true, std::memory_order_release);
}

inline std::uint64_t jit_finalize_track_end() noexcept {
    if (!g_jit_finalize_track.exchange(false, std::memory_order_acq_rel))
        return 0;
    const std::uint64_t max_id =
        g_jit_finalize_newborn_max_id.exchange(0, std::memory_order_acq_rel);
    const std::size_t max_chunk =
        g_jit_finalize_newborn_max_chunk.exchange(0, std::memory_order_acq_rel);
    g_jit_finalize_newborn_nonempty.store(false, std::memory_order_release);
    if (max_chunk > 0)
        jit_newborn_clear_chunks(max_chunk);
    return max_id;
}

// ── Safepoint check ─────────────────────────────────────────
// Called by the arena alloc path on every allocation. The
// implementation is `aura::serve::Fiber::check_gc_safepoint`.
// When null, the arena doesn't check safepoints (stdin mode,
// or the scheduler hasn't been initialized).
//
// Cost: when set, ~1 ns (atomic load + branch). The design
// recommends this for compute-heavy fibers that don't yield
// for long stretches but keep allocating.
using GcSafepointCheckFn = void (*)();
inline std::atomic<GcSafepointCheckFn> g_arena_safepoint_check{nullptr};

// ── Alloc accounting ────────────────────────────────────────
// Optional: called on every arena allocation to bump the
// GC's alloc counter. When the counter crosses the threshold,
// the GC triggers a collection cycle. Set by
// GCCollector::init at scheduler startup.
using GcRecordAllocFn = void (*)();
inline std::atomic<GcRecordAllocFn> g_arena_record_alloc{nullptr};

// ── Fiber-context probe (Issue #604) ────────────────────────
// Returns true when the calling thread is running inside a
// scheduled fiber (g_current_fiber != nullptr). compact() /
// defrag() consult this so that a compaction requested from a
// fiber context bumps compaction_yield_checks and hits the GC
// safepoint (coordinating the yield) rather than blindly
// trimming the buffer. Null in stdin mode / pre-scheduler, so
// the arena treats every compaction as non-fiber.
using GcFiberActiveFn = bool (*)();
inline std::atomic<GcFiberActiveFn> g_fiber_active{nullptr};

// ── Convenience: call if set ───────────────────────────────
inline void safepoint_check() noexcept {
    auto fn = g_arena_safepoint_check.load(std::memory_order_acquire);
    if (fn)
        fn();
}

inline void record_alloc() noexcept {
    auto fn = g_arena_record_alloc.load(std::memory_order_acquire);
    if (fn)
        fn();
}

inline bool fiber_active() noexcept {
    auto fn = g_fiber_active.load(std::memory_order_acquire);
    return fn ? fn() : false;
}

// Issue #1390: query whether a safepoint check function is
// registered. Used by ASTArena::request_defrag() to decide
// whether to emit a one-shot "no safepoint" warning, and
// exposed as (arena:safepoint-registered?) primitive.
inline bool safepoint_registered() noexcept {
    return g_arena_safepoint_check.load(std::memory_order_acquire) != nullptr;
}

// ── Safepoint active flag (Issue #1364) ───────────────────
// Set true for the duration of a STW GC pause (after all fibers
// arrived, until resume). Mutation primitives consult this via
// in_gc_safepoint() for telemetry (benign race — workspace_mtx_
// still serializes AST writes; see docs/development/safepoint-mutation.md).
inline std::atomic<bool> g_arena_safepoint_active{false};

// Issue #6198: process-wide exit hook registered by runtime_ssot.cpp so the
// safepoint layer stays compiler-independent (null in core-only embeds).
using SafepointExitHook = std::size_t (*)();
inline std::atomic<SafepointExitHook> g_safepoint_exit_hook{nullptr};

[[nodiscard]] inline bool in_gc_safepoint() noexcept {
    return g_arena_safepoint_active.load(std::memory_order_acquire);
}

// Issue #5510: the THREAD running the stop-the-world phase owns the
// safepoint. Its mark/sweep path can allocate, and an allocation edge calls
// Fiber::check_gc_safepoint() — without this flag the collector parked in
// its own safepoint and spun forever.
inline thread_local bool t_gc_safepoint_owner = false;

// RAII: nestable set of g_arena_safepoint_active for the pause window.
class ScopedSafepoint {
public:
    ScopedSafepoint() noexcept {
        prev_ = g_arena_safepoint_active.exchange(true, std::memory_order_acq_rel);
        prev_owner_ = t_gc_safepoint_owner;
        t_gc_safepoint_owner = true;
    }
    ~ScopedSafepoint() noexcept {
        t_gc_safepoint_owner = prev_owner_;
        g_arena_safepoint_active.store(prev_, std::memory_order_release);
        // Issue #6198: outermost safepoint exit deterministically drains the
        // retired FlatHashTable graveyard while all mutators are stopped.
        if (!prev_) {
            if (auto hook = g_safepoint_exit_hook.load(std::memory_order_acquire))
                (void)hook();
        }
    }
    ScopedSafepoint(const ScopedSafepoint&) = delete;
    ScopedSafepoint& operator=(const ScopedSafepoint&) = delete;
    ScopedSafepoint(ScopedSafepoint&&) = delete;
    ScopedSafepoint& operator=(ScopedSafepoint&&) = delete;

private:
    bool prev_ = false;
    bool prev_owner_ = false;
};

// Process-wide: fiber waited at safepoint while holding a mutation boundary.
// Bumped from Fiber::check_gc_safepoint (does not require CompilerMetrics).
inline std::atomic<std::uint64_t> g_safepoint_yield_on_mutation_total{0};
// Issue #1493: total wait time (µs) and event count while holding mutation.
inline std::atomic<std::uint64_t> g_safepoint_wait_while_mutation_held_us{0};
inline std::atomic<std::uint64_t> g_safepoint_wait_while_mutation_held_count{0};

inline void note_safepoint_yield_on_mutation() noexcept {
    g_safepoint_yield_on_mutation_total.fetch_add(1, std::memory_order_relaxed);
}

inline void note_safepoint_wait_while_mutation(std::uint64_t wait_us) noexcept {
    g_safepoint_wait_while_mutation_held_count.fetch_add(1, std::memory_order_relaxed);
    g_safepoint_wait_while_mutation_held_us.fetch_add(wait_us, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t safepoint_yield_on_mutation_total() noexcept {
    return g_safepoint_yield_on_mutation_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t safepoint_wait_while_mutation_held_us() noexcept {
    return g_safepoint_wait_while_mutation_held_us.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t safepoint_wait_while_mutation_held_count() noexcept {
    return g_safepoint_wait_while_mutation_held_count.load(std::memory_order_relaxed);
}

// ── Pending PanicCheckpoint GC defer (Issue #1489 / #651 / #1581) ───
// Process-wide depth: armed when an Evaluator holds a live
// PanicCheckpoint (save) and released on commit/restore.
// Scheduler GCCollector::request/collect and Evaluator::compact_sweep
// consult this so STW sweep does not reclaim pinned COW /
// StableNodeRef / EnvFrame state during the recovery window.
// Depth (not a bool) so nested evaluators / multi-checkpoint
// windows compose correctly.
//
// Issue #2002: per-evaluator discriminator table. The process-wide
// depth stays (aggregate metrics), but the per-evaluator table lets
// PanicCheckpointGuard cross-check expected_evaluator_id on arm/release
// and lets fiber-steal clear orphaned depth from the previous host.
// Bounded inline array + mutex (PanicCheckpoint save/restore is rare;
// per-call lock is fine).
inline std::atomic<std::uint32_t> g_gc_defer_pending_panic_depth{0};

// Issue #3850: process-wide live PanicCheckpoint count — independent of
// defer depth. steal_complete can clear per-eval panic defer while the
// Evaluator checkpoint remains live (Soft never clears CP; production
// historically cleared CP after defer drain). Moving densify must OR-gate
// on this the same way compact_sweep OR-gates has_panic_checkpoint().
// Depth (not a bool) so nested / multi-eval windows compose.
inline std::atomic<std::uint32_t> g_live_panic_checkpoint_depth{0};

inline void note_panic_checkpoint_live() noexcept {
    g_live_panic_checkpoint_depth.fetch_add(1, std::memory_order_acq_rel);
}

inline void note_panic_checkpoint_cleared() noexcept {
    auto prev = g_live_panic_checkpoint_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        if (g_live_panic_checkpoint_depth.compare_exchange_weak(
                prev, prev - 1, std::memory_order_acq_rel, std::memory_order_relaxed))
            return;
    }
}

[[nodiscard]] inline bool evaluator_has_panic_checkpoint_probe() noexcept {
    return g_live_panic_checkpoint_depth.load(std::memory_order_acquire) > 0;
}

namespace detail {
    // Issue #2173: bumped to 512 (max possible) — the effective per-process
    // cap is configurable via AURA_GC_DEFER_MAX_ARMED env var (default 64,
    // clamp 8..512). All arm/release/clear loops bound on gc_defer_max_armed()
    // instead of the constexpr so the env var + test setters take effect.
    constexpr std::size_t kMaxArmedEvaluators = 512;
    struct ArmedEvaluatorEntry {
        void* id = nullptr;
        std::uint32_t depth = 0;
    };
    inline std::array<ArmedEvaluatorEntry, kMaxArmedEvaluators> g_gc_defer_armed_table{};
    inline std::mutex g_gc_defer_armed_mtx{};
    // Issue #2173: per-process override for the effective max-armed cap.
    // 0 = use env-derived default (AURA_GC_DEFER_MAX_ARMED, default 64).
    // Tests set this via set_gc_defer_max_armed_for_test(n) to control
    // the loop bound on arm/release/clear without depending on env.
    inline std::atomic<std::size_t> g_max_armed_override{0};
    // Issue #2173: per-process override for the overflow policy.
    // 0 = use env-derived default (AURA_GC_DEFER_OVERFLOW_POLICY, default
    // ProcessWide). Tests set via set_gc_defer_overflow_policy_for_test(p).
    inline std::atomic<int> g_overflow_policy_override{0};
    // Issue #2338: production lock for overflow policy. When 1, env-empty
    // branch in gc_defer_overflow_policy() returns HardFail (not the legacy
    // ProcessWide silent fallback). Set by apply_production_security_defaults
    // after sandbox resolution; tests can override via the existing
    // set_gc_defer_overflow_policy_for_test(p) setter (which wins over
    // the lock — highest priority).
    inline std::atomic<int> g_production_locked{0};
} // namespace detail

// Issue #2173: overflow policy enum. ProcessWide is the legacy default
// (bump process-wide depth + table_overflow_total on overflow). HardFail
// returns false from try_arm_gc_defer_pending_panic_for without bumping
// process-wide depth — instead bumps dedicated
// g_gc_defer_arm_rejected_overflow_total. Expand is reserved for a
// future Phase 3 heap-backed table; current implementation falls back
// to ProcessWide semantics when Expand is selected.
enum class GcDeferOverflowPolicy : std::uint8_t {
    ProcessWide = 0,
    HardFail = 1,
    Expand = 2,
};

// Issue #2173: configurable per-process max-armed cap. Reads
// AURA_GC_DEFER_MAX_ARMED env var at first call (cached in static),
// clamped to [8, 512]. Tests override via set_gc_defer_max_armed_for_test.
[[nodiscard]] inline std::size_t gc_defer_max_armed() noexcept {
    const auto override = detail::g_max_armed_override.load(std::memory_order_acquire);
    if (override > 0) {
        if (override < 8)
            return 8;
        if (override > ::aura::scale::kFiveTwelve)
            return ::aura::scale::kFiveTwelve;
        return override;
    }
    static const std::size_t cached = []() noexcept -> std::size_t {
        const char* env = ::aura::config::raw(::aura::config::Key::AURA_GC_DEFER_MAX_ARMED);
        if (!env || !*env)
            return std::size_t{::aura::scale::kBits64};
        char* end = nullptr;
        const long v = std::strtol(env, &end, 10);
        if (end == env)
            return std::size_t{::aura::scale::kBits64};
        if (v < 8)
            return std::size_t{8};
        if (v > ::aura::scale::kFiveTwelve)
            return std::size_t{::aura::scale::kFiveTwelve};
        return static_cast<std::size_t>(v);
    }();
    return cached;
}

// Issue #2173: configurable overflow policy. Reads
// AURA_GC_DEFER_OVERFLOW_POLICY env var at first call. Valid values:
// "ProcessWide" (default, legacy), "HardFail", "Expand" (Phase 3, falls
// back to ProcessWide semantics). Tests override via
// set_gc_defer_overflow_policy_for_test.
[[nodiscard]] inline GcDeferOverflowPolicy gc_defer_overflow_policy() noexcept {
    const auto override = detail::g_overflow_policy_override.load(std::memory_order_acquire);
    if (override > 0) {
        if (override == 1)
            return GcDeferOverflowPolicy::HardFail;
        if (override == 2)
            return GcDeferOverflowPolicy::Expand;
        return GcDeferOverflowPolicy::ProcessWide;
    }
    static const GcDeferOverflowPolicy cached = []() noexcept -> GcDeferOverflowPolicy {
        const char* env = ::aura::config::raw(::aura::config::Key::AURA_GC_DEFER_OVERFLOW_POLICY);
        if (!env || !*env) {
            // Issue #2338: production default is HardFail (not ProcessWide
            // silent fallback). Dev / AURA_SANDBOX=off keeps ProcessWide.
            // Per-process production lock is captured at first call (cache
            // initialized lazily after security_defaults settles).
            return detail::g_production_locked.load(std::memory_order_acquire) == 1
                       ? GcDeferOverflowPolicy::HardFail
                       : GcDeferOverflowPolicy::ProcessWide;
        }
        // std::string_view reads up to but not including the null terminator,
        // and operator== does element-wise comparison (no over-read UB that
        // memcmp(env, "HardFail", 10) would trigger when "HardFail" is only
        // 9 chars + null).
        const std::string_view v(env);
        if (v == "HardFail")
            return GcDeferOverflowPolicy::HardFail;
        if (v == "Expand")
            return GcDeferOverflowPolicy::Expand;
        if (v == "ProcessWide")
            return GcDeferOverflowPolicy::ProcessWide;
        return GcDeferOverflowPolicy::ProcessWide;
    }();
    return cached;
}

// Issue #2173: test setters (per-process override). Reset to use env
// default by calling the reset variant (sets override back to 0).
//
// Issue #2429: policy / max-armed writers take g_gc_defer_armed_mtx so
// the overflow path's (policy load + arm/reject) under that same mutex
// is atomic w.r.t. concurrent set_gc_defer_overflow_policy_* flips.
// Without the lock, HardFail can land between the policy check and the
// ProcessWide arm → depth bumped under HardFail (safety bypass).
inline void set_gc_defer_max_armed_for_test(std::size_t n) noexcept {
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    detail::g_max_armed_override.store(n, std::memory_order_release);
}
inline void reset_gc_defer_max_armed_for_test() noexcept {
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    detail::g_max_armed_override.store(0, std::memory_order_release);
}
inline void set_gc_defer_overflow_policy_for_test(GcDeferOverflowPolicy p) noexcept {
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    detail::g_overflow_policy_override.store(static_cast<int>(p), std::memory_order_release);
}
inline void reset_gc_defer_overflow_policy_for_test() noexcept {
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    detail::g_overflow_policy_override.store(0, std::memory_order_release);
}

// Issue #2338: production lock setters/getters. Set by
// apply_production_security_defaults when sandbox != off. Tests use the
// existing set_gc_defer_overflow_policy_for_test(p) which wins over
// the lock (override > 0 check in gc_defer_overflow_policy).
// Issue #2429: also under g_gc_defer_armed_mtx (affects policy when
// override is unset and env cache has not locked in).
inline void set_gc_defer_production_locked(bool v) noexcept {
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    detail::g_production_locked.store(v ? 1 : 0, std::memory_order_release);
}
[[nodiscard]] inline bool gc_defer_production_locked() noexcept {
    return detail::g_production_locked.load(std::memory_order_acquire) == 1;
}

// Issue #2173: bumped when arm_gc_defer_pending_panic_for (or
// try_arm_gc_defer_pending_panic_for) overflows the bounded table AND
// the active overflow policy is HardFail. ProcessWide overflow bumps
// g_gc_defer_table_overflow_total instead (legacy semantics). Distinct
// counter so operators can distinguish "silent fallback" from
// "arm rejected" via (query:gc-defer-reason-stats).
inline std::atomic<std::uint64_t> g_gc_defer_arm_rejected_overflow_total{0};
[[nodiscard]] inline std::uint64_t gc_defer_arm_rejected_overflow_total() noexcept {
    return g_gc_defer_arm_rejected_overflow_total.load(std::memory_order_relaxed);
}

// Issue #2088: unified GcDeferReason bitmask. Combines all independent
// defer signals (panic, ffi-pin, future render-pin) into a single
// process-wide bitmask. Per-reason depth atomics stay (panic nesting,
// ffi-pin refcount) — the bitmask is just the "any reason armed" flag
// + observability surface for Agent dashboards. Combination bugs
// (FFI pin held + panic released, or reverse) are prevented because
// every consumer consults the single should_defer_destructive_gc().
// Declared here (before arm_gc_defer_pending_panic / arm_ffi_pin_defer
// at lines 186/241) so the bit-toggling calls compile in either order.
enum class GcDeferReason : std::uint32_t {
    None = 0,
    Panic = 1u << 0,
    FfiPin = 1u << 1,
    RenderPin = 1u << 2,     // Issue #2160: frame-level render-critical present defer
    MutationHold = 1u << 3,  // Issue #2204: outermost MutationBoundaryGuard hold
    ParallelBatch = 1u << 4, // #5739: a parallel-intend batch owns EvalValues
                             // outside the walker root sets; no destructive GC
                             // may sweep them until every task result is joined
};
inline constexpr std::uint32_t kGcDeferReasonNone = 0;
// Issue #2088: process-wide defer-reason bitmask. Atomic bitmask
// (not depth counter) — nested arm/release of the same reason is
// tracked by the per-reason depth atomics above. arm_defer sets the
// bit; release_defer clears the bit (no depth on the bitmask itself).
inline std::atomic<std::uint32_t> g_gc_defer_reasons{0};

// Issue #2088 / #2428: first-arm metrics (defined below; called from arm_defer).
inline void note_defer_reason_armed(GcDeferReason r, std::uint32_t prev_mask) noexcept;

// Issue #2088: set/clear a single reason bit. arm_defer / release_defer
// are idempotent — arming an already-set bit is a no-op; releasing
// an unset bit is a no-op. Returns the resulting bitmask.
//
// Issue #2428: use fetch_or so `prev` is the mask BEFORE this arm.
// Concurrent arms of the same bit: exactly one thread sees bit clear in
// prev (first-arm metric +1); others see bit already set (nested no-op).
// Callers must NOT separately load g_gc_defer_reasons then call arm_defer
// + note_defer_reason_armed (that double-counts under race).
inline std::uint32_t arm_defer(GcDeferReason r) noexcept {
    const auto bit = static_cast<std::uint32_t>(r);
    if (bit == kGcDeferReasonNone)
        return g_gc_defer_reasons.load(std::memory_order_acquire);
    // Atomic prev capture + set (Issue #2428).
    const auto prev = g_gc_defer_reasons.fetch_or(bit, std::memory_order_acq_rel);
    note_defer_reason_armed(r, prev);
    return prev | bit;
}
inline std::uint32_t release_defer(GcDeferReason r) noexcept {
    const auto bit = static_cast<std::uint32_t>(r);
    if (bit == kGcDeferReasonNone)
        return g_gc_defer_reasons.load(std::memory_order_acquire);
    auto prev = g_gc_defer_reasons.load(std::memory_order_relaxed);
    while (true) {
        const auto next = prev & ~bit;
        if (next == prev)
            return prev;
        if (g_gc_defer_reasons.compare_exchange_weak(prev, next, std::memory_order_acq_rel,
                                                     std::memory_order_relaxed))
            return next;
    }
}
// Snapshot the current reason bitmask (Agent-visible).
inline std::uint32_t defer_reasons_snapshot() noexcept {
    return g_gc_defer_reasons.load(std::memory_order_acquire);
}
// Issue #2088: single predicate replacing should_defer_compact_for_pending_checkpoint
// + ffi_pin_defer_active across all consumers (GCCollector::request/collect,
// compact_sweep, render hotpath). Returns true if ANY reason is armed.
[[nodiscard]] inline bool should_defer_destructive_gc() noexcept {
    return g_gc_defer_reasons.load(std::memory_order_acquire) != kGcDeferReasonNone;
}
// Signals from Fiber::yield → block_gc_for_pending_checkpoint
// trampoline (may fire many times per armed window).
inline std::atomic<std::uint64_t> g_gc_defer_pending_panic_signals{0};
// compact_sweep / collect aborted because defer was armed.
inline std::atomic<std::uint64_t> g_gc_sweep_skipped_pending_panic{0};
// Issue #1581: GCCollector::request() refused because defer was armed
// (scheduler-facing early-out before arming gc_in_progress).
inline std::atomic<std::uint64_t> g_gc_request_deferred_pending_panic{0};
// Issue #2086: bumped when arm_gc_defer_pending_panic_for overflows
// the bounded kMaxArmedEvaluators=64 per-evaluator table and falls back
// to process-wide-only arm (under many concurrent evaluators).
inline std::atomic<std::uint64_t> g_gc_defer_table_overflow_total{0};
// Provenance of the last scheduler defer signal (fiber id + checkpoint
// epoch). Written by send_defer_gc_signal; read by tests/metrics.
inline std::atomic<std::uint64_t> g_gc_defer_last_fiber_id{0};
inline std::atomic<std::uint64_t> g_gc_defer_last_checkpoint_epoch{0};

// Issue #2203: steal-complete single entry observability (process-wide).
// Bumped by aura_evaluator_on_steal_complete on every successful
// cross-worker steal (worker.cpp try_steal_from success path).
// g_steal_complete_total: every successful steal that hit the ABI.
// g_gc_defer_orphan_cleared_on_steal_total: sum of depths cleared via
// clear_gc_defer_for_evaluator from the steal-complete entry (orphan
// panic-defer from previous host). Distinct from CompilerMetrics
// gc_defer_orphan_cleared_total (which also tracks resume/migration).
inline std::atomic<std::uint64_t> g_steal_complete_total{0};                   // #2203
inline std::atomic<std::uint64_t> g_gc_defer_orphan_cleared_on_steal_total{0}; // #2203
// Issue #2314: residual GcDeferReason clear invoked from the steal-
// complete entry when defer_reasons_snapshot() != 0 post #2203 panic
// clear. Distinct from g_gc_defer_orphan_cleared_on_steal_total which
// counts cleared Panic depths — this counts steal-complete entries
// that invoked the residual interlock (once per entry, regardless of
// bits cleared).
inline std::atomic<std::uint64_t> g_residual_defer_cleared_on_steal_total{0}; // #2314
// Issue #2546: steal-complete success hard-AND residual GcDeferReason == 0.
// Under Hard/production, residual non-zero AFTER force_clear → fiber
// Cancel+Done (not enqueued Ready). Soft path only bumps leftover total.
// Distinct from residual_defer_cleared_on_steal_total (invoked clear) and
// mutation_boundary residual hard-fail (#2269 Guard Phase 5).
inline std::atomic<std::uint64_t> g_residual_defer_steal_hard_fail_total{0};     // #2546
inline std::atomic<std::uint64_t> g_residual_defer_steal_soft_leftover_total{0}; // #2546
// Issue #2667: PanicCheckpoint cleared on steal-complete (production
// path). Bumped when aura_evaluator_on_steal_complete clears a live
// PanicCheckpoint under production / Hard to prevent permanently
// armed panic defer across steal boundaries. Soft / dev_off: no
// action (preserve Soft semantics). Mirrors g_residual_defer_steal_*
// axis (production vs Soft + additive query counter).
inline std::atomic<std::uint64_t> g_panic_checkpoint_cleared_on_steal_total{0}; // #2667
// Issue #2710: PanicCheckpoint cleared on steal-complete (production
// Ok path). Bumped when aura_evaluator_on_steal_complete clears a live
// PanicCheckpoint under production / Hard + AURA_PANIC_CONTRACT=hard
// when the steal successfully enqueues (Ok path) — closes the residual
// half-open loop where a stolen fiber could enqueue Ready with a live
// PanicCheckpoint armed. Distinguishes from the #2667 hard-failed-path
// counter (g_panic_checkpoint_cleared_on_steal_total) so dashboards
// can attribute clears to Ok vs hard_failed paths. Soft / dev_off /
// unset: no action (preserve Soft ergonomics). Additive only — no
// regression on #2667 / #2546 / #2314 / #2203 surfaces.
inline std::atomic<std::uint64_t> g_panic_checkpoint_cleared_on_steal_ok_total{0}; // #2710
// Issue #2890: cross-fiber steal residual — the stolen fiber's
// PanicCheckpointHost lives on the PREVIOUS host evaluator
// (prev_eval_id), not necessarily the current scheduler eval. Under
// production (#2853 policy lock / production defaults / panic hard)
// force-clear + release defer so GC is not permanently armed across the
// steal boundary (transfer or clear on steal-complete). Soft / no
// checkpoint: zero extra work (observe-only). Additive — no regression
// on #2846 / #2667 / #2710 / #2314 / #2546 surfaces.
inline std::atomic<std::uint64_t> g_residual_defer_steal_checkpoint_cleared_total{0};  // #2890
inline std::atomic<std::uint64_t> g_residual_defer_steal_checkpoint_transfer_total{0}; // #2890
inline constexpr int kResidualDeferStealCheckpointIssue = 2890;
// Issue #2710: AURA_PANIC_CONTRACT=hard preference (process-wide).
// -1 = env/default unset, 0 = off (Soft observe), 1 = hard (production).
// Mirrors the AURA_GENERAL_OBJECT_PIN=required pattern (#2496 / #2597).
inline std::atomic<int> g_panic_contract_hard_pref{-1};
// Issue #2377: steal-complete strong entry missing (weak no-op or null
// under light/sandbox). Bumped when production would abort but Soft/
// sandbox path takes weak stub or legacy N-call fallback. Production
// multi-worker must never bump this (fail-closed instead).
inline std::atomic<std::uint64_t> g_steal_complete_entry_missing_total{0}; // #2377
[[nodiscard]] inline std::uint64_t steal_complete_total() noexcept {
    return g_steal_complete_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t gc_defer_orphan_cleared_on_steal_total() noexcept {
    return g_gc_defer_orphan_cleared_on_steal_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_defer_cleared_on_steal_total() noexcept {
    return g_residual_defer_cleared_on_steal_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_defer_steal_hard_fail_total() noexcept {
    return g_residual_defer_steal_hard_fail_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_defer_steal_soft_leftover_total() noexcept {
    return g_residual_defer_steal_soft_leftover_total.load(std::memory_order_relaxed);
}
// Issue #2667: getter for panic-checkpoint cleared-on-steal counter.
[[nodiscard]] inline std::uint64_t panic_checkpoint_cleared_on_steal_total() noexcept {
    return g_panic_checkpoint_cleared_on_steal_total.load(std::memory_order_relaxed);
}
// Issue #2710: getter for panic-checkpoint cleared-on-steal Ok-path counter.
[[nodiscard]] inline std::uint64_t panic_checkpoint_cleared_on_steal_ok_total() noexcept {
    return g_panic_checkpoint_cleared_on_steal_ok_total.load(std::memory_order_relaxed);
}
// Issue #2890: getters for steal-complete checkpoint residual counters.
[[nodiscard]] inline std::uint64_t residual_defer_steal_checkpoint_cleared_total() noexcept {
    return g_residual_defer_steal_checkpoint_cleared_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_defer_steal_checkpoint_transfer_total() noexcept {
    return g_residual_defer_steal_checkpoint_transfer_total.load(std::memory_order_relaxed);
}
// Issue #2890: test reset for steal-complete checkpoint residual counters.
inline void reset_residual_defer_steal_checkpoint_for_test() noexcept {
    g_residual_defer_steal_checkpoint_cleared_total.store(0, std::memory_order_relaxed);
    g_residual_defer_steal_checkpoint_transfer_total.store(0, std::memory_order_relaxed);
}
// Issue #2710: getter for panic-contract-hard preference (process-wide).
[[nodiscard]] inline int panic_contract_hard_pref_v_read() noexcept {
    return g_panic_contract_hard_pref.load(std::memory_order_relaxed);
}
// Issue #2710: read AURA_PANIC_CONTRACT env var at process start
// (called from production security defaults step). Values: "hard" /
// "1" / "true" / "yes" / "on" → enable production-hard face. "off" /
// "0" / "false" / "no" → disable (Soft observe). Unset → -1 (no
// preference; Soft path).
inline void apply_panic_contract_env() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_PANIC_CONTRACT);
    if (!e || !*e)
        return;
    std::string_view v(e);
    if (v == "hard" || v == "1" || v == "true" || v == "yes" || v == "on") {
        g_panic_contract_hard_pref.store(1, std::memory_order_release);
    } else if (v == "off" || v == "0" || v == "false" || v == "no") {
        g_panic_contract_hard_pref.store(0, std::memory_order_release);
    }
}
[[nodiscard]] inline std::uint64_t steal_complete_entry_missing_total() noexcept {
    return g_steal_complete_entry_missing_total.load(std::memory_order_relaxed);
}
inline void bump_steal_complete_entry_missing_total() noexcept {
    g_steal_complete_entry_missing_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #3275: tenant-scope resume weak no-op resolved (install/release
// weak stubs under non-production). Bumped when the light-link weak body
// runs (Soft / AURA_SANDBOX=off / test binaries without Evaluator).
// Production multi-tenant must never bump this — the weak body aborts
// under the production lock instead (fiber resume would otherwise run
// under the worker's ambient capability_tenant_id_, silently skipping
// principal rebind). Mirrors g_steal_complete_entry_missing_total (#2377).
inline std::atomic<std::uint64_t> g_tenant_scope_resume_missing_total{0}; // #3275
[[nodiscard]] inline std::uint64_t tenant_scope_resume_missing_total() noexcept {
    return g_tenant_scope_resume_missing_total.load(std::memory_order_relaxed);
}
inline void bump_tenant_scope_resume_missing_total() noexcept {
    g_tenant_scope_resume_missing_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2314: force_clear_residual_defer_for_evaluator is defined below
// force_clear_all_gc_defer_for_evaluator / mutation_hold helpers (order
// matters — header-only free functions must not call undeclared siblings).
//
// Issue #2846: residual-defer-after-exit closed loop — Agent-visible
// counter when residual GcDeferReason remains (or was force-cleared)
// after outermost MutationBoundary exit / steal-complete terminal.
// Soft: observe-only bump when residual survives exit (no clear).
// Production Clear: force clear + reconcile; bump when residual was
// non-zero at the exit boundary (closed-loop detection).
inline constexpr int kResidualDeferAfterExitIssue = 2846;
inline std::atomic<std::uint64_t> g_residual_defer_after_exit_total{0}; // #2846
[[nodiscard]] inline std::uint64_t residual_defer_after_exit_total() noexcept {
    return g_residual_defer_after_exit_total.load(std::memory_order_relaxed);
}

// Issue #2088: process-wide arm-count mirrors for Agent dashboards
// (query:gc-defer-reason-stats). Bumped when a reason bit transitions
// 0→set (first nest level), not on every nested arm. Combined any_total
// bumps when the whole bitmask transitions empty→non-empty.
inline std::atomic<std::uint64_t> g_gc_defer_arm_panic_total{0};
inline std::atomic<std::uint64_t> g_gc_defer_arm_ffi_pin_total{0};
inline std::atomic<std::uint64_t> g_gc_defer_arm_render_pin_total{0};
inline std::atomic<std::uint64_t> g_gc_defer_arm_mutation_hold_total{0}; // #2204
inline std::atomic<std::uint64_t> g_gc_defer_any_total{0};

// Note first arm of a reason (bit was clear). Updates process-wide arm
// counters. Called from arm_defer with the atomic prev mask from fetch_or
// (Issue #2428) — bumps exactly once per bit transition 0→1.
inline void note_defer_reason_armed(GcDeferReason r, std::uint32_t prev_mask) noexcept {
    const auto bit = static_cast<std::uint32_t>(r);
    if (bit == kGcDeferReasonNone)
        return;
    if ((prev_mask & bit) != 0)
        return; // already armed — nested
    if (prev_mask == kGcDeferReasonNone)
        g_gc_defer_any_total.fetch_add(1, std::memory_order_relaxed);
    if (r == GcDeferReason::Panic)
        g_gc_defer_arm_panic_total.fetch_add(1, std::memory_order_relaxed);
    else if (r == GcDeferReason::FfiPin)
        g_gc_defer_arm_ffi_pin_total.fetch_add(1, std::memory_order_relaxed);
    else if (r == GcDeferReason::RenderPin)
        g_gc_defer_arm_render_pin_total.fetch_add(1, std::memory_order_relaxed);
    else if (r == GcDeferReason::MutationHold)
        g_gc_defer_arm_mutation_hold_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2428: test-only zero of first-arm metrics (does not touch depths).
inline void reset_gc_defer_arm_metrics_for_test() noexcept {
    g_gc_defer_arm_panic_total.store(0, std::memory_order_relaxed);
    g_gc_defer_arm_ffi_pin_total.store(0, std::memory_order_relaxed);
    g_gc_defer_arm_render_pin_total.store(0, std::memory_order_relaxed);
    g_gc_defer_arm_mutation_hold_total.store(0, std::memory_order_relaxed);
    g_gc_defer_any_total.store(0, std::memory_order_relaxed);
}

inline void arm_gc_defer_pending_panic() noexcept {
    g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
    // Issue #2088 / #2428: arm_defer fetch_or + first-arm metrics.
    (void)arm_defer(GcDeferReason::Panic);
}

inline void release_gc_defer_pending_panic() noexcept {
    auto prev = g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        const auto next = prev - 1;
        if (g_gc_defer_pending_panic_depth.compare_exchange_weak(
                prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            // Issue #2088: clear Panic bit only when depth hits 0 (last
            // nested release). Intermediate releases keep the bit set so
            // should_defer_destructive_gc() still defers.
            if (next == 0)
                (void)release_defer(GcDeferReason::Panic);
            return;
        }
    }
    // Depth already 0 — ensure bit is clear (idempotent safety).
    (void)release_defer(GcDeferReason::Panic);
}

// Issue #2002: per-evaluator arm. Updates the per-evaluator table
// AND the process-wide aggregate depth (so existing gc_deferred_for_pending_panic()
// checks continue to work without changes). If evaluator_id is null,
// falls back to the legacy process-wide increment (no discriminator).
// Issue #2173: loop bound on gc_defer_max_armed() (env-configurable,
// default 64). Overflow path dispatches on gc_defer_overflow_policy():
//   - ProcessWide (legacy): bump process-wide depth + g_gc_defer_table_overflow_total
//   - HardFail: bump g_gc_defer_arm_rejected_overflow_total, no process depth bump
inline void arm_gc_defer_pending_panic_for(void* evaluator_id) noexcept {
    if (!evaluator_id) {
        arm_gc_defer_pending_panic();
        return;
    }
    const auto cap = gc_defer_max_armed();
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == evaluator_id) {
            ++e.depth;
            g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
            // Issue #2088 / #2428: keep Panic bit set for per-eval nested arm.
            (void)arm_defer(GcDeferReason::Panic);
            return;
        }
    }
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == nullptr) {
            e.id = evaluator_id;
            e.depth = 1;
            g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
            // Issue #2088 / #2428: first per-eval slot → arm Panic bit.
            (void)arm_defer(GcDeferReason::Panic);
            return;
        }
    }
    // Overflow: dispatch on policy (Issue #2173 / #2429).
    // Policy load is under g_gc_defer_armed_mtx (held above). Policy
    // writers (set_gc_defer_overflow_policy_for_test /
    // set_gc_defer_production_locked) take the same mutex — so
    // check + arm/reject is atomic w.r.t. concurrent HardFail flips.
    const auto policy = gc_defer_overflow_policy();
    if (policy == GcDeferOverflowPolicy::HardFail) {
        // HardFail: don't bump process-wide depth; bump dedicated counter.
        // Do not arm the Panic bit either — defer is NOT actually armed,
        // caller must observe try_arm_gc_defer_pending_panic_for return
        // value (or check this counter) before assuming GC deferral.
        g_gc_defer_arm_rejected_overflow_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // ProcessWide (default + Expand fallback): legacy behavior. Bump
    // process-wide depth + table_overflow_total + arm Panic bit.
    g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
    g_gc_defer_table_overflow_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2428: arm_defer owns atomic prev + first-arm metric.
    (void)arm_defer(GcDeferReason::Panic);
}

// Issue #2173: try-arm variant. Same semantics as arm_gc_defer_pending_panic_for
// except returns bool: true = armed (per-eval slot or ProcessWide overflow
// fallback), false = rejected by HardFail overflow policy. Caller MUST
// check the return value when HardFail policy is active — GC deferral is
// NOT armed on false return.
[[nodiscard]] inline bool try_arm_gc_defer_pending_panic_for(void* evaluator_id) noexcept {
    if (!evaluator_id) {
        arm_gc_defer_pending_panic();
        return true;
    }
    const auto cap = gc_defer_max_armed();
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == evaluator_id) {
            ++e.depth;
            g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
            (void)arm_defer(GcDeferReason::Panic); // Issue #2428
            return true;
        }
    }
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == nullptr) {
            e.id = evaluator_id;
            e.depth = 1;
            g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
            (void)arm_defer(GcDeferReason::Panic); // Issue #2428
            return true;
        }
    }
    // Overflow: policy check + arm under g_gc_defer_armed_mtx (Issue #2429).
    const auto policy = gc_defer_overflow_policy();
    if (policy == GcDeferOverflowPolicy::HardFail) {
        g_gc_defer_arm_rejected_overflow_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_gc_defer_pending_panic_depth.fetch_add(1, std::memory_order_acq_rel);
    g_gc_defer_table_overflow_total.fetch_add(1, std::memory_order_relaxed);
    (void)arm_defer(GcDeferReason::Panic); // Issue #2428
    return true;
}
// Issue #2005: explicit ffi-pin defer — increments while any
// (ffi:pin-buffer) primitive holds a LifetimePin for an FFI buffer that
// the render hotpath / MutationBoundary lightweight path depends on.
// compact_sweep / GCCollector consult ffi_pin_defer_active() before
// destructive reclaim; if true, defer (return empty CompactSweepResult +
// bump ffi_defer_because_pin_total in CompilerMetrics).
inline std::atomic<std::uint32_t> g_ffi_pin_defer_depth{0};
inline void arm_ffi_pin_defer() noexcept {
    g_ffi_pin_defer_depth.fetch_add(1, std::memory_order_acq_rel);
    // Issue #2088 / #2428: FfiPin bit + first-arm metric via arm_defer.
    (void)arm_defer(GcDeferReason::FfiPin);
}
inline void release_ffi_pin_defer() noexcept {
    auto prev = g_ffi_pin_defer_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        const auto next = prev - 1;
        if (g_ffi_pin_defer_depth.compare_exchange_weak(prev, next, std::memory_order_acq_rel,
                                                        std::memory_order_relaxed)) {
            // Issue #2088: clear FfiPin bit only on last release (depth→0).
            if (next == 0)
                (void)release_defer(GcDeferReason::FfiPin);
            return;
        }
    }
    // Depth already 0 — ensure bit is clear.
    (void)release_defer(GcDeferReason::FfiPin);
}
[[nodiscard]] inline bool ffi_pin_defer_active() noexcept {
    return g_ffi_pin_defer_depth.load(std::memory_order_acquire) > 0;
}
// Issue #2088 / #2005: nesting depth accessor (Agent + tests).
[[nodiscard]] inline std::uint32_t ffi_pin_defer_depth() noexcept {
    return g_ffi_pin_defer_depth.load(std::memory_order_acquire);
}

// Issue #2160: frame-level RenderPin defer (distinct from buffer-level FfiPin).
// Nested via process-wide depth so multi-thread concurrent present stays armed
// until the last exit. Wired from arena_policy::enter/exit_render_hotpath so
// Soft compact soft-gate + unified should_defer_destructive_gc share one enter.
inline std::atomic<std::uint32_t> g_render_pin_defer_depth{0};
// request()/collect()/compact_sweep deferred because RenderPin was armed.
inline std::atomic<std::uint64_t> g_gc_request_deferred_render_total{0};
inline std::atomic<std::uint64_t> g_gc_sweep_skipped_render_total{0};
inline std::atomic<std::uint64_t> g_defer_because_render_total{0};

inline void arm_render_pin_defer() noexcept {
    g_render_pin_defer_depth.fetch_add(1, std::memory_order_acq_rel);
    // Issue #2428: RenderPin bit + first-arm metric via arm_defer.
    (void)arm_defer(GcDeferReason::RenderPin);
}
inline void release_render_pin_defer() noexcept {
    auto prev = g_render_pin_defer_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        const auto next = prev - 1;
        if (g_render_pin_defer_depth.compare_exchange_weak(prev, next, std::memory_order_acq_rel,
                                                           std::memory_order_relaxed)) {
            if (next == 0)
                (void)release_defer(GcDeferReason::RenderPin);
            return;
        }
    }
    (void)release_defer(GcDeferReason::RenderPin);
}
[[nodiscard]] inline bool render_pin_defer_active() noexcept {
    return g_render_pin_defer_depth.load(std::memory_order_acquire) > 0;
}
[[nodiscard]] inline std::uint32_t render_pin_defer_depth() noexcept {
    return g_render_pin_defer_depth.load(std::memory_order_acquire);
}
inline void note_gc_request_deferred_render() noexcept {
    g_gc_request_deferred_render_total.fetch_add(1, std::memory_order_relaxed);
    g_defer_because_render_total.fetch_add(1, std::memory_order_relaxed);
}
inline void note_gc_sweep_skipped_render() noexcept {
    g_gc_sweep_skipped_render_total.fetch_add(1, std::memory_order_relaxed);
    g_defer_because_render_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2204: outermost MutationBoundaryGuard MutationHold defer.
// Process-wide depth so concurrent outermost Guards on distinct
// Evaluators keep the bit set until the last outer release. Nested
// guards must NOT call arm (outer already holds the bit / depth).
// Wired from MutationBoundaryGuard AcquireTag ctor / dtor only —
// not per-eval (steal clear leaves process bit alone; #2086).
inline std::atomic<std::uint32_t> g_mutation_hold_defer_depth{0};
inline std::atomic<std::uint64_t> g_gc_request_deferred_mutation_hold_total{0};
inline std::atomic<std::uint64_t> g_gc_sweep_skipped_mutation_hold_total{0};
inline std::atomic<std::uint64_t> g_defer_because_mutation_hold_total{0};

inline void arm_mutation_hold_defer() noexcept {
    g_mutation_hold_defer_depth.fetch_add(1, std::memory_order_acq_rel);
    // Issue #2428: MutationHold bit + first-arm metric via arm_defer.
    (void)arm_defer(GcDeferReason::MutationHold);
}
inline void release_mutation_hold_defer() noexcept {
    auto prev = g_mutation_hold_defer_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        const auto next = prev - 1;
        if (g_mutation_hold_defer_depth.compare_exchange_weak(prev, next, std::memory_order_acq_rel,
                                                              std::memory_order_relaxed)) {
            if (next == 0)
                (void)release_defer(GcDeferReason::MutationHold);
            return;
        }
    }
    (void)release_defer(GcDeferReason::MutationHold);
}
[[nodiscard]] inline bool mutation_hold_defer_active() noexcept {
    return g_mutation_hold_defer_depth.load(std::memory_order_acquire) > 0;
}
[[nodiscard]] inline std::uint32_t mutation_hold_defer_depth() noexcept {
    return g_mutation_hold_defer_depth.load(std::memory_order_acquire);
}
inline void note_gc_request_deferred_mutation_hold() noexcept {
    g_gc_request_deferred_mutation_hold_total.fetch_add(1, std::memory_order_relaxed);
    g_defer_because_mutation_hold_total.fetch_add(1, std::memory_order_relaxed);
}
inline void note_gc_sweep_skipped_mutation_hold() noexcept {
    g_gc_sweep_skipped_mutation_hold_total.fetch_add(1, std::memory_order_relaxed);
    g_defer_because_mutation_hold_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2002: per-evaluator release. Decrements the entry's depth;
// when the entry's depth hits 0, clears the id slot. Always decrements
// the process-wide aggregate too (so the aggregate matches what was
// armed, even if the per-evaluator slot is no longer found).
// Issue #2173: loop bound on gc_defer_max_armed() (only iterates slots
// that the active cap allows, matching the arm-loop bound).
inline void release_gc_defer_pending_panic_for(void* evaluator_id) noexcept {
    if (!evaluator_id) {
        release_gc_defer_pending_panic();
        return;
    }
    const auto cap = gc_defer_max_armed();
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == evaluator_id) {
            if (e.depth > 0)
                --e.depth;
            if (e.depth == 0)
                e.id = nullptr;
            break;
        }
    }
    auto prev = g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed);
    while (prev > 0) {
        const auto next = prev - 1;
        if (g_gc_defer_pending_panic_depth.compare_exchange_weak(
                prev, next, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            // Issue #2088: clear Panic bit when process-wide depth hits 0.
            if (next == 0)
                (void)release_defer(GcDeferReason::Panic);
            break;
        }
    }
}

[[nodiscard]] inline bool gc_deferred_for_pending_panic() noexcept {
    return g_gc_defer_pending_panic_depth.load(std::memory_order_acquire) > 0;
}

// Issue #2002: per-evaluator discriminator check. Returns true if
// the specific evaluator_id has at least one live PanicCheckpoint
// armed in the per-evaluator table. Returns false if the id is null
// or not found. Cross-evaluator steal can use this to detect stale
// defer depth owned by the previous host.
// Issue #2173: loop bound on gc_defer_max_armed().
[[nodiscard]] inline bool gc_deferred_for_evaluator(void* evaluator_id) noexcept {
    if (!evaluator_id)
        return false;
    const auto cap = gc_defer_max_armed();
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    for (std::size_t i = 0; i < cap; ++i) {
        const auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == evaluator_id)
            return e.depth > 0;
    }
    return false;
}

// Issue #2002: clear any deferred depth belonging to evaluator_id
// (used by fiber-steal path to orphan stale depth from the previous
// host). Returns the # of slots that were cleared (0 if none).
// Issue #2173: loop bound on gc_defer_max_armed(). Process-wide depth
// decrement + Panic bit clear on 0 remain correct for all slots that
// were actually table-backed (HardFail overflow path doesn't arm the
// bit, so there's nothing to clear for those slots).
[[nodiscard]] inline std::uint32_t clear_gc_defer_for_evaluator(void* evaluator_id) noexcept {
    if (!evaluator_id)
        return 0;
    std::uint32_t cleared = 0;
    const auto cap = gc_defer_max_armed();
    std::scoped_lock<std::mutex> lock(detail::g_gc_defer_armed_mtx);
    for (std::size_t i = 0; i < cap; ++i) {
        auto& e = detail::g_gc_defer_armed_table[i];
        if (e.id == evaluator_id) {
            cleared = e.depth;
            e.depth = 0;
            e.id = nullptr;
            break;
        }
    }
    if (cleared > 0) {
        auto prev = g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed);
        while (prev > 0) {
            const auto target = (prev >= cleared) ? prev - cleared : 0;
            if (g_gc_defer_pending_panic_depth.compare_exchange_weak(
                    prev, target, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                // Issue #2088: clear Panic bit when process-wide depth hits 0
                // after steal orphan-clear (no remaining armed panics).
                if (target == 0)
                    (void)release_defer(GcDeferReason::Panic);
                break;
            }
        }
    }
    return cleared;
}

// Issue #2296: process-wide bit-vs-depth reconcile after per-eval clear.
// Multi-eval + high-frequency steal can leave the Panic bit set while
// process depth has already drained to 0 (arm/release race lag). Returns
// the number of bits force-cleared (0 = already consistent).
//
// Issue #2437: check-then-act TOCTOU — a concurrent arm (depth 0→1 + set
// Panic bit) between the depth==0 load and release_defer could have its
// just-set bit cleared. Fix: CAS fence on depth (0→0 fails if armed) +
// post-clear repair (re-arm Panic bit if depth became non-zero).
inline std::atomic<std::uint64_t> g_gc_defer_bit_reconcile_total{0};
// Issue #2437: reconcile aborted because concurrent arm won (bit restored).
inline std::atomic<std::uint64_t> g_gc_defer_bit_reconcile_aborted_total{0};
[[nodiscard]] inline std::uint64_t gc_defer_bit_reconcile_total() noexcept {
    return g_gc_defer_bit_reconcile_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t gc_defer_bit_reconcile_aborted_total() noexcept {
    return g_gc_defer_bit_reconcile_aborted_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint32_t reconcile_gc_defer_bits_after_clear() noexcept {
    // Panic bit must track process-wide panic depth.
    //
    // Issue #2437 AC1: CAS 0→0 on depth — if a concurrent arm already moved
    // depth off zero, CAS fails and we leave the Panic bit alone.
    auto depth_expected = std::uint32_t{0};
    if (!g_gc_defer_pending_panic_depth.compare_exchange_strong(depth_expected, std::uint32_t{0},
                                                                std::memory_order_acq_rel,
                                                                std::memory_order_acquire)) {
        // depth > 0: someone holds Panic — do not clear.
        return 0;
    }
    // Depth was 0 at CAS. Still possible concurrent arm *after* CAS.
    const auto mask = g_gc_defer_reasons.load(std::memory_order_acquire);
    if ((mask & static_cast<std::uint32_t>(GcDeferReason::Panic)) == 0)
        return 0;
    (void)release_defer(GcDeferReason::Panic);
    // Repair: if concurrent arm raised depth after our clear, restore bit
    // so (depth>0) ⇒ Panic bit set. Do not count as a successful reconcile.
    if (g_gc_defer_pending_panic_depth.load(std::memory_order_acquire) > 0) {
        (void)arm_defer(GcDeferReason::Panic);
        g_gc_defer_bit_reconcile_aborted_total.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    g_gc_defer_bit_reconcile_total.fetch_add(1, std::memory_order_relaxed);
    return 1;
}

// Issue #5722: clear a reason bit whose depth is zero. A concurrent arm
// increments its depth before setting the bit, so CAS 0->0 fences the
// stale-bit case; if the depth becomes non-zero after the clear, re-arm
// the bit (the same repair as reconcile_gc_defer_bits_after_clear).
[[nodiscard]] inline std::uint32_t reconcile_stale_gc_defer_bits() noexcept {
    std::uint32_t cleared = reconcile_gc_defer_bits_after_clear();
    auto clear_if_depth_zero = [&cleared](std::atomic<std::uint32_t>& depth, GcDeferReason reason) {
        auto expected = std::uint32_t{0};
        if (!depth.compare_exchange_strong(expected, std::uint32_t{0}, std::memory_order_acq_rel,
                                           std::memory_order_acquire))
            return;
        const auto bit = static_cast<std::uint32_t>(reason);
        if ((g_gc_defer_reasons.load(std::memory_order_acquire) & bit) == 0)
            return;
        (void)release_defer(reason);
        if (depth.load(std::memory_order_acquire) > 0)
            (void)arm_defer(reason);
        else
            ++cleared;
    };
    clear_if_depth_zero(g_ffi_pin_defer_depth, GcDeferReason::FfiPin);
    clear_if_depth_zero(g_render_pin_defer_depth, GcDeferReason::RenderPin);
    clear_if_depth_zero(g_mutation_hold_defer_depth, GcDeferReason::MutationHold);
    return cleared;
}

// Issue #2296: Phase-5 Clear / multi-eval force-clear for one evaluator.
// Clears per-eval panic table + process depth, then reconciles the
// process-wide bitmask. MutationHold is process-wide (not per-eval) —
// caller / force_clear_residual may release hold only when no live
// outermost Guard remains (#3824); identity-keyed Panic clear stays here.
struct ForceClearGcDeferResult {
    std::uint32_t panic_depth_cleared = 0;
    std::uint32_t bits_reconciled = 0;
};

[[nodiscard]] inline ForceClearGcDeferResult
force_clear_all_gc_defer_for_evaluator(void* evaluator_id) noexcept {
    ForceClearGcDeferResult r{};
    r.panic_depth_cleared = clear_gc_defer_for_evaluator(evaluator_id);
    // Always reconcile even when cleared==0: multi-eval lag can leave
    // Panic bit set after another evaluator already drained depth.
    r.bits_reconciled = reconcile_gc_defer_bits_after_clear();
    return r;
}

// Issue #2314: shared helper for residual GcDeferReason clear — used by
// BOTH outermost Guard success exit (#2269 Clear policy) AND steal-
// complete orphan interlock (#2314 AC1.2). Idempotent: force_clear_all_
// gc_defer_for_evaluator is itself atomic + CAS-based; calling twice
// does not double-clear or double-bump. Returns the count of cleared
// panic depths + reconciled bits + hold-released flag for counter
// bumping (no caller-side idempotency bookkeeping required).
// Defined after force_clear_all_ / mutation_hold / reconcile so header
// free functions have complete declarations (CI asan clean build).
struct ResidualClearResult {
    std::uint64_t panic_depth_cleared = 0;
    std::uint64_t bits_reconciled = 0;
    bool hold_released = false;
};

// Issue #3824: refuse foreign force_clear of MutationHold while a live
// outermost Guard still holds (process held count SSOT; see file-scope
// aura_process_mutation_boundary_held_count declaration).
[[nodiscard]] inline bool mutation_hold_live_guard_held_for_force_clear() noexcept {
    // Matches issue refuse rule: !mutation_hold_live_snapshot().held for
    // foreign clear — process held count is the enter/exit SSOT (exact),
    // while the live snapshot probe is best-effort max-holder.
    return ::aura_process_mutation_boundary_held_count() > 0;
}

// Issue #2975: shared residual leftover predicate — outermost Guard exit
// and steal-complete (#2546 / #2890) use this one closed-loop definition.
// Happy path: single relaxed load (same as defer_reasons_snapshot).
// Issue #5992: a live outermost Guard's process-wide MutationHold is an
// active defer owned by that Guard, not residual left by a steal/exit.
// #3824 deliberately preserves that hold across a foreign force-clear, so
// re-reading its bit as residual cancelled healthy fibers and latched the
// residual-defer health axis on every concurrent mutate. Exclude only the
// MutationHold bit while a live Guard holds (the process held count is the
// #3824 SSOT); orphan holds (bit armed, no live Guard) and all other
// reasons still count as residual.
[[nodiscard]] inline bool residual_defer_leftover() noexcept {
    std::uint32_t reasons = defer_reasons_snapshot();
    if (reasons == kGcDeferReasonNone)
        return false;
    if (mutation_hold_live_guard_held_for_force_clear())
        reasons &= ~static_cast<std::uint32_t>(GcDeferReason::MutationHold);
    return reasons != kGcDeferReasonNone;
}

inline ResidualClearResult force_clear_residual_defer_for_evaluator(void* evaluator_id) noexcept {
    ResidualClearResult r{};
    const auto fr = force_clear_all_gc_defer_for_evaluator(evaluator_id);
    r.panic_depth_cleared = static_cast<std::uint64_t>(fr.panic_depth_cleared);
    r.bits_reconciled = static_cast<std::uint64_t>(fr.bits_reconciled);
    // Issue #3824: MutationHold is process-wide (not per-eval). Refuse
    // force_clear of the hold bit while any live outermost Guard still
    // holds — steal of A must not drop B's defer mid-mutate. EnvFrame /
    // Panic stay identity-keyed via force_clear_all_gc_defer_for_evaluator
    // above. Orphan residual (defer armed, no live Guard) still releases.
    // Soft leftover observe path unchanged (production_force=false skips
    // this helper entirely via close_residual_defer_after_exit).
    if (mutation_hold_defer_active() && !mutation_hold_live_guard_held_for_force_clear()) {
        release_mutation_hold_defer();
        r.hold_released = true;
    }
    // Final reconcile after hold release (hold bit ≠ Panic).
    r.bits_reconciled += reconcile_gc_defer_bits_after_clear();
    return r;
}

// Issue #2846: closed-loop residual-after-exit helper.
// Call from every outermost MutationBoundary exit (success *and*
// failure that is not intentional partial recovery) and every
// steal-complete residual terminal.
//
//   production_force=true  → force_clear_residual_defer_for_evaluator +
//                            reconcile; bump residual_defer_after_exit when
//                            residual was non-zero at entry (detected).
//   production_force=false → Soft observe only: do NOT clear, do NOT bump
//                            residual_defer_after_exit (Soft visibility via
//                            the legacy #2211 metric +
//                            g_residual_defer_steal_soft_leftover_total).
// Happy path (residual already 0): single relaxed load, zero clear work.
// Idempotent under multi-fiber (force_clear is CAS-based).
struct ResidualAfterExitResult {
    bool residual_seen = false;
    bool residual_after = false;
    ResidualClearResult clear{};
};
inline ResidualAfterExitResult close_residual_defer_after_exit(void* evaluator_id,
                                                               bool production_force) noexcept {
    ResidualAfterExitResult out{};
    // Zero-cost happy path — single relaxed snapshot load.
    // Issue #5992: live peer MutationHold is active defer, not residual.
    if (!residual_defer_leftover())
        return out;
    out.residual_seen = true;
    if (production_force) {
        // Production denseness: never leave residual armed across exit /
        // steal-complete (permanent GC starvation under multi-fiber).
        out.clear = force_clear_residual_defer_for_evaluator(evaluator_id);
        // Final process-wide reconcile if bits lag multi-eval depth drain.
        if (defer_reasons_snapshot() != 0)
            out.clear.bits_reconciled += reconcile_gc_defer_bits_after_clear();
    }
    out.residual_after = residual_defer_leftover();
    // Closed-loop detection (#2846, tightened for the #2931 soak gate):
    // count a detection ONLY when the production force-clear path ran, so
    // every residual_defer_after_exit bump is matched by exactly one clear
    // invocation (mutation_boundary_residual_defer_forced_clear_total on
    // outermost exits / residual_defer_cleared_on_steal_total on
    // steal-complete). Soft observe-only exits must NOT land here — the
    // #2931 gate (d_after_exit <= matching_clears) treats an unmatched
    // detection as unbounded residual growth, and Soft observe by design
    // never clears.
    if (production_force)
        g_residual_defer_after_exit_total.fetch_add(1, std::memory_order_relaxed);
    return out;
}

// Residual leftover after close, or last densify window reported
// !pin_contract_held / incomplete-remap. Used by the production
// outermost-exit hard gate (AC1 / AC4).
[[nodiscard]] inline bool outermost_exit_should_fail_closed(bool residual_after,
                                                            bool pin_contract_held,
                                                            bool incomplete_remap) noexcept {
    return residual_after || !pin_contract_held || incomplete_remap;
}

// Issue #2975: production hard gate on outermost MutationBoundary exit
// (success *and* non-intentional-failure). Soft: never force-clear or fail
// the mutation (observe-only, AC2). When residual==0 and pin held:
// single relaxed load, no clear (AC3).
inline constexpr int kOutermostExitResidualPinGateIssue = 2975;
inline std::atomic<std::uint64_t> g_residual_after_exit_hard_fail_total{0};
inline std::atomic<std::uint64_t> g_pin_contract_fail_on_exit_total{0};
inline std::atomic<std::uint8_t> g_last_outermost_exit_force_reason{
    0}; // 0=none 1=residual 2=pin 3=incomplete

enum class OutermostExitForceReason : std::uint8_t {
    None = 0,
    ResidualDefer = 1,
    PinContract = 2,
    IncompleteRemap = 3,
};

struct OutermostExitHardGateResult {
    ResidualAfterExitResult residual{};
    bool residual_after = false;
    bool pin_contract_held = true;
    bool incomplete_remap = false;
    bool hard_fail = false;
    bool happy_path = false;
    OutermostExitForceReason force_reason = OutermostExitForceReason::None;
};

[[nodiscard]] inline std::uint64_t residual_after_exit_hard_fail_total() noexcept {
    return g_residual_after_exit_hard_fail_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t pin_contract_fail_on_exit_total() noexcept {
    return g_pin_contract_fail_on_exit_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint8_t last_outermost_exit_force_reason() noexcept {
    return g_last_outermost_exit_force_reason.load(std::memory_order_relaxed);
}

inline void reset_outermost_exit_residual_pin_gate_for_test() noexcept {
    g_residual_after_exit_hard_fail_total.store(0, std::memory_order_relaxed);
    g_pin_contract_fail_on_exit_total.store(0, std::memory_order_relaxed);
    g_last_outermost_exit_force_reason.store(0, std::memory_order_relaxed);
}

// production_force: force-clear residual (Clear / production). Soft=false
// observe-only (no clear). fail_closed: production hard-face — mark the
// mutation failed when leftover residual / pin / incomplete remain.
// Composes with #2932 hold-budget fail-closed (independent counters).
inline OutermostExitHardGateResult
gate_outermost_exit_residual_and_pin(void* evaluator_id, bool production_force,
                                     bool pin_contract_held = true, bool incomplete_remap = false,
                                     bool fail_closed = false) noexcept {
    OutermostExitHardGateResult out{};
    out.pin_contract_held = pin_contract_held;
    out.incomplete_remap = incomplete_remap;
    // AC3: zero happy-path cost — one relaxed residual load when pin held
    // and no incomplete remap (locals already computed by Phase 5).
    if (!residual_defer_leftover() && pin_contract_held && !incomplete_remap) {
        out.happy_path = true;
        return out;
    }
    if (residual_defer_leftover())
        out.residual = close_residual_defer_after_exit(evaluator_id, production_force);
    out.residual_after = residual_defer_leftover();
    if (!outermost_exit_should_fail_closed(out.residual_after, pin_contract_held, incomplete_remap))
        return out;
    if (out.residual_after)
        out.force_reason = OutermostExitForceReason::ResidualDefer;
    else if (!pin_contract_held)
        out.force_reason = OutermostExitForceReason::PinContract;
    else
        out.force_reason = OutermostExitForceReason::IncompleteRemap;
    g_last_outermost_exit_force_reason.store(static_cast<std::uint8_t>(out.force_reason),
                                             std::memory_order_relaxed);
    if (!pin_contract_held)
        g_pin_contract_fail_on_exit_total.fetch_add(1, std::memory_order_relaxed);
    // Soft (AC2): observe-only — never fail the mutation. Production
    // fail_closed flips hard_fail so the Guard can mark_outermost_failed.
    if (fail_closed) {
        out.hard_fail = true;
        if (out.residual_after)
            g_residual_after_exit_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}

// ── Issue #2364: PanicCheckpoint residual × densify closed loop ──
// After densify (success or fail that leaves the evaluator live), residual
// Panic defer must not outlive a cleared PanicCheckpoint, and a still-
// live checkpoint must keep defer armed so GC/compact stay suppressed.
// Soft / no-panic / no-densify: free early-out (one relaxed load pair).
//
// Policy:
//   has_checkpoint && !defer_for_eval  → re-arm (try_arm)
//   !has_checkpoint && defer_for_eval  → clear residual for this eval
//   AURA_PANIC_CONTRACT=hard && residual outlives cleared CP → abort
inline std::atomic<std::uint64_t> g_panic_defer_after_densify_total{0};
inline std::atomic<std::uint64_t> g_panic_defer_after_densify_cleared_total{0};
inline std::atomic<std::uint64_t> g_panic_defer_after_densify_rearmed_total{0};
inline std::atomic<std::uint64_t> g_panic_defer_after_densify_hard_fail_total{0};
[[nodiscard]] inline std::uint64_t panic_defer_after_densify_total() noexcept {
    return g_panic_defer_after_densify_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t panic_defer_after_densify_cleared_total() noexcept {
    return g_panic_defer_after_densify_cleared_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t panic_defer_after_densify_rearmed_total() noexcept {
    return g_panic_defer_after_densify_rearmed_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t panic_defer_after_densify_hard_fail_total() noexcept {
    return g_panic_defer_after_densify_hard_fail_total.load(std::memory_order_relaxed);
}

struct PanicDeferDensifyAuditResult {
    bool residual_found = false;
    bool cleared = false;
    bool rearmed = false;
    bool hard_fail = false;
    bool free_path = false; // Soft / no-panic / no-densify early-out
};

[[nodiscard]] inline bool panic_contract_hard_enabled() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_PANIC_CONTRACT);
    return env != nullptr && *env != '\0' && std::string_view(env) == "hard";
}

// Issue #2598: AURA_PANIC_CONTRACT=soft operator override (mirrors #2596 /
// #2597 patterns). When set under production, force Soft semantics
// for audit_panic_defer_after_densify (residual clear-only, no hard
// abort). Aligns with the #2338 GcDefer overflow operator-override
// pattern. Production lock + soft_override=false → hard fail.
[[nodiscard]] inline bool panic_contract_soft_override() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_PANIC_CONTRACT);
    if (env == nullptr || *env == '\0')
        return false;
    std::string_view v(env);
    if (v == "soft" || v == "0" || v == "off" || v == "false" || v == "no")
        return true;
    return false;
}

// densify_ran: true when Moving densify was attempted (enabled) this exit.
// has_panic_checkpoint: Evaluator still holds a live PanicCheckpoint.
inline PanicDeferDensifyAuditResult audit_panic_defer_after_densify(void* evaluator_id,
                                                                    bool has_panic_checkpoint,
                                                                    bool densify_ran) noexcept {
    PanicDeferDensifyAuditResult r{};
    // Soft free path: no densify + no checkpoint + no panic bit/depth.
    if (!densify_ran && !has_panic_checkpoint) {
        const auto depth = g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed);
        const auto reasons = g_gc_defer_reasons.load(std::memory_order_relaxed);
        const bool panic_bit = (reasons & static_cast<std::uint32_t>(GcDeferReason::Panic)) != 0;
        if (depth == 0 && !panic_bit) {
            r.free_path = true;
            return r;
        }
        // Residual panic state without densify / checkpoint is still
        // interesting for observability, but Phase 5 residual policy
        // already handled the success path. Only densify-boundary work
        // runs when densify_ran.
        if (!densify_ran) {
            r.free_path = true;
            return r;
        }
    }
    if (!densify_ran) {
        r.free_path = true;
        return r;
    }

    g_panic_defer_after_densify_total.fetch_add(1, std::memory_order_relaxed);
    // Use atomic depth directly (accessor is defined later in this header).
    const auto depth_now = g_gc_defer_pending_panic_depth.load(std::memory_order_acquire);
    const bool deferred_for_eval =
        evaluator_id ? gc_deferred_for_evaluator(evaluator_id) : (depth_now > 0);
    const auto reasons = g_gc_defer_reasons.load(std::memory_order_acquire);
    const bool panic_bit = (reasons & static_cast<std::uint32_t>(GcDeferReason::Panic)) != 0;

    if (has_panic_checkpoint) {
        // Live checkpoint must keep Panic defer armed across densify.
        if (!deferred_for_eval) {
            r.residual_found = true;
            if (try_arm_gc_defer_pending_panic_for(evaluator_id)) {
                r.rearmed = true;
                g_panic_defer_after_densify_rearmed_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return r;
    }

    // Checkpoint gone: residual panic defer for this eval must not linger.
    if (deferred_for_eval || panic_bit) {
        r.residual_found = true;
        // Issue #2598: production lock (mirrors #2338 GcDefer overflow
        // HardFail pattern). Under production_locked + !soft_override →
        // hard fail. Operator env AURA_PANIC_CONTRACT=soft forces Soft
        // semantics (override). Explicit env=hard still wins
        // (pre-existing path). Aligns with steal residual hard-AND #2546.
        const bool hard_from_env = panic_contract_hard_enabled();
        const bool soft_override = panic_contract_soft_override();
        const bool production_lock = gc_defer_production_locked();
        if (hard_from_env || (production_lock && !soft_override)) {
            r.hard_fail = true;
            g_panic_defer_after_densify_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr,
                         "[#2598] residual Panic GcDefer after densify outlives "
                         "cleared PanicCheckpoint (production lock or env=hard) — aborting\n");
            std::abort();
        }
        // Soft/clear: force-clear residual for this evaluator (panic table
        // + depth + bit reconcile). Do NOT release MutationHold here —
        // densify audit is panic-scoped (hold already released in Phase 5).
        // Explicit env=soft under production still takes this path
        // (operator override wins).
        if (evaluator_id) {
            const auto fr = force_clear_all_gc_defer_for_evaluator(evaluator_id);
            (void)fr;
            r.cleared = true;
        } else if (panic_bit || depth_now > 0) {
            (void)release_defer(GcDeferReason::Panic);
            while (g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed) > 0)
                release_gc_defer_pending_panic();
            r.cleared = true;
        }
        if (r.cleared)
            g_panic_defer_after_densify_cleared_total.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

[[nodiscard]] inline std::uint32_t gc_defer_pending_panic_depth() noexcept {
    return g_gc_defer_pending_panic_depth.load(std::memory_order_acquire);
}

inline void note_gc_defer_pending_panic_signal() noexcept {
    g_gc_defer_pending_panic_signals.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t gc_defer_pending_panic_signals() noexcept {
    return g_gc_defer_pending_panic_signals.load(std::memory_order_relaxed);
}

// Issue #1581: scheduler-facing defer signal. Records fiber/epoch
// provenance so GCCollector and observability can attribute skips.
// Always bumps the signal counter; callers still arm depth separately.
inline void send_defer_gc_signal(std::uint64_t fiber_id, std::uint64_t checkpoint_epoch) noexcept {
    g_gc_defer_last_fiber_id.store(fiber_id, std::memory_order_relaxed);
    g_gc_defer_last_checkpoint_epoch.store(checkpoint_epoch, std::memory_order_relaxed);
    note_gc_defer_pending_panic_signal();
}

[[nodiscard]] inline std::uint64_t gc_defer_last_fiber_id() noexcept {
    return g_gc_defer_last_fiber_id.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t gc_defer_last_checkpoint_epoch() noexcept {
    return g_gc_defer_last_checkpoint_epoch.load(std::memory_order_relaxed);
}

inline void note_gc_sweep_skipped_pending_panic() noexcept {
    g_gc_sweep_skipped_pending_panic.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t gc_sweep_skipped_pending_panic() noexcept {
    return g_gc_sweep_skipped_pending_panic.load(std::memory_order_relaxed);
}

inline void note_gc_request_deferred_pending_panic() noexcept {
    g_gc_request_deferred_pending_panic.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t gc_request_deferred_pending_panic() noexcept {
    return g_gc_request_deferred_pending_panic.load(std::memory_order_relaxed);
}

// True when compact_sweep / collect / request must skip destructive GC.
// Alias kept for scheduler call sites (#1581 AC naming).
[[nodiscard]] inline bool should_defer_compact_for_pending_checkpoint() noexcept {
    return gc_deferred_for_pending_panic();
}

// ── Arena auto-compact notification (Issue #743 / #2438) ────
// Called from arena.ixx when allocate_raw auto-compact fires
// or fiber-safe compact/defrag coordinates a safepoint.
// Wired by CompilerService at startup to bump CompilerMetrics.
//
// Issue #2438 lifecycle invariant (Option A + in-flight drain):
//   * Function pointers are static (no capture of CompilerService*).
//     Callables load g_current_compiler_service at call time.
//   * Teardown MUST: (1) store nullptr hooks, (2) wait until
//     g_arena_compact_hook_in_flight == 0, (3) null g_current_compiler_service,
//     (4) destroy CompilerService. clear_arena_compact_notify_hooks()
//     implements (1)+(2). CompilerService::~CompilerService calls it
//     before clearing g_current (AC2).
//   * notify_* increments in_flight around the load+call so a concurrent
//     clear waits for any in-progress call that may still read g_current.
//   * Without the drain, load(fn) → dtor frees service → fn() uses
//     g_current_compiler_service → UAF on metrics().
using ArenaAutoCompactTriggerFn = void (*)();
inline std::atomic<ArenaAutoCompactTriggerFn> g_arena_auto_compact_trigger{nullptr};

using ArenaFiberSafeCompactFn = void (*)();
inline std::atomic<ArenaFiberSafeCompactFn> g_arena_fiber_safe_compact{nullptr};

// Issue #2438: in-flight notify_* count (teardown wait target).
inline std::atomic<std::uint32_t> g_arena_compact_hook_in_flight{0};
// Observability: how many times teardown waited for in-flight notify.
inline std::atomic<std::uint64_t> g_arena_compact_hook_clear_wait_total{0};
inline std::atomic<std::uint64_t> g_arena_compact_hook_clear_total{0};
// Wired sentinel for query / coverage.
inline std::atomic<std::uint64_t> arena_compact_notify_lifecycle_wired{1};
inline constexpr int kArenaCompactNotifyLifecycleIssue = 2438;

[[nodiscard]] inline std::uint32_t arena_compact_hook_in_flight() noexcept {
    return g_arena_compact_hook_in_flight.load(std::memory_order_acquire);
}

// Issue #2438: store nullptr on both hooks, then wait for in-flight
// notify_* to finish before the caller may free CompilerService /
// null g_current_compiler_service.
inline void clear_arena_compact_notify_hooks() noexcept {
    g_arena_auto_compact_trigger.store(nullptr, std::memory_order_release);
    g_arena_fiber_safe_compact.store(nullptr, std::memory_order_release);
    g_arena_compact_hook_clear_total.fetch_add(1, std::memory_order_relaxed);
    // Drain: any notify that loaded a non-null fn and entered the call
    // still holds in_flight until return.
    std::uint32_t spins = 0;
    while (g_arena_compact_hook_in_flight.load(std::memory_order_acquire) != 0) {
        if (spins == 0)
            g_arena_compact_hook_clear_wait_total.fetch_add(1, std::memory_order_relaxed);
        ++spins;
        // Avoid busy-hot spinning forever under load; yield cooperatively.
#if defined(__cpp_lib_atomic_wait)
        // No atomic_wait on the counter without notify; spin-yield is fine.
#endif
        std::this_thread::yield();
    }
}

inline void notify_auto_compact_trigger() noexcept {
    // Issue #2438: hold in_flight for the entire load+call so teardown
    // drain cannot free CompilerService while we may still touch it via
    // g_current_compiler_service inside fn().
    g_arena_compact_hook_in_flight.fetch_add(1, std::memory_order_acq_rel);
    auto fn = g_arena_auto_compact_trigger.load(std::memory_order_acquire);
    if (fn)
        fn();
    g_arena_compact_hook_in_flight.fetch_sub(1, std::memory_order_release);
}

inline void notify_fiber_safe_compact() noexcept {
    g_arena_compact_hook_in_flight.fetch_add(1, std::memory_order_acq_rel);
    auto fn = g_arena_fiber_safe_compact.load(std::memory_order_acquire);
    if (fn)
        fn();
    g_arena_compact_hook_in_flight.fetch_sub(1, std::memory_order_release);
}

// Issue #3617: thread-local mirror of the outermost Guard-enter evaluator
// identity (the void* Fiber::set_evaluator_id stamps, #2727). Arena-side
// stamp sites in core read this to key per-eval last-proof slots without a
// serve-layer dependency. Set/cleared by MutationBoundaryGuard enter/dtor
// (evaluator_mutation_boundary.cpp) alongside the per-Fiber field;
// steal-complete restamps pass the explicit evaluator id instead (they may
// run on the thief's thread).
// Issue #4716: this mirror is EXECUTION CONTEXT, not a per-thread cache.
// The Guard that stamps it can yield inside the mutation boundary and
// resume on another worker; a bare thread_local then either loses the
// identity or attributes one fiber's proof to a sibling. It now lives in
// the running fiber's context (core/fiber_context.hh). The header keeps its
// no-STL contract by going through a C face — the read is off the
// allocation hot path (densify Moving-window completion only).
extern "C" void* aura_fiber_eval_identity_get() noexcept;
extern "C" void aura_fiber_eval_identity_set(void* id) noexcept;
inline void set_current_eval_identity(void* id) noexcept {
    aura_fiber_eval_identity_set(id);
}
[[nodiscard]] inline void* current_eval_identity() noexcept {
    return aura_fiber_eval_identity_get();
}

} // namespace aura::gc_hooks

#endif // AURA_CORE_GC_HOOKS_H
