#include "core/scale_constants.hh"
// serve/scheduler.cpp — Multi-threaded fiber scheduler
#include "core/runtime_config.hh"
#include "scheduler.h"
#include "core/allocator_reclaim.hh"
#include "core/region_heap.hh"

extern "C" bool aura_gc_scheduler_idle_reclaim() noexcept __attribute__((weak));
#include "gc_coordinator.h"
#include "aura_platform.h"
#include "core/gc_hooks.h"
#include "core/resource_quota.hh"
#include "compiler/lock_order_audit.h"  // Issue #2354: rank audit
#include "runtime_production_abi.h"     // Issue #3476: Ready weld
#include "steal_safety.h"               // Issue #3950: Ready residual-zero
#include "observability/aura_probes.hh" // Issue #5409: USDT fiber__spawn
#include <cstring>
#include <poll.h>
#include <unistd.h>
#include "core/ownership.hh" // Issue #4936: NoCopy

extern "C" int aura_production_defaults_active_probe() noexcept;

import std;
#if AURA_HAVE_EPOLL
#include <sys/epoll.h>
#endif
#if AURA_HAVE_EVENTFD
#include <sys/eventfd.h>
#endif

namespace aura::serve {

extern "C" void aura_scheduler_init_record_ok();
extern "C" void aura_scheduler_init_record_err();

// Issue #1633: C ABI from aura_jit_bridge — Guard dtor invokes this when
// hold > long_mutation_threshold_us. Wire to g_scheduler->on_long_mutation_held.
extern "C" void aura_set_long_mutation_scheduler_hook(void (*fn)(std::uint64_t fiber_id,
                                                                 std::uint64_t duration_us));

// Issue #1641: weak C trampoline (strong def in evaluator_fiber_mutation.cpp).
extern "C" void aura_evaluator_bump_starvation_mitigated_for_boundary() __attribute__((weak));

// Issue #4299: weak C mirror for the agents_active one-shot release on the
// abandoned body's Done/reap edge (strong def in
// evaluator_fiber_mutation.cpp). Reuses OrchModuleStats.agents_active — no
// new field, no new query key.
extern "C" void aura_orch_release_agents_active_once() __attribute__((weak));

// Issue #4299: consume a transferred agents_active one-shot exactly once at
// the fiber Done/reap edge. The live-abandon writer dropped the AgentHandle
// (and its agents_active_held flag) while the body was still live, so the
// Fiber carries the one-shot. A body that exits before the hard deadline is
// consumed here (on_fiber_done); one that never yields is consumed in
// reap_orphans_now. Exchange-clear makes the pair idempotent (no double drop).
static void consume_agents_active_oneshot(Fiber* f) noexcept {
    if (!f)
        return;
    if (!f->consume_agents_active_oneshot_transferred())
        return;
    if (aura_orch_release_agents_active_once)
        aura_orch_release_agents_active_once();
}

static void long_mutation_hook_trampoline(std::uint64_t fiber_id,
                                          std::uint64_t duration_us) noexcept {
    if (g_scheduler != nullptr)
        g_scheduler->on_long_mutation_held(fiber_id, duration_us);
}

// Issue #3553: file-scope atomic sibling of safepoint_wait_while_mutation_held
// (fiber.h). Bumped in eventfd / IO-thread wake path when the waking Fiber is
// deferred to next cooperative edge because some other Fiber holds an
// outermost MutationBoundaryGuard (g_process_mutation_boundary_held_count > 0).
// Soft / Off path: zero-cost (single atomic load + branch in wake handler).
// NOT inserted in metrics middle — file-scope atomic, sibling family.
static std::atomic<std::uint64_t> g_eventfd_wake_force_safepoint_total{0};

// Issue #3555: file-scope max-latency tracker for the
// safepoint_blocked_by_long_mutation counter (relaxed CAS — p99 SLO
// proxy: max ≤ kMailboxP99SLO_us ⇒ p99 ≤ kMailboxP99SLO_us). Bumped
// from fiber.cpp safepoint wait path on > 1ms waits (same condition
// as the per-GC counter).
static std::atomic<std::int64_t> g_safepoint_blocked_by_long_mutation_max_us{0};

// Issue #3555: accessor for the file-scope max-latency tracker.
std::int64_t safepoint_blocked_by_long_mutation_max_us_v_read() noexcept {
    return g_safepoint_blocked_by_long_mutation_max_us.load(std::memory_order_relaxed);
}

// Issue #3555: accessor for the #3553 file-scope atomic sibling of
// safepoint_wait_while_mutation_held (fiber.h member).
std::uint64_t eventfd_wake_force_safepoint_total_v_read() noexcept {
    return g_eventfd_wake_force_safepoint_total.load(std::memory_order_relaxed);
}

// Issue #3555: bump the max tracker (relaxed CAS loop). Called from
// fiber.cpp safepoint wait path on > 1ms holds (same gate as the
// per-GC safepoint_blocked_by_long_mutation counter).
void record_safepoint_blocked_by_long_mutation_us(std::int64_t us) noexcept {
    if (us <= 0)
        return;
    auto cur = g_safepoint_blocked_by_long_mutation_max_us.load(std::memory_order_relaxed);
    while (us > cur) {
        if (g_safepoint_blocked_by_long_mutation_max_us.compare_exchange_weak(
                cur, us, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }
}

// ── Constructor ───────────────────────────────────────

Scheduler::Scheduler(int num_workers) {
    // Initialize metrics
    metrics_on_ = true;
    // Default: hardware concurrency, capped at reasonable range
    if (num_workers <= 0) {
        num_workers = static_cast<int>(std::thread::hardware_concurrency());
        if (num_workers < 2)
            num_workers = 2;
        if (num_workers > ::aura::scale::kBits16)
            num_workers = ::aura::scale::kBits16;
    }
    num_workers_ = num_workers;

    // Create epoll instance
#if AURA_HAVE_EPOLL
    epoll_fd_ = ::epoll_create1(0);
    if (epoll_fd_ == -1) {
        aura_scheduler_init_record_err();
        throw std::system_error(errno, std::generic_category(), "scheduler epoll_create");
    }

    // Register stdin (fd 0) with edge-triggered mode so the IO
    // thread can wake when input arrives (REPL / serve-async mode).
    // This is best-effort: in test environments stdin may be a
    // socket or a redirected file descriptor that the kernel
    // refuses to add to epoll with EPERM. We log and continue
    // rather than abort the scheduler — tests that don't drive
    // stdin don't care, and crashing here made the test_concurrent
    // binary flaky in CI sandboxes (Issue #115 follow-up).
    stdin_fd_ = STDIN_FILENO;
    struct epoll_event ee;
    ee.events = EPOLLIN | EPOLLET;
    ee.data.ptr = nullptr; // nullptr = stdin event
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, stdin_fd_, &ee) == -1) {
        std::fprintf(stderr,
                     "scheduler: stdin not epollable (errno=%d: %s); "
                     "REPL/serve-async stdin handling disabled for this scheduler\n",
                     errno, std::strerror(errno));
        stdin_fd_ = -1; // mark as not registered
    }
#else
    // macOS: no epoll. serve-async is disabled; the scheduler can
    // still be constructed (workers spin up) but run() is a no-op.
    epoll_fd_ = -1;
    stdin_fd_ = -1;
#endif

#if AURA_HAVE_EPOLL
    // Issue #4883: one completion eventfd for all offload jobs. The pool
    // writes only this fd (never a Fiber's fd); the IO thread drains the
    // MPSC queue and validates each {fiber_id, wait_gen} before resuming.
    offload_completion_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (offload_completion_fd_ >= 0) {
        struct epoll_event ce;
        ce.events = EPOLLIN;
        ce.data.ptr = &offload_completion_token_;
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, offload_completion_fd_, &ce) == -1) {
            std::fprintf(stderr, "scheduler: offload completion eventfd registration failed: %s\n",
                         std::strerror(errno));
            ::close(offload_completion_fd_);
            offload_completion_fd_ = -1;
        }
    } else {
        std::fprintf(stderr, "scheduler: offload completion eventfd failed: %s\n",
                     std::strerror(errno));
    }
#endif

    // Also register the scheduler's own wakeup eventfd for fast shutdown
    // (self-wake from stop())

    // Create workers
    workers_.reserve(num_workers_);
    for (int i = 0; i < num_workers_; ++i) {
        auto w = std::make_unique<WorkerThread>(i, this);
        workers_.push_back(std::move(w));
    }

    // Size metrics to match workers
    metrics_.resize_workers(static_cast<size_t>(num_workers_));

    // Initialize GC collector
    gc_collector_ = std::make_unique<GCCollector>(this);

    // Issue #810: successful init path (AuraResult-style ok counter).
    aura_scheduler_init_record_ok();
}

// Issue #4041: one Fibers release, same tenant key as spawn.
// Tenant 0 / per-tenant off decrements only the process counter.
// Do not also notify_fiber_done on the reap path (that double-releases).
static void release_owned_fiber_quota(const Fiber* fiber) noexcept {
    if (!fiber)
        return;
    aura::core::resource_quota::process_resource_quota().release(
        aura::core::resource_quota::Dimension::Fibers, 1, fiber->quota_tenant_id());
}

// ── Destructor ───────────────────────────────────────

Scheduler::~Scheduler() {
    stop();
    for (auto& w : workers_) {
        w->join();
    }
    workers_.clear();
    // Issue #4004: flip handoff source-live before observers / fiber
    // destroy so join_via_handoff pollers return Invalid without deref.
    if (handoff_source_live_)
        handoff_source_live_->store(false, std::memory_order_release);
    // Issue #2782: invalidate AgentScope (etc.) observers BEFORE fibers
    // are destroyed so holders can null Scheduler* + Fiber* and avoid UAF
    // on session-boundary mis-order (Scheduler dtor before scope dtor).
    {
        std::vector<AgentScopeObserver> observers;
        {
            std::scoped_lock<std::mutex> lock(agent_scope_observers_mutex_);
            observers.swap(agent_scope_observers_);
        }
        for (const auto& o : observers) {
            if (o.fn && o.cookie)
                o.fn(o.cookie);
        }
    }
    // Issue #707: destroy owned fibers so per-fiber stack vectors
    // return to the bounded pool instead of leaking until process exit.
    // Issue #4041: workers are already joined. A fiber that never reached
    // on_fiber_done (yielded body, stack Scheduler destroyed before the
    // orphan hard deadline — parallel_intend timeout) still holds a Fibers
    // reservation. Release that once. Done fibers were released in
    // on_fiber_done; reaped fibers were released in reap_orphans_now.
    // Issue #4442: a spawn body keeps the last MultiFiberMailbox in func_.
    // ~Fiber then close() acquires Level::Mailbox. That must not run while
    // OwnedFibers is held (Hard lock-order canary). Under the lock only
    // consume quota and the agents_active one-shot, then swap the vector
    // out. Destructors run after the lock drops.
    std::vector<std::unique_ptr<Fiber>> dying_fibers;
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        for (auto& owned : owned_fibers_) {
            Fiber* f = owned.get();
            if (!f || f->is_done() || f->is_reclaimed())
                continue;
            // Issue #4334 (Chain A): consume a transferred agents_active
            // one-shot before the Fiber storage dies. #4326 moves the
            // gauge off a live-Reclaimed ~AgentHandle onto the Fiber;
            // without this dtor consume the flag is never read when the
            // Scheduler dies before the orphan hard deadline and
            // agents_active stays elevated for the process lifetime.
            // Exchange-clear keeps it idempotent against a concurrent or
            // earlier reap (no double drop).
            consume_agents_active_oneshot(f);
            release_owned_fiber_quota(f);
        }
        dying_fibers.swap(owned_fibers_);
        owned_fiber_set_.clear();
        // Issue #4854: pending raw pointers die with the owned vector.
        pending_retire_fibers_.clear();
        pending_retire_count_.store(0, std::memory_order_release);
        auto_retire_fibers_.clear();
        auto_retire_count_.store(0, std::memory_order_release);
    }
    dying_fibers.clear();
    if (offload_completion_fd_ >= 0) {
        ::close(offload_completion_fd_);
        offload_completion_fd_ = -1;
    }
    if (epoll_fd_ >= 0)
        ::close(epoll_fd_);
}

void Scheduler::register_agent_scope_observer(void* cookie,
                                              Scheduler::ScopeLifetimeFn fn) noexcept {
    if (!cookie || !fn)
        return;
    std::scoped_lock<std::mutex> lock(agent_scope_observers_mutex_);
    // Replace if already registered (idempotent re-bind).
    for (auto& o : agent_scope_observers_) {
        if (o.cookie == cookie) {
            o.fn = fn;
            return;
        }
    }
    agent_scope_observers_.push_back(AgentScopeObserver{cookie, fn});
}

void Scheduler::unregister_agent_scope_observer(void* cookie) noexcept {
    if (!cookie)
        return;
    std::scoped_lock<std::mutex> lock(agent_scope_observers_mutex_);
    agent_scope_observers_.erase(
        std::remove_if(agent_scope_observers_.begin(), agent_scope_observers_.end(),
                       [cookie](const AgentScopeObserver& o) { return o.cookie == cookie; }),
        agent_scope_observers_.end());
}

// ── spawn — create a new fiber ────────────────────────
// Creates the fiber and assigns it to a worker (round-robin).

// Issue #4851: pick (once) the worker that owns the FIFO start lane.
int Scheduler::fifo_lane_worker() noexcept {
    const int lane = fifo_lane_worker_id_.load(std::memory_order_acquire);
    if (lane >= 0)
        return std::min(lane, static_cast<int>(workers_.size()) - 1);
    int expected = -1;
    const int candidate = next_worker_id();
    if (fifo_lane_worker_id_.compare_exchange_strong(expected, candidate, std::memory_order_acq_rel,
                                                     std::memory_order_acquire))
        return candidate;
    return std::min(expected, static_cast<int>(workers_.size()) - 1);
}

void Scheduler::note_scheduler_activity() noexcept {
    const auto now_ns =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    last_activity_ns_.store(now_ns, std::memory_order_relaxed);
    idle_gc_done_.store(false, std::memory_order_relaxed);
}

void Scheduler::maybe_run_idle_gc(std::uint64_t now_ns) noexcept {
    static constexpr std::uint64_t kCheckIntervalNs = 1'000'000'000ULL;
    if (now_ns < last_idle_gc_check_ns_ + kCheckIntervalNs)
        return;
    last_idle_gc_check_ns_ = now_ns;
    if (idle_gc_done_.load(std::memory_order_relaxed))
        return;
    static const std::uint64_t kIdleThresholdNs = []() -> std::uint64_t {
        std::uint64_t ms = 6000ULL;
        if (const char* env_ms = std::getenv("AURA_IDLE_GC_MS")) {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(env_ms, &end, 10);
            if (end != env_ms && *end == '\0')
                ms = static_cast<std::uint64_t>(parsed);
        }
        return ms * 1'000'000ULL;
    }();
    if (kIdleThresholdNs == 0)
        return;
    const std::uint64_t last_act = last_activity_ns_.load(std::memory_order_relaxed);
    if (last_act == 0 || now_ns <= last_act || (now_ns - last_act) < kIdleThresholdNs)
        return;
    // Issue #6317: do not gate on RegionHeap committed/live ratio before GC
    // runs — dead objects from a completed burst still count toward live_bytes
    // until swept, and glibc/PairSlab pages also need forced idle reclaim.
    // idle_gc_done_ guarantees this runs at most once per idle window.
    if (!idle_gc_done_.exchange(true, std::memory_order_acq_rel)) {
        if (aura_gc_scheduler_idle_reclaim) {
            (void)aura_gc_scheduler_idle_reclaim();
        } else {
            (void)aura::region_heap::global_heap().scavenge_free_regions(/*force_all=*/true);
            aura::memory::reclaim_allocator_pages_force();
        }
    }
}

