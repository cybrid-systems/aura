#include "core/scale_constants.hh"
// serve/scheduler.h — Multi-threaded fiber scheduler
#ifndef AURA_SERVE_SCHEDULER_H
#define AURA_SERVE_SCHEDULER_H

#include "fiber.h"
#include "worker.h"
#include "metrics.h"
#include "compiler/lock_order_audit.h" // #63723 follow-up: OwnedFibers audit rank
#include <ucontext.h>
#include <chrono>
#include <deque>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <vector>
#include <atomic>
#include <mutex>
#include <cstdlib>
#include <cstdint>

namespace aura::serve {

// Forward declarations
class GCCollector;

// Issue #5716 / #5702: Result of non-blocking epoll fd wait on the scheduler.
enum class FdWaitStatus : int {
    Ready = 0,
    Timeout = 1,
    Cancelled = 2,
    Error = 3,
};

using FdCancelCheckFn = bool (*)(void*) noexcept;

// ── Scheduler — M:N fiber scheduler ────────────────────
//
// Manages N WorkerThreads and an IO event loop.
// Fibers are distributed across workers for parallel execution.
//
// Architecture:
//   - IO thread (main thread): epoll_wait for eventfd/stdin events,
//     dispatches woken fibers to workers
//   - Worker threads: run fibers from local queues
//   - Fiber lifecycle:         spawn → [Ready → Running → yield → Ready|Waiting → Done]
//   - Event-driven wakeup:     Waiting fiber's eventfd fires → IO thread enqueues to worker
class Scheduler {
public:
    explicit Scheduler(int num_workers = 0);
    ~Scheduler();

    // Non-copyable
    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;
    Scheduler(Scheduler&&) = delete;
    Scheduler& operator=(Scheduler&&) = delete;

    // Create a new fiber. The fiber is assigned to a worker
    // (round-robin across available workers, or load-aware when enabled).
    // Issue #4851: fifo_start places the new fiber on the worker's FIFO
    // start-order queue instead of the LIFO deque, so a batch of scope
    // bodies begins in spawn order (the first-spawned failing body runs
    // before its siblings and :on-join-fail "cancel" can fire early).
    Fiber* spawn(Fiber::Func func, size_t stack_size = Fiber::default_stack_size(),
                 bool fifo_start = false);

    // Issue #4851: the worker that owns the FIFO start lane. Scope bodies
    // that share the per-Evaluator apply gate are serialized, so they must
    // also START in spawn order: with the round-robin assignment a later
    // sibling could reach the apply gate first, which hid a failing first
    // sibling behind the slow ones and made :on-join-fail "cancel" wait for
    // the whole :timeout-ms. All FIFO-start bodies therefore share ONE
    // worker's FIFO queue and run in spawn order.
    [[nodiscard]] int fifo_lane_worker() noexcept;

    // Create a new fiber pinned to a specific worker (affinity).
    // worker_id: 0..num_workers-1. The fiber will always run on
    // that worker, even after yield/wakeup (cache-aware scheduling).
    Fiber* spawn_with_affinity(Fiber::Func func, int worker_id,
                               size_t stack_size = 2uz * ::aura::scale::kOneK *
                                                   ::aura::scale::kOneK,
                               bool auto_retire = false);

    // Run the event loop until all fibers are done.
    // This is called on the main thread (IO thread).
    void run();

    // Stop all workers and the event loop
    void stop();

    // Issue #5444: wake a blocked IO loop so its next iteration recomputes
    // the epoll timeout. A timed park armed while run() is already inside
    // epoll_wait is invisible to the timeout computed before it existed, so
    // the sleeper waited for the idle tick instead of its deadline. The kick
    // rides the offload-completion eventfd the loop already polls; draining
    // it on an empty queue is a no-op. Any thread.
    void wake_io_loop() noexcept;

    // Issue #5449: publish a timed-park deadline into the ordered deadline
    // queue (min-heap) the IO loop consumes. Called by
    // Fiber::set_park_deadline_ms on a worker; kicks an IO loop that is
    // already inside epoll_wait so it recomputes its timeout. Any thread.
    void note_park_deadline(Fiber* fiber, std::uint64_t deadline_ns,
                            std::uint64_t generation) noexcept;

    // Issue #5716 / #5702: Park the current fiber on the scheduler's epoll
    // instance until `fd` matches `epoll_events` (EPOLLIN / EPOLLOUT),
    // `timeout_ms` elapses (<0 = infinite, 0 = probe once), or `cancel_check`
    // fires. Never blocks the calling worker thread.
    [[nodiscard]] FdWaitStatus wait_fd(int fd, std::uint32_t epoll_events, int timeout_ms,
                                       FdCancelCheckFn cancel_check, void* cancel_ctx,
                                       std::uint32_t* out_revents = nullptr) noexcept;

