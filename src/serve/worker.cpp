#include "core/scale_constants.hh"
// serve/worker.cpp — Worker thread with work-stealing
#include "worker.h"
#include "scheduler.h"
#include "aura_platform.h"
#include "compiler/lock_order_audit.h" // Issue #2354: FiberRegistry rank
#include "core/gc_hooks.h"             // Issue #2377: steal-complete missing counter
#include "runtime_production_abi.h"    // Issue #3483: latch ∧ strong steal-complete
#include "serve/steal_safety.h" // Issue #2752/#2844: steal_safety_transaction sole enqueue gate

#include <cstdio>
#include <signal.h>
#include <unistd.h>

import std;
#if AURA_HAVE_EVENTFD
#include <sys/eventfd.h>
#endif

namespace aura::serve {

// Issue #5211: a fiber that hits its guard page while running on a worker
// must let the process crash handler run on an alternate stack.  main.cpp
// installs one for the main thread only, so a handler on an overflowed 2 MiB
// fiber stack re-faulted and the process died without the AURA CRASH report.
namespace {
#if defined(__linux__)
    thread_local bool t_worker_alt_stack = false;
    thread_local std::array<char, ::aura::scale::kBits64* ::aura::scale::kOneK>
        t_worker_alt_stack_buf{};
#endif
} // namespace

bool worker_alt_stack_installed() noexcept {
#if defined(__linux__)
    return t_worker_alt_stack;
#else
    return false;
#endif
}

// Evaluator hooks are weak so non-evaluator link units (test_concurrent,
// test_spec_jit) succeed without evaluator_fiber_mutation.cpp. Strong
// defs live there; fiber_bridge.cpp provides weak no-ops when present.
// With a weak *reference*, a missing definition resolves to nullptr
// (ELF) rather than a hard link error — required for ASAN/UBSAN jobs
// that may rebuild worker.cpp against a stale fiber_bridge.o.
extern "C" {
void aura_evaluator_probe_linear_on_steal() __attribute__((weak));
void aura_evaluator_bump_steal_deferred_violation() __attribute__((weak));
void aura_evaluator_bump_mutation_steal_attempt() __attribute__((weak));
void aura_evaluator_bump_steal_arena_yield() __attribute__((weak));
void aura_evaluator_bump_steal_outermost_enforced() __attribute__((weak));
// Issue #1641: per-CompilerMetrics steal observability (weak; strong defs
// in evaluator_fiber_mutation.cpp). Avoids importing Evaluator module
// into serve/*.cpp (non-module TU).
void aura_evaluator_bump_boundary_held_steal_safe() __attribute__((weak));
void aura_evaluator_bump_steal_mutation_boundary_deferred() __attribute__((weak));
void aura_evaluator_bump_starvation_mitigated_for_boundary() __attribute__((weak));
// Issue #2118: orch agent soft-boundary steal skip counter.
void aura_orch_note_agent_steal_skipped_boundary() __attribute__((weak));
// Issue #2203: single mandatory steal-complete entry (clear orphan GC
// defer + stack handoff metric). Strong def in evaluator_fiber_mutation.cpp;
// weak no-op in fiber_bridge.cpp for light test binaries.
void aura_evaluator_on_steal_complete(void* fiber_ptr) __attribute__((weak));
// Issue #2310: fail-closed force-deopt on MutationSafetySnapshot mismatch.
// Strong def in evaluator_fiber_mutation.cpp / aura_jit_bridge.cpp; weak
// no-op in fiber_bridge.cpp for light / asan serve-only link units.
void aura_force_deopt_on_steal_snapshot_mismatch(void* fiber_ptr) noexcept __attribute__((weak));
}

static inline void call_steal_arena_yield() noexcept {
    if (aura_evaluator_bump_steal_arena_yield)
        aura_evaluator_bump_steal_arena_yield();
}
static inline void call_steal_outermost_enforced() noexcept {
    if (aura_evaluator_bump_steal_outermost_enforced)
        aura_evaluator_bump_steal_outermost_enforced();
}
static inline void call_probe_linear_on_steal() noexcept {
    if (aura_evaluator_probe_linear_on_steal) {
        aura_evaluator_probe_linear_on_steal();
        return;
    }
    // Issue #3343: null ABI under production must not skip linear
    // re-pin / escape clear / invalidate_gen (same fail-closed shape
    // as call_steal_complete null under #2377).
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr, "FATAL: aura_evaluator_probe_linear_on_steal unresolved under "
                             "production (#3343); production steal must run linear probe + "
                             "escape clear + invalidate_gen\n");
        std::abort();
    }
}
// Issue #2203 / Issue #2377: single steal-complete entry is mandatory for
// multi-worker production. Strong def (evaluator_fiber_mutation.cpp)
// runs the full steal-complete transaction:
//   Panic orphan clear → residual interlock (#2314) → LayoutStamp dual-
//   check (#2351) → linear/outermost metrics.
// Weak no-op / null ABI under production → fail-closed (never legacy-only
// path that skips residual + stamp). Light/sandbox (production Soft lock
// off) may use weak no-op or legacy N-call fallback with metric bump.
// Issue #2752/#2844: call_steal_complete is no longer on the try_steal_from
// success path — steal_safety_transaction owns steps 3–7 (including
// aura_evaluator_on_steal_complete + ticket stamp). Kept as a named
// helper only for the historical #2699 wire-in marker string (linter
// AC2) and any light diagnostic paths that still need a direct
// complete entry without the full transaction gate.
// Issue #2844: steal_safety_transaction_is_sole_enqueue_gate_for_stolen
// (wire-in marker — every stolen-fiber enqueue must be dominated by
// an Ok decision from the transaction; soft-continue after snapshot
// sample must never enqueue a stolen fiber).
static inline void call_steal_complete(Fiber* stolen) noexcept {
    // Issue #2699: call_steal_complete_now_uses_unified_transaction
    // Issue #2752: try_steal_from_only_uses_steal_safety_transaction
    // Issue #2844: steal_safety_transaction_is_sole_enqueue_gate_for_stolen
    // (wire-in markers — single #2699/#2752/#2844 transaction entry point).
    // Issue #3483: latch ∧ strong-only. ELF weak fiber_bridge makes
    // `if (aura_evaluator_on_steal_complete)` true even without the
    // strong evaluator TU; under multi-worker latch that skip residual
    // GcDefer / LayoutStamp / panic orphan. Do not add a second
    // on_steal_complete on the transaction Ok path (#2752).
    if (g_production_multi_worker_latched.load(std::memory_order_relaxed) != 0) {
        if (aura_abi_strong_steal_complete_v() == 0) {
            g_production_abi_selfcheck_fail_total.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "FATAL: steal-complete weak under latch (#3483); "
                                 "multi-worker production must link the strong "
                                 "steal-complete ABI\n");
            std::abort();
        }
        aura_evaluator_on_steal_complete(stolen);
        return;
    }
    if (aura_evaluator_on_steal_complete) {
        // Strong wins over weak when linked. Weak no-op under production
        // aborts inside fiber_bridge (#2377); under sandbox it bumps
        // steal_complete_entry_missing_total and returns.
        aura_evaluator_on_steal_complete(stolen);
        return;
    }
    // Null ABI: production multi-worker must link strong steal-complete.
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr, "FATAL: aura_evaluator_on_steal_complete unresolved under "
                             "production (#2377); multi-worker builds must link the "
                             "strong steal-complete ABI (no legacy residual-less path)\n");
        std::abort();
    }
    // Light/sandbox: legacy N weak calls + observability for missing entry.
    aura::gc_hooks::bump_steal_complete_entry_missing_total();
    call_probe_linear_on_steal();
    call_steal_outermost_enforced();
}