Fiber* Scheduler::spawn(Fiber::Func func, size_t stack_size, bool fifo_start) {
    note_scheduler_activity();
    ::aura::observability::SdtFiberSpawn sdt_spawn;
    // Issue #1579 / #1618: process-wide fiber quota via ResourceQuotaManager
    // before spawn (misbehaving agent isolation). Returns nullptr when
    // fibers dimension is exceeded. Paired release in on_fiber_done.
    // Typed ResourceQuotaExceeded at orch callers (not PanicCheckpoint).
    using aura::core::resource_quota::Dimension;
    using aura::core::resource_quota::process_resource_quota;
    using aura::core::resource_quota::process_resource_quota_manager;
    // Issue #3049: key fiber reserve by admission tenant when per-tenant
    // quota is armed (TLS or parent fiber principal). tenant=0 keeps the
    // process-global path (AC3).
    auto spawn_tenant = aura::core::resource_quota::current_quota_tenant();
    if (spawn_tenant == 0 && g_current_fiber)
        spawn_tenant = g_current_fiber->assigned_tenant_id();
    if (auto err = process_resource_quota_manager().check_and_consume_fiber(spawn_tenant)) {
        (void)err;
        // Issue #1600: orchestration spawn reject metrics (typed error at caller).
        process_resource_quota().fiber_spawn_rejected_total.fetch_add(1, std::memory_order_relaxed);
        process_resource_quota().orchestration_quota_exceeded_total.fetch_add(
            1, std::memory_order_relaxed);
        return nullptr;
    }

    auto fb = std::make_unique<Fiber>(std::move(func), stack_size);
    auto* ptr = fb.get();
    ptr->set_quota_tenant_id(spawn_tenant);

    // Issue #2227: owner Scheduler back-pointer so the orch join path
    // can register hard-reclaim orphans without a global FiberId → Scheduler
    // lookup. Set before any registration so a concurrent note_orphan
    // call from a join path sees a non-null owner_sched().
    ptr->set_owner_sched(this);

    // Issue #5538: do not register the eventfd here. A fiber that runs to
    // completion never waits, so it pays no eventfd and no epoll_ctl. The
    // worker arms EPOLLIN|EPOLLONESHOT when it commits a Waiting park.

    // Store fiber for lifetime management (Issue #707: per-scheduler).
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        owned_fiber_set_.emplace(ptr, owned_fibers_.size());
        owned_fibers_.push_back(std::move(fb));
    }

    // Assign to a worker (load-aware when enabled, fallback to round-robin)
    int wid = 0;
    if (ptr->affinity() >= 0) {
        // Pinned fiber: respect affinity, clamp to valid range
        wid = std::min(ptr->affinity(), static_cast<int>(workers_.size()) - 1);
        if (wid < 0)
            wid = 0;
    } else if (fifo_start) {
        // Issue #4851: FIFO start lane — one worker owns the spawn-order
        // queue, so a serialized batch of scope bodies begins in spawn
        // order (the failing first sibling must reach the apply gate
        // before its slow siblings).
        wid = fifo_lane_worker();
    } else {
        wid = use_load_aware_distribution_ ? next_worker_id_load_aware() : next_worker_id();
    }
    // Issue #119: register the fiber in the worker's
    // registry so fiber:join can find the Fiber* by ID.
    // Register before publishing the fiber to a worker: it may start,
    // offload and park immediately, and an offload completion that cannot
    // find the fiber by ID is discarded, leaving the fiber parked forever.
    // A fiber that finishes immediately also unregisters itself, so a
    // registration after enqueue could reinsert an already completed fiber.
    workers_[wid]->register_fiber(ptr);
    if (fifo_start)
        workers_[wid]->enqueue_fifo(ptr);
    else
        workers_[wid]->enqueue(ptr);

    // Always-on spawn-activity counter (gates the IO loop auto-stop).
    spawns_total_.fetch_add(1, std::memory_order_release);

    // Metrics
    if (metrics_on_) {
        metrics_.fibers_spawned.fetch_add(1, std::memory_order_relaxed);
    }

    return ptr;
}

Fiber* Scheduler::spawn_with_affinity(Fiber::Func func, int worker_id, size_t stack_size,
                                      bool auto_retire) {
    // Issue #5508: never index workers_ with an inherited / caller id that
    // does not exist. -1 means "normal lane" (round robin).
    if (worker_id < 0 || worker_id >= num_workers_)
        worker_id = -1;
    // Issue #1579 / #1618: same process-wide fiber quota as spawn() via manager.
    using aura::core::resource_quota::process_resource_quota;
    using aura::core::resource_quota::process_resource_quota_manager;
    auto spawn_tenant = aura::core::resource_quota::current_quota_tenant();
    if (spawn_tenant == 0 && g_current_fiber)
        spawn_tenant = g_current_fiber->assigned_tenant_id();
    if (auto err = process_resource_quota_manager().check_and_consume_fiber(spawn_tenant)) {
        (void)err;
        // Issue #1600
        process_resource_quota().fiber_spawn_rejected_total.fetch_add(1, std::memory_order_relaxed);
        process_resource_quota().orchestration_quota_exceeded_total.fetch_add(
            1, std::memory_order_relaxed);
        return nullptr;
    }

    auto fb = std::make_unique<Fiber>(std::move(func), stack_size);
    auto* ptr = fb.get();
    ptr->set_quota_tenant_id(spawn_tenant);
    // Issue #4856: the fiber belongs to THIS scheduler — record the owner
    // exactly like Scheduler::spawn does. Without it every fiber created
    // through this entry point (the serve session fibers, the bench fiber,
    // every fiber:spawn body) reported owner_sched() == nullptr, so the
    // orch spawn path (#4843) fell back to the process holder scheduler and
    // put the agent body on a SECOND scheduler: the body never ran under
    // --serve-async-bench and the join reported the agent as reclaimed /
    // invalid instead of the body failure.
    ptr->set_owner_sched(this);
    if (auto_retire)
        ptr->set_auto_retire_on_done(true);
    if (worker_id >= 0 && worker_id < static_cast<int>(workers_.size())) {
        ptr->set_affinity(worker_id);
    }

    // Issue #5538: eventfd registration is deferred to the Waiting park.
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        owned_fiber_set_.emplace(ptr, owned_fibers_.size());
        owned_fibers_.push_back(std::move(fb));
    }

    // Issue #5508: worker_id == -1 (unknown / out of range) takes the normal
    // round-robin lane instead of indexing past workers_.
    const int target = worker_id >= 0 ? worker_id : next_worker_id();
    // Issue #119: register before publishing the fiber to a worker, as in
    // spawn(), so an immediate offload completion can find it by ID.
    workers_[target]->register_fiber(ptr);
    workers_[target]->enqueue(ptr);

    // Always-on spawn-activity counter (gates the IO loop auto-stop).
    spawns_total_.fetch_add(1, std::memory_order_release);

    if (metrics_on_) {
        metrics_.fibers_spawned.fetch_add(1, std::memory_order_relaxed);
    }

    return ptr;
}

// Issue #4698: spawn a fiber whose pending body closure is pinned against
// the tree-walker reclaim until the body has been applied. See the
// declaration in scheduler.h for the contract.
std::int64_t spawn_with_pinned_body(Scheduler& sched, void* evaluator, Fiber::Func body,
                                    int worker_id, size_t stack_size, bool auto_retire) {
    // The pin has to be in place BEFORE the fiber exists: the scheduler
    // may run the body on a worker concurrently, and the body closure is a
    // tree-walker temporary that fiber:spawn drops on return.
    // Issue #5099: pin the body closure id fiber:spawn noted, not every
    // closure allocated before this spawn. A watermark over the newest id
    // also pinned capture frames of fibers that had already finished.
    const std::uint64_t noted = aura_fiber_take_spawn_body();
    const std::uint64_t pinned =
        evaluator ? aura_fiber_root_pending_closure(evaluator, noted) : noted;
    auto* fiber = sched.spawn_with_affinity(
        [body = std::move(body), evaluator, pinned]() mutable {
            // Release the pin once the body has been applied: the closure
            // is not needed any more. The guard also releases on the error
            // path.
            struct PendingBodyPinRelease : ::aura::core::NoCopy {
                void* evaluator;
                std::uint64_t cid;
                ~PendingBodyPinRelease() {
                    if (evaluator)
                        aura_fiber_release_pending_closure(evaluator, cid);
                }
            } pin_release{{}, evaluator, pinned};
            body();
        },
        worker_id, stack_size, auto_retire);
    if (!fiber) {
        // The fiber was never created: drop the pin now (no body will run).
        if (evaluator)
            aura_fiber_release_pending_closure(evaluator, pinned);
        return 0;
    }
    return static_cast<std::int64_t>(fiber->id());
}

// ── stop ─────────────────────────────────────────────

void Scheduler::stop() {
    running_.store(false, std::memory_order_release);
    for (auto& w : workers_) {
        w->stop();
    }
    // Issue #4898: run() parks in epoll_wait for up to 1000 ms and only
    // re-reads running_ when it returns. Nothing woke it here, so a caller
    // that stops and then joins the IO thread (parallel-intend's per-call
    // local scheduler under orch:run-workflow) waited out the full idle
    // timeout whenever the loop was already parked: ~1000 ms per call.
    // Kick the loop through the offload completion eventfd it already
    // polls; drain_offload_completions() on an empty queue is a no-op.
    wake_io_loop();
}

void Scheduler::wake_io_loop() noexcept {
#if AURA_HAVE_EPOLL
    if (offload_completion_fd_ >= 0) {
        const std::uint64_t one = 1;
        (void)::write(offload_completion_fd_, &one, sizeof(one));
    }
#endif
}

// Issue #5449: Fiber::set_park_deadline_ms arms a deadline on a worker. The
// deadline goes into the owner scheduler's min-heap and the IO loop is kicked
// when it is already blocked in epoll_wait with an older timeout. Without a
// scheduler loop (thread backend) there is nothing to publish or wake.
void scheduler_note_park_deadline(Fiber* fiber, std::uint64_t deadline_ns,
                                  std::uint64_t generation) noexcept {
    if (fiber == nullptr || deadline_ns == 0)
        return;
    Scheduler* sched = fiber->owner_sched();
    if (sched == nullptr)
        sched = g_scheduler;
    if (sched == nullptr)
        return;
    sched->note_park_deadline(fiber, deadline_ns, generation);
}

// Issue #5449: O(log armed) instead of O(owned_fibers) per IO turn. An entry
// is live while the fiber still owns exactly that (deadline, generation) pair;
// an early wake / re-arm / done fiber leaves an entry that is dropped when it
// reaches the head.
void Scheduler::note_park_deadline(Fiber* fiber, std::uint64_t deadline_ns,
                                   std::uint64_t generation) noexcept {
    if (fiber == nullptr || deadline_ns == 0)
        return;
    {
        // Issue #5950: leaf lock. It is never held while another rank is
        // acquired and no path takes an audited lock under it, so the
        // rank table must not reject a deadline armed from a fiber:sleep
        // that already has an IO wait rank on this worker.
        std::lock_guard<std::mutex> lock(park_deadlines_mutex_);
        park_deadlines_.push(ParkDeadline{deadline_ns, generation, fiber});
        // Issue #6340: early-woken wait_fd timeouts leave stale entries in the
        // min-heap until their 30s-60s deadline expires. Compact dead entries
        // periodically so the priority_queue vector stays bounded.
        if (park_deadlines_.size() >= 4096 && (park_deadlines_.size() & 4095) == 0) {
            std::vector<ParkDeadline> live_entries;
            live_entries.reserve(256);
            while (!park_deadlines_.empty()) {
                const ParkDeadline& top = park_deadlines_.top();
                Fiber* f = top.fiber;
                if (f != nullptr && !f->is_done() && f->park_deadline_ns() == top.deadline_ns &&
                    f->park_deadline_generation() == top.generation) {
                    live_entries.push_back(top);
                }
                park_deadlines_.pop();
            }
            std::priority_queue<ParkDeadline, std::vector<ParkDeadline>, ParkDeadlineLater>
                compacted(ParkDeadlineLater{}, std::move(live_entries));
            park_deadlines_.swap(compacted);
        }
    }
    // Issue #5444: the loop may be inside epoll_wait with a timeout computed
    // before this deadline existed. An eventfd write returns it at once and
    // the next iteration peeks the new heap head.
    wake_io_loop();
}

bool Scheduler::next_park_deadline_ns(std::uint64_t& out) noexcept {
    std::lock_guard<std::mutex> lock(park_deadlines_mutex_);
    while (!park_deadlines_.empty()) {
        const ParkDeadline& top = park_deadlines_.top();
        Fiber* fiber = top.fiber;
        if (fiber != nullptr && !fiber->is_done() && fiber->park_deadline_ns() == top.deadline_ns &&
            fiber->park_deadline_generation() == top.generation) {
            out = top.deadline_ns;
            return true;
        }
        park_deadlines_.pop();
    }
    return false;
}

std::vector<Fiber*> Scheduler::take_expired_park_deadlines(std::uint64_t now_ns) {
    std::vector<Fiber*> expired;
    std::vector<ParkDeadline> deferred;
    std::lock_guard<std::mutex> lock(park_deadlines_mutex_);
    for (;;) {
        if (park_deadlines_.empty())
            break;
        const ParkDeadline top = park_deadlines_.top();
        Fiber* fiber = top.fiber;
        const bool live = fiber != nullptr && !fiber->is_done() &&
                          fiber->park_deadline_ns() == top.deadline_ns &&
                          fiber->park_deadline_generation() == top.generation;
        if (!live) {
            park_deadlines_.pop();
            continue;
        }
        if (top.deadline_ns > now_ns)
            break;
        park_deadlines_.pop();
        // A live deadline that has elapsed before the fiber is actually parked
        // (state Running/Ready) must stay in the heap: the fiber may be
        // preempted between arming the deadline and entering Waiting/yield.
        // Dropping it here loses the only timeout wake and strands the fiber
        // forever (the dist wait_read timeout hang). Keep the entry until the
        // fiber parks or clears/re-arms it (which bumps the generation).
        // Same rule for a waiter still inside yield: the worker clears
        // queued_ in the resume-return path, and the next IO turn fires.
        //
        // Issue #6180: do NOT break here. That entry is at the heap head
        // (earliest deadline); breaking stalled every later expired timer
        // behind a fiber that had not committed its park yet, so a single
        // preempted/queued fiber froze all fiber:sleep/join/mailbox timeout
        // wakes in the process. Defer it and keep scanning the remaining
        // expired entries; reinsert it after the pass.
        if (fiber->state() != FiberState::Waiting || fiber->is_queued()) {
            deferred.push_back(top);
            continue;
        }
        // The mailbox recv re-runs its own deadline check after the resume;
        // only a fiber still parked Waiting needs this synthetic wake. A
        // fiber already queued (eventfd wake) must not be enqueued twice.
        if (fiber->state() == FiberState::Waiting && !fiber->is_queued())
            expired.push_back(fiber);
    }
    for (const ParkDeadline& entry : deferred)
        park_deadlines_.push(entry);
    return expired;
}