    // Issue #5716: Unregister `fd` before ::close(fd) and wake any fiber
    // currently parked on it with EPOLLHUP|EPOLLERR.
    void unwatch_fd(int fd) noexcept;

    // Issue #4726: the idle auto-stop ("all fibers done, no spawn for ~3s →
    // self-destruct") is a SERVE-lifecycle convenience: it exists so a
    // scheduler nobody stops does not hang an embedder. A producer that OWNS
    // the scheduler for the process lifetime must disable it: the orch
    // primitives keep one process-wide Scheduler in a static holder and
    // never recreate it, so a self-destruct stops the workers while the owner
    // keeps handing them work — every later spawn is enqueued into a stopped
    // worker, its body never runs, and scope-join-all / fiber:join time out
    // (the #4726 face: after an idle gap all waiters stay unwoken and the
    // join reports timeout). Default stays ENABLED (serve + tests unchanged).
    void set_idle_auto_stop(bool on) noexcept {
        idle_auto_stop_.store(on, std::memory_order_release);
    }
    [[nodiscard]] bool idle_auto_stop() const noexcept {
        return idle_auto_stop_.load(std::memory_order_acquire);
    }

    // Issue #4756: decide the #3586 / #3476 / #3950 start gates on the
    // CALLER's thread, once per Scheduler. run() calls this first, so a
    // plain run() is unchanged; a host that starts the pool on another
    // thread (the process-lifetime orch scheduler holder) calls it before
    // it starts that thread. Reading the gate inside the new thread made
    // the decision race the caller's own face transition: a member that
    // armed production, spawned (which lazily starts the holder) and then
    // restored the dev face in the same block aborted with the #3586 FATAL
    // on a start that was armed when it was requested. The refusal itself
    // is unchanged — an unarmed multi-worker start still aborts.
    void evaluate_start_gate();

    // ── Event management ────────────────────────────
    // Register a fiber's eventfd with the epoll instance.
    // Called during fiber spawn or session setup.
    // Thread-safe.
    void register_event_fiber(int eventfd, Fiber* fiber);

    // Remove a fiber from the event map.
    // Called by worker when fiber is Done.
    // Thread-safe.
    void unregister_fiber(int eventfd);

    // ── Issue #5727: fd readiness park ───────────────
    // Park the calling fiber until the fd is readable or the deadline
    // passes. The fd is registered in the scheduler's epoll set
    // (level-triggered), so the worker thread stays free for other fibers.
    // Returns:
    //   1  readable
    //   0  deadline expired (or the fiber was cancelled)
    //  -1  error / registration failed
    // timeout_ms < 0 waits without a deadline. A host-thread caller (no
    // scheduler fiber) or a live mutation boundary falls back to one
    // blocking poll of the same budget, preserving the old shape.
    int await_fd_readable(int fd, int timeout_ms);

    // ── Callbacks for workers ───────────────────────
    // Notify scheduler that a fiber is done.
    // Thread-safe.
    void on_fiber_done(Fiber* fiber);

    // Check if there are any fibers in Waiting state (on epoll).
    // Issue #5538: O(1) atomic, not a walk of wait_map_.
    bool has_waiting_fibers() const;