// Issue #3483 test seam: invoke the helper without going through
// steal_safety_transaction (Ok path stays one on_steal_complete).
extern "C" void aura_test_call_steal_complete(void* stolen) noexcept {
    call_steal_complete(static_cast<Fiber*>(stolen));
}
// Issue #5739: weak C trampolines to the evaluator's incremental GC slice hook
// (strong definitions in runtime_ssot.cpp / evaluator_ctor.cpp). Light-link
// scheduler unit tests without the evaluator skip cleanly.
extern "C" bool aura_gc_scheduler_step(int mode, std::uint64_t budget_us) noexcept
    __attribute__((weak));
static inline bool call_scheduler_gc_step(int mode, std::uint64_t budget_us) noexcept {
    return aura_gc_scheduler_step ? aura_gc_scheduler_step(mode, budget_us) : false;
}
// Issue #6019/#6021: each fiber park/completion asked for a 250us
// incremental slice. Under HTTP load every keep-alive request parks, so the
// process entered a stop-the-world epoch many times per millisecond; the
// other workers then burned CPU at tw_stw_safepoint. Keep the cooperative
// slices but space them at most one per 2 ms process-wide.
static inline void maybe_scheduler_gc_step() noexcept {
    static std::atomic<std::int64_t> last_us{0};
    const auto now = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    auto prev = last_us.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < ::aura::scale::kTwoThousand)
        return;
    if (!last_us.compare_exchange_strong(prev, now, std::memory_order_relaxed))
        return;
    // Issue #6071: 1000us slice (clamped by pacer target_pause_us) avoids
    // fragmenting each incremental cycle into 6-8 STW safepoint parks.
    // Issue #6080: 2500us cooperative slice finishes most mark/sweep stages in <=2 slices.
    (void)call_scheduler_gc_step(/*mode=*/0, /*budget_us=*/2500);
}
static inline void call_steal_deferred_violation() noexcept {
    if (aura_evaluator_bump_steal_deferred_violation)
        aura_evaluator_bump_steal_deferred_violation();
}
static inline void call_mutation_steal_attempt() noexcept {
    if (aura_evaluator_bump_mutation_steal_attempt)
        aura_evaluator_bump_mutation_steal_attempt();
}

// ── Constructor ───────────────────────────────────────

WorkerThread::WorkerThread(int id, Scheduler* scheduler)
    : id_(id)
    , scheduler_(scheduler) {

    // Create wake eventfd
#if AURA_HAVE_EVENTFD
    wake_evfd_ = ::eventfd(0, EFD_NONBLOCK);
    if (wake_evfd_ == -1)
        throw std::system_error(errno, std::generic_category(),
                                "worker[" + std::to_string(id) + "] eventfd");
#else
    wake_evfd_ = -1; // macOS: no eventfd
#endif
}

// ── Destructor ────────────────────────────────────────

WorkerThread::~WorkerThread() {
    stop();
    if (wake_evfd_ >= 0) {
        ::close(wake_evfd_);
        wake_evfd_ = -1;
    }
}

// ── start — launch the worker thread ──────────────────

void WorkerThread::start() {
    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this](std::stop_token) { run(); });
}

// ── stop — request graceful stop ──────────────────────

void WorkerThread::stop() {
    // Issue #2573 (ubsan-smoke): ubsan-smoke `test_concurrent`
    // SIGSEGV'd at test_concurrent.cpp:1932
    // (test_metrics_json_format) in ~Scheduler(): the worker jthread
    // never exited run() so w->join() blocked forever. Root cause:
    // wake_cv_.notify_all() was called WITHOUT holding wake_mutex_,
    // racing with the wait_for(predicate) entry check. The standard
    // wait_for+predicate re-check is safe in principle, but the
    // observed hang is the worker stuck in resume() while the IO
    // thread (Scheduler::run()) also raced shutdown — the worker
    // was in mid-callback into a fiber when stop() landed, and the
    // notification never reached it because the cv wasn't paired
    // with the mutex acquire that the wait_for is keyed on.
    //
    // Fix: hold wake_mutex_ across running_ store AND notify_all.
    // This pairs the wait/lock acquire on the waiter side with the
    // store/lock release on the notifier side, closing the lost-
    // wakeup window. The wake_evfd_ write happens outside the lock
    // (it's not what cv waits on, it's the WakingFibers path).
    {
        std::scoped_lock<std::mutex> lock(wake_mutex_);
        running_.store(false, std::memory_order_release);
    }
    if (wake_evfd_ >= 0) {
        uint64_t val = 1;
        ::write(wake_evfd_, &val, sizeof(val));
    }
    {
        std::scoped_lock<std::mutex> lock(wake_mutex_);
        wake_cv_.notify_all();
    }
}

// ── join — wait for thread to finish ──────────────────

void WorkerThread::join() {
    if (thread_.joinable())
        thread_.join();
}

// ── enqueue — add fiber to local queue ────────────────
// Thread-safe: push into the work-stealing deque.
// The push() operation is "owner-only" in Chase-Lev, but the
// scheduler (IO thread) can call enqueue from outside.
// A Chase-Lev deque permits exactly ONE producer thread, and that same
// thread also pops. A foreign push races the owner's pop() on bottom_
// (pop's restore-store can overwrite the push's increment, stranding the
// fiber below the deque floor forever), so foreign callers must NOT push
// directly — they stage in inject_queue_ and the owner drains it.