void Scheduler::forget_park_deadline(Fiber* fiber) noexcept {
    if (fiber == nullptr)
        return;
    std::lock_guard<std::mutex> lock(park_deadlines_mutex_);
    if (park_deadlines_.empty())
        return;
    std::vector<ParkDeadline> kept;
    kept.reserve(park_deadlines_.size());
    while (!park_deadlines_.empty()) {
        const ParkDeadline top = park_deadlines_.top();
        park_deadlines_.pop();
        if (top.fiber != fiber)
            kept.push_back(top);
    }
    for (const ParkDeadline& entry : kept)
        park_deadlines_.push(entry);
}

// ── register_event_fiber ─────────────────────────────

void Scheduler::register_event_fiber(int eventfd, Fiber* fiber) {
#if AURA_HAVE_EPOLL
    struct epoll_event ee;
    ee.events = EPOLLIN | EPOLLONESHOT;
    ee.data.ptr = fiber;
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, eventfd, &ee);
#endif
    if (fiber)
        fiber->set_epoll_armed(true);

    ::aura::compiler::lock_order::AuditedMutexLock lock(
        wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
    wait_map_[eventfd] = fiber;
}

void Scheduler::note_fiber_waiting(Fiber* fiber) noexcept {
    if (fiber == nullptr)
        return;
    if (!fiber->exchange_waiting_counted(true))
        waiting_count_.fetch_add(1, std::memory_order_release);
}

void Scheduler::note_fiber_runnable(Fiber* fiber) noexcept {
    if (fiber == nullptr)
        return;
    if (fiber->exchange_waiting_counted(false)) {
        auto cur = waiting_count_.load(std::memory_order_relaxed);
        while (cur > 0 && !waiting_count_.compare_exchange_weak(
                              cur, cur - 1, std::memory_order_release, std::memory_order_relaxed)) {
        }
    }
}

void Scheduler::arm_waiting_fiber(Fiber* fiber) noexcept {
#if AURA_HAVE_EPOLL
    if (fiber == nullptr || epoll_fd_ < 0)
        return;
    const int fd = fiber->eventfd();
    if (fd < 0)
        return;
    const bool diag = std::getenv("AURA_STALE_PARK_DIAG") != nullptr;
    struct epoll_event ee{};
    ee.events = EPOLLIN | EPOLLONESHOT;
    ee.data.ptr = fiber;
    const auto log_ready_at_arm = [&](const char* via) {
        if (!diag)
            return;
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, 0) > 0)
            std::fprintf(stderr, "scheduler: arm-ready fiber=%llu fd=%d via=%s wait=%s\n",
                         static_cast<unsigned long long>(fiber->id()), fd, via,
                         fiber->wait_kind() ? fiber->wait_kind() : "?");
    };
    // Issue #6180: EPOLL_CTL_MOD fails with ENOENT when the fd was removed
    // from the epoll set behind epoll_armed_ (e.g. a teardown/reset path);
    // the old code returned silently and the parked fiber could never be
    // woken again. Fall through to ADD on ENOENT and heal the wait map on
    // every arm.
    if (fiber->epoll_armed()) {
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee) == 0) {
            {
                ::aura::compiler::lock_order::AuditedMutexLock lock(
                    wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
                wait_map_[fd] = fiber;
            }
            log_ready_at_arm("MOD");
            return;
        }
        if (errno != ENOENT) {
            if (diag)
                std::fprintf(stderr, "scheduler: arm-mod-failed fiber=%llu fd=%d errno=%d\n",
                             static_cast<unsigned long long>(fiber->id()), fd, errno);
            return;
        }
        fiber->set_epoll_armed(false);
    }
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ee) != 0) {
        if (errno != EEXIST) {
            if (diag)
                std::fprintf(stderr, "scheduler: arm-add-failed fiber=%llu fd=%d errno=%d\n",
                             static_cast<unsigned long long>(fiber->id()), fd, errno);
            return;
        }
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee) != 0) {
            if (diag)
                std::fprintf(stderr, "scheduler: arm-add-mod-failed fiber=%llu fd=%d errno=%d\n",
                             static_cast<unsigned long long>(fiber->id()), fd, errno);
            return;
        }
    }
    log_ready_at_arm("ADD");
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
        wait_map_[fd] = fiber;
    }
    fiber->set_epoll_armed(true);
#else
    (void)fiber;
#endif
}

// Issue #6180: test door — remove a fiber eventfd from epoll without
// touching Fiber state, simulating a lost epoll registration so the
// watchdog's direct eventfd probe is the only recovery path.
bool Scheduler::disarm_event_fiber_for_test(Fiber* fiber) noexcept {
#if AURA_HAVE_EPOLL
    if (fiber == nullptr || epoll_fd_ < 0)
        return false;
    const int evfd = fiber->eventfd_raw();
    if (evfd < 0)
        return false;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, evfd, nullptr) != 0)
        return false;
    fiber->set_epoll_armed(false);
    return true;
#else
    (void)fiber;
    return false;
#endif
}

// ── Issue #4883: offload completion channel ──────────

void Scheduler::post_offload_completion(std::uint64_t fiber_id, std::uint64_t wait_gen) {
    if (offload_completion_fd_ < 0)
        return;
    {
        std::scoped_lock<std::mutex> lock(offload_completion_mutex_);
        offload_completions_.push_back(OffloadCompletion{fiber_id, wait_gen});
    }
    const std::uint64_t one = 1;
    (void)::write(offload_completion_fd_, &one, sizeof(one));
}

void Scheduler::drain_offload_completions() noexcept {
    if (offload_completion_fd_ < 0)
        return;
    std::uint64_t drained = 0;
    while (::read(offload_completion_fd_, &drained, sizeof(drained)) > 0) {
    }
    std::vector<OffloadCompletion> items;
    {
        std::scoped_lock<std::mutex> lock(offload_completion_mutex_);
        items.swap(offload_completions_);
    }
    for (const auto& item : items) {
        Fiber* fiber = fiber_by_id(item.fiber_id);
        if (!fiber || fiber->is_done()) {
            offload_stale_completions_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (item.wait_gen != kOffloadAnyWaitGen && fiber->wait_generation() != item.wait_gen) {
            offload_stale_completions_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // Issue #5657: deliver through the offload park hand-off instead of
        // testing Waiting/!queued here. The completion may land while the
        // requester is still inside Fiber::yield (state Waiting but queued_
        // not yet cleared); the old check dropped that only wake and the
        // fiber slept forever. note_offload_park_ready() stores Owed in that
        // window and the worker requeues after the swap.
        // The atomic hand-off is the sole owner of the wake. Reading queued_
        // first and discarding the result lost the wake when the worker
        // committed Parked between those two operations: note consumed
        // Parked -> Idle and returned true, but nobody enqueued the fiber.
        if (!fiber->note_offload_park_ready())
            continue;
        int wid = 0;
        if (fiber->affinity() >= 0) {
            wid = std::min(fiber->affinity(), static_cast<int>(workers_.size()) - 1);
            if (wid < 0)
                wid = 0;
        } else {
            wid = next_worker_id();
        }
        if (wid >= 0 && wid < static_cast<int>(workers_.size()))
            workers_[wid]->enqueue(fiber);
    }
}

// ── unregister_fiber ─────────────────────────────────

void Scheduler::unregister_fiber(int eventfd) {
#if AURA_HAVE_EPOLL
    ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, eventfd, nullptr);
#endif
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
    wait_map_.erase(eventfd);
}

// ── Issue #5727 / #5716: fd readiness park ───────────
// Delegates to the unified wait_fd epoll reactor when called from a fiber
// owned by this scheduler without a live mutation boundary; falls back to
// blocking ::poll otherwise.
int Scheduler::await_fd_readable(int fd, int timeout_ms) {
    if (fd < 0)
        return -1;
    Fiber* self = g_current_fiber;
    const bool can_park = self != nullptr && self->owner_sched() == this && epoll_fd_ >= 0 &&
                          aura_evaluator_mutation_boundary_depth() == 0 &&
                          !self->mutation_safety_snapshot().held;
    if (!can_park) {
        const auto deadline = timeout_ms < 0 ? std::chrono::steady_clock::time_point::max()
                                             : std::chrono::steady_clock::now() +
                                                   std::chrono::milliseconds(timeout_ms);
        for (;;) {
            int wait_ms = -1;
            if (timeout_ms >= 0) {
                const auto now = std::chrono::steady_clock::now();
                const auto left =
                    now < deadline
                        ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                              .count()
                        : 0;
                wait_ms = left < 1 ? 0 : static_cast<int>(left);
            }
            struct pollfd pfd = {fd, POLLIN, 0};
            const int pr = ::poll(&pfd, 1, wait_ms);
            if (pr > 0)
                return 1;
            if (pr == 0) {
                if (timeout_ms < 0 || std::chrono::steady_clock::now() < deadline)
                    continue;
                return 0;
            }
            if (errno != EINTR)
                return -1;
        }
    }
#if AURA_HAVE_EPOLL
    auto cancel_cb = +[](void* ctx) noexcept -> bool {
        auto* f = static_cast<Fiber*>(ctx);
        return f != nullptr && f->is_cancel_requested();
    };
    const auto st = wait_fd(fd, EPOLLIN, timeout_ms, cancel_cb, self, nullptr);
    if (st == FdWaitStatus::Ready)
        return 1;
    if (st == FdWaitStatus::Timeout || st == FdWaitStatus::Cancelled)
        return 0;
    return -1;
#else
    return -1;
#endif
}

// ── on_fiber_done — called by worker when fiber completes ──
// Removes the fiber's eventfd from epoll and cleans up wait map.

void Scheduler::on_fiber_done(Fiber* fiber) {
    if (!fiber)
        return;
    // Issue #1579: release process fiber quota reserved at spawn.
    // Issue #3049 / #4041: same tenant key as reserve (0 = process-global).
    release_owned_fiber_quota(fiber);
    // Issue #4299: pair a transferred agents_active +1 when the abandoned
    // body exits before the hard deadline (the handle is already gone).
    consume_agents_active_oneshot(fiber);

    note_fiber_runnable(fiber);
    // Issue #5538: a fiber that never waited has no eventfd. eventfd()
    // would create one just to close it.
    const int evfd = fiber->eventfd_raw();
    if (evfd >= 0) {
#if AURA_HAVE_EPOLL
        if (fiber->epoll_armed())
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, evfd, nullptr);
#endif
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
        wait_map_.erase(evfd);
        // Issue #4176: close the done fiber's wake eventfd here. The
        // epoll interest is gone and joiner wakes use the JOINERS' own
        // fds — this fd is never read or written again. Completed
        // fibers stay owned until ~Scheduler (#3905), so without this
        // every fiber ever spawned leaked one fd for the process
        // lifetime (+1 per serve-async oneshot; long Soft serves hit
        // RLIMIT_NOFILE). Idempotent (stores -1; ~Fiber backstop safe).
        fiber->close_eventfd();
    }

    // Issue #119: remove the fiber from its worker's registry.
    // We don't know which worker it was on, so scan all. The
    // per-worker register/unregister uses a small mutex, so
    // this is cheap. (The fiber is also no longer on any
    // worker's queue at this point — the worker has
    // decremented running_fiber_count and the queue push
    // happens during dispatch.)
    for (auto& w : workers_) {
        w->unregister_fiber(fiber);
    }

    // Issue #119: wake all fibers that joined on this one. The
    // joiner_map_ entry is cleared after notification so a
    // future join on the same (now-destroyed) target ID won't
    // try to wake dead fibers. Joiners are notified by writing
    // a 1 to their eventfds — the IO thread's epoll will pick
    // up the write and resume the joiner.
    std::vector<Fiber*> joiners;
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            joiner_map_mutex_, ::aura::compiler::lock_order::Level::Joiner);
        auto it = joiner_map_.find(fiber->id());
        if (it != joiner_map_.end()) {
            joiners = std::move(it->second);
            joiner_map_.erase(it);
        }
    }
    for (Fiber* joiner : joiners) {
        if (!joiner)
            continue;
        if (joiner->state() == FiberState::Waiting)
            joiner->set_state(FiberState::Ready);
        int joiner_evfd = joiner->eventfd();
        if (joiner_evfd >= 0) {
            uint64_t one = 1;
            // Best-effort: ignore short writes. The joiner's
            // eventfd is non-blocking (EFD_NONBLOCK), so this
            // write either succeeds or is dropped (already 1).
            ::write(joiner_evfd, &one, sizeof(one));
        }
    }

    if (metrics_on_) {
        metrics_.fibers_completed.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #4443: resume() has returned on the worker, so the stack
    // is not live. Drop the VMAs and func_ here. The Fiber* stays in
    // owned_fibers_ (#3905). No OwnedFibers lock is held, so a mailbox
    // close inside func_ does not invert with that rank (#4442).
    fiber->release_done_resources();
    // Issue #6340: queue script-spawned Done fibers for grace-period
    // retirement on the IO thread so long-running servers do not retain
    // ~5.5 KiB Fiber objects forever per HTTP request / fiber:spawn.
    if (fiber->auto_retire_on_done() && fiber->mailbox() == nullptr) {
        const auto now_ms =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now().time_since_epoch())
                                           .count());
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        if (owned_fiber_set_.find(fiber) != owned_fiber_set_.end()) {
            auto_retire_fibers_.emplace_back(fiber, now_ms);
            auto_retire_count_.store(auto_retire_fibers_.size(), std::memory_order_release);
        }
    }
}

std::unique_ptr<Fiber> Scheduler::take_owned_fiber_locked(const Fiber* fiber) noexcept {
    auto sit = owned_fiber_set_.find(fiber);
    if (sit == owned_fiber_set_.end())
        return nullptr;
    const std::size_t idx = sit->second;
    owned_fiber_set_.erase(sit);
    if (idx >= owned_fibers_.size())
        return nullptr;
    std::unique_ptr<Fiber> out = std::move(owned_fibers_[idx]);
    const std::size_t last = owned_fibers_.size() - 1;
    if (idx != last) {
        owned_fibers_[idx] = std::move(owned_fibers_[last]);
        if (owned_fibers_[idx]) {
            owned_fiber_set_[owned_fibers_[idx].get()] = idx;
        }
    }
    owned_fibers_.pop_back();
    return out;
}