    // Issue #5538: park commit / the enqueue that resumes it.
    void note_fiber_waiting(Fiber* fiber) noexcept;
    void note_fiber_runnable(Fiber* fiber) noexcept;
    // Issue #6180: stale-park watchdog observability. The IO loop
    // periodically probes parked fibers whose deadline elapsed, whose fd
    // is ready, or whose eventfd has a pending wake; this recovers any
    // lost wake instead of stranding the fiber forever.
    [[nodiscard]] std::uint64_t stale_park_recovered_total() const noexcept {
        return stale_park_recovered_total_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t stale_park_probe_total() const noexcept {
        return stale_park_probe_total_.load(std::memory_order_relaxed);
    }
    // Issue #6180 test doors: drop a fiber's deadline heap entry (keeping
    // the fiber's own generation, so only the watchdog can wake it) and
    // deregister a fiber eventfd from epoll (so only the watchdog probe
    // can recover its pending wake).
    void forget_park_deadline_for_test(Fiber* fiber) noexcept { forget_park_deadline(fiber); }
    bool disarm_event_fiber_for_test(Fiber* fiber) noexcept;
    // EPOLLIN|EPOLLONESHOT. Re-armed on every Waiting park so a write that
    // arrived while the fiber was queued is delivered once, without the
    // level-triggered epoll spin.
    void arm_waiting_fiber(Fiber* fiber) noexcept;

    // ── Issue #4854: retire a settled Done fiber ───────────────────
    // owned_fibers_ is the lifetime registry (#3905): a completed fiber
    // stays owned until ~Scheduler so a Reclaimed-pending AgentHandle can
    // still answer by name. Once the handle has settled (Done-path
    // cleanup ran, no must_wait/deferred flags, mailbox detached), nothing
    // can reach the Fiber* again — it is unreachable from the name table,
    // the scope handles_, wait_map_ (erased in on_fiber_done), joiner_map_
    // (erased there too) and every worker registry. The object (plus its
    // heap bookkeeping) is then pure retention: a long-running orch host
    // paid sizeof(Fiber) + helpers per spawn-agent / scope-spawn forever.
    // This drops it (null vector slot + owned_fiber_set_ erase) outside
    // the OwnedFibers lock so ~Fiber may close a mailbox under Level::Mailbox.
    // Returns true when the fiber was owned, Done, unattached and retired.
    // Live / Reclaimed-pending / attached fibers are refused (no early free).
    [[nodiscard]] bool retire_done_fiber(Fiber* fiber) noexcept;

    // Issue #4854: number of Done fibers retired early (observability).
    [[nodiscard]] std::uint64_t fibers_retired_total() const noexcept {
        return fibers_retired_total_.load(std::memory_order_relaxed);
    }

    // Issue #4854 safety: the long-lived --serve-async scheduler can still
    // name a Done fiber from its session/handoff machinery and the
    // process-wide TW root registry; early retirement there produced a
    // load-dependent SIGSEGV in the #4706 two-fiber-yield program. Serve
    // turns retirement off for its own scheduler; --load/orch hosts keep it.
    void set_retire_done_fibers_disabled(bool disabled) noexcept {
        retire_done_fibers_disabled_.store(disabled, std::memory_order_release);
    }

    // Issue #4854: drain the deferred-retire queue. retire_done_fiber can
    // run while the worker is still finishing on_fiber_done (the joiner is
    // woken before release_done_resources runs). Such a fiber is queued
    // and destroyed here once done_resources_released() is true. Runs from
    // the IO-loop tick; zero cost when nothing is queued.
    std::size_t maybe_retire_pending_done_fibers() noexcept;

    // Issue #119: proper-blocking fiber:join API. The
    // joiner fiber is registered against the target fiber's
    // id. When the target completes (on_fiber_done), all
    // registered joiners are woken by writing to their eventfds.
    //
    // The joiner calls this from inside its own fiber (it has
    // a current Fiber*). The target may or may not exist yet
    // (a fiber ID is just an int64_t; the lookup goes through
    // `fiber_by_id`). If the target is already done, the
    // joiner is NOT registered — the caller checks via
    // `fiber_by_id(id)->is_done()` before calling add_joiner.
    //
    // Returns true on success, false if the target fiber
    // cannot be found (caller should treat that as a join
    // failure).
    bool add_joiner(std::uint64_t target_fiber_id, Fiber* joiner);

    // Issue #119: remove a previously-registered joiner. Called
    // by the joiner after it wakes up (regardless of whether
    // the target completed or the join timed out), to clean
    // up the map. Idempotent: removing a joiner that wasn't
    // registered is a no-op.
    void remove_joiner(std::uint64_t target_fiber_id, Fiber* joiner);

    // Issue #6003: every mark_reclaimed path drops the fiber's joiner_map_
    // entry and wakes its registered joiners once. A reclaimed fiber never
    // reaches on_fiber_done, so leaving raw Fiber* entries there leaks the
    // map and can later write a retired joiner's eventfd. Idempotent.
    void detach_reclaimed_joiners(Fiber* fiber);
    // Issue #6002/#6003 test door: count of live joiner_map_ entries.
    [[nodiscard]] std::size_t joiner_map_size_for_test() const {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            joiner_map_mutex_, ::aura::compiler::lock_order::Level::Joiner);
        std::size_t n = 0;
        for (const auto& kv : joiner_map_)
            n += kv.second.size();
        return n;
    }

    // Timed-park expiry test doors: expire deadlines at now_ns and report
    // how many armed entries remain in the heap.
    std::size_t take_expired_park_deadlines_for_test(std::uint64_t now_ns) {
        return take_expired_park_deadlines(now_ns).size();
    }
    [[nodiscard]] std::size_t park_deadline_heap_size_for_test() const {
        std::lock_guard<std::mutex> lock(park_deadlines_mutex_);
        return park_deadlines_.size();
    }

    // Issue #119: lookup a Fiber* by its ID. Returns nullptr
    // if no such fiber exists (either the fiber has been
    // destroyed, or the id was never valid). Used by the
    // evaluator's fiber:join to check if the target is
    // already done before registering as a joiner.
    Fiber* fiber_by_id(std::uint64_t fiber_id) const;