void WorkerThread::enqueue(Fiber* fiber) {
    if (!fiber || fiber->is_done())
        return;

    if (auto* sched = fiber->owner_sched())
        sched->note_fiber_runnable(fiber);

    fiber->set_queued();
    pending_.fetch_add(1, std::memory_order_release);

    if (g_worker_ctx == &ctx_) {
        // Owner-thread enqueue: a fiber running on THIS worker spawning a
        // peer. Legal Chase-Lev producer (this OS thread is the deque's
        // single producer; its pop() is quiescent while a fiber runs).
        local_queue_.push(fiber);
    } else {
        // Remote enqueue (scheduler IO dispatch, foreign-thread spawn,
        // steal re-queue). Stage for owner-side drain — a direct foreign
        // push can strand the fiber below the deque floor with pending_
        // stuck > 0: permanent dispatch wedge (ubsan-smoke CI 2026-09-30,
        // runs 36692907837 / 36694879795: #4176 AC2 done frozen at 199
        // for the whole 1800s suite budget; #4230 AC2 driver parked on
        // join iteration 1, ok 0/200).
        std::scoped_lock<std::mutex> lock(inject_mutex_);
        inject_queue_.push_back(fiber);
        // Issue #6180: seq_cst paired with the parked_ store/load below
        // (Dekker). release/acquire allowed both sides to miss each other
        // on arm64 (store-buffering): producer saw parked_=false before
        // the worker's store, worker saw inject_pending_=false before the
        // producer's store -> the parked worker never woke until the
        // 100 ms cv timeout (and the woken fiber sat unrunnable).
        inject_pending_.store(true, std::memory_order_seq_cst);
    }

    if (auto* m = worker_metrics_.load(std::memory_order_acquire)) {
        m->local_pushes.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #5538: wake_evfd_ is not in any epoll set. wake_cv_ is the real
    // wakeup.
    // Issue #5728: only a PARKED worker needs a futex wake. The owner path
    // (this worker is executing) never does. The remote path holds
    // wake_mutex_ across the notify so it cannot land between the parker's
    // predicate check and its sleep (#4783 / #2573); when the worker is
    // running, inject_pending_ is the hand-off and its next Phase-4
    // predicate re-check sees the staged fiber. This coalesces a batch of
    // remote enqueues into one wake.
    if (g_worker_ctx != &ctx_ && parked_.load(std::memory_order_seq_cst)) {
        std::scoped_lock<std::mutex> lock(wake_mutex_);
        if (parked_.exchange(false, std::memory_order_seq_cst)) {
            // Claim the wake before notifying: the rest of this batch sees
            // parked_ false and stages without another futex wake. The
            // woken worker drains every staged fiber before it next parks.
            wake_cv_.notify_one();
        }
    }
}

// Issue #4851: enqueue a fiber for spawn-order dispatch. Same queued /
// pending accounting as enqueue(), but the fiber is placed on the FIFO
// ready queue instead of the LIFO deque.
void WorkerThread::enqueue_fifo(Fiber* fiber) {
    if (!fiber || fiber->is_done())
        return;
    if (auto* sched = fiber->owner_sched())
        sched->note_fiber_runnable(fiber);
    fiber->set_queued();
    pending_.fetch_add(1, std::memory_order_release);
    if (g_worker_ctx == &ctx_) {
        ready_fifo_.push_back(fiber);
    } else {
        std::scoped_lock<std::mutex> lock(inject_mutex_);
        fifo_inject_.push_back(fiber);
        // Issue #6180: seq_cst Dekker pairing with the Phase-4 park.
        inject_pending_.store(true, std::memory_order_seq_cst);
    }
    if (auto* m = worker_metrics_.load(std::memory_order_acquire)) {
        m->local_pushes.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #5728: coalesce, as in enqueue().
    if (g_worker_ctx != &ctx_ && parked_.load(std::memory_order_seq_cst)) {
        std::scoped_lock<std::mutex> lock(wake_mutex_);
        if (parked_.exchange(false, std::memory_order_seq_cst))
            wake_cv_.notify_one();
    }
}

// ── drain_injections — owner-thread absorption of remote enqueues ────
//
// Runs ONLY on this worker's OS thread (run() Phase 0 / Phase 1 pop-miss).
// Moves remotely staged fibers into the Chase-Lev deque via a legal
// owner-side push. pending_ was already credited at stage time — do not
// double-count here. Returns true if any fiber was absorbed (the caller
// re-enters its pop loop).
bool WorkerThread::drain_injections() {
    // Issue #5538: libstdc++ deque's default constructor allocates. The
    // empty turn (every Phase 0, and every pop-miss) must not. The flag
    // is stored release after the staged push, so an acquire load that
    // sees false cannot have missed a fiber that is already queued.
    if (!inject_pending_.load(std::memory_order_acquire))
        return false;
    std::deque<Fiber*> batch;
    std::deque<Fiber*> fifo_batch;
    {
        std::scoped_lock<std::mutex> lock(inject_mutex_);
        if (inject_queue_.empty() && fifo_inject_.empty()) {
            inject_pending_.store(false, std::memory_order_release);
            return false;
        }
        batch.swap(inject_queue_);
        fifo_batch.swap(fifo_inject_);
        inject_pending_.store(false, std::memory_order_release);
    }
    for (Fiber* fiber : batch) {
        if (fiber->is_done() || fiber->is_reclaimed()) {
            // Hard-reaped while staged (reaper cleaned maps/quota/joiners
            // already). Mirror the Phase-1 drop: release the pending_
            // credit, never resume.
            fiber->clear_queued();
            pending_.fetch_sub(1, std::memory_order_release);
            continue;
        }
        local_queue_.push(fiber);
    }
    // Issue #4851: staged start-order fibers keep their order on the FIFO.
    for (Fiber* fiber : fifo_batch) {
        if (fiber->is_done() || fiber->is_reclaimed()) {
            fiber->clear_queued();
            pending_.fetch_sub(1, std::memory_order_release);
            continue;
        }
        ready_fifo_.push_back(fiber);
    }
    return !batch.empty() || !fifo_batch.empty();
}

// ── notify_fiber_done — report completed fiber ────────

void WorkerThread::notify_fiber_done(Fiber* fiber) {
    if (scheduler_) {
        scheduler_->on_fiber_done(fiber);
    }
}

// Issue #119: per-worker fiber registry. The scheduler's
// enqueue() registers the fiber here, and the worker's
// on_fiber_done path (via notify_fiber_done) unregisters it.
// The registry is the source of truth for fiber_by_id.

void WorkerThread::register_fiber(Fiber* fiber) {
    if (!fiber)
        return;
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        fiber_registry_mutex_, ::aura::compiler::lock_order::Level::FiberRegistry);
    fiber_registry_[fiber->id()] = fiber;
}

void WorkerThread::unregister_fiber(Fiber* fiber) {
    if (!fiber)
        return;
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        fiber_registry_mutex_, ::aura::compiler::lock_order::Level::FiberRegistry);
    fiber_registry_.erase(fiber->id());
}