// ── Issue #4854: retire a settled Done fiber ─────────────────────────
// See scheduler.h. The caller (orch AgentHandle settle path) has already
// established: body Done, Done-path cleanup ran, no Reclaimed-pending
// flags, mailbox detached. Nothing owns the Fiber* anymore, so removing it
// from owned_fibers_ releases the retention a long-running orch host paid
// per spawn-agent / scope-spawn.
//
// Guards kept here anyway (defence in depth):
//   - !is_done()              → live body, never free (#2661)
//   - mailbox() != nullptr    → the mailbox still lists this fiber in
//                              attachers_; ~Fiber would leave it dangling
//   - not in owned_fiber_set_ → already retired / foreign fiber
// The unique_ptr is moved out and destroyed AFTER the OwnedFibers lock
// drops: ~Fiber unregisters the process fiber registry and closes any
// mailbox (Level::Mailbox), and taking Mailbox under OwnedFibers would
// invert the declared rank (see ~Scheduler's #4442 note).
bool Scheduler::retire_done_fiber(Fiber* fiber) noexcept {
    // Issue #4854 safety: never destroy a fiber owned by the long-lived
    // serve scheduler. Its session/handoff machinery and the process-wide
    // tree-walker root registry can still name a Done fiber after
    // release_done_resources, and the #4706 serve-async test (two fibers
    // yielding while allocating) showed a load-dependent SIGSEGV
    // (si_addr=0x10) once retirement landed. --load / orch hosts — the
    // retention this fix targets — keep retirement.
    if (retire_done_fibers_disabled_.load(std::memory_order_acquire))
        return false;
    if (!fiber || !fiber->is_done())
        return false;
    if (fiber->mailbox() != nullptr)
        return false;
    std::unique_ptr<Fiber> dying;
    bool deferred = false;
    bool should_wake_io = false;
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        auto sit = owned_fiber_set_.find(fiber);
        if (sit == owned_fiber_set_.end())
            return false;
        // Issue #4854 / #6229: defer Fiber destruction to the IO thread tick
        // whenever done resources are not yet released, a stale-park probe is
        // active, or the caller is not the running IO thread. This ensures
        // recover_stale_parks() and epoll wake paths on the IO thread never
        // dereference a Fiber destroyed concurrently by a worker/joiner.
        const bool on_foreign_io_thread = io_loop_active_.load(std::memory_order_acquire) &&
                                          std::this_thread::get_id() != io_thread_id_;
        const bool probe_active = active_stale_park_probes_.load(std::memory_order_acquire) != 0;
        if (!fiber->done_resources_released() || on_foreign_io_thread || probe_active) {
            // Ownership of the Fiber object moves to the deferred queue:
            // the caller must drop its raw pointer (return true), but the
            // object is destroyed on the next IO tick.
            const bool was_empty = pending_retire_fibers_.empty();
            pending_retire_fibers_.push_back(fiber);
            pending_retire_count_.store(pending_retire_fibers_.size(), std::memory_order_release);
            deferred = true;
            should_wake_io = was_empty && on_foreign_io_thread;
        } else {
            contract_assert(active_stale_park_probes_.load(std::memory_order_acquire) == 0);
            contract_assert(!io_loop_active_.load(std::memory_order_acquire) ||
                            std::this_thread::get_id() == io_thread_id_);
            dying = take_owned_fiber_locked(fiber);
            if (!dying)
                return false;
            // Issue #5449: the Fiber object dies below; no heap entry may keep
            // naming it.
            forget_park_deadline(fiber);
        }
    }
    if (deferred) {
        if (should_wake_io)
            wake_io_loop();
        return true;
    }
    fibers_retired_total_.fetch_add(1, std::memory_order_relaxed);
    return true; // dying destroys the Fiber here, outside the lock
}

// Issue #4854: drain deferred Done fibers. Same lifetime invariant as
// retire_done_fiber: only owned, Done, released, unattached fibers are
// destroyed; everything else stays owned (Reclaimed-pending handle).
std::size_t Scheduler::maybe_retire_pending_done_fibers() noexcept {
    const bool has_pending = pending_retire_count_.load(std::memory_order_acquire) != 0;
    const bool has_auto = auto_retire_count_.load(std::memory_order_acquire) != 0;
    if (!has_pending && !has_auto)
        return 0;
    if (active_stale_park_probes_.load(std::memory_order_acquire) != 0)
        return 0;
    contract_assert(!io_loop_active_.load(std::memory_order_acquire) ||
                    std::this_thread::get_id() == io_thread_id_);
    const auto now_ms =
        has_auto
            ? static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count())
            : 0ull;
    constexpr std::uint64_t kAutoRetireGraceMs = 250;
    constexpr std::size_t kAutoRetireBatchMax = 1024;
    std::vector<std::unique_ptr<Fiber>> dying;
    std::vector<Fiber*> keep;
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        for (Fiber* fiber : pending_retire_fibers_) {
            if (!fiber || owned_fiber_set_.find(fiber) == owned_fiber_set_.end()) {
                continue; // already retired / ~Scheduler cleared it
            }
            if (!fiber->is_done() || !fiber->done_resources_released() ||
                fiber->mailbox() != nullptr) {
                keep.push_back(fiber);
                continue;
            }
            if (auto owned = take_owned_fiber_locked(fiber)) {
                dying.push_back(std::move(owned));
                forget_park_deadline(fiber);
            } else {
                keep.push_back(fiber);
            }
        }
        pending_retire_fibers_.swap(keep);
        pending_retire_count_.store(pending_retire_fibers_.size(), std::memory_order_release);
        std::size_t retired_auto = 0;
        while (!auto_retire_fibers_.empty() && retired_auto < kAutoRetireBatchMax) {
            const auto [fiber, done_ms] = auto_retire_fibers_.front();
            if (now_ms < done_ms || (now_ms - done_ms) < kAutoRetireGraceMs)
                break;
            auto_retire_fibers_.pop_front();
            if (!fiber || owned_fiber_set_.find(fiber) == owned_fiber_set_.end())
                continue;
            if (!fiber->is_done() || !fiber->done_resources_released() ||
                fiber->mailbox() != nullptr)
                continue;
            if (auto owned = take_owned_fiber_locked(fiber)) {
                dying.push_back(std::move(owned));
                forget_park_deadline(fiber);
                ++retired_auto;
            }
        }
        auto_retire_count_.store(auto_retire_fibers_.size(), std::memory_order_release);
    }
    const std::size_t n = dying.size();
    fibers_retired_total_.fetch_add(n, std::memory_order_relaxed);
    return n; // dying destroyed here, outside the lock
}

// Issue #119: add a joiner fiber to a target's wait list.
// Returns true on success, false if the target fiber can't
// be found — or if the target is already Done (#4230 done-face
// re-check; callers treat false as already-done/vanished and
// re-check is_done() / fall through to the result fetch).
bool Scheduler::add_joiner(std::uint64_t target_fiber_id, Fiber* joiner) {
    if (!joiner)
        return false;
    Fiber* target = fiber_by_id(target_fiber_id);
    if (!target)
        return false;
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        joiner_map_mutex_, ::aura::compiler::lock_order::Level::Joiner);
    // Issue #4230: register-after-notify lost-wake closure. The old shape
    // trusted the caller's pre-lock is_done() probe: between that probe and
    // this critical section, the target could complete and on_fiber_done
    // could run its joiner-notify pass with our entry STILL ABSENT from
    // joiner_map_ — the write-1-to-joiner-eventfd wake never fires, the
    // joiner parks in BlockingIO forever, and under sustained sequential
    // (fiber:join (fiber:spawn ...)) load the serve-async sock stalls past
    // the client's raw_line budget (measured: 64 sequential oneshots ok,
    // then a serve_session_timeout mid-batch). The re-check below runs
    // INSIDE the same mutex on_fiber_done's notify pass holds, so the two
    // critical sections are mutually exclusive: either the notify pass
    // already ran (the mutex chain publishes the worker's
    // state_.store(Done, release), which is sequenced-before
    // notify_fiber_done — we observe Done here and return false, caller
    // fetches the ready result instead of parking), or it runs strictly
    // after we release with our entry present and the wake fires. No
    // interleaving can leave a registered joiner unwoken.
    if (target->is_done())
        return false;
    // Issue #6003: a reclaimed target never reaches on_fiber_done, so a
    // joiner registered after the reclaim transition would park forever.
    // Re-check the reclaimed face inside the same mutex the reaper's join
    // cleanup holds.
    if (target->is_reclaimed())
        return false;
    auto& list = joiner_map_[target_fiber_id];
    // Idempotent: if the joiner is already in the list, skip.
    for (auto* f : list) {
        if (f == joiner)
            return true;
    }
    list.push_back(joiner);
    return true;
}

// Issue #119: remove a joiner. Idempotent.
void Scheduler::remove_joiner(std::uint64_t target_fiber_id, Fiber* joiner) {
    if (!joiner)
        return;
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        joiner_map_mutex_, ::aura::compiler::lock_order::Level::Joiner);
    auto it = joiner_map_.find(target_fiber_id);
    if (it == joiner_map_.end())
        return;
    auto& list = it->second;
    list.erase(std::remove(list.begin(), list.end(), joiner), list.end());
    if (list.empty())
        joiner_map_.erase(it);
}

// Issue #6003: drop a reclaimed fiber's joiner_map_ entry and wake every
// registered joiner. Shared by the orphan reaper and dispose_no_edge_holder
// so every mark_reclaimed path has the same cleanup semantics.
void Scheduler::detach_reclaimed_joiners(Fiber* fiber) {
    if (!fiber)
        return;
    ::aura::compiler::lock_order::AuditedMutexLock jl(joiner_map_mutex_,
                                                      ::aura::compiler::lock_order::Level::Joiner);
    auto jit = joiner_map_.find(fiber->id());
    if (jit == joiner_map_.end())
        return;
    for (Fiber* joiner : jit->second) {
        if (!joiner)
            continue;
        if (joiner->state() == FiberState::Waiting)
            joiner->set_state(FiberState::Ready);
        const auto joiner_evfd = joiner->eventfd();
        if (joiner_evfd >= 0) {
            std::uint64_t one = 1;
            (void)::write(joiner_evfd, &one, sizeof(one));
        }
    }
    joiner_map_.erase(jit);
}

// Issue #2227: hard-reclaim orphan tracking. The orch join path
// registers a fiber here after observing !is_done() post-drain.
// The Scheduler holds the orphan for hard_deadline_ms, then
// reaps it via reap_orphans_now(). Idempotent: if the same
// fiber is already on the orphan list (e.g. multiple residual
// observations for the same fiber), the entry is refreshed in
// place (newest hard_deadline wins) instead of double-registered.
void Scheduler::note_orphan_fiber(Fiber* f, std::uint64_t hard_deadline_ms) noexcept {
    if (!f || hard_deadline_ms == 0)
        return;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(hard_deadline_ms);
    ::aura::compiler::lock_order::AuditedMutexLock lock(
        orphan_mutex_, ::aura::compiler::lock_order::Level::Orphan);
    // Refresh in place if already registered (newest deadline wins).
    for (auto& e : orphan_fibers_) {
        if (e.fiber == f) {
            e.hard_deadline = deadline;
            // Size unchanged; still publish for desync safety.
            orphan_count_cached_.store(orphan_fibers_.size(), std::memory_order_relaxed);
            return;
        }
    }
    orphan_fibers_.push_back(OrphanEntry{f, deadline});
    // Issue #2396: publish size for zero-cost empty tick check.
    orphan_count_cached_.store(orphan_fibers_.size(), std::memory_order_relaxed);
}

// Issue #2227: force-reap all orphans past their hard_deadline.
// For each candidate (!is_done && !is_reclaimed):
//   - mark fiber reclaimed_ (so joiners see "logically done")
//   - drop from wait_map_ / joiner_map_ (wake joiners with 1-byte write)
//   - unregister from all workers
//   - release process fiber quota (paired with spawn)
//   - bump orphans_reaped_total_
// Issue #3905: do not drop a live body from owned_fibers_ — keep
// the object until body Done / on_fiber_done / ~Scheduler.
// Returns the number of fibers actually reaped. Idempotent: a
// second call past the same deadline is a no-op (all entries
// already removed from orphan_fibers_).
//
// Lock order: orphan_mutex_ is held throughout the reaping pass
// (the list is small, typically 0–1 entries under cancel storms).
// Per-fiber cleanup acquires wait_map_mutex_ → joiner_map_mutex_
// → owned_fibers_mutex_ in the same order as on_fiber_done
// (line 271) to avoid inversion. Per-worker unregister takes the
// worker's own internal mutex; order across workers doesn't matter.
std::size_t Scheduler::reap_orphans_now() noexcept {
    const auto now = std::chrono::steady_clock::now();
    // Issue #2469: two-phase extraction to minimize orphan_mutex_
    // hold time under cancel storms. Phase 1 (under orphan_mutex_):
    // identify candidates + move them out of orphan_fibers_ into a
    // local vector. Phase 2 (orphan_mutex_ RELEASED): do the
    // per-fiber cleanup (mark_reclaimed + wait_map/joiner_map/
    // owned_fibers mutex acquisitions + quota release + metrics)
    // without holding orphan_mutex_. This lets concurrent
    // note_orphan_fiber() interleave instead of blocking for the
    // entire reaping pass (which could be many milliseconds under
    // N=100 parallel timeouts all timing out simultaneously).
    std::vector<OrphanEntry> to_reap;
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            orphan_mutex_, ::aura::compiler::lock_order::Level::Orphan);
        // Phase 1: identify candidates and extract them
        for (auto it = orphan_fibers_.begin(); it != orphan_fibers_.end();) {
            Fiber* f = it->fiber;
            if (!f) {
                it = orphan_fibers_.erase(it);
                continue;
            }
            // Issue #4041: a body that finished before the hard deadline
            // already released quota in on_fiber_done. Drop the Fiber*
            // so a long-lived Scheduler does not keep one entry per timeout.
            if (f->is_done()) {
                it = orphan_fibers_.erase(it);
                continue;
            }
            if (it->hard_deadline > now || f->is_reclaimed()) {
                // Not yet due, or already reaped (quota released below).
                // Keep not-yet-due live entries until the deadline.
                ++it;
                continue;
            }
            // Extract under lock; per-fiber cleanup happens after release.
            to_reap.push_back(std::move(*it));
            it = orphan_fibers_.erase(it);
        }
        // Issue #2396: keep empty-check atomic in sync after extract/erase.
        orphan_count_cached_.store(orphan_fibers_.size(), std::memory_order_relaxed);
    } // orphan_mutex_ released here

    // Phase 2: per-fiber cleanup WITHOUT orphan_mutex_ held.
    // note_orphan_fiber() can interleave freely during this loop.
    std::size_t reaped = 0;
    for (auto& entry : to_reap) {
        Fiber* f = entry.fiber;
        // Force-reclaim path. Mark reclaimed_ first so any
        // concurrent joiner sees the flag before they observe
        // removal from the maps.
        f->mark_reclaimed();
        // Drop from wait_map_ (epoll wake-ups for this fiber id
        // are no longer relevant; the body is detached).
        //
        // Issue #4176 follow-up (fd budget): the reaper owns the
        // fiber's full wake-fd teardown. A reclaimed fiber never
        // reaches on_fiber_done — the worker's dispatch loop drops
        // is_reclaimed() fibers WITHOUT notify_fiber_done (the
        // reaper already cleaned maps/quota/joiners) — so the #4176
        // eventfd close there never runs for this fiber. Without
        // the close here every hard-reaped fiber leaked its wake
        // eventfd for the Scheduler's lifetime (fiber objects stay
        // owned until ~Scheduler, #3905): one fd per orch join
        // hard-timeout — the exact RLIMIT_NOFILE growth class
        // #4176 reported. Mirror on_fiber_done's teardown order:
        // epoll DEL (outside the lock) → wait_map_ erase (under
        // the lock) → close_eventfd (idempotent, stores -1;
        // ~Fiber backstop safe). Safe because mark_reclaimed()
        // above makes any in-flight resume() a no-op (#2468) and
        // nothing reads or writes this fiber's eventfd afterwards.
        note_fiber_runnable(f);
#if AURA_HAVE_EPOLL
        {
            const auto evfd = f->eventfd_raw();
            if (evfd >= 0 && f->epoll_armed())
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, evfd, nullptr);
        }