    // Issue #4883: offload completion channel. Pool threads publish a
    // completion after Ticket::status; the IO thread validates fiber_id and
    // wait_gen and re-queues only the matching park. A stale completion
    // (reaped fiber or an older wait) is dropped and counted.
    // Issue #5514: ~0ull = wake the fiber regardless of its current wait
    // generation. Offload waiters re-check their ticket after every wake, so
    // a cross-ticket / stale-generation wake is a harmless spurious wake,
    // whereas dropping it hung the requester forever.
    static constexpr std::uint64_t kOffloadAnyWaitGen = ~0ull;
    void post_offload_completion(std::uint64_t fiber_id, std::uint64_t wait_gen);
    [[nodiscard]] std::uint64_t offload_stale_completions() const noexcept {
        return offload_stale_completions_.load(std::memory_order_relaxed);
    }

    // ── Issue #2227 / #2396: hard-reclaim orphan tracking ─────────
    // The orch join path (cancel_and_drain_* / join_agent / parallel
    // Timeout residual) calls note_orphan_fiber after observing
    // !is_done() post-drain. The Scheduler holds the orphan for
    // hard_deadline_ms, then reaps it: removes from wait_map_ /
    // joiner_map_, sets the fiber's reclaimed_ flag (so the next
    // joiner sees "logically done"), wakes any registered joiners.
    // Issue #3905: do not owned_fibers_.erase a live (!is_done) body —
    // Reclaimed-pending AgentHandle / name-table keep Fiber* across
    // hard-reap. Object stays until Done / on_fiber_done / ~Scheduler.
    // Bodies that never yield still consume stack until they return —
    // documented limitation, same as the cooperative cancel protocol
    // (#2153).
    //
    // Issue #2396: production residual hard-reclaim is tick-driven.
    // Scheduler::run() (IO/epoll loop) and maybe_reap_orphans_on_tick()
    // call reap_orphans_now() on a cadence (AURA_ORPHAN_REAP_INTERVAL_MS,
    // default 50) when orphan_count() > 0. Zero cost when empty (single
    // relaxed load — does not take orphan_mutex_). Tests may call
    // maybe_reap_orphans_on_tick() or reap_orphans_now() eagerly.
    struct OrphanEntry {
        Fiber* fiber;
        std::chrono::steady_clock::time_point hard_deadline;
    };
    void note_orphan_fiber(Fiber* f, std::uint64_t hard_deadline_ms) noexcept;
    // Force-reap all orphans past their hard_deadline. Returns
    // the number of fibers actually reclaimed. Idempotent.
    std::size_t reap_orphans_now() noexcept;
    // Issue #2396: production tick entry — interval-gated reap when
    // orphan_count_cached_ > 0. Returns fibers reaped this call.
    std::size_t maybe_reap_orphans_on_tick() noexcept;
    // Issue #2396: AURA_ORPHAN_REAP_INTERVAL_MS (default 50, clamp 1..5000).
    [[nodiscard]] static std::uint64_t orphan_reap_interval_ms() noexcept;
    // Cached size (relaxed) — zero-cost empty check for tick path.
    [[nodiscard]] std::size_t orphan_count() const noexcept;
    [[nodiscard]] std::uint64_t orphans_reaped_total() const noexcept;
    // Issue #2396 observability (tick-driven path only).
    [[nodiscard]] std::uint64_t orphans_tick_reap_total() const noexcept;
    [[nodiscard]] std::uint64_t tick_orphan_mutex_acquired_total() const noexcept;

    // ── Worker management ───────────────────────────
    int num_workers() const { return num_workers_; }
    // Issue #4424: worker index whose OS thread is running the caller,
    // or -1 when the caller is not a fiber on this scheduler.
    int caller_worker_index() const noexcept;
    WorkerThread* worker(int idx);
    int next_worker_id(); // round-robin assignment

    // ── Phase 4: load-aware worker selection ─────────
    // Picks the worker with the smallest local queue.
    // Falls back to round-robin when queue sizes are unavailable.
    int next_worker_id_load_aware();

    // ── Stdin fiber ─────────────────────────────────
    void set_stdin_fiber(Fiber* f) { stdin_fiber_ = f; }
    Fiber* stdin_fiber() const { return stdin_fiber_; }

    // ── GC support (P2) ─────────────────────────────
    // Access the GC collector (may be null if not initialized).
    GCCollector* gc_collector() const { return gc_collector_.get(); }

    // Request all workers reach safepoint for GC.
    // Returns number of workers that acknowledged.
    int request_gc_safepoint();

    // Wait for all workers to reach safepoint.
    // Returns true if all workers arrived within timeout_ms.
    bool wait_for_safepoint(int timeout_ms = ::aura::scale::kHundred);

    // Resume all workers after GC completes.
    void resume_from_gc();