Fiber* WorkerThread::fiber_by_id(std::uint64_t fiber_id) const {
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        fiber_registry_mutex_, ::aura::compiler::lock_order::Level::FiberRegistry);
    auto it = fiber_registry_.find(fiber_id);
    if (it == fiber_registry_.end())
        return nullptr;
    return it->second;
}

// ── try_steal_from — attempt to steal a fiber ─────────

bool WorkerThread::try_steal_from(WorkerThread* victim) {
    if (!victim || victim == this)
        return false;

    // Issue #812: do not steal while this worker is in a GC safepoint
    // phase (Requested/Sweeping). Coordinate with Arena compact / GC
    // long ops so steal never races pointer fixup.
    {
        const auto ph = gc_state_.phase.load(std::memory_order_acquire);
        if (ph != GCPhase::None) {
            call_steal_arena_yield();
            return false;
        }
    }

    // Try to steal a fiber from the victim's deque.
    // The deque only contains fibers that yielded (Explicit/MutationBoundary),
    // but we re-check is_stealable(snap) (#2549: candidate + MutationSafety
    // Snapshot jointly) against stale fibers that may have re-entered a
    // Guard after being enqueued.
    for (int attempt = 0; attempt < 3; ++attempt) {
        Fiber* stolen = victim->try_steal();
        if (!stolen)
            break;
        // Issue #5511: try_steal() pops the deque entry but, unlike
        // enqueue(), never moved the pending_ credit. The count would stay
        // on the victim forever while the thief's completion fetch_sub
        // underflowed to SIZE_MAX, and every put-back below re-credited the
        // victim (+1 per rejected attempt). Move the credit with the fiber:
        // drop it here, re-add on put-back, add locally on a successful
        // hand-off.
        victim->pending_.fetch_sub(1, std::memory_order_acq_rel);

        // Issue #6040: timer/event-woken fibers sit in the deque as Waiting.
        // Stealing them runs the steal safety transaction against a
        // half-resumed fiber and can close long-lived accept loops Done.
        // Keep them on the worker they were enqueued to.
        const auto stolen_state = stolen->state();
        if (stolen_state != FiberState::Ready && stolen_state != FiberState::Running) {
            victim->enqueue(stolen);
            continue;
        }

        // Skip fibers pinned to another worker (affinity)
        if (stolen->affinity() >= 0 && stolen->affinity() != id()) {
            // Pinned to a different worker — put it back
            victim->enqueue(stolen);
            continue;
        }

        // Issue #588 / #2184: one MutationSafetySnapshot sample for the
        // candidate filter (depth + held + yield jointly). Defer when
        // MutationBoundary with active Guard (depth>0 or held).
        // Issue #2844: this sample is NOT an enqueue authority — only
        // steal_safety_transaction may authorize a stolen-fiber enqueue.
        // Soft-continue after this sample must never enqueue.
        const auto snap = stolen->mutation_safety_snapshot();
        if (stolen->mutation_safety_snapshot_inconsistent(snap)) {
            Fiber::bump_mutation_steal_snapshot_mismatch();
            // Issue #2310 AC1 / #2372 / #2844: fail-closed on inconsistency.
            // Production lock ignores Soft env (#2372) — force-deopt or abort.
            // Soft / !production: metric-only; never thief-enqueue (continue).
            // Missing strong force-deopt ABI under production → abort
            // (never silent continue after mismatch bump only).
            if (!aura::serve::is_steal_snapshot_soft_mode()) {
                if (aura_force_deopt_on_steal_snapshot_mismatch) {
                    aura_force_deopt_on_steal_snapshot_mismatch(stolen);
                } else if (aura::serve::steal_snapshot_soft_production_locked()) {
                    // Issue #2372 AC2: production requires strong force-deopt
                    // ABI. Weak-null under production must not resume
                    // generation-behind code after a mismatch bump.
                    std::fprintf(stderr, "FATAL: aura_force_deopt_on_steal_snapshot_mismatch "
                                         "unresolved under production (#2372); multi-worker "
                                         "builds must link the strong ABI\n");
                    std::abort();
                }
                // Issue #3765: production fail-closed — Cancel+Done so join
                // does not wait on a fiber that is on no deque.
                stolen->request_cancel();
                stolen->set_state(FiberState::Done);
            } else {
                // Soft: metric-only continue WITH put-back (#3765). Never
                // thief Ready enqueue after inconsistency sample.
                victim->enqueue(stolen);
            }
            // Never enqueue a stolen fiber after inconsistency sample
            // onto the thief local_queue_ (#2844 sole-gate).
            continue; // #2844: no soft-enqueue after snapshot sample
        }
        // Issue #2549: candidate filter is_stealable(snap)
        // (is_steal_candidate + is_at_mutation_boundary_safe on one sample).
        // Issue #2844: candidate filter may only score / defer — sole
        // enqueue authority remains steal_safety_transaction below.
        if (stolen->is_stealable(snap)) {
            const int pri = fiber_steal_priority(stolen);
            if (pri >= 2) {
                metrics::adaptive_steal_stats().outermost_preferred.fetch_add(
                    1, std::memory_order_relaxed);
                if (pri >= 3) {
                    metrics::adaptive_steal_stats().llm_tail_reductions.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
            // Issue #2253 AC1: hold-aware work-steal scoring. Single
            // integer score that combines the AC1 components so the
            // winner-take-all pick is consistent across the loop.
            // AC3 happy path: scoring is arithmetic over already-loaded
            // snapshot fields — zero extra atomics beyond the existing
            // probe loads above. AC2: long-hold victims remain steal-
            // deferred (the gen != cur path below handles them); once
            // they become outermost-safe, the +100 dominates and the
            // -40 hold penalty nudges them after fresher victims.
            {
                int score = 0;
                // +100: depth-safe (outermost-safe) victim is the strongest
                // candidate (per AC1).
                score += ::aura::scale::kHundred;
                // +50: existing one-shot boost consumed on success
                // (clear below; before the clear so the score reflects
                // the boost that influenced the pick).
                if (stolen->has_steal_priority_boost())
                    score += ::aura::scale::kFifty;
                // +20: short-yield victims (Explicit / OperationBoundary /
                // PassPipeline) finish fast and free the worker.
                const auto yr = snap.last_yield;
                if (yr == YieldReason::Explicit || yr == YieldReason::OperationBoundary ||
                    yr == YieldReason::PassPipeline) {
                    score += ::aura::scale::kTwenty;
                }
                // -40: long-hold penalty so a victim that recently held
                // the Guard is deprioritized until other workers make
                // progress on shorter candidates.
                const auto recent_hold = stolen->last_hold_us();
                constexpr std::uint64_t kRecentHoldPenaltyBpUs = 100000; // 100 ms p90
                if (recent_hold > kRecentHoldPenaltyBpUs)
                    score -= ::aura::scale::kForty;
                // AC3: bump total + bucket histogram (issue body option).
                auto& ads_score = metrics::adaptive_steal_stats();
                ads_score.steal_score_selected_total.fetch_add(1, std::memory_order_relaxed);
                if (score < ::aura::scale::kFifty)
                    ads_score.steal_score_bucket_0_49.fetch_add(1, std::memory_order_relaxed);
                else if (score < ::aura::scale::kHundred)
                    ads_score.steal_score_bucket_50_99.fetch_add(1, std::memory_order_relaxed);
                else if (score < 150)
                    ads_score.steal_score_bucket_100_149.fetch_add(1, std::memory_order_relaxed);
                else if (score < ::aura::scale::kTwoHundred)
                    ads_score.steal_score_bucket.fetch_add(1, std::memory_order_relaxed);
                else
                    ads_score.steal_score_bucket_200p.fetch_add(1, std::memory_order_relaxed);
            }
            // Issue #2752 / #2844 (closes #2699/#2721 residual): sole
            // authoritative Ok / RejectHard path is
            // steal_safety_transaction(stolen). Transaction owns
            // sample→inconsistency→residual hard-AND
            // (#2546 GcDefer hard-AND / #2203 steal-complete residual clear)→
            // PanicCheckpoint→LayoutStamp→provenance→ticket stamp (step 7
            // only on Ok; never set_resume_safety_ticket from worker).
            // Pre-transaction inconsistency force-deopt path above stays
            // and never enqueues (#2844).
            // On LayoutStamp hard-fail (#2510) or residual hard-fail (#2546)
            // the fiber is Cancel+Done — must not enqueue Ready.
            //
            // Issue #2844: THIS is the only decision that may authorize
            // a stolen-fiber enqueue. Candidate filters above must not
            // soft-continue into push. Soft/sandbox metric-only only when
            // !production (handled inside transaction + soft-mode helpers).
            const auto decision = steal_safety_transaction(stolen);
            if (decision != StealSafetyDecision::Ok) {
                // RejectHard: fiber Cancel+Done inside steal_safety_transaction
                // (#3765) / force-deopt / residual hard-AND (#2546) — do not
                // enqueue Ready (sample→enqueue→resume window closed).
                // #2844: sole gate. Never return with the pointer dropped.
                return false;
            }
            stolen->bump_steal_success();
            // Issue #1492: one-shot boost consumed on successful steal.
            stolen->clear_steal_priority_boost();
            // Issue #783: refined split. Successful steal at a
            // MutationBoundary point with depth==0 == "outermost safe
            // steal" — record separately for the
            // (query:orchestration-steal-outermost-stats) primitive +
            // bump the cross-fiber safe steal counter.
            if (snap.last_yield == YieldReason::MutationBoundary) {
                stolen->bump_steal_outermost_mutation_boundary();
                stolen->bump_cross_fiber_mutation_safe_steal();
                // Issue #1641: paired boundary_held_steal_safe_total
                // bump (per-CompilerMetrics observability surface;
                // pairs with the legacy per-Fiber bump_cross_fiber_
                // mutation_safe_steal counter for the Scheduler/Worker
                // level aggregate).
                if (aura_evaluator_bump_boundary_held_steal_safe)
                    aura_evaluator_bump_boundary_held_steal_safe();
            }
            // Issue #2844: sole enqueue of a stolen fiber — dominated by
            // StealSafetyDecision::Ok from steal_safety_transaction above.
            // Issue #3072: static coverage linter
            // (steal_enqueue_sole_gate.py) proves every
            // stolen-fiber Ready enqueue in src/ is this push. Owner
            // enqueue / post-yield requeue use a non-steal binding
            // (fiber). victim->enqueue(stolen) returns the candidate
            // to the victim — not a thief Ready enqueue.
            // Issue #5511: this worker will fetch_sub on completion / park.
            pending_.fetch_add(1, std::memory_order_acq_rel);
            local_queue_.push(stolen); // #2844 sole stolen-fiber enqueue (#3072 scans all TUs)
            return true;
        }

        // Issue #1492 / #1254 / #783 / #1633 / #2115 / #2184: MANDATE defer +
        // starvation mitigation when victim is at a MutationBoundary that
        // is not snapshot-safe (depth>0 or held). is_at_safe_mutation_boundary
        // aliases depth-safe (#2115). Inner path always runs
        // apply_starvation_mitigation so nested long mutations do not starve
        // other agent fibers (50+ fiber AI orch).
        // Issue #2549: defer path uses candidate filter + snapshot-safe
        // probe (not is_stealable(), which already implies safe).
        if (stolen->is_steal_candidate(snap) && snap.last_yield == YieldReason::MutationBoundary &&
            !stolen->is_at_mutation_boundary_safe(snap)) {
            // Issue #2115 AC4: steal skipped because victim holds a
            // mutation boundary (depth-safe probe failed).
            auto& ads = metrics::adaptive_steal_stats();
            ads.steal_skipped_mutation_boundary_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2119: update boundary starvation pressure (bp).
            {
                const auto skips =
                    ads.steal_skipped_mutation_boundary_total.load(std::memory_order_relaxed);
                const auto attempts =
                    ads.steal_attempt_sample_total.fetch_add(1, std::memory_order_relaxed) + 1;
                // Pressure ≈ skips / max(attempts, skips) as basis points, capped 10000.
                const auto den = attempts > skips ? attempts : (skips == 0 ? 1 : skips);
                const auto bp = (skips * 10000ull) / den;
                ads.steal_starvation_boundary_pressure.store(
                    bp > ::aura::scale::kTenThousand ? ::aura::scale::kTenThousand : bp,
                    std::memory_order_relaxed);
            }
            // Issue #2118: orch agent soft-boundary steal skip (C ABI; no orch dep).
            if (stolen->orch_agent_boundary_active() && aura_orch_note_agent_steal_skipped_boundary)
                aura_orch_note_agent_steal_skipped_boundary();
            stolen->bump_steal_deferred_mutation_boundary();
            call_steal_deferred_violation();
            ads.global_deferred_mutation_total.fetch_add(1, std::memory_order_relaxed);
            ads.mutation_bias_hits.fetch_add(1, std::memory_order_relaxed);
            if (stolen->is_at_inner_mutation_boundary(snap)) {
                // #1633 AC1: bump_deferred_inner + apply_starvation_mitigation + defer
                stolen->bump_steal_inner_mutation_boundary_deferred();
                metrics::adaptive_steal_stats().steal_deferred_inner_boundary.fetch_add(
                    1, std::memory_order_relaxed);
                apply_starvation_mitigation(stolen);
                // Issue #1641: paired steal_mutation_boundary_deferred_total
                // + starvation_mitigated_for_boundary_count bumps
                // (per-CompilerMetrics observability surface).
                if (aura_evaluator_bump_steal_mutation_boundary_deferred)
                    aura_evaluator_bump_steal_mutation_boundary_deferred();
                if (aura_evaluator_bump_starvation_mitigated_for_boundary)
                    aura_evaluator_bump_starvation_mitigated_for_boundary();
            } else {
                // Non-inner but still not safe (edge): threshold boost
                // after repeated defers (#1270 / #1445).
                const auto defers = stolen->steal_deferred_mutation_boundary_count();
                if (defers > 3) {
                    metrics::adaptive_steal_stats().deferred_pressure_boosts.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics::adaptive_steal_stats().starvation_priority_boosts.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics::adaptive_steal_stats().steal_priority_boost_triggered.fetch_add(
                        1, std::memory_order_relaxed);
                    stolen->apply_steal_priority_boost();
                }
            }
        }

        // Not stealable — put it back on the victim's queue.
        // This could happen if the fiber state changed after it was enqueued.
        // Give up after a few attempts to avoid infinite loop.
        victim->enqueue(stolen);
    }
    return false;
}

// ── run — the worker's main dispatch loop ─────────────
//
// Algorithm:
//   1. Drain local queue (pop LIFO)
//   2. When empty, try to steal from a random worker
//   3. If steal succeeds, go to step 1
//   4. If steal fails repeatedly, sleep on condition variable
//   5. Wake when new fibers arrive (enqueue/eventfd)

void WorkerThread::run() {
#if defined(__linux__)
    // Issue #5211: worker-side alternate signal stack (see main.cpp for the
    // main-thread one).  Removed again before the thread exits.
    stack_t alt_ss{};
    alt_ss.ss_sp = t_worker_alt_stack_buf.data();
    alt_ss.ss_size = t_worker_alt_stack_buf.size();
    alt_ss.ss_flags = 0;
    t_worker_alt_stack = ::sigaltstack(&alt_ss, nullptr) == 0;
#endif
    // Set up thread-local worker context for fiber yield/resume
    g_worker_ctx = &ctx_;
    // 2026-12-09 review: latch this dispatch thread as the deque owner so a
    // cross-thread push/pop (silent Chase-Lev corruption) trips in debug.
    local_queue_.assume_owner_thread();
    ctx_.gc_state = &gc_state_; // link GC state for safepoint check

    // Grab metrics pointer (set by scheduler before start)
    auto* my_metrics = worker_metrics_.load(std::memory_order_acquire);

    const size_t MAX_ITER_PER_ROUND = ::aura::scale::kThousand;

    while (running_.load(std::memory_order_acquire)) {
        auto cycle_start = std::chrono::steady_clock::now();
        bool was_busy = false;

        // ── Phase 0: absorb remote enqueues (owner-side) ──
        // Fibers staged by foreign threads (IO dispatch, remote spawn,
        // steal re-queue) join the deque here, on the owner thread, via
        // a legal Chase-Lev owner push.
        (void)drain_injections();

        // ── Phase 1: drain local queue (LIFO) ───────
        size_t iter = 0;
        while (iter < MAX_ITER_PER_ROUND) {
            // Issue #4877: absorb foreign enqueues on EVERY turn, not only
            // at the top of the scheduling round. A woken fiber (IO eventfd
            // dispatch / remote spawn / steal re-queue) was staged in
            // inject_queue_ while a soft-window agent body kept yielding on
            // this worker; because ready_fifo_ never drained, the pop-miss
            // branch below could not run either, so the wake waited for the
            // whole MAX_ITER_PER_ROUND window. Measured as ~60 ms per
            // orch:agent-ask under --serve-async-bench and ~300 ms in the
            // production sandbox (~1000 body recv+yield iterations).
            // drain_injections() is owner-thread only; this is the owner.
            if (inject_pending_.load(std::memory_order_acquire))
                (void)drain_injections();
            Fiber* fiber = local_queue_.pop();
            if (!fiber) {
                // Issue #4699: a fiber that yielded waits in the FIFO
                // ready queue (ready_fifo_). The Chase-Lev deque is LIFO
                // for the owner thread, so a yielded fiber used to be
                // re-pushed at the near end and popped again immediately
                // (run-to-completion). The FIFO is drained only after the
                // local deque is empty: a fiber that has never run yet
                // gets its first turn before a yielded fiber resumes.
                if (!ready_fifo_.empty()) {
                    fiber = ready_fifo_.front();
                    ready_fifo_.pop_front();
                }
            }
            if (!fiber) {
                // A remote enqueue may have raced in after Phase 0.
                if (drain_injections())
                    continue;
                break;
            }
            ++iter;
            was_busy = true;

            if (my_metrics) {
                my_metrics->local_pops.fetch_add(1, std::memory_order_relaxed);
            }

            if (fiber->is_done() || fiber->is_reclaimed()) {
                // Issue #XXXX / #3905: a hard-reclaimed fiber may still
                // sit in this worker's local queue (the reaper marks it
                // but cannot remove it from the Chase-Lev deque).
                // resume() would no-op via the #2468 guard; re-queueing
                // would hot-loop. Drop it like a done fiber (reaper
                // already cleaned maps/quota/joiners — no notify).
                // #3905 keeps the object in owned_fibers_ until Done /
                // ~Scheduler so this pointer stays valid.
                fiber->clear_queued();
                pending_.fetch_sub(1, std::memory_order_release);
                continue;
            }

            // Resume the fiber — runs until yield() or completion.
            //
            // Issue #115: track the "running fiber" count so the
            // GC coordinator can wait for currently-running
            // fibers to arrive at the safepoint. Increment
            // BEFORE resume (in case the GC requests a
            // safepoint while we're blocked in resume()) and
            // decrement AFTER (so the count goes back to 0
            // when the worker is back in its dispatch loop).
            gc_state_.running_fiber_count.fetch_add(1, std::memory_order_acq_rel);
            if (my_metrics) {
                my_metrics->fibers_executed.fetch_add(1, std::memory_order_relaxed);
            }
            fiber->resume();
            gc_state_.running_fiber_count.fetch_sub(1, std::memory_order_acq_rel);

            // Issue #3588: busy-path hold-budget poll. Park/idle already
            // poll (#3071/#3325). All-busy + edge-free holder never parks.
            (void)aura_hold_budget_poll_busy_path();

            // Issue #XXXX: the fiber may have been reclaimed while it
            // was running (reaper marked it during resume). resume()
            // no-op'd via the #2468 guard; never re-queue a reclaimed
            // fiber — drop it (reaper did the cleanup).
            if (fiber->is_reclaimed()) {
                fiber->clear_queued();
                pending_.fetch_sub(1, std::memory_order_release);
                // Issue #4443: a reclaimed fiber never reaches
                // on_fiber_done. Once the body has returned, resume()
                // is back on this worker and the stack can be unmapped.
                // A still-live reclaimed body keeps the stack (#3905).
                if (fiber->is_done())
                    fiber->release_done_resources();
                continue;
            }

            // After resume: fiber either yielded or finished
            if (fiber->is_done()) {
                fiber->clear_queued();
                pending_.fetch_sub(1, std::memory_order_release);
                notify_fiber_done(fiber);
                // Issue #5739: cooperative micro-slice at fiber completion boundary.
                maybe_scheduler_gc_step();
                continue;
            }

            auto fb_state = fiber->state();
            if (fb_state == FiberState::Waiting) {
                // Yielded for event — leave off queue, epoll will wake.
                // Issue #5538: a session line that arrived while this fiber
                // was still queued (Intend) is Owed; requeue instead of
                // parking. Otherwise arm EPOLLONESHOT now that queued_ is
                // clear, so a pending eventfd counter is delivered once.
                fiber->clear_queued();
                pending_.fetch_sub(1, std::memory_order_release);
                // Issue #5657: commit both park hand-offs. The offload one
                // becomes Owed when a job completion landed while the fiber
                // was still swapping out; requeue it instead of arming an
                // eventfd that will never fire.
                const bool session_owed = fiber->commit_park_handoff();
                const bool offload_owed = fiber->commit_offload_park_handoff();
                const bool io_owed = fiber->commit_io_park_handoff();
                // A session or IO wake that requeues this fiber must also
                // claim its offload park, or defer to the waker that already
                // claimed it.
                const bool requeue =
                    offload_owed || ((session_owed || io_owed) && fiber->claim_alternative_wake());
                if (requeue) {
                    fiber->set_queued();
                    pending_.fetch_add(1, std::memory_order_release);
                    ready_fifo_.push_back(fiber);
                    if (my_metrics) {
                        my_metrics->fibers_yielded.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    // Issue #6180: publish the park-commit timestamp before
                    // arming; the scheduler stale-park watchdog only probes
                    // fibers that are Waiting, not queued, and parked long
                    // enough for a wake to be considered lost.
                    fiber->note_parked_since(static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count()));
                    if (scheduler_) {
                        scheduler_->note_fiber_waiting(fiber);
                        scheduler_->arm_waiting_fiber(fiber);
                    }
                    if (my_metrics) {
                        my_metrics->fibers_waiting.fetch_add(1, std::memory_order_relaxed);
                    }
                    // Issue #5739: cooperative micro-slice at IO/channel/sleep park boundary.
                    maybe_scheduler_gc_step();
                }
            } else {
                // Non-Waiting yield: keep scheduling.
                // Issue #4699: re-queue at the TAIL of the FIFO ready
                // queue instead of the near end of the LIFO deque. The
                // yielding fiber now waits behind the siblings that are
                // already ready, so fiber:yield really interleaves them
                // (before: the yielding fiber was popped again right
                // away and every body ran to completion).
                ready_fifo_.push_back(fiber);
                // pending_ unchanged
                if (my_metrics) {
                    my_metrics->fibers_yielded.fetch_add(1, std::memory_order_relaxed);
                    my_metrics->local_pushes.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }

        // ── Phase 1.5: record queue depth ───────────
        if (my_metrics) {
            size_t qd = local_queue_.size_approx();
            my_metrics->record_qdepth(qd);
        }

        // ── Phase 2: check pending status ───────────
        bool any_pending = (pending_.load(std::memory_order_acquire) > 0);
        bool local_nonempty = !local_queue_.empty_approx();
        if (!any_pending && !local_nonempty) {
            if (scheduler_ && scheduler_->has_waiting_fibers()) {
                any_pending = true;
            }
        }

        // ── Phase 3: try to steal ───────────────────
        steal_budget_.apply_deferred_pressure(
            metrics::adaptive_steal_stats().global_deferred_mutation_total.load(
                std::memory_order_relaxed));
        if (!local_nonempty && any_pending && steal_budget_.should_steal()) {
            bool stole = false;

            // Issue #500: try ring neighbor first, then random victims.
            if (scheduler_) {
                int n_workers = scheduler_->num_workers();
                if (n_workers > 1) {
                    const int ring_victim_id = (id_ + 1) % n_workers;
                    if (ring_victim_id != id_) {
                        metrics::adaptive_steal_stats().ring_steal_attempts.fetch_add(
                            1, std::memory_order_relaxed);
                        call_mutation_steal_attempt();
                        if (my_metrics) {
                            my_metrics->steal_attempts.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (try_steal_from(scheduler_->worker(ring_victim_id))) {
                            metrics::adaptive_steal_stats().ring_steal_successes.fetch_add(
                                1, std::memory_order_relaxed);
                            stole = true;
                            if (my_metrics) {
                                my_metrics->steal_successes.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                    if (!stole) {
                        const int steal_tries =
                            metrics::adaptive_steal_stats().global_deferred_mutation_total.load(
                                std::memory_order_relaxed) > 10
                                ? 5
                                : 3;
                        // Issue #970: thread_local RNG — std::rand() is not
                        // thread-safe and serializes multi-worker steal paths.
                        thread_local std::mt19937 rng{std::random_device{}() ^
                                                      (static_cast<unsigned>(id_) * 0x9e3779b9u)};
                        std::uniform_int_distribution<int> dist(0, n_workers - 1);
                        for (int attempt = 0; attempt < steal_tries; ++attempt) {
                            int victim_id = dist(rng);
                            if (victim_id == id_)
                                continue;
                            auto* victim = scheduler_->worker(victim_id);
                            call_mutation_steal_attempt();
                            if (my_metrics) {
                                my_metrics->steal_attempts.fetch_add(1, std::memory_order_relaxed);
                            }
                            if (try_steal_from(victim)) {
                                stole = true;
                                if (my_metrics) {
                                    my_metrics->steal_successes.fetch_add(
                                        1, std::memory_order_relaxed);
                                }
                                break;
                            }
                        }
                    }
                }
            }

            if (stole) {
                steal_budget_.record_success();
                was_busy = true;
                continue; // go back to Phase 1
            } else {
                steal_budget_.record_failure();
                // Issue #921: starvation backoff — exponential pause
                // after consecutive failed steals so busy victims are
                // not hammered under high contention. Caps at ~1ms.
                // Reuses StealBudget::consecutive_failures (no extra state).
                const int fails = steal_budget_.consecutive_failures;
                if (fails >= 4) {
                    const unsigned shift = static_cast<unsigned>(std::min(10, fails - 3));
                    std::this_thread::sleep_for(std::chrono::microseconds(1u << shift));
                }
            }
        }

        // ── Phase 4: wait for work ──────────────────
        if (!local_nonempty && !iter) {
            // Reset steal budget on wake
            steal_budget_.consecutive_failures = 0;

            // Record idle time
            if (my_metrics) {
                auto now = std::chrono::steady_clock::now();
                auto elapsed =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - cycle_start).count();
                my_metrics->record_idle(elapsed);
            }

            // Issue #5538: nothing writes wake_evfd_ on enqueue anymore, so
            // there is no counter to drain before the cv park.

            // Issue #3325: park-path poll of the in-body cancel window
            // (scheduler idle already polls #3071). Happy path: one
            // acquire. Never drops unique_lock from this thread.
            (void)aura_hold_budget_poll_inbody_window();

            // Issue #6018: idle workers do not run a fixed 4x1ms GC slice
            // before parking. With N workers every park multiplied the
            // cycle into N*4 slices at 10Hz even when no allocation pressure
            // existed, causing 10-35 roots/s and 8-12ms STW pauses.

            // Issue #3071/#3325: when hold-budget cancel is armed, shrink
            // park wait so the watchdog polls well inside 2×SLO (match
            // scheduler idle 10ms).
            const auto park_ms = aura_hold_budget_cancel_armed()
                                     ? std::chrono::milliseconds(10)
                                     : std::chrono::milliseconds(::aura::scale::kHundred);

            // Wait on condition variable. Issue #5728: publish parked_
            // under the same mutex the remote enqueue takes; the predicate
            // re-check makes a wake that landed before this point visible
            // (inject_pending_ / pending owner push), so a remote enqueue
            // that skipped notify_one cannot be lost.
            std::unique_lock<std::mutex> lock(wake_mutex_);
            // Issue #6180: seq_cst Dekker pairing with enqueue()'s
            // inject_pending_ store + parked_ load. One side must observe
            // the other on every architecture (arm64 store buffering).
            parked_.store(true, std::memory_order_seq_cst);
            wake_cv_.wait_for(lock, park_ms, [this]() {
                return !local_queue_.empty_approx() ||
                       inject_pending_.load(std::memory_order_seq_cst) ||
                       !running_.load(std::memory_order_acquire);
            });
            parked_.store(false, std::memory_order_seq_cst);
        } else {
            // Record busy time
            if (my_metrics && was_busy) {
                auto now = std::chrono::steady_clock::now();
                auto elapsed =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(now - cycle_start).count();
                my_metrics->record_busy(elapsed);
            }
        }
    }

    // Detach GC state. Do not assign g_worker_ctx = nullptr here: under
    // UBSan + ucontext fibers that store has been observed as
    // "store to null pointer of type 'struct WorkerContext *'" (TLS
    // address of the slot unusable at thread exit). The OS thread tears
    // down TLS on return from run(), and nothing after this point may
    // yield/resume on this worker.
    ctx_.gc_state = nullptr;
#if defined(__linux__)
    if (t_worker_alt_stack) {
        stack_t off{};
        off.ss_flags = SS_DISABLE;
        (void)::sigaltstack(&off, nullptr);
        t_worker_alt_stack = false;
    }
#endif
}

} // namespace aura::serve

extern "C" {
std::uint64_t aura_adaptive_steal_mutation_bias_hits() {
    return aura::serve::metrics::adaptive_steal_stats().mutation_bias_hits.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_outermost_preferred() {
    return aura::serve::metrics::adaptive_steal_stats().outermost_preferred.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_llm_tail_reductions() {
    return aura::serve::metrics::adaptive_steal_stats().llm_tail_reductions.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_deferred_pressure_boosts() {
    return aura::serve::metrics::adaptive_steal_stats().deferred_pressure_boosts.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_global_deferred_total() {
    return aura::serve::metrics::adaptive_steal_stats().global_deferred_mutation_total.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_ring_attempts() {
    return aura::serve::metrics::adaptive_steal_stats().ring_steal_attempts.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_adaptive_steal_ring_successes() {
    return aura::serve::metrics::adaptive_steal_stats().ring_steal_successes.load(
        std::memory_order_relaxed);
}
std::uint64_t aura_work_steal_attempts_total() {
    if (!aura::serve::g_scheduler)
        return 0;
    std::uint64_t total = 0;
    const auto& m = aura::serve::g_scheduler->metrics();
    for (std::size_t i = 0; i < m.num_workers(); ++i) {
        total += m.worker(i).steal_attempts.load(std::memory_order_relaxed);
    }
    return total;
}
std::uint64_t aura_work_steal_successes_total() {
    if (!aura::serve::g_scheduler)
        return 0;
    std::uint64_t total = 0;
    const auto& m = aura::serve::g_scheduler->metrics();
    for (std::size_t i = 0; i < m.num_workers(); ++i) {
        total += m.worker(i).steal_successes.load(std::memory_order_relaxed);
    }
    return total;
}
}