#endif
        {
            ::aura::compiler::lock_order::AuditedMutexLock wl(
                wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
            const auto evfd = f->eventfd_raw();
            if (evfd >= 0)
                wait_map_.erase(evfd);
        }
        f->close_eventfd();
        // Unregister from all workers (no future dispatch).
        for (auto& w : workers_) {
            w->unregister_fiber(f);
        }
        // Drop from joiner_map_ and wake any registered joiners (#6003).
        detach_reclaimed_joiners(f);
        // Issue #3905: never drop a live (!is_done) body from
        // owned_fibers_. Production Reclaimed-pending AgentHandle /
        // name-table / mailbox attachers keep Fiber* across hard-reap.
        // Destroying here is UAF on wait_reclaimed_body / find /
        // ensure / mailbox notify. Maps / joiners / quota still
        // cleaned; object stays until body Done / on_fiber_done /
        // ~Scheduler (same lifecycle as normally-completed fibers).
        // Extends #2468 ("don't destroy worker-held") to "don't
        // destroy any live body"; #2397 workers-not-live destroy arm
        // is retired for live bodies.
        // Pair the still-running gauge here (abandon) so a later
        // ~Fiber / body-exit does not double-drop. Belt: detach the
        // mailbox attacher so notify cannot walk this Fiber* after
        // wait_map_ is dropped (object stays owned).
        f->abandon_join_drain_still_running();
        f->detach_mailbox_if_attached();
        // Release process fiber quota (paired with spawn). Always:
        // the fiber is logically reclaimed (maps/joiners cleaned,
        // reclaimed_ set) and the worker never notifies a reclaimed
        // fiber, so this is the single quota release.
        // Issue #4041: same tenant key as spawn / on_fiber_done.
        // Tenant 0 skips release_tenant and only drops the process counter.
        release_owned_fiber_quota(f);
        // Issue #4299: pair a transferred agents_active +1 on the hard-reap
        // edge (body never yielded; on_fiber_done never ran for it).
        consume_agents_active_oneshot(f);
        if (metrics_on_) {
            metrics_.fibers_completed.fetch_add(1, std::memory_order_relaxed);
        }
        orphans_reaped_total_.fetch_add(1, std::memory_order_relaxed);
        ++reaped;
    }
    return reaped;
}

std::size_t Scheduler::orphan_count() const noexcept {
    // Issue #2396: single relaxed load (no orphan_mutex_ on hot/tick path).
    return orphan_count_cached_.load(std::memory_order_relaxed);
}

std::uint64_t Scheduler::orphans_reaped_total() const noexcept {
    return orphans_reaped_total_.load(std::memory_order_relaxed);
}

std::uint64_t Scheduler::orphans_tick_reap_total() const noexcept {
    return orphans_tick_reap_total_.load(std::memory_order_relaxed);
}

std::uint64_t Scheduler::tick_orphan_mutex_acquired_total() const noexcept {
    return tick_orphan_mutex_acquired_total_.load(std::memory_order_relaxed);
}

// Issue #2396: AURA_ORPHAN_REAP_INTERVAL_MS — min gap between tick-driven
// reaps (default 50ms). Clamped to [1, 5000] so tests can force fast cadence
// without spinning and production cannot set multi-minute gaps by accident.
std::uint64_t Scheduler::orphan_reap_interval_ms() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_ORPHAN_REAP_INTERVAL_MS);
    if (e == nullptr || e[0] == '\0')
        return ::aura::scale::kFifty;
    std::uint64_t v = 0;
    for (const char* p = e; *p >= '0' && *p <= '9'; ++p)
        v = v * 10 + static_cast<std::uint64_t>(*p - '0');
    if (v == 0)
        return ::aura::scale::kFifty;
    if (v > ::aura::scale::kFiveThousand)
        return ::aura::scale::kFiveThousand;
    return v;
}

// Issue #2396: production tick entry for residual hard-reclaim.
// Zero cost when orphan_count_cached_ == 0 (no mutex). Interval-gated
// when non-empty. Invoked from Scheduler::run() every IO loop pass and
// available to tests as the production path (prefer over ad-hoc
// reap_orphans_now when asserting tick-driven convergence).
std::size_t Scheduler::maybe_reap_orphans_on_tick() noexcept {
    if (orphan_count_cached_.load(std::memory_order_relaxed) == 0)
        return 0; // AC2: no orphan_mutex_ when empty
    const auto now = std::chrono::steady_clock::now();
    const auto interval = std::chrono::milliseconds(orphan_reap_interval_ms());
    if (last_orphan_reap_tp_.time_since_epoch().count() != 0 &&
        now - last_orphan_reap_tp_ < interval) {
        return 0;
    }
    last_orphan_reap_tp_ = now;
    // About to take orphan_mutex_ inside reap_orphans_now.
    tick_orphan_mutex_acquired_total_.fetch_add(1, std::memory_order_relaxed);
    orphans_tick_reap_total_.fetch_add(1, std::memory_order_relaxed);
    return reap_orphans_now();
}

// Issue #119: lookup a fiber by ID. Returns nullptr if no
// such fiber exists. Used by the evaluator's fiber:join to
// check if the target is done before registering as a joiner.
Fiber* Scheduler::fiber_by_id(std::uint64_t fiber_id) const {
    // Linear scan over workers. The number of workers is small
    // (typically <= 8), so this is fine for now. If joiner-map
    // traffic becomes a hotspot, switch to a per-worker hashmap.
    for (auto& w : workers_) {
        Fiber* f = w->fiber_by_id(fiber_id);
        if (f)
            return f;
    }
    return nullptr;
}

// ── has_waiting_fibers — check epoll wait map ─────────

void Scheduler::on_long_mutation_held(std::uint64_t fiber_id, std::uint64_t duration_us) {
    // Issue #2253: store last_hold_us on the fiber so the steal
    // scorer can read it back (the previous (void)duration_us cast
    // discarded the signal entirely). Done BEFORE the early-return
    // branch so the value persists even when starvation mitigation
    // is not applicable (e.g. fiber unknown — unit tests).
    if (fiber_id != 0) {
        if (Fiber* f = fiber_by_id(fiber_id)) {
            f->set_last_hold_us(duration_us);
        }
    }
    // Issue #1445 AC6 / #1633: long-holder event is a first-class
    // starvation-mitigation signal (linked to steal-defer fairness).
    metrics::adaptive_steal_stats().starvation_mitigated_count.fetch_add(1,
                                                                         std::memory_order_relaxed);
    // Issue #1633: full apply_starvation_mitigation when fiber is
    // resolvable — same package as steal-path inner defer (priority
    // boost + deferred_pressure + steal_inner_deferred_starvation_mitigated).
    if (fiber_id != 0) {
        if (Fiber* f = fiber_by_id(fiber_id)) {
            apply_starvation_mitigation(f);
            // Issue #1641: paired starvation_mitigated_for_boundary_count
            // bump (per-CompilerMetrics observability surface; pairs with
            // the legacy adaptive_steal_stats starvation-related counters
            // so dashboards can filter "starvation caused by mutation
            // boundary" specifically).
            // Issue #1641: C weak trampoline (serve TU cannot name Evaluator).
            if (aura_evaluator_bump_starvation_mitigated_for_boundary)
                aura_evaluator_bump_starvation_mitigated_for_boundary();
            return;
        }
    }
    // Fiber unknown (unit tests / pointer-id legacy): bump metrics only.
    metrics::adaptive_steal_stats().deferred_pressure_boosts.fetch_add(1,
                                                                       std::memory_order_relaxed);
    metrics::adaptive_steal_stats().steal_inner_deferred_starvation_mitigated_count.fetch_add(
        1, std::memory_order_relaxed);
    metrics::adaptive_steal_stats().starvation_priority_boosts.fetch_add(1,
                                                                         std::memory_order_relaxed);
}

bool Scheduler::has_waiting_fibers() const {
    // Issue #5538: the worker calls this on every empty-queue turn. Walking
    // wait_map_ (one lock per live fiber via owned_fibers_end_contains) made
    // an idle session pool scale with the fiber count. The park/enqueue
    // edges maintain waiting_count_.
    return waiting_count_.load(std::memory_order_acquire) > 0;
}

// ── caller_worker_index — OS thread → worker ─────────
// Issue #4424: parallel-intend joins from the caller fiber. A task
// pushed onto that worker sits under the LIFO joiner and is not
// stealable until it has yielded, so it never starts.

int Scheduler::caller_worker_index() const noexcept {
    for (int i = 0; i < num_workers_; ++i) {
        if (workers_[i] && workers_[i]->runs_on_this_thread())
            return i;
    }
    return -1;
}

// ── worker — access worker by index ──────────────────

WorkerThread* Scheduler::worker(int idx) {
    if (idx < 0 || idx >= num_workers_)
        return nullptr;
    return workers_[idx].get();
}

// ── next_worker_id — round-robin worker assignment ────

int Scheduler::next_worker_id() {
    int id = next_worker_.fetch_add(1, std::memory_order_acq_rel);
    return id % num_workers_;
}

// ── next_worker_id_load_aware — pick least-loaded worker ──
// Scans workers' local queue sizes and picks the one with
// the smallest queue. Falls back to round-robin if
// all queues are empty (avoids unnecessary scanning).

int Scheduler::next_worker_id_load_aware() {
    int best_id = 0;
    size_t best_size = SIZE_MAX;
    bool any_nonempty = false;

    for (int i = 0; i < num_workers_; ++i) {
        auto* w = workers_[i].get();
        if (!w)
            continue;
        size_t qs = w->queue_size();
        if (qs > 0)
            any_nonempty = true;
        if (qs <= best_size) {
            best_size = qs;
            best_id = i;
        }
    }

    if (!any_nonempty) {
        // All empty — fall back to simple round-robin
        return next_worker_id();
    }

    return best_id;
}

// ── run — main IO event loop ─────────────────────────
//
// The IO thread (main thread) runs the epoll event loop.
// It monitors:
//   - stdin (fd 0): new commands for session fibers
//   - Worker wake eventfds: not used directly here since workers
//     self-wake via their own eventfd
//   - Fiber eventfds: when a fiber in Waiting state gets woken
//     (e.g., by send/recv or thread pool completion), the IO thread
//     enqueues it to a worker.

// ── evaluate_start_gate — the #3586 / #3476 / #3950 start decision ──
//
// Issue #4756: these gates read the production face; that decision used
// to be taken inside run(), i.e. inside whichever thread the owner
// started. The process-lifetime orch scheduler holder starts run() on a
// helper thread, so a caller that armed production, spawned (lazily
// starting the holder) and then restored the dev face in the same block
// could have its legitimately armed start refused: the helper thread read
// the face after the caller's restore (intermittent #3586 FATAL in
// test_orch_agent_batch's test_orch_obs_facade member). Deciding here —
// on the caller's thread, exactly once — makes the gate read the face the
// owner started under, and keeps the refusal itself unchanged: an
// unarmed multi-worker start still aborts (chaos_soak_production_gate
// AC1 drives Scheduler(2).run() directly).
void Scheduler::evaluate_start_gate() {
    if (start_gate_evaluated_.exchange(true, std::memory_order_acq_rel))
        return;
    // Issue #3586: unarmed multi-worker is silent Soft (I6). Refuse
    // start unless production bootstrap is latched or AURA_SANDBOX=off.
    // Armed / single-worker: one probe load, no getenv.
    if (workers_.size() > 1 && aura_production_defaults_active_probe() == 0) {
        const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        const bool sandbox_off = sb && *sb && std::strcmp(sb, "off") == 0;
        if (!sandbox_off) {
            std::fprintf(stderr, "FATAL: multi-worker needs production bootstrap "
                                 "(apply_production_security_defaults) or AURA_SANDBOX=off\n");
            std::fflush(stderr);
            std::abort();
        }
    }
    // Issue #3476: weld production Ready before WorkerThread::start so
    // g_production_multi_worker_latched is not host-optional (I3/I6).
    // workers_.size()>1 → aura_runtime_require_production_multi_worker
    // (abort on Soft / sandbox=off / residual when self-check is required).
    // Single-worker / Soft unit / light-link uses require_production_abi
    // (#3098 AC3 — no abort). Caller of multi-worker Ready must not be
    // tests/light-link without production defaults (function header).
    if (workers_.size() > 1 && production_abi_selfcheck_required()) {
        (void)aura_runtime_require_production_multi_worker();
        // Issue #3950: Ready consults residual-zero SSOT here (same abort
        // shape as ABI self-check). Helper already aborts; this is the
        // production door next to require_production_multi_worker so
        // coverage sees the accessor, not only the ABI TU.
        // Soft / sandbox=off / N==1 skip this arm.
        if (steal_safety_production_residual_zero_v_read() == 0) {
            std::fprintf(stderr, "FATAL: multi-worker Ready residual-zero failed (#3950) "
                                 "— steal-safety residuals must be 0 before WorkerThread::start\n");
            std::fflush(stderr);
            std::abort();
        }
    } else {
        (void)aura_runtime_require_production_abi();
    }
}