    // Accessors
    int epoll_fd() const { return epoll_fd_; }

    // ── Metrics access ──────────────────────────────
    metrics::GlobalMetrics& metrics() { return metrics_; }
    const metrics::GlobalMetrics& metrics() const { return metrics_; }
    std::string metrics_json() const { return metrics_.to_json(); }
    void enable_metrics(bool on = true) { metrics_on_ = on; }
    bool metrics_enabled() const { return metrics_on_; }

    // Issue #1443 AC3 follow-up + #1445 AC6: scheduler hook for long-mutation.
    // Called from MutationBoundaryGuard dtor when an outermost Guard exits
    // with hold duration > long_mutation_threshold_us. Default impl bumps
    // starvation_mitigated_count (AdaptiveStealStats) so waiters can be
    // priority-boosted. fiber_id is the outermost fiber; duration_us is the
    // hold duration in microseconds.
    void on_long_mutation_held(std::uint64_t fiber_id, std::uint64_t duration_us);

    // Issue #2782: AgentScope lifetime observers (opaque cookies — no
    // reverse dep on orch/). Register so ~Scheduler can invalidate
    // borrowed Scheduler* holders BEFORE owned fibers are destroyed
    // (avoids UAF on sched_ / Fiber* after session-boundary mis-order).
    // Cookie + fn are identity for unregister; fn(cookie) is invoked
    // once from ~Scheduler (before owned_fibers_.clear). Not a global
    // agent registry — per-Scheduler observer list only.
    using ScopeLifetimeFn = void (*)(void* cookie) noexcept;
    void register_agent_scope_observer(void* cookie, ScopeLifetimeFn fn) noexcept;
    void unregister_agent_scope_observer(void* cookie) noexcept;

    // Issue #4004: HandoffToken / import-proxy lifetime edge. Export copies
    // this shared flag; ~Scheduler stores false before owned_fibers_.clear
    // so join_via_handoff does not deref a destroyed Fiber*.
    [[nodiscard]] std::shared_ptr<std::atomic<bool>> handoff_source_live() const noexcept {
        return handoff_source_live_;
    }

private:
    int num_workers_;
    std::vector<std::unique_ptr<WorkerThread>> workers_;
    std::atomic<int> next_worker_{0}; // round-robin counter

    // IO thread resources
    int epoll_fd_ = -1;
    // Issue #5538: fibers whose worker has committed a Waiting park and
    // that have not been enqueued or finished since.
    std::atomic<std::uint64_t> waiting_count_{0};
    int stdin_fd_ = -1;

    // Issue #4883: one completion eventfd for the whole scheduler, plus an
    // MPSC queue of {fiber_id, wait_gen}. The pool never touches a Fiber*.
    struct OffloadCompletion {
        std::uint64_t fiber_id = 0;
        std::uint64_t wait_gen = 0;
    };
    int offload_completion_fd_ = -1;
    int offload_completion_token_ = 0; // epoll data.ptr sentinel
    mutable std::mutex offload_completion_mutex_;
    std::vector<OffloadCompletion> offload_completions_;
    std::atomic<std::uint64_t> offload_stale_completions_{0};
    void drain_offload_completions() noexcept;

    // eventfd → Fiber mapping (protected by mutex)
    std::unordered_map<int, Fiber*> wait_map_;
    mutable std::mutex wait_map_mutex_;

    // Issue #5716 / #5702 / #5727: Non-blocking IO fd watcher table (supports
    // concurrent reader + writer fibers on the same full-duplex socket).
    // fd_wait_mutex_ is an internal leaf lock (taken alone, no audited lock
    // acquired under it); per #5950 it stays out of the per-fiber rank table,
    // so a stale SocketWait depth after a fiber park never surfaces as a
    // phantom held rank in GC/worker slices.
    struct FdWaitEntry {
        Fiber* fiber = nullptr;
        std::atomic<std::uint32_t> revents{0};
        std::atomic<bool> active{true};
    };
    struct FdWaitSlot {
        std::shared_ptr<FdWaitEntry> reader;
        std::shared_ptr<FdWaitEntry> writer;
        std::uint32_t gen = 0;
        bool in_epoll = false;
    };
    static constexpr std::uint64_t kEpollFdTagBit = std::uint64_t{1} << 63;
    std::unordered_map<int, FdWaitSlot> fd_wait_map_;
    mutable std::mutex fd_wait_mutex_;
    std::atomic<std::uint32_t> fd_wait_gen_{1};
    void handle_fd_epoll_event(int fd, std::uint32_t gen, std::uint32_t ev) noexcept;
    // Returns true when this call handed the fiber to a worker queue.
    bool enqueue_fiber_from_io(Fiber* fiber) noexcept;
    // Issue #6180: periodic lost-wake recovery on the IO thread.
    void recover_stale_parks(std::uint64_t now_ns) noexcept;
    static constexpr std::uint64_t kStaleParkWatchdogIntervalNs = 250'000'000ULL;
    static constexpr std::uint64_t kStaleParkThresholdNs = 100'000'000ULL;
    std::atomic<std::uint64_t> stale_park_recovered_total_{0};
    std::atomic<std::uint64_t> stale_park_probe_total_{0};
    std::uint64_t last_stale_park_log_ns_ = 0;

