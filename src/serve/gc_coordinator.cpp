#include "core/scale_constants.hh"
// serve/gc_coordinator.cpp — GC coordinator implementation
#include "gc_coordinator.h"
#include "scheduler.h"
#include "core/gc_hooks.h"
#include "core/gc_pause_trace.hh"       // Issue #5713: runtime STW pause trace
#include "observability/aura_probes.hh" // Issue #5409: USDT gc probes

import std;
extern "C" std::size_t aura_drain_retired_hash_tables();
// Issue #5519 follow-up: fiber-only embed targets link libaura_fiber_rt.a
// without the compiler runtime's strong definition. Absent that runtime
// there is no retired-hash registry to drain, so the weak fallback is a
// no-op instead of an undefined symbol.
extern "C" __attribute__((weak)) std::size_t aura_drain_retired_hash_tables() {
    return 0;
}

namespace aura::serve {

// ── Constructor ─────────────────────────────────────────

GCCollector::GCCollector(Scheduler* sched)
    : scheduler_(sched) {
    if (sched) {
        alloc_threshold_ = 100000;
    }
}

// ── request — trigger GC if threshold crossed ──────────

bool GCCollector::request() {
    if (gc_in_progress_.load(std::memory_order_acquire))
        return false;

    // Issue #1581 / #1489: refuse to arm a GC cycle while a
    // PanicCheckpoint recovery window is open. Avoids marking
    // gc_in_progress only to abort in collect().
    if (aura::gc_hooks::should_defer_destructive_gc()) {
        // Issue #2088 / #2160 / #2204: unified predicate — defers on ANY
        // reason (panic + ffi pin + render-pin + mutation-hold).
        // Per-reason counters for Agents.
        if (aura::gc_hooks::gc_deferred_for_pending_panic())
            aura::gc_hooks::note_gc_request_deferred_pending_panic();
        if (aura::gc_hooks::render_pin_defer_active())
            aura::gc_hooks::note_gc_request_deferred_render();
        if (aura::gc_hooks::mutation_hold_defer_active())
            aura::gc_hooks::note_gc_request_deferred_mutation_hold();
        return false;
    }

    int64_t count = alloc_counter_.load(std::memory_order_relaxed);
    if (count < alloc_threshold_)
        return false;

    bool expected = false;
    if (!gc_in_progress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;

    // Re-check after CAS: a checkpoint may have been saved between
    // the first probe and arming gc_in_progress (TOCTOU).
    if (aura::gc_hooks::should_defer_destructive_gc()) {
        if (aura::gc_hooks::gc_deferred_for_pending_panic())
            aura::gc_hooks::note_gc_request_deferred_pending_panic();
        if (aura::gc_hooks::render_pin_defer_active())
            aura::gc_hooks::note_gc_request_deferred_render();
        if (aura::gc_hooks::mutation_hold_defer_active())
            aura::gc_hooks::note_gc_request_deferred_mutation_hold();
        gc_in_progress_.store(false, std::memory_order_release);
        return false;
    }

    return true;
}

// ── register_root_source / unregister_root_source ──────

void GCCollector::register_root_source(int worker_id, GCRootFlushFn fn) {
    std::scoped_lock<std::mutex> lock(root_sources_mutex_);
    root_sources_[worker_id] = std::move(fn);
}

void GCCollector::unregister_root_source(int worker_id) {
    std::scoped_lock<std::mutex> lock(root_sources_mutex_);
    root_sources_.erase(worker_id);
}

// ── register_sweep_fn — register evaluator heap compaction (Phase 4) ─

void GCCollector::register_sweep_fn(GCSweepFn fn) {
    sweep_fn_ = std::move(fn);
}

// ── collect_roots — enumerate all registered root sources ──

void GCCollector::collect_roots(GCRootSet& out) {
    out.clear();
    std::scoped_lock<std::mutex> lock(root_sources_mutex_);
    for (auto& [wid, fn] : root_sources_) {
        if (fn)
            fn(out);
    }
}

// ── collect — full GC cycle ────────────────────────────

bool GCCollector::collect() {
    ::aura::observability::SdtGcCollect sdt_gc;
    if (!gc_in_progress_.load(std::memory_order_acquire))
        return false;

    // Issue #1489 / #1581: defer full GC while a PanicCheckpoint
    // recovery window is open (arm on save / block_gc trampoline;
    // release on commit/restore). Avoid compact_sweep of pinned state.
    // Issue #2088: defer on ANY reason (panic + ffi pin + future render),
    // not just panic.
    if (aura::gc_hooks::should_defer_destructive_gc()) {
        if (aura::gc_hooks::gc_deferred_for_pending_panic())
            aura::gc_hooks::note_gc_sweep_skipped_pending_panic();
        if (aura::gc_hooks::render_pin_defer_active())
            aura::gc_hooks::note_gc_sweep_skipped_render();
        if (aura::gc_hooks::mutation_hold_defer_active())
            aura::gc_hooks::note_gc_sweep_skipped_mutation_hold();
        gc_in_progress_.store(false, std::memory_order_release);
        return false;
    }

    auto start = std::chrono::steady_clock::now();
    const std::uint64_t trace_total_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_total_wall_start_ms = aura::gc_trace::now_wall_ms();

    // ── Phase 1a: Broadcast safepoint ─────────────────
    scheduler_->request_gc_safepoint();

    // Issue #5510: (gc-heap) is called from a fiber, i.e. from one of the
    // workers this safepoint waits for. That fiber never reaches its own
    // check_gc_safepoint (it is blocked here), so all_quiescent() always
    // failed and every serve-mode collect returned #f after ~100 ms. Record
    // the caller as arrived for the duration of the collect.
    const int caller_wid = scheduler_->caller_worker_index();
    struct CallerArrival5510 {
        Scheduler* sched = nullptr;
        int wid = -1;
        bool on = false;
        ~CallerArrival5510() {
            if (!on || sched == nullptr)
                return;
            if (auto* w = sched->worker(wid))
                w->gc_state().fibers_at_safepoint.fetch_sub(1, std::memory_order_acq_rel);
        }
    } caller_arrival{scheduler_, caller_wid, caller_wid >= 0};
    if (caller_arrival.on) {
        if (auto* w = scheduler_->worker(caller_wid))
            w->gc_state().fibers_at_safepoint.fetch_add(1, std::memory_order_acq_rel);
    }

    // ── Phase 1b: Wait for all workers to arrive ──────
    const std::uint64_t trace_sp_start_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_sp_wall_start_ms = aura::gc_trace::now_wall_ms();
    auto safepoint_start = std::chrono::steady_clock::now();
    bool all_stopped = scheduler_->wait_for_safepoint(::aura::scale::kHundred);
    auto safepoint_end = std::chrono::steady_clock::now();
    const std::uint64_t trace_sp_end_us = aura::gc_trace::now_steady_us();
    const std::int64_t trace_sp_wall_end_ms = aura::gc_trace::now_wall_ms();

    if (!all_stopped) {
        scheduler_->resume_from_gc();
        gc_in_progress_.store(false, std::memory_order_release);
        return false;
    }

    // Issue #1581: re-check after safepoint wait — a mutator may have
    // saved a PanicCheckpoint during the wait window (TOCTOU vs entry
    // probe). Abort before mark/sweep so pinned COW/StableNodeRef stay.
    // Issue #2088: defer on ANY reason (panic + ffi pin + future render).
    if (aura::gc_hooks::should_defer_destructive_gc()) {
        if (aura::gc_hooks::gc_deferred_for_pending_panic())
            aura::gc_hooks::note_gc_sweep_skipped_pending_panic();
        if (aura::gc_hooks::render_pin_defer_active())
            aura::gc_hooks::note_gc_sweep_skipped_render();
        if (aura::gc_hooks::mutation_hold_defer_active())
            aura::gc_hooks::note_gc_sweep_skipped_mutation_hold();
        scheduler_->resume_from_gc();
        gc_in_progress_.store(false, std::memory_order_release);
        return false;
    }

    auto safepoint_us =
        std::chrono::duration_cast<std::chrono::microseconds>(safepoint_end - safepoint_start)
            .count();
    aura::gc_trace::record_stw_phase("safepoint", "serve_gc", trace_sp_start_us, trace_sp_end_us,
                                     trace_sp_wall_start_ms, trace_sp_wall_end_ms);

    // Issue #1364: advertise STW window to mutators (in_gc_safepoint).
    // Scope covers mark+sweep until resume_from_gc below.
    std::uint64_t trace_freed_total = 0;
    std::uint64_t trace_root_total = 0;
    {
        aura::gc_hooks::ScopedSafepoint safepoint_active_guard;
        // Issue #5519: the old blocks of a grown hash table are retired, not
        // freed, because a reader may still hold the pointer outside its
        // read lock. Every fiber is stopped here, so the retired list can be
        // drained safely.
        (void)aura_drain_retired_hash_tables();

        // ── Phase 2: Collect roots from all registered sources ──
        const std::uint64_t trace_roots_start_us = aura::gc_trace::now_steady_us();
        const std::int64_t trace_roots_wall_start_ms = aura::gc_trace::now_wall_ms();
        auto roots_start = std::chrono::steady_clock::now();
        GCRootSet roots;
        collect_roots(roots);
        auto roots_end = std::chrono::steady_clock::now();
        const std::uint64_t trace_roots_end_us = aura::gc_trace::now_steady_us();
        const std::int64_t trace_roots_wall_end_ms = aura::gc_trace::now_wall_ms();
        auto roots_us =
            std::chrono::duration_cast<std::chrono::microseconds>(roots_end - roots_start).count();

        trace_root_total = static_cast<std::uint64_t>(
            roots.string_roots.size() + roots.pair_roots.size() + roots.closure_roots.size() +
            roots.fiber_result_roots.size() + roots.workspace_roots.size() +
            roots.compiler_closure_roots.size() + roots.compiler_env_roots.size());
        metrics_.root_count.store(static_cast<int64_t>(trace_root_total),
                                  std::memory_order_relaxed);
        // Sub-microsecond root scans round to 0 on steady_clock; keep the
        // metric positive when a callback actually supplied roots.
        if (roots_us == 0 && trace_root_total > 0)
            roots_us = 1;
        metrics_.root_collect_us.fetch_add(roots_us, std::memory_order_relaxed);
        aura::gc_trace::record_stw_phase("roots", "serve_gc", trace_roots_start_us,
                                         trace_roots_end_us, trace_roots_wall_start_ms,
                                         trace_roots_wall_end_ms, trace_root_total, 0);

        // ── Phase 3: Mark from roots ──────────────────────
        const std::uint64_t trace_mark_start_us = aura::gc_trace::now_steady_us();
        const std::int64_t trace_mark_wall_start_ms = aura::gc_trace::now_wall_ms();
        auto mark_start = std::chrono::steady_clock::now();
        // Issue #2084: inject real heap sizes from the evaluator so the
        // MarkBitVectors cover the full current heap extent. Without
        // this, mark_from_roots only resizes to max root index + 1 and
        // high-water dead slots above any live root never enter the
        // MarkBitVector — silently under-covering the heap under
        // long-running mutate+GC loops (production review gap G-mark-size).
        // Metrics for injection are recorded inside mark_from_roots when
        // any size arg is non-zero (covers both size_fn_ and direct tests).
        std::size_t s_size = 0, p_size = 0, c_size = 0;
        if (size_fn_) {
            const auto sp = size_fn_();
            s_size = std::get<0>(sp);
            p_size = std::get<1>(sp);
            c_size = std::get<2>(sp);
        }
        mark_from_roots(roots, s_size, p_size, c_size);
        auto mark_end = std::chrono::steady_clock::now();
        auto mark_us =
            std::chrono::duration_cast<std::chrono::microseconds>(mark_end - mark_start).count();
        metrics_.mark_us.fetch_add(mark_us, std::memory_order_relaxed);

        // Issue #205: env-walk. The evaluator walks env_frames_
        // (O(frames) SoA linear pass, replacing the old pointer
        // chase). Produces pair/closure index lists. We then
        // call mark_env_frame_roots to set the bits. The walk
        // runs AFTER mark_from_roots so the mark vectors are
        // already sized (mark_env_frame_roots is a no-op if the
        // vectors aren't sized yet). The walk is also additive:
        // it doesn't replace the explicit root sources, it
        // ADDS to them (env chains are not always reachable from
        // the root sources, e.g., a frame that's only reachable
        // through another frame's parent_id).
        if (env_walk_fn_) {
            EnvFrameRoots env_roots;
            env_walk_fn_(env_roots);
            mark_env_frame_roots(env_roots.pair_roots, env_roots.closure_roots);
        }
        aura::gc_trace::record_stw_phase("mark", "serve_gc", trace_mark_start_us,
                                         aura::gc_trace::now_steady_us(), trace_mark_wall_start_ms,
                                         aura::gc_trace::now_wall_ms(),
                                         static_cast<std::uint64_t>(s_size + p_size + c_size), 0);

        // ── Phase 4: Sweep (skeleton) ─────────────────────
        const std::uint64_t trace_sweep_start_us = aura::gc_trace::now_steady_us();
        const std::int64_t trace_sweep_wall_start_ms = aura::gc_trace::now_wall_ms();
        auto sweep_start = std::chrono::steady_clock::now();
        auto sweep_result = sweep();
        auto sweep_end = std::chrono::steady_clock::now();
        auto sweep_us =
            std::chrono::duration_cast<std::chrono::microseconds>(sweep_end - sweep_start).count();
        metrics_.sweep_us.fetch_add(sweep_us, std::memory_order_relaxed);
        metrics_.strings_freed.fetch_add(static_cast<int64_t>(sweep_result.strings_freed),
                                         std::memory_order_relaxed);
        metrics_.pairs_freed.fetch_add(static_cast<int64_t>(sweep_result.pairs_freed),
                                       std::memory_order_relaxed);
        metrics_.closures_freed.fetch_add(static_cast<int64_t>(sweep_result.closures_freed),
                                          std::memory_order_relaxed);
        trace_freed_total = static_cast<std::uint64_t>(
            sweep_result.strings_freed + sweep_result.pairs_freed + sweep_result.closures_freed +
            sweep_result.fiber_results_freed);
        aura::gc_trace::record_stw_phase("sweep", "serve_gc", trace_sweep_start_us,
                                         aura::gc_trace::now_steady_us(), trace_sweep_wall_start_ms,
                                         aura::gc_trace::now_wall_ms(), 0, trace_freed_total);

    } // end ScopedSafepoint — clear active flag before resume

    // ── Phase 1e: Resume workers ──────────────────────
    scheduler_->resume_from_gc();

    auto end = std::chrono::steady_clock::now();
    auto total_us = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
    aura::gc_trace::record_stw_phase("total", "serve_gc", trace_total_start_us,
                                     aura::gc_trace::now_steady_us(), trace_total_wall_start_ms,
                                     aura::gc_trace::now_wall_ms(), trace_root_total,
                                     trace_freed_total);

    // Update metrics
    auto gc_idx = metrics_.gc_count.fetch_add(1, std::memory_order_relaxed);
    metrics_.total_pause_us.fetch_add(total_us, std::memory_order_relaxed);
    metrics_.max_pause_us.store(
        std::max(metrics_.max_pause_us.load(std::memory_order_relaxed), total_us),
        std::memory_order_relaxed);
    metrics_.safepoint_wait_us.fetch_add(safepoint_us, std::memory_order_relaxed);

    reset_alloc_counter();
    gc_in_progress_.store(false, std::memory_order_release);

    return true;
}

// ── mark_from_roots — set mark bits from root set (Phase 3) ─

void GCCollector::mark_from_roots(const GCRootSet& roots, size_t string_heap_size,
                                  size_t pairs_size, size_t closures_size) {
    // Size the mark vectors
    // If the caller passed 0 for sizes, we use the max root index + 1
    size_t s_size = string_heap_size > 0 ? string_heap_size : 0;
    size_t p_size = pairs_size > 0 ? pairs_size : 0;
    size_t c_size = closures_size > 0 ? closures_size : 0;

    // Issue #2084: when sizes are explicitly injected (non-zero args),
    // record process-wide + per-collector metrics so Agents / tests can
    // verify full-heap coverage (not root-max fallback).
    const bool sizes_injected = (string_heap_size > 0 || pairs_size > 0 || closures_size > 0);
    if (sizes_injected) {
        metrics_.mark_size_injected_total.fetch_add(1, std::memory_order_relaxed);
        metrics_.mark_size_injected_heaps_total.fetch_add(
            static_cast<int64_t>(string_heap_size + pairs_size + closures_size),
            std::memory_order_relaxed);
        metrics_.last_injected_string_size.store(static_cast<int64_t>(string_heap_size),
                                                 std::memory_order_relaxed);
        metrics_.last_injected_pairs_size.store(static_cast<int64_t>(pairs_size),
                                                std::memory_order_relaxed);
        metrics_.last_injected_closures_size.store(static_cast<int64_t>(closures_size),
                                                   std::memory_order_relaxed);
        g_mark_size_injected_total.fetch_add(1, std::memory_order_relaxed);
        g_mark_size_injected_heaps_total.fetch_add(
            static_cast<std::int64_t>(string_heap_size + pairs_size + closures_size),
            std::memory_order_relaxed);
        g_last_injected_string_size.store(static_cast<std::int64_t>(string_heap_size),
                                          std::memory_order_relaxed);
        g_last_injected_pairs_size.store(static_cast<std::int64_t>(pairs_size),
                                         std::memory_order_relaxed);
        g_last_injected_closures_size.store(static_cast<std::int64_t>(closures_size),
                                            std::memory_order_relaxed);
    }

    // If no sizes given, compute from roots (pre-#2084 fallback).
    // Issue #5509: ALWAYS grow to a root's index. Closure ids are monotonic
    // and never reused, so the live count (the #2084 size) can be smaller
    // than a live root's id; set() would silently drop that root and the
    // sweep then deleted the closure.
    for (auto idx : roots.string_roots)
        if (static_cast<size_t>(idx) >= s_size)
            s_size = static_cast<size_t>(idx) + 1;
    for (auto idx : roots.pair_roots)
        if (static_cast<size_t>(idx) >= p_size)
            p_size = static_cast<size_t>(idx) + 1;
    for (auto idx : roots.closure_roots)
        if (static_cast<size_t>(idx) >= c_size)
            c_size = static_cast<size_t>(idx) + 1;

    // Initialize mark vectors
    if (s_size > 0) {
        string_marks_.resize(s_size);
        string_marks_.clear_all();
        for (auto idx : roots.string_roots)
            string_marks_.set(static_cast<size_t>(idx));
    }
    if (p_size > 0) {
        pair_marks_.resize(p_size);
        pair_marks_.clear_all();
        for (auto idx : roots.pair_roots)
            pair_marks_.set(static_cast<size_t>(idx));
    }
    if (c_size > 0) {
        closure_marks_.resize(c_size);
        closure_marks_.clear_all();
        for (auto idx : roots.closure_roots)
            closure_marks_.set(static_cast<size_t>(idx));
    }
}

// Issue #172 / #204: env_frame_roots walk integration.
// The caller (evaluator) walks the env_frames_ SoA arena
// (O(frames)) and produces 3 index lists (cells, pairs,
// closures reachable through env parent chains). The GC
// marks each list's indices in the corresponding MarkBitVector.
//
// This replaces the old pointer-chasing Env* walk with a
// single linear pass over the env_frames_ arena, which is
// the issue's "3-5x faster mark phase" benefit for large
// workspaces. The decoupling (caller does the walk) keeps
// the GC's surface area narrow — it doesn't need to know
// EnvFrame's layout.
void GCCollector::mark_env_frame_roots(const std::vector<int64_t>& pair_roots,
                                       const std::vector<int64_t>& closure_roots) {
    // The mark vectors are sized lazily by mark_from_roots.
    // If the caller invokes mark_env_frame_roots BEFORE
    // mark_from_roots (unlikely but possible), the set()
    // calls below silently no-op because the bits_ vector
    // hasn't been resized yet. The caller should typically
    // call mark_from_roots first (to size the mark vectors
    // based on heap sizes) and then mark_env_frame_roots
    // (to add the env-walk roots). Either order is safe.
    for (auto idx : pair_roots) {
        if (idx >= 0)
            pair_marks_.set(static_cast<size_t>(idx));
    }
    for (auto idx : closure_roots) {
        if (idx >= 0)
            closure_marks_.set(static_cast<size_t>(idx));
    }
}

GCSweepResult GCCollector::sweep() {
    GCSweepResult result;

    // If a sweep callback is registered, let the evaluator compact its heaps
    if (sweep_fn_) {
        GCSweepBuffers bufs;
        bufs.string_marks = &string_marks_;
        bufs.pair_marks = &pair_marks_;
        bufs.closure_marks = &closure_marks_;
        result = sweep_fn_(bufs);
    } else {
        // No callback: just count dead entries
        if (string_marks_.size() > 0)
            result.strings_freed = string_marks_.count_dead();
        if (pair_marks_.size() > 0)
            result.pairs_freed = pair_marks_.count_dead();
        if (closure_marks_.size() > 0)
            result.closures_freed = closure_marks_.count_dead();
    }

    // Clear mark state for next cycle (move-only MarkBitVector; #2117).
    string_marks_.reset();
    pair_marks_.reset();
    closure_marks_.reset();

    return result;
}

} // namespace aura::serve