void Scheduler::run() {
    // Issue #4424: do not replace a live g_scheduler. parallel-intend used
    // to run a stack Scheduler on a helper thread while serve was already
    // in this loop. That store raced with workers loading the pointer, and
    // the nested exit wrote nullptr so the outer loop never published
    // itself again (join spins, GC safepoints miss the live workers).
    // Install only when the pointer is null, and restore that null on
    // exit. A live pointer is not written. Not a second steal protocol.
    const bool installed_g_scheduler = (g_scheduler == nullptr);
    if (installed_g_scheduler)
        g_scheduler = this;
    // Issue #1633: wire MutationBoundaryGuard long-hold → on_long_mutation_held
    // so nested/long mutation always triggers starvation mitigation.
    // A nested run leaves the outer hook in place (#4424).
    if (installed_g_scheduler)
        aura_set_long_mutation_scheduler_hook(&long_mutation_hook_trampoline);

    // Issue #743: wire arena fiber-context probes for tests and
    // serve paths that construct Scheduler without serve_async.
    aura::gc_hooks::g_fiber_active.store(
        +[]() noexcept { return aura::serve::g_current_fiber != nullptr; });
    aura::gc_hooks::g_arena_safepoint_check.store(
        +[]() noexcept { aura::serve::Fiber::check_gc_safepoint(); });

    // Link metrics to workers before starting
    for (size_t i = 0; i < workers_.size(); ++i) {
        workers_[i]->set_metrics(&metrics_.worker(i));
    }

    // Issue #4756: the #3586 / #3476 / #3950 start gates are decided
    // here, once, on the thread that asked for the pool. See
    // evaluate_start_gate(): a host that starts the pool on another
    // thread (the orch scheduler holder) must decide before it hands the
    // face window over, not after.
    evaluate_start_gate();

    // Start all workers
    for (auto& w : workers_) {
        w->start();
    }

    // Auto-stop bookkeeping: idle ticks only count when NO spawn happened
    // since the previous tick (see spawns_total_ in scheduler.h).
    std::uint64_t last_seen_spawns = spawns_total_.load(std::memory_order_acquire);
    int idle_ticks = 0;

#if AURA_HAVE_EPOLL
    struct epoll_event events[256];
    const auto steady_now_ns = []() noexcept -> std::uint64_t {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
    };
    // Issue #6180: stale-park watchdog cadence (IO thread only).
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        io_thread_id_ = std::this_thread::get_id();
        io_loop_active_.store(true, std::memory_order_release);
    }
    std::uint64_t last_watchdog_ns = steady_now_ns();

    while (running_.load(std::memory_order_acquire)) {
        // Block on epoll_wait for events
        // Timeout: check running_ periodically (in case all fibers are busy).
        // Issue #2396: when orphans are pending, shrink timeout to the
        // orphan reap interval so residual hard-reclaim is not delayed by
        // a full 1s idle wait (cancel-storm convergence).
        int wait_ms = ::aura::scale::kThousand;
        if (orphan_count_cached_.load(std::memory_order_relaxed) > 0) {
            const auto iv = static_cast<int>(orphan_reap_interval_ms());
            wait_ms = iv > 0 ? iv : ::aura::scale::kFifty;
        }
        // Issue #3071: when hold-budget cancel is armed, shrink the
        // idle wait so the in-body window watchdog polls well inside
        // the 2× SLO bound (no unlock; cooperative re-arm only).
        if (aura_hold_budget_cancel_armed() && wait_ms > 10)
            wait_ms = 10;
        // Issue #6180: while any fiber is parked, wake the IO loop at least
        // once per watchdog interval so recover_stale_parks() can re-probe
        // lost wakes (and deferred deadline entries) without waiting for the
        // 1 s idle tick.
        if (waiting_count_.load(std::memory_order_acquire) > 0) {
            const int watchdog_ms = static_cast<int>(kStaleParkWatchdogIntervalNs / 1'000'000ULL);
            if (wait_ms > watchdog_ms)
                wait_ms = watchdog_ms;
        }
        // Issue #2554 / #4506 / #5449: a timed mailbox park is Waiting (so
        // the steal walk and #4506 AC4 observe it) but nothing else wakes it,
        // so the scheduler re-queues it at its own deadline. Deadlines are
        // armed into park_deadlines_ at park time, so the IO loop reads the
        // nearest one in O(1) (plus lazy stale-head pops) instead of scanning
        // every owned fiber on each turn. A parked fiber need not be
        // epoll-registered; the heap, not wait_map_, is the source of truth.
        bool timed_park_armed = false; // #5414: a Waiting fiber with a deadline
        {
            std::uint64_t nearest = 0;
            if (next_park_deadline_ns(nearest)) {
                timed_park_armed = true;
                const auto now_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
                const std::uint64_t delta_ns = nearest > now_ns ? nearest - now_ns : 0;
                int park_ms = static_cast<int>((delta_ns + 999999ULL) / 1000000ULL);
                if (park_ms < 1)
                    park_ms = 1;
                if (park_ms < wait_ms)
                    wait_ms = park_ms;
            }
        }
        int n = ::epoll_wait(epoll_fd_, events, ::aura::scale::kTwoHundredFiftySix, wait_ms);

        if (!running_.load(std::memory_order_acquire))
            break;

        if (n < 0) {
            if (errno == EINTR)
                continue;
            std::fprintf(stderr, "scheduler: epoll_wait failed: %s\n", std::strerror(errno));
            break;
        }

        // Process events
        for (int i = 0; i < n; ++i) {
            if (events[i].data.ptr == &offload_completion_token_) {
                drain_offload_completions();
                continue;
            }
            if ((events[i].data.u64 & kEpollFdTagBit) != 0) {
                const int wfd = static_cast<int>(events[i].data.u64 & 0xFFFFFFFFULL);
                const auto wgen = static_cast<std::uint32_t>(
                    (events[i].data.u64 >> ::aura::scale::kBits32) & 0x7FFFFFFFULL);
                handle_fd_epoll_event(wfd, wgen, events[i].events);
                continue;
            }
            if (events[i].data.ptr == nullptr) {
                // stdin event — wake the stdin fiber AND all waiting fibers
                if (metrics_on_) {
                    metrics_.io_stdin_events.fetch_add(1, std::memory_order_relaxed);
                }
                // Issue #3521: never enqueue a fiber that is already on a
                // worker (is_queued — includes in-resume). CI stdin is a
                // readable pipe; EPOLLET fires once and used to double-resume
                // alongside the fiber eventfd write → swapcontext SIGSEGV.
                auto enqueue_parked = [&](Fiber* fiber) {
                    if (!fiber || fiber->is_done() || fiber->is_queued())
                        return;
                    // Take ownership of an offload park as well; otherwise
                    // the later offload completion enqueues the same fiber.
                    if (!fiber->claim_alternative_wake())
                        return;
                    int wid = 0;
                    if (fiber->affinity() >= 0) {
                        wid = std::min(fiber->affinity(), static_cast<int>(workers_.size()) - 1);
                        if (wid < 0)
                            wid = 0;
                    } else {
                        wid = next_worker_id();
                    }
                    workers_[wid]->enqueue(fiber);
                };
                enqueue_parked(stdin_fiber_);
                // Wake parked fibers on stdin activity (REPL / serve-async).
                {
                    ::aura::compiler::lock_order::AuditedMutexLock lock(
                        wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
                    for (auto& [evfd, fiber] : wait_map_) {
                        // Issue #63723: same defensive guard as
                        // in has_waiting_fibers() — skip entries
                        // whose Fiber* is not currently owned by
                        // this scheduler (stale/corrupt entries
                        // that would crash on fiber->state()).
                        if (!fiber)
                            continue;
                        if (!owned_fibers_end_contains(fiber))
                            continue;
                        // Issue #4176: never stdin-broadcast a fiber
                        // parked in fiber:join (BlockingIO). A join
                        // park's only wake protocol is the target's
                        // on_fiber_done eventfd write; a broadcast wake
                        // resumes the joiner early, the join primitive
                        // erases the pending result slot, and the next
                        // denseness spawn deadlocks on the body mutex
                        // (worker stuck → sock stall, IO thread idle in
                        // ep_poll). Plain session parks use Explicit
                        // and stay broadcast-woken.
                        if (fiber->last_yield_reason() == YieldReason::BlockingIO)
                            continue;
                        if (fiber->state() == FiberState::Waiting)
                            enqueue_parked(fiber);
                    }
                }
            } else {
                // Fiber eventfd event
                auto* fiber = static_cast<Fiber*>(events[i].data.ptr);
                // Issue #63723: defensive guard against corrupted
                // Fiber* pointers (test_issue_226 crash). If the
                // fiber is not currently owned by this scheduler,
                // skip the event rather than dereference a stale
                // pointer. The eventfd may have been left in
                // epoll after a fiber was completed and removed
                // from wait_map_; the spurious wakeup is harmless
                // once we drop the event.
                if (!fiber)
                    continue;
                if (!owned_fibers_end_contains(fiber)) {
                    // Drop the event. Drain the eventfd so it
                    // doesn't re-fire (EFD_NONBLOCK on fiber
                    // eventfds).
                    uint64_t val = 0;
                    ::read(fiber->eventfd(), &val, sizeof(val));
                    continue;
                }
                if (fiber->is_done())
                    continue;

                // Issue #3521: skip if already queued / in resume. Stdin
                // EPOLLET on a CI pipe plus this write used to enqueue the
                // same Waiting fiber twice → double swapcontext SIGSEGV.
                // Do NOT drain on this path. The fiber fd is EPOLLONESHOT
                // (#5538): delivery already disarmed it, so ignoring the
                // event does not spin epoll_wait. The counter stays in the
                // eventfd. The worker re-arms with EPOLL_CTL_MOD when the
                // fiber next commits a Waiting park, which is what delivers
                // a write that landed while the body was still queued.
                // Draining here ate the test/host wake while the body was
                // still in its first resume (stage=1 published before
                // yield(BlockingIO)) and ubsan-smoke then waited 60s for
                // stage 2.
                if (fiber->is_queued()) {
                    if (std::getenv("AURA_STALE_PARK_DIAG") != nullptr)
                        std::fprintf(stderr,
                                     "scheduler: eventfd-skip-queued fiber=%llu state=%u wait=%s\n",
                                     static_cast<unsigned long long>(fiber->id()),
                                     static_cast<unsigned>(fiber->state()),
                                     fiber->wait_kind() ? fiber->wait_kind() : "?");
                    continue;
                }

                // Drain the eventfd (read the 8-byte counter)
                uint64_t val = 0;
                ::read(fiber->eventfd(), &val, sizeof(val));

                // Metrics
                if (metrics_on_) {
                    metrics_.io_events_processed.fetch_add(1, std::memory_order_relaxed);
                }

                // Issue #6336 (clarifies #3553): an eventfd / IO wake is NOT a
                // delayed-resume gate. A Fiber legitimately parked on BlockingIO
                // cannot hold an outermost Guard: Fiber::yield rejects BlockingIO
                // (and soft-window non-Explicit parks) while this-fiber boundary
                // depth/held > 0 (#2200/#4721/#4853), and resume invariants reject
                // a stolen/held boundary. So resuming the woken Fiber does not let a
                // boundary holder bypass force-safepoint. When some Fiber still holds
                // an outermost Guard (process-wide held > 0), conservatively mark the
                // waking Fiber's force_safepoint_requested_ so its next cooperative
                // edge consumes it via #3133 (Fiber::check_gc_safepoint / poll), and
                // count the event; we do not tag YieldReason::MutationBoundary
                // (#3765) and do not hold the Fiber off the run queue. Safety for the
                // holder itself comes from workspace_mtx_ / region locks plus park
                // rejection, not from delaying this Fiber. Single atomic load +
                // branch — zero-cost when no Fiber holds the boundary.
                if (aura_process_mutation_boundary_held_count() > 0 &&
                    fiber->last_yield_reason() != YieldReason::MutationBoundary) {
                    // Issue #3765: keep force-safepoint intent; do not tag
                    // BlockingIO waiters as MutationBoundary (that made
                    // is_steal_candidate true while some other fiber holds Guard).
                    fiber->request_force_safepoint();
                    g_eventfd_wake_force_safepoint_total.fetch_add(1, std::memory_order_relaxed);
                }

                if (!fiber->claim_alternative_wake())
                    continue;
                // Enqueue to a worker for resumption (respect affinity)
                int wid = 0;
                if (fiber->affinity() >= 0) {
                    wid = std::min(fiber->affinity(), static_cast<int>(workers_.size()) - 1);
                    if (wid < 0)
                        wid = 0;
                } else {
                    wid = next_worker_id();
                }
                workers_[wid]->enqueue(fiber);
            }
        }

        // Issue #2554 / #4506 / #5449: re-queue timed parks whose deadline
        // elapsed so the mailbox recv re-runs its deadline check. The expired
        // entries are popped from the min-heap; a parked fiber that is not
        // epoll-registered is still woken. Cost follows the expired count,
        // never the owned-fiber count.
        const auto now_ns = steady_now_ns();
        {
            std::vector<Fiber*> expired = take_expired_park_deadlines(now_ns);
            for (auto* fiber : expired) {
                if (fiber->is_done() || fiber->is_queued())
                    continue;
                fiber->cancel_io_park_handoff();
                enqueue_fiber_from_io(fiber);
                if (metrics_on_)
                    metrics_.io_events_processed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #6180: periodic lost-wake recovery (stale fd/timer/eventfd
        // parks). Runs only while fibers are parked and at most once per
        // watchdog interval; zero work when no fiber is waiting.
        if (n > 0)
            note_scheduler_activity();
        if (now_ns >= last_watchdog_ns + kStaleParkWatchdogIntervalNs) {
            last_watchdog_ns = now_ns;
            if (waiting_count_.load(std::memory_order_acquire) > 0)
                recover_stale_parks(now_ns);
        }
        maybe_run_idle_gc(now_ns);

        // Check if all fibers are done
        {
            ::aura::compiler::lock_order::AuditedMutexLock lock(
                wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
            bool all_idle = wait_map_.empty();
            if (all_idle) {
                // No fibers in epoll — check if any have pending work
                for (auto& w : workers_) {
                    if (w->queue_size() > 0 || w->pending_count() > 0) {
                        all_idle = false;
                        break;
                    }
                }
                // Issue #5414: a fiber parked on a (fiber:sleep) deadline is
                // waiting, not done. Without this, three idle ticks abandoned
                // a sleep longer than the idle window.
                if (timed_park_armed)
                    all_idle = false;
                // Issue #5538: a parked fiber may not be in wait_map_ yet
                // (the worker arms epoll just after clear_queued). The
                // waiting count is published first.
                if (waiting_count_.load(std::memory_order_acquire) > 0)
                    all_idle = false;
                if (all_idle && !running_.load(std::memory_order_acquire))
                    break;
                // If idle for multiple cycles, auto-stop (avoids hang).
                // Only ticks with NO spawn activity since the previous
                // tick may count toward self-destruct: a 1s epoll tick
                // that lands in the transient between-iterations gap of
                // a busy spawn loop (wait_map_ empty, queues drained for
                // a few ms) must not stop a working scheduler out from
                // under its spawner. ubsan-smoke CI 2026-09-30 (runs
                // 36692907837 / 36694879795): 3 CUMULATIVE idle ticks
                // fired mid-loop in test_concurrent #4176 AC2 under
                // 2-core + UBSAN slowness — run() stopped and joined the
                // workers while the test thread kept spawning, freezing
                // dispatch forever (done stuck at 199/226, ok 0/200).
                const std::uint64_t now_spawns = spawns_total_.load(std::memory_order_acquire);
                const bool spawned_since_tick = now_spawns != last_seen_spawns;
                last_seen_spawns = now_spawns;
                // Issue #4726: an owner that keeps this scheduler for the
                // process lifetime opts out — self-stopping would strand every
                // later spawn on stopped workers (bodies never run, joins time
                // out). Default true keeps the serve idle-shutdown behaviour.
                if (all_idle && !spawned_since_tick && idle_auto_stop()) {
                    ++idle_ticks;
                    if (idle_ticks >= 3) {
                        // All fibers completed, no spawn for ~3s — auto-stop
                        running_.store(false, std::memory_order_release);
                        break;
                    }
                } else {
                    idle_ticks = 0;
                }
            }
        }

        // Issue #2396: production residual hard-reclaim is tick-driven.
        // Zero cost when orphan_count_cached_ == 0; interval-gated when set.
        // Cancel storms converge without test-only reap_orphans_now calls.
        (void)maybe_reap_orphans_on_tick();
        // Issue #4854: drain Done fibers whose worker has finished
        // release_done_resources since the orch settle requested retire.
        // Zero cost when nothing is queued (one relaxed load).
        (void)maybe_retire_pending_done_fibers();
        // Issue #3071 / #3325: idle-tick poll of the in-body cancel window.
        // Happy path (armed_ns == 0): one acquire inside the C ABI.
        // #3325: production multi-worker re-injects no-edge holders past
        // 2×SLO (same-fiber consume; foreign unique_lock stays with owner).
        (void)aura_hold_budget_poll_inbody_window();
    }
#else
    // macOS: no epoll. Workers start then immediately stop.
    // serve-async is disabled; main.cpp blocks --serve-async.
    std::fprintf(stderr, "scheduler: serve-async not supported on macOS\n");
#endif

    // Stop all workers
    for (auto& w : workers_) {
        w->stop();
    }
    for (auto& w : workers_) {
        w->join();
    }
    // Issue #6229: drain any deferred retires once workers have joined and
    // clear io_loop_active_ before leaving the IO thread.
    (void)maybe_retire_pending_done_fibers();
    {
        ::aura::compiler::lock_order::AuditedMutexLock lock(
            owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
        io_loop_active_.store(false, std::memory_order_release);
        io_thread_id_ = std::thread::id{};
    }

    // Issue #4424: only the run that installed g_scheduler unwires and
    // restores nullptr. A nested run must leave the live pointer alone.
    if (installed_g_scheduler)
        aura_set_long_mutation_scheduler_hook(nullptr); // #1633: unwire long-hold hook
    if (installed_g_scheduler)
        g_scheduler = nullptr;
}

// ── GC safepoint support (P2) ─────────────────────────

int Scheduler::request_gc_safepoint() {
    // Broadcast GCPhase::Requested to all workers
    int acknowledged = 0;
    for (auto& w : workers_) {
        if (!w)
            continue;
        auto& gc = w->gc_state();
        gc.phase.store(GCPhase::Requested, std::memory_order_release);
        gc.fibers_at_safepoint.store(0, std::memory_order_release);
        ++acknowledged;
    }
    return acknowledged;
}

bool Scheduler::wait_for_safepoint(int timeout_ms) {
    // Helper: check if all workers are quiescent (no running
    // fibers, no fibers arrived at safepoint, no queued fibers).
    //
    // Issue #115: also check `running_fiber_count_`. A fiber
    // currently executing on a worker holds the worker's stack
    // with live references. If the GC proceeds while a fiber
    // is running, those stack references are missed during
    // root collection, leading to use-after-free during sweep.
    //
    // The fiber's own `check_gc_safepoint` will increment
    // `fibers_at_safepoint` when the fiber next yields or
    // allocates. The running-fiber counter is the worker's
    // accounting: it's > 0 while the worker is in `resume()`
    // and the fiber hasn't yielded back yet.
    auto all_quiescent = [this]() {
        for (auto& w : workers_) {
            if (!w)
                continue;
            auto& gc = w->gc_state();
            // Skip workers with no active fibers (empty queue, nothing
            // pending, no running fiber). These workers are
            // participating in the safepoint trivially (they have
            // nothing to wait for).
            if (w->queue_size() == 0 && w->pending_count() == 0 &&
                gc.fibers_at_safepoint.load(std::memory_order_acquire) == 0 &&
                gc.running_fiber_count.load(std::memory_order_acquire) == 0) {
                continue;
            }
            // Worker has active state. Wait for the running fiber
            // (if any) to finish, AND for a fiber to have
            // arrived at the safepoint. The `running_fiber_count
            // == 0` check ensures the fiber is no longer
            // executing; the `fibers_at_safepoint >= 1` check
            // ensures it arrived at the safepoint.
            //
            // Important: a fiber that has called check_gc_safepoint()
            // and entered the spin-wait IS at the safepoint, even
            // though running_fiber_count is still 1 (the fiber
            // is in resume() spin-waiting, not yielded). So we
            // only require running_fiber_count == 0 if no fiber
            // has yet arrived — the "running but not arrived"
            // case is the one that the Issue #115 fix targets.
            if (gc.fibers_at_safepoint.load(std::memory_order_acquire) < 1 &&
                gc.running_fiber_count.load(std::memory_order_acquire) > 0) {
                return false;
            }
            if (gc.fibers_at_safepoint.load(std::memory_order_acquire) < 1) {
                return false;
            }
        }
        return true;
    };

    // Spin for a short time first (fast path)
    constexpr int SPIN_US = 100;
    int elapsed_us = 0;
    while (elapsed_us < SPIN_US * 10) { // max ~1ms spin
        if (all_quiescent())
            return true;
        // Tiny pause to avoid hammering
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        asm volatile("yield" ::: "memory");
#else
        asm volatile("" ::: "memory");
#endif
        elapsed_us += 1;
    }

    // After spin fails, fall back to epoll timeout wait
    for (int attempt = 0; attempt < std::max(1, timeout_ms); ++attempt) {
        if (all_quiescent())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    return false; // timeout
}

void Scheduler::resume_from_gc() {
    for (auto& w : workers_) {
        if (!w)
            continue;
        auto& gc = w->gc_state();
        gc.phase.store(GCPhase::None, std::memory_order_release);
    }
}

// ── Issue #5716 / #5702: Non-blocking epoll wait_fd reactor ──────────────

bool Scheduler::enqueue_fiber_from_io(Fiber* fiber) noexcept {
    if (!fiber || fiber->is_done() || fiber->is_queued() || workers_.empty())
        return false;
    if (!fiber->claim_alternative_wake())
        return false;
    int wid = 0;
    if (fiber->affinity() >= 0) {
        wid = std::min(fiber->affinity(), static_cast<int>(workers_.size()) - 1);
        if (wid < 0)
            wid = 0;
    } else {
        wid = next_worker_id();
    }
    workers_[wid]->enqueue(fiber);
    return true;
}

// Issue #6180: scheduler-level lost-wake watchdog. Runs on the IO thread at
// most once per kStaleParkWatchdogIntervalNs (and only while fibers are
// parked). Ready state is re-probed from the kernel rather than replayed
// from epoll, so it recovers:
//   - an fd waiter whose EPOLLONESHOT delivery raced registration/re-arm;
//   - a timed park whose deadline heap entry was lost or deferred;
//   - an eventfd waiter whose ONE-SHOT wake was disarmed before delivery.
// A recovered wake is a spurious wake from the fiber's point of view: the
// park loop re-checks its predicate, so correctness never depends on the
// watchdog; it only prevents a single lost wake from wedging the process.
void Scheduler::recover_stale_parks(std::uint64_t now_ns) noexcept {
    // Issue #6229: pin Fiber lifetimes for the duration of this watchdog pass
    // so neither candidates nor wake_fibers can be Heap-UAF'd after releasing
    // owned_fibers_mutex_ / fd_wait_mutex_.
    struct StaleParkProbeGuard {
        std::atomic<std::uint32_t>& counter;
        explicit StaleParkProbeGuard(std::atomic<std::uint32_t>& c) noexcept
            : counter(c) {
            counter.fetch_add(1, std::memory_order_acq_rel);
        }
        ~StaleParkProbeGuard() noexcept { counter.fetch_sub(1, std::memory_order_acq_rel); }
    } probe_guard(active_stale_park_probes_);
    std::vector<Fiber*> wake_fibers;
#if AURA_HAVE_EPOLL
    // 1) Non-blocking fd readiness probe for stale wait_fd entries.
    {
        std::unique_lock<std::mutex> lk(fd_wait_mutex_);
        for (auto it = fd_wait_map_.begin(); it != fd_wait_map_.end();) {
            const int fd = it->first;
            auto& slot = it->second;
            const auto stale_for = [&](const std::shared_ptr<FdWaitEntry>& e) noexcept -> bool {
                if (!e || !e->fiber)
                    return false;
                Fiber* f = e->fiber;
                if (f->is_done() || f->is_queued() || f->state() != FiberState::Waiting)
                    return false;
                const auto since = f->parked_since_ns();
                return since != 0 && now_ns >= since && now_ns - since >= kStaleParkThresholdNs;
            };
            const bool r_stale = stale_for(slot.reader);
            const bool w_stale = stale_for(slot.writer);
            if (!r_stale && !w_stale) {
                ++it;
                continue;
            }
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = static_cast<short>((r_stale ? POLLIN : 0) | (w_stale ? POLLOUT : 0));
            const int pr = ::poll(&pfd, 1, 0);
            stale_park_probe_total_.fetch_add(1, std::memory_order_relaxed);
            if (pr <= 0 || pfd.revents == 0) {
                ++it;
                continue;
            }
            std::uint32_t ev = 0;
            if (pfd.revents & POLLIN)
                ev |= EPOLLIN;
            if (pfd.revents & POLLOUT)
                ev |= EPOLLOUT;
            if (pfd.revents & POLLHUP)
                ev |= EPOLLHUP;
            if ((pfd.revents & POLLERR) || (pfd.revents & POLLNVAL))
                ev |= EPOLLERR;
            const bool match_r =
                r_stale && (ev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0;
            const bool match_w = w_stale && (ev & (EPOLLOUT | EPOLLHUP | EPOLLERR)) != 0;
            if (!match_r && !match_w) {
                ++it;
                continue;
            }
            Fiber* wr = nullptr;
            Fiber* ww = nullptr;
            if (match_r) {
                // Issue #6348: readiness store paired with the wake-side
                // seq_cst hand-off fence (Dekker StoreLoad).
                slot.reader->revents.store(ev, std::memory_order_seq_cst);
                slot.reader->active.store(false, std::memory_order_release);
                wr = slot.reader->fiber;
                slot.reader.reset();
            }
            if (match_w) {
                slot.writer->revents.store(ev, std::memory_order_seq_cst);
                slot.writer->active.store(false, std::memory_order_release);
                if (slot.writer->fiber != wr)
                    ww = slot.writer->fiber;
                slot.writer.reset();
            }
            if (!slot.reader && !slot.writer) {
                if (slot.in_epoll && epoll_fd_ >= 0)
                    (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                it = fd_wait_map_.erase(it);
            } else {
                const std::uint32_t next_gen =
                    (fd_wait_gen_.fetch_add(1, std::memory_order_relaxed) & 0x7FFFFFFFu);
                slot.gen = next_gen;
                struct epoll_event ee{};
                ee.events = EPOLLONESHOT | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
                if (slot.reader)
                    ee.events |= EPOLLIN;
                if (slot.writer)
                    ee.events |= EPOLLOUT;
                ee.data.u64 = kEpollFdTagBit |
                              (static_cast<std::uint64_t>(next_gen) << ::aura::scale::kBits32) |
                              static_cast<std::uint32_t>(fd);
                if (epoll_fd_ >= 0)
                    (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee);
                ++it;
            }
            if (wr)
                wake_fibers.push_back(wr);
            if (ww)
                wake_fibers.push_back(ww);
        }
    }
#else
    (void)now_ns;
#endif
    // 2) Timed/eventfd parks: probe fibers committed to Waiting long enough
    //    that a pending wake cannot be ordinary latency.
    {
        std::vector<Fiber*> candidates;
        {
            ::aura::compiler::lock_order::AuditedMutexLock lock(
                owned_fibers_mutex_, ::aura::compiler::lock_order::Level::OwnedFibers);
            for (auto& up : owned_fibers_) {
                Fiber* f = up.get();
                if (!f || f->is_done() || f->is_reclaimed())
                    continue;
                if (f->state() != FiberState::Waiting || f->is_queued())
                    continue;
                const auto since = f->parked_since_ns();
                if (since == 0 || now_ns < since)
                    continue;
                if (now_ns - since < kStaleParkThresholdNs)
                    continue;
                candidates.push_back(f);
            }
        }
        contract_assert(active_stale_park_probes_.load(std::memory_order_acquire) > 0);
        for (Fiber* f : candidates) {
            const auto since = f->parked_since_ns();
            const char* reason = nullptr;
            const auto deadline = f->park_deadline_ns();
            const int evfd = f->eventfd_raw();
            if (deadline != 0 && deadline <= now_ns) {
                reason = "deadline";
            } else if (evfd >= 0) {
                struct pollfd pfd{};
                pfd.fd = evfd;
                pfd.events = POLLIN;
                const int pr = ::poll(&pfd, 1, 0);
                stale_park_probe_total_.fetch_add(1, std::memory_order_relaxed);
                if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0)
                    reason = "eventfd";
            }
            if (reason == nullptr)
                continue;
            if (f->is_done() || f->is_queued())
                continue;
            // The wake producer may have flipped Waiting -> Ready and written
            // the eventfd while this IO thread was probing it. That wake is
            // already queued in epoll; stealing it here is a false positive
            // (and would misattribute a normal wake to watchdog recovery).
            if (f->state() != FiberState::Waiting) {
                if (std::getenv("AURA_STALE_PARK_DIAG") != nullptr)
                    std::fprintf(stderr,
                                 "scheduler: stale-park-skip-wake-race fiber=%llu reason=%s "
                                 "state=%u wait=%s\n",
                                 static_cast<unsigned long long>(f->id()), reason,
                                 static_cast<unsigned>(f->state()),
                                 f->wait_kind() ? f->wait_kind() : "?");
                continue;
            }
            // Count the recovery before publishing the fiber to a worker.
            // enqueue hands it to a worker that may resume it and, once the
            // body finishes, clear queued_ before this IO thread re-reads
            // is_queued(); the old post-enqueue is_queued() check then
            // dropped a recovery that really happened, so the counter could
            // stay flat although the watchdog woke the fiber (issue-farm
            // (1/4) on 292092587: "#6180: watchdog recovery counter
            // advanced"). Roll back only when the enqueue itself refused.
            const auto total =
                stale_park_recovered_total_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (!enqueue_fiber_from_io(f)) {
                stale_park_recovered_total_.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            if (last_stale_park_log_ns_ == 0 ||
                now_ns >= last_stale_park_log_ns_ + 1'000'000'000ULL) {
                last_stale_park_log_ns_ = now_ns;
                bool map_has = false;
                bool map_match = false;
                if (evfd >= 0) {
                    ::aura::compiler::lock_order::AuditedMutexLock lock(
                        wait_map_mutex_, ::aura::compiler::lock_order::Level::WaitMap);
                    auto mit = wait_map_.find(evfd);
                    map_has = mit != wait_map_.end();
                    map_match = map_has && mit->second == f;
                }
                const auto ts_ms =
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               std::chrono::system_clock::now().time_since_epoch())
                                               .count());
                const char* wait_kind = f->wait_kind();
                std::fprintf(
                    stderr,
                    "scheduler: stale-park watchdog recovered fiber=%llu reason=%s parked_ms=%llu "
                    "total=%llu ts_ms=%lld yield=%s wait=%s aux=%llu armed=%d "
                    "in_wait_map=%d/%d state=%u\n",
                    static_cast<unsigned long long>(f->id()), reason,
                    static_cast<unsigned long long>(
                        since != 0 && now_ns >= since ? (now_ns - since) / 1'000'000ULL : 0ULL),
                    static_cast<unsigned long long>(total), ts_ms, f->yield_classification(),
                    wait_kind ? wait_kind : "unknown",
                    static_cast<unsigned long long>(f->wait_aux()), f->epoll_armed() ? 1 : 0,
                    map_has ? 1 : 0, map_match ? 1 : 0, static_cast<unsigned>(f->state()));
            }
        }
    }
    contract_assert(active_stale_park_probes_.load(std::memory_order_acquire) > 0);
    for (Fiber* f : wake_fibers) {
        if (!f || f->is_done())
            continue;
        if (f->note_io_park_ready())
            enqueue_fiber_from_io(f);
        // Owed (handoff=1) is requeued by the worker; Parked (handoff=2)
        // enqueues here. Either way the recorded fd readiness was delivered.
        if (f->is_queued() || f->state() == FiberState::Waiting)
            stale_park_recovered_total_.fetch_add(1, std::memory_order_relaxed);
    }
}

void Scheduler::handle_fd_epoll_event(int fd, std::uint32_t gen, std::uint32_t ev) noexcept {
#if AURA_HAVE_EPOLL
    Fiber* wake_reader = nullptr;
    Fiber* wake_writer = nullptr;
    {
        std::unique_lock<std::mutex> lk(fd_wait_mutex_);
        auto it = fd_wait_map_.find(fd);
        if (it == fd_wait_map_.end() || it->second.gen != gen)
            return;
        auto& slot = it->second;
        const bool match_r =
            slot.reader != nullptr && (ev & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0;
        const bool match_w = slot.writer != nullptr && (ev & (EPOLLOUT | EPOLLHUP | EPOLLERR)) != 0;
        if (match_r) {
            slot.reader->revents.store(ev, std::memory_order_seq_cst);
            slot.reader->active.store(false, std::memory_order_release);
            wake_reader = slot.reader->fiber;
            slot.reader.reset();
        }
        if (match_w) {
            slot.writer->revents.store(ev, std::memory_order_seq_cst);
            slot.writer->active.store(false, std::memory_order_release);
            if (slot.writer->fiber != wake_reader)
                wake_writer = slot.writer->fiber;
            slot.writer.reset();
        }
        if (!slot.reader && !slot.writer) {
            if (slot.in_epoll && epoll_fd_ >= 0)
                (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
            fd_wait_map_.erase(it);
        } else if (epoll_fd_ >= 0) {
            const std::uint32_t next_gen =
                (fd_wait_gen_.fetch_add(1, std::memory_order_relaxed) & 0x7FFFFFFFu);
            slot.gen = next_gen;
            struct epoll_event ee{};
            ee.events = EPOLLONESHOT | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
            if (slot.reader)
                ee.events |= EPOLLIN;
            if (slot.writer)
                ee.events |= EPOLLOUT;
            ee.data.u64 = kEpollFdTagBit | (static_cast<std::uint64_t>(next_gen) << 32) |
                          static_cast<std::uint32_t>(fd);
            (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee);
        }
    }
    if (metrics_on_ && (wake_reader || wake_writer))
        metrics_.io_events_processed.fetch_add(1, std::memory_order_relaxed);
    if (wake_reader && wake_reader->note_io_park_ready())
        enqueue_fiber_from_io(wake_reader);
    if (wake_writer && wake_writer->note_io_park_ready())
        enqueue_fiber_from_io(wake_writer);
#else
    (void)fd;
    (void)gen;
    (void)ev;
#endif
}

void Scheduler::unwatch_fd(int fd) noexcept {
#if AURA_HAVE_EPOLL
    if (fd < 0)
        return;
    Fiber* wake_reader = nullptr;
    Fiber* wake_writer = nullptr;
    {
        std::unique_lock<std::mutex> lk(fd_wait_mutex_);
        auto it = fd_wait_map_.find(fd);
        if (it == fd_wait_map_.end())
            return;
        auto& slot = it->second;
        if (slot.reader) {
            slot.reader->revents.store(EPOLLHUP | EPOLLERR, std::memory_order_seq_cst);
            slot.reader->active.store(false, std::memory_order_release);
            wake_reader = slot.reader->fiber;
        }
        if (slot.writer) {
            slot.writer->revents.store(EPOLLHUP | EPOLLERR, std::memory_order_seq_cst);
            slot.writer->active.store(false, std::memory_order_release);
            if (slot.writer->fiber != wake_reader)
                wake_writer = slot.writer->fiber;
        }
        if (slot.in_epoll && epoll_fd_ >= 0)
            (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        fd_wait_map_.erase(it);
    }
    if (wake_reader && wake_reader->note_io_park_ready())
        enqueue_fiber_from_io(wake_reader);
    if (wake_writer && wake_writer->note_io_park_ready())
        enqueue_fiber_from_io(wake_writer);
#else
    (void)fd;
#endif
}

FdWaitStatus Scheduler::wait_fd(int fd, std::uint32_t epoll_events, int timeout_ms,
                                FdCancelCheckFn cancel_check, void* cancel_ctx,
                                std::uint32_t* out_revents) noexcept {
#if AURA_HAVE_EPOLL
    if (out_revents)
        *out_revents = 0;
    if (fd < 0 || epoll_fd_ < 0)
        return FdWaitStatus::Error;
    Fiber* fiber = g_current_fiber;
    if (!fiber)
        return FdWaitStatus::Error;
    if (timeout_ms != 0 && cancel_check && cancel_check(cancel_ctx))
        return FdWaitStatus::Cancelled;

    const bool want_in = (epoll_events & EPOLLIN) != 0;
    const bool want_out = (epoll_events & EPOLLOUT) != 0;
    if (!want_in && !want_out)
        return FdWaitStatus::Error;

    // timeout_ms == 0 or live mutation boundary (where Fiber::yield is
    // refused per #2200 / #5727): fall back to ::poll with the same budget.
    const bool live_mutation_boundary =
        aura_evaluator_mutation_boundary_depth() != 0 ||
        (g_current_fiber && g_current_fiber->mutation_safety_snapshot().held);
    if (timeout_ms == 0 || live_mutation_boundary) {
        const auto deadline =
            timeout_ms < 0
                ? std::chrono::steady_clock::time_point::max()
                : (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms));
        for (;;) {
            int wait_ms = -1;
            if (timeout_ms >= 0) {
                const auto now = std::chrono::steady_clock::now();
                const auto left =
                    now < deadline
                        ? std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                              .count()
                        : 0;
                wait_ms = left < 1 ? 0 : static_cast<int>(left);
            }
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = static_cast<short>((want_in ? POLLIN : 0) | (want_out ? POLLOUT : 0));
            const int pr = ::poll(&pfd, 1, wait_ms);
            if (pr > 0) {
                if (out_revents) {
                    std::uint32_t rev = 0;
                    if (pfd.revents & POLLIN)
                        rev |= EPOLLIN;
                    if (pfd.revents & POLLOUT)
                        rev |= EPOLLOUT;
                    if (pfd.revents & POLLHUP)
                        rev |= EPOLLHUP;
                    if (pfd.revents & POLLERR)
                        rev |= EPOLLERR;
                    *out_revents = rev;
                }
                return FdWaitStatus::Ready;
            }
            if (pr == 0) {
                if (timeout_ms < 0 || std::chrono::steady_clock::now() < deadline)
                    continue;
                return FdWaitStatus::Timeout;
            }
            if (errno == EINTR)
                continue;
            return FdWaitStatus::Error;
        }
    }

    const bool has_deadline = timeout_ms > 0;
    const auto deadline =
        has_deadline ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms))
                     : std::chrono::steady_clock::time_point{};

    auto entry = std::make_shared<FdWaitEntry>();
    entry->fiber = fiber;

    auto arm_fd = [&]() -> bool {
        std::unique_lock<std::mutex> lk(fd_wait_mutex_);
        auto& slot = fd_wait_map_[fd];
        if (want_in)
            slot.reader = entry;
        if (want_out)
            slot.writer = entry;
        const std::uint32_t gen =
            (fd_wait_gen_.fetch_add(1, std::memory_order_relaxed) & 0x7FFFFFFFu);
        slot.gen = gen;
        struct epoll_event ee{};
        ee.events = EPOLLONESHOT | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
        if (slot.reader)
            ee.events |= EPOLLIN;
        if (slot.writer)
            ee.events |= EPOLLOUT;
        ee.data.u64 = kEpollFdTagBit | (static_cast<std::uint64_t>(gen) << 32) |
                      static_cast<std::uint32_t>(fd);
        int rc = ::epoll_ctl(epoll_fd_, slot.in_epoll ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &ee);
        if (rc != 0) {
            if (errno == EEXIST)
                rc = ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee);
            else if (errno == ENOENT)
                rc = ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ee);
        }
        if (rc != 0) {
            if (slot.reader == entry)
                slot.reader.reset();
            if (slot.writer == entry)
                slot.writer.reset();
            if (!slot.reader && !slot.writer)
                fd_wait_map_.erase(fd);
            return false;
        }
        slot.in_epoll = true;
        return true;
    };

    auto disarm_fd = [&]() noexcept {
        entry->active.store(false, std::memory_order_release);
        std::unique_lock<std::mutex> lk(fd_wait_mutex_);
        auto it = fd_wait_map_.find(fd);
        if (it == fd_wait_map_.end())
            return;
        auto& slot = it->second;
        if (slot.reader == entry)
            slot.reader.reset();
        if (slot.writer == entry)
            slot.writer.reset();
        if (!slot.reader && !slot.writer) {
            if (slot.in_epoll && epoll_fd_ >= 0)
                (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
            fd_wait_map_.erase(it);
        } else if (epoll_fd_ >= 0) {
            const std::uint32_t gen =
                (fd_wait_gen_.fetch_add(1, std::memory_order_relaxed) & 0x7FFFFFFFu);
            slot.gen = gen;
            struct epoll_event ee{};
            ee.events = EPOLLONESHOT | EPOLLRDHUP | EPOLLERR | EPOLLHUP;
            if (slot.reader)
                ee.events |= EPOLLIN;
            if (slot.writer)
                ee.events |= EPOLLOUT;
            ee.data.u64 = kEpollFdTagBit | (static_cast<std::uint64_t>(gen) << 32) |
                          static_cast<std::uint32_t>(fd);
            (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ee);
        }
    };

    bool resumed_from_park = false;
    for (;;) {
        if (cancel_check && cancel_check(cancel_ctx)) {
            disarm_fd();
            return FdWaitStatus::Cancelled;
        }
        if (const auto rev = entry->revents.load(std::memory_order_acquire); rev != 0) {
            disarm_fd();
            if (out_revents)
                *out_revents = rev;
            return FdWaitStatus::Ready;
        }
        // Issue #6180: after a park wake with no recorded revents, ask the
        // kernel once (poll(0)) before re-parking or declaring timeout.
        // This closes the ready-before-registration / epoll-delivery-window
        // race: a readiness that raced arm_fd or was lost with a disarmed
        // EPOLLONESHOT is still observed here instead of parking forever
        // or reporting Timeout on a ready fd.
        if (resumed_from_park) {
            resumed_from_park = false;
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = static_cast<short>((want_in ? POLLIN : 0) | (want_out ? POLLOUT : 0));
            const int pr = ::poll(&pfd, 1, 0);
            if (pr > 0 && pfd.revents != 0) {
                std::uint32_t rev = 0;
                if (pfd.revents & POLLIN)
                    rev |= EPOLLIN;
#ifdef POLLRDHUP
                if (pfd.revents & POLLRDHUP)
                    rev |= EPOLLRDHUP;
#endif
                if (pfd.revents & POLLOUT)
                    rev |= EPOLLOUT;
                if (pfd.revents & POLLHUP)
                    rev |= EPOLLHUP;
                if ((pfd.revents & POLLERR) || (pfd.revents & POLLNVAL))
                    rev |= EPOLLERR;
                if (rev != 0) {
                    disarm_fd();
                    if (out_revents)
                        *out_revents = rev;
                    return FdWaitStatus::Ready;
                }
            }
        }
        int remaining_ms = -1;
        if (has_deadline) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                disarm_fd();
                return FdWaitStatus::Timeout;
            }
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            remaining_ms = left < 1 ? 1 : static_cast<int>(std::min<long long>(left, 3'600'000));
        }

        // Publish Intend BEFORE arming epoll so an instant readiness event
        // sets Owed and the worker immediately re-queues without parking.
        entry->active.store(true, std::memory_order_release);
        fiber->set_wait_kind("wait-fd", static_cast<std::uint64_t>(fd));
        fiber->begin_io_park_handoff();
        if (!arm_fd()) {
            fiber->cancel_io_park_handoff();
            return FdWaitStatus::Error;
        }
        // Publish Waiting BEFORE arming the deadline. The scheduler's expiry
        // pass keeps an expired entry only while the fiber is Waiting (queued
        // here until the worker commits the park); arming while still Running
        // lets a scheduling stall past the deadline make it discard the entry.
        fiber->set_state(FiberState::Waiting);
        if (has_deadline)
            fiber->set_park_deadline_ms(remaining_ms);

        if (entry->revents.load(std::memory_order_acquire) != 0 ||
            (cancel_check && cancel_check(cancel_ctx))) {
            if (has_deadline)
                fiber->clear_park_deadline();
            fiber->cancel_io_park_handoff();
            fiber->set_state(FiberState::Running);
            continue;
        }

        Fiber::yield(YieldReason::BlockingIO);

        if (has_deadline)
            fiber->clear_park_deadline();
        fiber->cancel_io_park_handoff();
        fiber->set_state(FiberState::Running);
        resumed_from_park = true;
    }
#else
    (void)fd;
    (void)epoll_events;
    (void)timeout_ms;
    (void)cancel_check;
    (void)cancel_ctx;
    (void)out_revents;
    return FdWaitStatus::Error;
#endif
}

FdWaitStatus scheduler_wait_fd(int fd, std::uint32_t epoll_events, int timeout_ms,
                               FdCancelCheckFn cancel_check, void* cancel_ctx,
                               std::uint32_t* out_revents) noexcept {
    Fiber* fiber = g_current_fiber;
    if (!fiber)
        return FdWaitStatus::Error;
    Scheduler* sched = fiber->owner_sched();
    if (!sched)
        sched = g_scheduler;
    if (!sched)
        return FdWaitStatus::Error;
    return sched->wait_fd(fd, epoll_events, timeout_ms, cancel_check, cancel_ctx, out_revents);
}

void scheduler_unwatch_fd(int fd) noexcept {
    Scheduler* sched = nullptr;
    if (g_current_fiber)
        sched = g_current_fiber->owner_sched();
    if (!sched)
        sched = g_scheduler;
    if (sched)
        sched->unwatch_fd(fd);
}

} // namespace aura::serve