    // Issue #6317: low-frequency idle-GC trigger (fires at most once per idle window).
    void note_scheduler_activity() noexcept;
    void maybe_run_idle_gc(std::uint64_t now_ns) noexcept;
    std::atomic<std::uint64_t> last_activity_ns_{0};
    std::atomic<bool> idle_gc_done_{true};
    std::uint64_t last_idle_gc_check_ns_ = 0;

    // Issue #63723: helper to check if a Fiber* is still
    // owned by owned_fibers_ (source of truth for live
    // fibers). Used by Scheduler::run's event-dispatch to
    // skip stale events whose Fiber* has been corrupted or
    // whose atomic load would SIGSEGV (the underlying
    // corruption that produces these stale entries is a
    // separate root-cause investigation; this is a minimal
    // defensive guard).
    // Thread-safety (#63723 follow-up, orch batch rc=139 family):
    // owned_fibers_ is mutated ONLY under owned_fibers_mutex_ - spawn()
    // push_back (scheduler.cpp) and ~Scheduler clear. Callers here run on
    // worker threads (WorkerThread::run - has_waiting_fibers) and on the
    // IO thread event dispatch, but the scan used to run WITHOUT the
    // mutex. A concurrent spawn push_back reallocation then freed the
    // vector storage mid-iteration, and the f.get() load read a unique_ptr
    // out of freed memory - the intermittent SIGSEGV seen as
    // WorkerThread::run / has_waiting_fibers / unique_ptr element get
    // (documented leftover-scheduler-fiber UAF family). Take the lock:
    // the three call sites order WaitMap(8) -> OwnedFibers(10) ascending
    // (has_waiting_fibers and the stdin-broadcast dispatch) or take
    // OwnedFibers alone (the fiber-eventfd dispatch), and no path acquires
    // WaitMap/Joiner while OwnedFibers is held. on_fiber_done /
    // reap_orphans_now only reach Joiner(9) and never take OwnedFibers,
    // so there is no inversion.
    bool owned_fibers_end_contains(const Fiber* fiber) const {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        // Issue #4443: membership is the set, not a scan of every
        // historical Fiber header. The vector still owns the objects.
        return owned_fiber_set_.find(fiber) != owned_fiber_set_.end();
    }

    // Issue #119: joiner map — target fiber ID → set of joiner
    // fibers. When a target fiber completes, all its joiners
    // are woken via their eventfds (one write per joiner; the
    // scheduler writes to each joiner's eventfd, which is also
    // registered in wait_map_ for epoll).
    //
    // Stored as a map from target's uint64_t ID to a vector of
    // joiner Fiber* pointers. The vector is keyed so the same
    // joiner can join multiple targets without double-registration.
    std::unordered_map<std::uint64_t, std::vector<Fiber*>> joiner_map_;
    mutable std::mutex joiner_map_mutex_;
    // Issue #2227: hard-reclaim orphan list. Each entry is a fiber
    // that has been observed as !is_done() after the cooperative
    // drain window; the scheduler reaps it when its hard_deadline
    // elapses (drop from wait_map_ / joiner_map_, set reclaimed_
    // flag, wake joiners). Issue #3905: live bodies stay in
    // owned_fibers_ until Done / ~Scheduler. Small (one entry per
    // residual fiber); mutated only under orphan_mutex_.
    std::vector<OrphanEntry> orphan_fibers_;
    mutable std::mutex orphan_mutex_;
    std::atomic<std::uint64_t> orphans_reaped_total_{0};
    // Issue #2396: relaxed size for empty-check without taking
    // orphan_mutex_ on the production tick (AC2 zero cost when empty).
    std::atomic<std::size_t> orphan_count_cached_{0};
    std::chrono::steady_clock::time_point last_orphan_reap_tp_{};
    std::atomic<std::uint64_t> orphans_tick_reap_total_{0};
    std::atomic<std::uint64_t> tick_orphan_mutex_acquired_total_{0};

    // Stdin fiber (handles stdin line protocol in serve mode)
    Fiber* stdin_fiber_ = nullptr;

    // Runtime flag
    std::atomic<bool> running_{true};

    // Total fibers admitted via spawn/spawn_with_affinity (always-on,
    // metrics-independent). Gates the IO loop's auto-stop: an idle tick
    // only counts toward self-destruct when NO spawn happened since the
    // previous tick — a 1s epoll tick landing in the transient
    // between-iterations gap of a busy spawn loop (wait_map_ empty and
    // queues drained for a few ms) must never accumulate toward stopping
    // a working scheduler.
    std::atomic<std::uint64_t> spawns_total_{0};
    // Issue #4726: false when the owner keeps this scheduler for the process
    // lifetime (the orch static holder); the IO loop then never self-stops.
    std::atomic<bool> idle_auto_stop_{true};
    // Issue #4756: one-shot latch for evaluate_start_gate() (the #3586 /
    // #3476 / #3950 start decision). evaluate_start_gate() sets it before
    // the gates run; run() then reuses the decision instead of reading the
    // production face a second time from the worker-starting thread.
    std::atomic<bool> start_gate_evaluated_{false};
    // Issue #4004: true until ~Scheduler (store false before fiber destroy).
    std::shared_ptr<std::atomic<bool>> handoff_source_live_{
        std::make_shared<std::atomic<bool>>(true)};

    // ── Config ───────────────────────────────────────
    // Use load-aware distribution instead of round-robin
    bool use_load_aware_distribution_ = true;

    // GC collector (Phase 1-4, initialized in constructor)
    std::unique_ptr<GCCollector> gc_collector_;

    // Metrics collection
    metrics::GlobalMetrics metrics_;
    std::atomic<bool> metrics_on_{true};

    // Issue #4851: FIFO start lane worker (-1 = not chosen yet).
    std::atomic<int> fifo_lane_worker_id_{-1};

    // Issue #707: per-scheduler fiber ownership so ~Fiber returns
    // per-fiber stack storage to the bounded pool on teardown.
    std::vector<std::unique_ptr<Fiber>> owned_fibers_;
    // Issue #4443: O(1) owned_fibers_end_contains. Inserted with the
    // vector under owned_fibers_mutex_. Cleared with the swap in
    // ~Scheduler. Does not own the Fiber.
    std::unordered_map<const Fiber*, std::size_t> owned_fiber_set_;
    // Helper (caller holds owned_fibers_mutex_): O(1) swap-and-pop removal.
    std::unique_ptr<Fiber> take_owned_fiber_locked(const Fiber* fiber) noexcept;
    // Issue #4854: early-retired Done fibers (owned_fibers_ slots nulled).
    std::atomic<std::uint64_t> fibers_retired_total_{0};
    std::atomic<bool> retire_done_fibers_disabled_{false};
    // Issue #4854: Done fibers whose worker has not finished
    // release_done_resources yet. Reaped by
    // maybe_retire_pending_done_fibers on the IO tick. Mutated only under
    // owned_fibers_mutex_. Raw pointers are validated against
    // owned_fiber_set_ on drain (a duplicate / already-destroyed entry is
    // skipped).
    std::vector<Fiber*> pending_retire_fibers_;
    std::atomic<std::size_t> pending_retire_count_{0};
    // Issue #6340: grace-period retirement queue for script-spawned Done fibers.
    std::deque<std::pair<Fiber*, std::uint64_t>> auto_retire_fibers_;
    std::atomic<std::size_t> auto_retire_count_{0};
    // Issue #6229: converge Fiber destruction onto the IO thread tick outside
    // recover_stale_parks() so raw Fiber* snapshots collected in
    // recover_stale_parks() / handle_fd_epoll_event() cannot be Heap-UAF'd by
    // concurrent worker/joiner retire_done_fiber() calls.
    std::atomic<bool> io_loop_active_{false};
    std::thread::id io_thread_id_{};
    std::atomic<std::uint32_t> active_stale_park_probes_{0};
    // mutable: owned_fibers_end_contains() runs from the const
    // has_waiting_fibers() / const event-dispatch paths (#63723).
    mutable std::mutex owned_fibers_mutex_;

    // Issue #5449: timed-park deadlines in deadline order. An entry is live
    // while the fiber still owns that exact (deadline, generation) pair;
    // stale heads (early wake, re-arm, done) are discarded lazily. Queue
    // size follows the number of armed parks, never the number of owned
    // fibers, so the IO loop no longer scans owned_fibers_ per turn.
    struct ParkDeadline {
        std::uint64_t deadline_ns = 0;
        std::uint64_t generation = 0;
        Fiber* fiber = nullptr;
    };
    struct ParkDeadlineLater {
        bool operator()(const ParkDeadline& a, const ParkDeadline& b) const noexcept {
            return a.deadline_ns > b.deadline_ns;
        }
    };
    std::priority_queue<ParkDeadline, std::vector<ParkDeadline>, ParkDeadlineLater> park_deadlines_;
    // Issue #5950: leaf lock. Callers may arm a deadline from fiber:sleep
    // while an IO wait rank is live on the same worker; no path acquires
    // an audited lock while holding this one, so it stays outside the
    // global rank table (plain mutex, not AuditedMutexLock).
    mutable std::mutex park_deadlines_mutex_;
    // Nearest live armed deadline; stale heads are dropped. False when no
    // timed park is armed.
    bool next_park_deadline_ns(std::uint64_t& out) noexcept;
    // Pop every armed deadline that elapsed at now_ns and return the fibers
    // still parked Waiting on it (not done, not already enqueued).
    std::vector<Fiber*> take_expired_park_deadlines(std::uint64_t now_ns);
    // Issue #5449: drop every heap entry that names `fiber` before the Fiber
    // object is destroyed (retirement path). Lazy invalidation alone cannot
    // protect a freed Fiber from a later peek/expire dereference.
    void forget_park_deadline(Fiber* fiber) noexcept;

    // Issue #2782: AgentScope (and similar) observers notified before
    // fiber teardown so borrowed Scheduler* / Fiber* can be nulled.
    struct AgentScopeObserver {
        void* cookie = nullptr;
        ScopeLifetimeFn fn = nullptr;
    };
    std::vector<AgentScopeObserver> agent_scope_observers_;
    mutable std::mutex agent_scope_observers_mutex_;
};

// Issue #5716 / #5702: Convenience entry points for the currently running
// scheduler fiber (no-op / Error when called outside a scheduler fiber).
[[nodiscard]] FdWaitStatus scheduler_wait_fd(int fd, std::uint32_t epoll_events, int timeout_ms,
                                             FdCancelCheckFn cancel_check, void* cancel_ctx,
                                             std::uint32_t* out_revents = nullptr) noexcept;
void scheduler_unwatch_fd(int fd) noexcept;

} // namespace aura::serve

namespace aura::serve {
// ── Issue #3555: chaos soak deploy gate SLO + accessors ───
//
// kMailboxP99SLO_us: SLO ceiling for safepoint_blocked_by_long_mutation
// event latency under the chaos soak deploy gate. 50ms — any single
// event exceeding this fails the gate (conservative p99 proxy:
// max ≤ SLO ⇒ p99 ≤ SLO; documented in #3555 close comment).
inline constexpr std::int64_t kMailboxP99SLO_us = 50'000;

// safepoint_blocked_by_long_mutation_max_us_v_read: file-scope max-latency
// tracker (relaxed CAS), sibling of Fiber::safepoint_blocked_by_long_mutation
// (per-GC count). Read by the chaos soak deploy gate to enforce the p99 SLO.
std::int64_t safepoint_blocked_by_long_mutation_max_us_v_read() noexcept;

// eventfd_wake_force_safepoint_total_v_read: file-scope atomic sibling of
// Fiber::safepoint_wait_while_mutation_held (#3553). Read by the chaos
// soak deploy gate as one of the 6 hard-fail counters.
std::uint64_t eventfd_wake_force_safepoint_total_v_read() noexcept;

// record_safepoint_blocked_by_long_mutation_us: bump the max tracker.
// Called from fiber.cpp safepoint wait path (where the per-GC counter
// is also bumped, on > 1ms waits).
void record_safepoint_blocked_by_long_mutation_us(std::int64_t us) noexcept;

// -- Issue #4698: spawn a fiber whose pending body closure is pinned ---
//
// The fiber body closure is a tree-walker temporary: fiber:spawn drops it
// when the spawn returns, so nothing roots it. The tree-walker reclaim
// (Evaluator::maybe_reclaim_tw_unreachable - the #4459 / #4474 safepoint)
// can then erase it before the worker thread applies it: apply_closure
// returns nullopt, the body never runs and fiber:join returns void
// (silent result loss - 7 of 8 spawned fibers lost their results under
// aura --serve-async).
//
// This helper pins the pending body through the evaluator's own
// pinned-closure watermark (the same mechanism the CLI thread backend
// uses since #4697):
//
//   * the pin is taken BEFORE the fiber exists - the scheduler may run
//     the body on a worker concurrently, so the pin has to be in place
//     first, and
//   * the pin is released once the body has been applied - the closure is
//     not needed after that.
//
// evaluator: the session Evaluator that owns the pending body closure
// (nullptr disables the pin). body: the fiber body. worker_id: the
// worker affinity. Returns the new fiber id, or 0 when the fiber was not
// created.
std::int64_t spawn_with_pinned_body(Scheduler& sched, void* evaluator, Fiber::Func body,
                                    int worker_id, size_t stack_size = Fiber::default_stack_size(),
                                    bool auto_retire = false);

} // namespace aura::serve

#endif // AURA_SERVE_SCHEDULER_H
