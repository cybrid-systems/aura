#include "core/scale_constants.hh"
// serve/fiber.h — Stackful fiber for async serve
#ifndef AURA_SERVE_FIBER_H
#define AURA_SERVE_FIBER_H

#include "core/atomic_fence_port.h"

#include <ucontext.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

// Issue #438: C-linkage forward declaration of the
// per-thread mutation boundary depth probe. Defined
// in evaluator_fiber_mutation.cpp.
extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
// Issue #4697: pending thread-fiber body root (CLI thread backend).
// The tree-walker reclaim (Evaluator::maybe_reclaim_tw_unreachable, the
// #4459 / #4474 safepoint) marks from env frames and the CURRENT
// thread's pinned temporaries only, then erases every closure no root
// references. A pending thread-fiber's body closure is a tree-walker
// temporary — fiber:spawn drops it when the spawn returns — so the
// reclaim could erase it before the worker thread applied it:
// apply_closure returned nullopt, the body never ran and fiber:join
// returned void (silent result loss — the first fibers spawned in the
// first call of a function lost their results).
//
// These hooks are the C-linkage face of that root. The strong definition
// (evaluator_fiber_mutation.cpp) raises the evaluator's own
// pinned-closure watermark (gc_safe_closure_id_) over the pending body
// closure id, so the reclaim keeps the closure until the fiber body has
// run. The watermark is per-evaluator state, so it protects the closure
// against the reclaim on EVERY thread: the spawning thread and the worker
// thread that applies the body.
//
// fiber_bridge.cpp provides the weak no-op for link units without the
// evaluator.
extern "C" void aura_fiber_root_pending_body(void* evaluator, std::uint64_t closure_id,
                                             std::uint64_t fiber_id) noexcept;
extern "C" void aura_fiber_release_pending_body(void* evaluator, std::uint64_t fiber_id) noexcept;
// Issue #4698: the same pending-body root for the serve-async SCHEDULER
// backend. The scheduler runs the body on a worker thread, so the body
// closure must survive the tree-walker reclaim that runs on the
// SPAWNING thread until the worker has applied it. The root is taken
// before the fiber exists (the scheduler may run the body
// concurrently) and released once the body has been applied, so the pin
// covers exactly the pending window. This root is NOT keyed by a fiber
// id: the serve layer owns the root/release pair around the body call.
extern "C" void aura_fiber_root_pending_body_latest(void* evaluator) noexcept;
extern "C" void aura_fiber_release_pending_body_latest(void* evaluator) noexcept;
// Issue #5099: the serve-async scheduler pins the exact body closure, not
// every closure allocated before it. fiber:spawn notes the closure id on
// this thread; spawn_with_pinned_body takes it and roots that id only.
extern "C" void aura_fiber_note_spawn_body(std::uint64_t closure_id) noexcept;
extern "C" std::uint64_t aura_fiber_take_spawn_body() noexcept;
// Returns the closure id that was actually pinned (0 stays 0 only when the
// evaluator is null).
extern "C" std::uint64_t aura_fiber_root_pending_closure(void* evaluator,
                                                         std::uint64_t closure_id) noexcept;
extern "C" void aura_fiber_release_pending_closure(void* evaluator,
                                                   std::uint64_t closure_id) noexcept;
// Snapshot of body-closure ids the sweep must keep. Keyed roots store
// closure_id+1; this writes the closure id itself.
extern "C" void aura_collect_pending_body_closures(const void* evaluator,
                                                   std::vector<std::uint64_t>& out) noexcept;
// Issue #4713: tree-walker safepoint (walker opcode back-edge / yield / join
// wait). A collector that requested an epoch parks the calling fiber here
// until the mark+sweep is done; one atomic load when no epoch is in flight.
extern "C" void aura_tw_safepoint() noexcept;
// Issue #4747: tree-walker threads on OTHER threads that run WITHOUT a
// certified fiber segment (CLI thread-backend fiber bodies, plain host
// threads). Both destructive sweeps stand down while one runs.
extern "C" int aura_tw_plain_walkers_other() noexcept;
// Issue #4713: observability — reclaims that ran with registered fiber
// segments, and foreign fiber segments such a reclaim marked (a non-zero
// cross count proves the multi-fiber mark path ran instead of the old
// #2738 bail-out). Read by (query:tw-root-reclaims) /
// (query:tw-root-cross-marks).
extern "C" std::uint64_t aura_tw_registry_reclaim_total() noexcept;
extern "C" std::uint64_t aura_tw_registry_cross_marks_total() noexcept;
// Issue #4706 / #4713: tree-walker roots across a fiber context switch.
// The walker's root stacks (env frames / pinned results / pinned vectors /
// pinned spans) used to be thread_locals, which stranded a migrated fiber's
// Env** in the yielding thread (SIGSEGV in
// Evaluator::maybe_reclaim_tw_unreachable). Since #4713 the segment is
// per-fiber and lives in a process-level registry: it is created on spawn
// (aura_tw_roots_new), the running thread only caches a pointer to it
// (attach on resume / detach at yield), and it is dropped on finish
// (aura_tw_roots_free). A reclaim on any thread marks every registered
// segment, parking a RUNNING body at its next safepoint instead of bailing
// on the old "more than one walker thread" guard.
extern "C" void* aura_tw_roots_new() noexcept;
extern "C" void* aura_tw_roots_detach() noexcept;
extern "C" void aura_tw_roots_attach(void* state) noexcept;
extern "C" void aura_tw_roots_free(void* state) noexcept;

// Issue #5518: per-execution-context pair root chain. Mirrors the #4713
// tree-walker segment: created at spawn, bound on resume (so a migrate keeps
// push/pop on the same chain), freed before the stack goes away.
extern "C" void* aura_pair_roots_ctx_new();
extern "C" void aura_pair_roots_ctx_free(void* ctx);
extern "C" void aura_pair_roots_bind(void* ctx);
// Issue #6226: per-fiber stackmap::FrameStack. Lazily created on first resume,
// bound for the body (so JIT native push/pop stay on this fiber's stack across
// yield/migrate), unbound on yield, registered for STW root scans, freed with
// the other root segments. Weak no-ops when the stackmap TU is not linked.
extern "C" void* aura_fiber_frame_stack_new();
extern "C" void aura_fiber_frame_stack_free(void* stack);
// Returns the previously active frame stack (may be nullptr = worker TLS).
extern "C" void* aura_fiber_frame_stack_bind(void* stack);
// Issue #5561: host-frame owner for the resumed fiber. Weak no-op when the
// host AOT ABI is not linked. nullptr clears it on yield.
extern "C" void aura_host_bind_owner(void* token);
// Issue #2114 / #2188: outermost Guard held flag (weak default 0 in
// fiber_bridge when Evaluator not linked).
// Issue #2849: also true when process-wide held count > 0 so cross-thread
// mailbox push/fanout observes mid-mutation without TLS yield_hook bind.
extern "C" int aura_evaluator_mutation_boundary_held();
// Issue #2849: process-wide outermost Guard enter/exit (paired with
// mutation_boundary_held_.store true/false). Mailbox mid-mutation delivery
// gate + steal observers use the count via aura_evaluator_mutation_boundary_held.
extern "C" void aura_process_mutation_boundary_held_enter() noexcept;
extern "C" void aura_process_mutation_boundary_held_exit() noexcept;
// Issue #2956: process-wide outermost held count (observe-only; 0 when weak).
extern "C" std::uint32_t aura_process_mutation_boundary_held_count() noexcept;
// Issue #2956: post-publish mirror canary (outermost Guard / soft orch boundary).
// is_active: 0 → nested no-op (AC2); 1 → sample snapshot + process probe.
// expect_held: 1 after enter publish, 0 after exit publish.
// check_process: 1 for full Guard (enter requires process held > 0); 0 for soft.
// Returns 1 if consistent/skipped, 0 if inconsistency detected (and counted).
extern "C" int aura_mutation_boundary_assert_mirrors_consistent(int is_active, int expect_held,
                                                                int check_process) noexcept;
extern "C" std::uint64_t aura_mutation_mirror_inconsistency_hard_total() noexcept;
extern "C" std::uint64_t aura_mutation_mirror_inconsistency_soft_total() noexcept;
extern "C" std::uint64_t aura_fiber_current_id();

// Issue #2491: TenantScope install / release hooks at fiber resume /
// yield boundary. Strong definitions live in evaluator_fiber_mutation.cpp;
// weak no-op stubs in fiber_bridge.cpp keep non-evaluator link units
// (test_concurrent / test_issue_*) resolving without dragging the full
// module into their link unit.
extern "C" void aura_fiber_install_tenant_scope_for_resume(void* fiber_ptr) noexcept;
extern "C" void aura_fiber_release_tenant_scope_after_yield() noexcept;
// Issue #4098: reconcile this thread's boundary-audit note with the fiber
// about to run, and drop it when the fiber yields back. Strong defs in
// evaluator_fiber_mutation.cpp; weak no-ops in fiber_bridge.cpp.
extern "C" void aura_fiber_reconcile_boundary_audit_on_resume(void* fiber_ptr) noexcept;
extern "C" void aura_fiber_clear_boundary_audit_after_yield() noexcept;
// Issue #3563: registry-only session revoke (Reclaimed / fiber-stack join).
extern "C" void aura_evaluator_on_fiber_join_session_revoke(void* joined_fiber);

// Issue #588: per-fiber mutation stack depth from opaque storage.
// Used by is_at_mutation_boundary_safe() on the victim fiber
// during work-steal (thief thread must not read thread_local).
extern "C" std::size_t aura_evaluator_mutation_stack_depth_from_ptr(void* mutation_stack_storage);

// Issue #4721: REAL (non-soft) frame count from the same opaque storage.
// The orch agent-body window (#2118/#2515) pushes a `orch_soft_frame`
// checkpoint that is a steal-visibility mark only — it holds no
// workspace_mtx_ and carries no rollback snapshot. Steal safety must keep
// treating it as "boundary live" (#2184), but the messaging gates must
// not: an agent body otherwise cannot use its own mailbox.
extern "C" std::size_t
aura_evaluator_mutation_stack_real_depth_from_ptr(void* mutation_stack_storage) noexcept;

// Issue #4721: this-fiber REAL boundary truth (any non-soft frame).
// Mailbox recv Policy A (#2188/#3673) and try_pop gate on this instead of
// the raw depth: a soft-only orch window neither parks-under-lock nor
// inverts Workspace→Mailbox, so it must not empty every in-body recv.
extern "C" int aura_evaluator_mutation_boundary_this_fiber_real() noexcept;

// Issue #4721: boundary held by anything OTHER than this fiber's soft
// window (outermost Guard flag on the shared Evaluator, or the #2849
// process-wide live-Guard count). Push/broadcast sender gate (#2849/#3613)
// keys on this OR this_fiber_real — never on a soft-only depth.
extern "C" int aura_evaluator_mutation_boundary_held_nonlocal() noexcept;

// Issue #2184: process-wide steal snapshot mismatch counter
// (depth/held/yield inconsistent after resume or under steal).
extern "C" void aura_dump_fiber_states();
extern "C" std::uint64_t aura_pressure_isolated_fibers_total();
extern "C" bool aura_isolate_current_fiber_for_memory_pressure();
extern "C" std::uint64_t aura_fiber_static_mutation_steal_snapshot_mismatch_total();

// Issue #2310: process-wide force-deopt counter bumped whenever a
// steal snapshot inconsistency triggers fail-closed (force-deopt +
// full refresh under exclusive recovery). Distinct from
// mutation_steal_snapshot_mismatch_total_ which is observed-only —
// this is the actual fail-closed enforcement counter for production.
extern "C" std::uint64_t aura_fiber_static_steal_snapshot_mismatch_force_deopt_total();
// Issue #2346: resume hard-fail total (fail-closed canary).
extern "C" std::uint64_t aura_fiber_static_steal_snapshot_hard_fail_total();
// Issue #2518: resume safety ticket mismatch total (sample seq ≠ current).
extern "C" std::uint64_t aura_fiber_static_steal_safety_ticket_mismatch_total();
// Issue #2677: LayoutStamp resume mismatch total (process-wide Fiber static).
extern "C" std::uint64_t aura_fiber_static_layout_stamp_resume_mismatch_total();
// Issue #2779: sum of the three #2677 resume fence counters (one alert).
extern "C" std::uint64_t aura_fiber_static_resume_fence_fail_total();

// Issue #451: C-linkage shim for Fiber's static GC-pause
// counter (defined in fiber.cpp / fiber_bridge.cpp).
extern "C" std::uint64_t aura_fiber_static_gc_pause_attributed_to_mutation();

// Issue #783: C-linkage shims for the refined work-steal
// metrics (outermost vs inner MutationBoundary split +
// cross-fiber safe steal). All process-wide aggregates
// bumped from WorkerThread::steal() alongside the
// per-Fiber counters. The (query:orchestration-steal-
// outermost-stats) primitive reads these.
extern "C" std::uint64_t aura_fiber_static_steal_outermost_mutation_boundary_total();
extern "C" std::uint64_t aura_fiber_static_steal_inner_mutation_boundary_deferred_total();
extern "C" std::uint64_t aura_fiber_static_cross_fiber_mutation_safe_steal_total();

namespace aura::serve {

// Issue #3525: ctor inherit / no-parent sentinel for assigned_tenant_id_.
// Distinct from 0 so resume mismatch cannot short-circuit (0 previously
// muted JIT worker / eval-flat / test fibers). Not a real tenant id —
// TenantScope is not installed for this value. Mailbox uses
// has_assigned_tenant() so deliver does not flood SE on unset fibers.
inline constexpr std::uint64_t kUnsetTenant = ~std::uint64_t{0};

// Forward declare (full type in scheduler.h) — used by Fiber owner back-pointer.
class Scheduler;
class Fiber;

// Issue #5449: an armed park deadline is published into the owner
// Scheduler's deadline heap (and the IO loop is kicked if it is already
// blocked in epoll_wait). Defined in scheduler.cpp; a no-op while no
// scheduler loop is installed (thread backend).
void scheduler_note_park_deadline(Fiber* fiber, std::uint64_t deadline_ns,
                                  std::uint64_t generation) noexcept;

// Issue #3369: forward declare (full type in multi_fiber_mailbox.h) —
// used by Fiber::mailbox_ back-pointer so the steal-complete strong def
// can walk pending held_ref messages under the mailbox mutex without
// inventing a process-global AgentRegistry. MultiFiberMailbox::attach
// sets the pointer when the fiber is bound; detach clears it on detach.
namespace mf_mailbox {
    class MultiFiberMailbox;
} // namespace mf_mailbox

// ── Yield reason — why a fiber yielded (Issue #31) ────
// Used by the scheduler to determine if a fiber is at a safe
// point to steal. Only fibers that yielded for Explicit or
// MutationBoundary reasons can be safely stolen — they have
// completed an operation and their state is consistent.
// Fibers in Waiting or BlockingIO have an eventfd pending
// and should not be moved between workers.
enum class YieldReason : uint8_t {
    BlockingIO,        // waiting for external IO (eventfd)
    MutationBoundary,  // yield after completing a mutation/ast:* op
    Explicit,          // explicit yield() call
    SchedulerSteal,    // fiber was stolen by another worker
    OperationBoundary, // yield at sender/receiver boundary (exec adapter)
    PassPipeline,      // yield between incremental pass-pipeline stages (#494)
};

// Issue #2184: atomic MutationSafetySnapshot for steal decisions.
// depth from victim mutation_stack_storage_; held + defuse_version from
// fiber-local mirrors published on Guard enter/exit / checkpoint push
// / resume sync (seqlock — no torn depth/held pair under TSan).
// Contract: live outermost Guard on F's evaluator ⟺ snapshot.held
// (or depth>0 under soft orch agent window) ⇒ steal unsafe.
struct MutationSafetySnapshot {
    std::size_t depth = 0;
    // Issue #4721: frames pushed by real MutationBoundaryGuards only
    // (orch_soft_frame == false). deliverable-for-mailbox below uses this,
    // so a peer can push to an agent body that is only inside the #2118
    // soft window; steal safety keeps using depth/held unchanged.
    std::size_t real_depth = 0;
    bool held = false;
    std::uint64_t defuse_version = 0;
    YieldReason last_yield = YieldReason::Explicit;
    // Issue #2518: even safety_seq_ at sample time (ticket). Steal captures
    // this; resume must match current even seq or hard-fail (closes the
    // sample→enqueue→steal→resume window after Guard enter/exit).
    std::uint64_t ticket = 0;
};

// Issue #2680: cross-fiber mailbox delivery happens-before contract.
// Mirrors the steal-safety contract (see MutationSafetySnapshot above) for
// the mailbox delivery path. Two fibers sharing one Evaluator MUST NOT
// observe each other's mid-mutation state through mailbox messages:
//
//   - The sender (or any fiber on the shared Evaluator) holds an outermost
//     MutationBoundaryGuard  ⇒  mailbox push / broadcast_fanout defers
//     (Backpressure, not dropped). Receiver becomes deliverable after the
//     outermost Guard exits (depth==0 && !held).
//
//   - The recv path (multi_fiber_mailbox.h L820-821) refuses to park while
//     a boundary is live — Policy A non-blocking empty return + counter.
//
//   - Both push and broadcast_fanout consult `aura_evaluator_mutation_
//     boundary_held()` + `aura_evaluator_mutation_boundary_depth()` (C ABI
//     shims wired by evaluator_fiber_mutation.cpp) so the delivery gate
//     uses the SAME authority as steal safety (per AC2).
//
//   - Issue #2987: after the #2849 depth||held check, mailbox delivery
//     hard-ANDs the same residual StealInvariant table as steal
//     (LayoutStampMatch / TicketFresh / GcDeferClear; EnvFrameOk when
//     the payload carries a held-ref). RejectHard → Backpressure.
//
//   - Soft / observe-only mode keeps the same gate (no behavior change for
//     tests) but bumps the `_soft_observe_total` counter instead of the
//     `_hard_total` counter, so production dashboards distinguish.
//
// Reuses #2184 snapshot for the per-target-fiber check (push / fanout
// guard the receiver's own state in addition to the shared-Evaluator
// check). Zero-cost happy path: a single relaxed load on the deferred
// counter proxy when deferred_depth==0.

// Fiber state
enum class FiberState : uint8_t {
    Ready,   // can be scheduled
    Running, // currently executing on a worker
    Waiting, // waiting for eventfd
    Done,    // completed
};

// 2026-12-09 review: the scheduler used to write state_ from ~20 sites with
// no edge check, so a resurrect (Done -> Running), a duplicate Done, or a
// rewound Running -> Waiting was only ever caught by a chaos soak. The table
// is the single source of truth for legal edges.
//
// Self-transitions are legal: several paths re-stamp the state they already
// hold, and a no-op must never abort (the GC phase-graph lesson from the
// 2026-12-09 contract round).
inline constexpr bool fiber_state_transition_legal(FiberState from, FiberState to) noexcept {
    if (from == to)
        return true;
    switch (from) {
        case FiberState::Ready:
            return to == FiberState::Running || to == FiberState::Waiting || to == FiberState::Done;
        case FiberState::Running:
            return to == FiberState::Ready || to == FiberState::Waiting || to == FiberState::Done;
        case FiberState::Waiting:
            return to == FiberState::Ready || to == FiberState::Running || to == FiberState::Done;
        case FiberState::Done:
            return false; // terminal: no resurrection
    }
    return false;
}

// Issue #1584: structured Fiber::join result.
enum class JoinStatus : uint8_t {
    Ok = 0,        // target(s) completed
    Timeout = 1,   // deadline elapsed before Done
    Cancelled = 2, // joiner cancel requested
    Invalid = 3,   // null / self-join / missing target
    // Issue #2467: target was force-reclaimed via
    // Scheduler::reap_orphans_now but the body fiber is still
    // executing (non-yielding tight loop). Joiner must NOT free
    // shared resources on this path — the body may still touch
    // them. Cleanup is deferred until Fiber destructor runs after
    // state_==Done. Backward-compatible addition (existing callers
    // pattern-match Ok/Timeout/Cancelled/Invalid won't see change).
    Reclaimed = 4,
};

struct JoinResult {
    JoinStatus status = JoinStatus::Ok;
    std::uint64_t wait_us = 0; // wall time spent waiting
};

// Issue #5538: callee-saved register file for the aarch64 fiber switch.
// glibc swapcontext issues two rt_sigprocmask syscalls per hop. The fast
// path saves x19–x30, sp, and the AAPCS callee-saved FP lanes (d8–d15)
// and does not touch the thread signal mask (it is per-thread, not
// per-fiber). Layout is the ABI of aura_fiber_switch; do not reorder.
struct alignas(::aura::scale::kBits16) FiberSwitchCtx {
    std::uint64_t x19 = 0, x20 = 0, x21 = 0, x22 = 0;
    std::uint64_t x23 = 0, x24 = 0, x25 = 0, x26 = 0;
    std::uint64_t x27 = 0, x28 = 0, x29 = 0, x30 = 0;
    std::uint64_t sp = 0;
    std::uint64_t pad = 0; // keep d8 16-byte aligned for stp
    std::uint64_t d8 = 0, d9 = 0, d10 = 0, d11 = 0;
    std::uint64_t d12 = 0, d13 = 0, d14 = 0, d15 = 0;
};

// ── Fiber — stackful coroutine with ucontext ───────────
// Each fiber has its own stack (mmap'd with guard page, recycled after
// Done) and an eventfd for scheduler wakeup. The eventfd is created on
// the first wait, not at construction.
class Fiber {
public:
    using Func = std::function<void()>;

    // Issue #6319: default stack reduced from 2 MiB to 512 KiB (overridable via
    // AURA_FIBER_STACK_KB).
    static constexpr size_t kDefaultStackSize = 512uz * ::aura::scale::kOneK;
    static size_t default_stack_size() noexcept;

    Fiber(Func func, size_t stack_size = default_stack_size());
    ~Fiber();

    // Non-copyable, movable
    Fiber(const Fiber&) = delete;
    Fiber& operator=(const Fiber&) = delete;
    Fiber(Fiber&&) = delete;
    Fiber& operator=(Fiber&&) = delete;

    // Switch FROM worker TO this fiber.
    // The worker saves its own loop context via thread_local.
    // After the fiber yields, control returns to the worker's loop.
    void resume();

    // Switch FROM this fiber TO the current worker's loop context.
    // Static — uses thread_local g_worker_ctx.
    static void yield();

    // Yield with reason — allows scheduler to make safe-steal decisions.
    // Fibers that yield with BlockingIO will not be stolen; fibers that
    // yield with MutationBoundary or Explicit are safe to steal.
    static void yield(YieldReason reason);

    // Issue #4853: the trampoline's hand-back after the body returns. This
    // must never be gated by the mutation-boundary / soft-orch-window check:
    // the body is already done, the fiber will not run again, and the swap
    // cannot deadlock. A gated (rejected) completion yield returned from the
    // body entry with uc_link == nullptr, so libc called exit() and killed
    // the process while another fiber was still joining.
    static void yield_completion();

    // Current yield reason (for the scheduler to inspect)
    YieldReason last_yield_reason() const { return last_yield_reason_; }
    void set_yield_reason(YieldReason reason) { last_yield_reason_ = reason; }

    // Check if a GC safepoint has been requested (P2).
    // If so, block until the GC phase returns to None.
    // Called from yield() and alloc() paths.
    // Implementation in fiber.cpp (to avoid inline issues with C++26 modules).
    static void check_gc_safepoint();

    // Issue #2549: reason-class candidate filter only.
    // True when last_yield is Explicit / MutationBoundary / OperationBoundary /
    // PassPipeline. Does NOT consult MutationSafetySnapshot (depth / held).
    // Steal safety is defined solely by MutationSafetySnapshot; reason class
    // is only a candidate filter. Prefer is_stealable() / is_stealable(snap)
    // for enqueue decisions.
    [[nodiscard]] bool is_steal_candidate() const noexcept {
        auto reason = last_yield_reason_.load(std::memory_order_acquire);
        return reason == YieldReason::Explicit || reason == YieldReason::MutationBoundary ||
               reason == YieldReason::OperationBoundary || reason == YieldReason::PassPipeline;
    }

    // Issue #2549: candidate filter from a pre-sampled snapshot (zero extra
    // yield-reason load when snap already held on the steal path).
    [[nodiscard]] bool is_steal_candidate(const MutationSafetySnapshot& snap) const noexcept {
        return snap.last_yield == YieldReason::Explicit ||
               snap.last_yield == YieldReason::MutationBoundary ||
               snap.last_yield == YieldReason::OperationBoundary ||
               snap.last_yield == YieldReason::PassPipeline;
    }

    // Issue #2549: authoritative steal-safe predicate.
    // is_steal_candidate() && is_at_mutation_boundary_safe() — returns false
    // when depth>0 or held under MutationBoundary (matches snapshot contract).
    // Happy path: one reason load + one snapshot sample (AC5: no extra atomics
    // beyond the existing safe probe). Prefer the snap overload when a
    // MutationSafetySnapshot is already held.
    [[nodiscard]] bool is_stealable() const noexcept {
        return is_steal_candidate() && is_at_mutation_boundary_safe();
    }

    // Issue #2549: joint decision from one pre-sampled snapshot (try_steal_from).
    [[nodiscard]] bool is_stealable(const MutationSafetySnapshot& s) const noexcept {
        return is_steal_candidate(s) && is_at_mutation_boundary_safe(s);
    }

    // Issue #2184: one acquire-ordered sample for steal path.
    // depth from victim mutation_stack_storage_ (not thief TLS);
    // held / defuse from fiber-local seqlock mirrors.
    [[nodiscard]] MutationSafetySnapshot mutation_safety_snapshot() const noexcept {
        MutationSafetySnapshot s;
        // Seqlock read of held/defuse mirrors (AC3: no torn pair).
        // Issue #2518: capture even seq as ticket for sample→resume check.
        for (;;) {
            const auto seq1 = safety_seq_.load(std::memory_order_acquire);
            if (seq1 & 1u)
                continue; // writer in progress
            s.held = held_mirror_.load(std::memory_order_relaxed) != 0;
            s.defuse_version = defuse_mirror_.load(std::memory_order_relaxed);
            // Issue #6344: keep payload loads before the closing seq sample.
            aura::util::thread_fence(std::memory_order_acquire);
            const auto seq2 = safety_seq_.load(std::memory_order_relaxed);
            if (seq1 == seq2) {
                s.ticket = seq1; // even stable seq at sample time
                break;
            }
        }
        s.depth = aura_evaluator_mutation_stack_depth_from_ptr(
            mutation_stack_storage_.load(std::memory_order_acquire));
        // Issue #4721: same storage, real-Guard-only count (soft orch
        // frames excluded) — mailbox delivery keys on this.
        s.real_depth = aura_evaluator_mutation_stack_real_depth_from_ptr(
            mutation_stack_storage_.load(std::memory_order_acquire));
        s.last_yield = last_yield_reason_.load(std::memory_order_acquire);
        return s;
    }

    // Issue #2518: current even safety_seq_ (one acquire load; spin if odd).
    // Cost: single atomic load on happy (even) path (AC4).
    [[nodiscard]] std::uint64_t current_safety_ticket() const noexcept {
        auto seq = safety_seq_.load(std::memory_order_acquire);
        while (seq & 1u)
            seq = safety_seq_.load(std::memory_order_acquire);
        return seq;
    }

    // Issue #2518: steal success stamps resume ticket from sample snap.
    void set_resume_safety_ticket(std::uint64_t ticket) noexcept {
        resume_safety_ticket_ = ticket;
        has_resume_safety_ticket_ = true;
    }
    void clear_resume_safety_ticket() noexcept {
        has_resume_safety_ticket_ = false;
        resume_safety_ticket_ = 0;
    }
    [[nodiscard]] bool has_resume_safety_ticket() const noexcept {
        return has_resume_safety_ticket_;
    }
    [[nodiscard]] std::uint64_t resume_safety_ticket() const noexcept {
        return resume_safety_ticket_;
    }

    // Issue #2954: per-Fiber steal decision window (replaces process-wide
    // g_steal_safety_decision_mu for #2901 residual hard-AND + ticket stamp).
    // Concurrent steals of *different* fibers no longer serialize. Same-fiber
    // concurrent decision is rare; try_begin CAS-spins with contention counter
    // owned by steal_safety. Happy path: one CAS acquire + one release store.
    [[nodiscard]] bool try_begin_steal_decision() noexcept {
        std::uint8_t expected = 0;
        return steal_decision_busy_.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                                            std::memory_order_acquire);
    }
    void end_steal_decision() noexcept { steal_decision_busy_.store(0, std::memory_order_release); }
    [[nodiscard]] bool steal_decision_busy() const noexcept {
        return steal_decision_busy_.load(std::memory_order_acquire) != 0;
    }

    // Issue #2184: publish fiber-visible held/defuse mirrors (Guard
    // enter/exit, checkpoint push/pop, resume sync). Seqlock write.
    void publish_mutation_safety_mirrors(std::size_t depth, bool held,
                                         std::uint64_t defuse_version) noexcept {
        (void)depth; // depth is authoritative from mutation_stack_storage_
        safety_seq_.fetch_add(1, std::memory_order_release); // odd = writing
        // Issue #6344: keep mirror stores after the odd marker on weak memory.
        aura::util::thread_fence(std::memory_order_acq_rel);
        held_mirror_.store(held ? 1u : 0u, std::memory_order_relaxed);
        defuse_mirror_.store(defuse_version, std::memory_order_relaxed);
        safety_seq_.fetch_add(1, std::memory_order_release); // even = stable
    }

    // Issue #438 / #588 / #1254 / #2115 / #2118 / #2184: depth-safe mutation
    // boundary probe for work-stealing. Uses MutationSafetySnapshot so
    // depth + held + yield are one logical sample (not separate loads).
    //
    // Returns true if steal is safe at this yield point:
    //   - not an orch agent soft-boundary window with depth>0 / held, AND
    //   - not held (outermost Guard live), AND
    //   - yield reason is not MutationBoundary, OR
    //   - yield is MutationBoundary and depth==0 && !held.
    [[nodiscard]] bool is_at_mutation_boundary_safe() const noexcept {
        return is_at_mutation_boundary_safe(mutation_safety_snapshot());
    }

    // Issue #2184: evaluate safety from a pre-sampled snapshot (try_steal_from
    // samples once and reuses for metrics).
    [[nodiscard]] bool
    is_at_mutation_boundary_safe(const MutationSafetySnapshot& s) const noexcept {
        // Issue #2118: orch agent soft boundary + (depth>0 | held) → never safe.
        // Issue #2515: soft path now publishes held_mirror_ via the same
        // publish_mutation_safety_mirrors the full Guard path uses
        // (orch_soft_boundary_enter/exit in evaluator_fiber_mutation.cpp).
        // Pre-check below stays identical — soft + full agree on the
        // depth/held input.
        if (orch_agent_boundary_active() && (s.depth > 0 || s.held))
            return false;
        // Outermost Guard live (held) → never steal-safe (#2184 contract).
        if (s.held)
            return false;
        if (s.last_yield != YieldReason::MutationBoundary)
            return true;
        // Issue #588 + #1254 + #2115 + #2184: only depth==0 && !held is safe.
        return s.depth == 0 && !s.held;
    }

    // Issue #4721: mailbox DELIVERY safety (push / broadcast_fanout target
    // gate). Distinct from is_at_mutation_boundary_safe above on purpose:
    // that predicate must keep returning false for the #2118 soft orch
    // window (stealing a body mid-window is unsafe), while a peer pushing a
    // message to a body that is only inside that window must be admitted —
    // the window holds no workspace_mtx_ and no rollback checkpoint, so
    // enqueueing cannot expose mid-mutation state, and the body's own pop
    // is gated on the same real-frame truth. Only a REAL Guard frame
    // (real_depth > 0) defers (#2312/#2680 contract kept for that case).
    [[nodiscard]] bool is_mailbox_deliverable(const MutationSafetySnapshot& s) const noexcept {
        return s.real_depth == 0;
    }

    // Issue #2184: post-resume / steal invariant — depth>0 implies
    // MutationBoundary yield (or orch agent window). Returns true on mismatch.
    [[nodiscard]] bool
    mutation_safety_snapshot_inconsistent(const MutationSafetySnapshot& s) const noexcept {
        if (s.depth > 0 && s.last_yield != YieldReason::MutationBoundary &&
            !orch_agent_boundary_active())
            return true;
        // held without depth under MB yield is allowed briefly during
        // outermost enter; held with depth==0 after exit is a bug.
        if (s.held && s.depth == 0 && s.last_yield == YieldReason::MutationBoundary)
            return false; // enter path may publish held before stack push
        return false;
    }

    static void bump_mutation_steal_snapshot_mismatch() noexcept {
        mutation_steal_snapshot_mismatch_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t mutation_steal_snapshot_mismatch_total() noexcept {
        return mutation_steal_snapshot_mismatch_total_.load(std::memory_order_relaxed);
    }
    // Issue #2310: process-wide force-deopt counter. Bumped by
    // aura_force_deopt_on_steal_snapshot_mismatch (C ABI hook in
    // aura_jit_bridge.cpp / evaluator_fiber_mutation.cpp) on every
    // fail-closed trigger. Distinct from
    // mutation_steal_snapshot_mismatch_total_ — that one is observed-
    // only (soft metric); this one is the actual enforcement counter.
    // See WorkerThread::try_steal_from for the call site.
    static void bump_steal_snapshot_mismatch_force_deopt() noexcept {
        steal_snapshot_mismatch_force_deopt_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t steal_snapshot_mismatch_force_deopt_total() noexcept {
        return steal_snapshot_mismatch_force_deopt_total_.load(std::memory_order_relaxed);
    }
    // Issue #2346: resume hard-fail counter (fail-closed canary). Distinct
    // from force-deopt (#2310 steal path) and observed-only mismatch (#2184).
    static void bump_steal_snapshot_hard_fail() noexcept {
        steal_snapshot_hard_fail_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t steal_snapshot_hard_fail_total() noexcept {
        return steal_snapshot_hard_fail_total_.load(std::memory_order_relaxed);
    }
    // Issue #2518: resume ticket mismatch (sample seq ≠ current seq).
    static void bump_steal_safety_ticket_mismatch() noexcept {
        steal_safety_ticket_mismatch_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t steal_safety_ticket_mismatch_total() noexcept {
        return steal_safety_ticket_mismatch_total_.load(std::memory_order_relaxed);
    }
    // Issue #2346 / #2518: post-sync resume invariant. Samples one snapshot.
    // Soft → bump mismatch, return true (continue). Hard → bump mismatch +
    // hard-fail, mark cancel/Done, return false (no swapcontext).
    // Issue #2518: if resume_safety_ticket_ set (steal path) and current
    // even seq ≠ ticket → treat as inconsistent (Guard enter/exit mid-window).
    // Happy path: one snapshot load (+ ticket compare if set).
    // Tests may call this directly with injected ticket / mirrors.
    // Issue #2702: production hard-fail on resume-time snapshot
    // inconsistency or ticket mismatch. AC1 — production lock ⇒
    // request_cancel + set_state(Done), no swapcontext body. AC2 — Soft
    // / test override: metric-only continue (existing Soft ergonomics).
    // AC3 — ticket is one-shot (cleared after check). AC4 — ticket
    // stamped only on Ok steal safety transaction (#2699); resume
    // never sees a ticket from a RejectHard path. Implementation lives
    // in fiber.cpp::check_and_enforce_resume_snapshot_invariant; the
    // counters + linter verify the contract.
    [[nodiscard]] bool check_and_enforce_resume_snapshot_invariant() noexcept;
    // Issue #2677: consolidated resume invariant — single call site from
    // Fiber::resume. Checks BOTH resume-safety-ticket (via
    // check_and_enforce_resume_snapshot_invariant) AND LayoutStamp fence
    // (via aura_evaluator_check_resume_layout_stamp C ABI). Mismatch on
    // either fails-closed under Hard / bumps mismatch counter under Soft.
    // Replaces the previous two-fence split (ticket in fiber.cpp,
    // LayoutStamp in evaluator_fiber_mutation.cpp) and is now the
    // single resume-time invariant. CLI test override still
    // `set_steal_snapshot_soft_for_test(true)` keeps Soft ergonomics.
    [[nodiscard]] bool check_and_enforce_resume_invariants() noexcept;
    // Issue #2677: per-Fiber static counter for LayoutStamp mismatch on
    // resume (process-wide aggregate mirrors the per-CompilerMetrics
    // counter, exposed so primitive query keys can read the global
    // total without walking fibers). Bumped by
    // aura_evaluator_check_resume_layout_stamp (strong def in
    // evaluator_fiber_mutation.cpp) on every fresh-check fail.
    static void bump_layout_stamp_resume_mismatch() noexcept {
        layout_stamp_resume_mismatch_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t layout_stamp_resume_mismatch_total() noexcept {
        return layout_stamp_resume_mismatch_total_.load(std::memory_order_relaxed);
    }
    // Issue #2779: aggregate of the three #2677 resume fence counters
    // (steal_snapshot_hard_fail_total + steal_safety_ticket_mismatch_total
    // + layout_stamp_resume_mismatch_total). Three relaxed loads —
    // near-zero cost. Production alerts use this single sum; the same
    // operator playbook applies regardless of which fence tripped
    // (investigate recent steal + force recompile). Per-fence keys
    // remain for breakdown.
    [[nodiscard]] static std::uint64_t resume_fence_fail_total() noexcept {
        return steal_snapshot_hard_fail_total() + steal_safety_ticket_mismatch_total() +
               layout_stamp_resume_mismatch_total();
    }

    // Issue #2118: set when orch agent body soft-registers mutation depth
    // (lightweight; not a full MutationBoundaryGuard — fiber stack limit).
    [[nodiscard]] bool orch_agent_boundary_active() const noexcept {
        return orch_agent_boundary_active_.load(std::memory_order_acquire);
    }
    void set_orch_agent_boundary_active(bool v) noexcept {
        orch_agent_boundary_active_.store(v, std::memory_order_release);
    }

    // Issue #4853: set while this fiber waits inside Fiber::join. The
    // orch agent-body window (#2118) is SOFT: it holds no workspace_mtx_
    // and no rollback checkpoint. A join wait inside it must hand the turn
    // to the scope children it waits for — with the yield blocked, the wait
    // busy-spun its worker thread and the children assigned to that worker
    // never ran (the inner scope-join-all timed out with short counts).
    // Only the join's own EXPLICIT yield is allowed (it re-queues the fiber
    // as Ready, so it always resumes); the BlockingIO park stays blocked,
    // because a parked fiber inside the window was not re-woken at
    // shutdown and hung the scheduler stop.
    [[nodiscard]] bool join_wait_yield_allowed() const noexcept {
        return join_wait_yield_allowed_.load(std::memory_order_acquire);
    }
    void set_join_wait_yield_allowed(bool v) noexcept {
        join_wait_yield_allowed_.store(v, std::memory_order_release);
    }

    // Issue #4862: the user-visible (fiber:yield) inside the soft orch
    // agent-body window must hand the turn back. Without it a polling body
    // hot-spins and pins its worker thread: under --serve-async-bench (Soft
    // auto workers=1) the parked orch:agent-ask fiber could never be
    // resumed, so the ask hung forever (no reply AND no :timeout-ms). The
    // soft window holds no workspace_mtx_ / rollback checkpoint and this
    // yield re-queues the fiber as Ready (it never parks), so it is safe
    // there. The mailbox park path never sets this flag, so the #4721
    // "no park inside the soft window" contract is unchanged.
    [[nodiscard]] bool soft_window_yield_allowed() const noexcept {
        return soft_window_yield_allowed_.load(std::memory_order_acquire);
    }
    void set_soft_window_yield_allowed(bool v) noexcept {
        soft_window_yield_allowed_.store(v, std::memory_order_release);
    }

    // Issue #4873: set around the hand-back yield in
    // MultiFiberMailbox::recv inside the soft orch agent-body window.
    [[nodiscard]] bool mailbox_wait_yield_allowed() const noexcept {
        return mailbox_wait_yield_allowed_.load(std::memory_order_acquire);
    }
    void set_mailbox_wait_yield_allowed(bool v) noexcept {
        mailbox_wait_yield_allowed_.store(v, std::memory_order_release);
    }

    // Issue #448 / #2115 / #2549: alias of depth-safe API. Historical #448
    // implementation always returned false for MutationBoundary yields
    // (no depth probe), so steal callers that used this name were
    // either over-conservative or — if mixed with is_steal_candidate alone —
    // incomplete. Unified to is_at_mutation_boundary_safe() so all
    // steal decision points share one truth. is_stealable() now also
    // requires this probe (reason class alone is only a candidate filter).
    [[nodiscard]] bool is_at_safe_mutation_boundary() const noexcept {
        return is_at_mutation_boundary_safe();
    }

    // Issue #1254 / #2184: true when yielded at MutationBoundary with
    // depth > 0 (inner nested Guard). Uses snapshot for joint sample.
    [[nodiscard]] bool is_at_inner_mutation_boundary() const noexcept {
        return is_at_inner_mutation_boundary(mutation_safety_snapshot());
    }
    [[nodiscard]] bool
    is_at_inner_mutation_boundary(const MutationSafetySnapshot& s) const noexcept {
        return s.last_yield == YieldReason::MutationBoundary && s.depth > 0;
    }

    // Issue #451: yield_classification() — returns a
    // sub-reason string for the current yield. Used
    // by (query:orchestration-metrics) to break down
    // yields by reason + sub-class. The P0 returns the
    // existing YieldReason as a string; the follow-up
    // adds the sub-reason enum (e.g. MutationBoundary
    // + outermost vs MutationBoundary + inner).
    // Diagnostic wait-site label (set before each scheduler park) so the
    // stale-park watchdog can report what a recovered fiber was waiting on.
    void set_wait_kind(const char* kind, std::uint64_t aux = 0) noexcept {
        wait_kind_.store(kind, std::memory_order_relaxed);
        wait_aux_.store(aux, std::memory_order_relaxed);
    }
    [[nodiscard]] const char* wait_kind() const noexcept {
        return wait_kind_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t wait_aux() const noexcept {
        return wait_aux_.load(std::memory_order_relaxed);
    }
    const char* yield_classification() const {
        switch (last_yield_reason_.load(std::memory_order_acquire)) {
            case YieldReason::BlockingIO:
                return "BlockingIO";
            case YieldReason::MutationBoundary:
                return aura_evaluator_mutation_stack_depth_from_ptr(
                           mutation_stack_storage_.load(std::memory_order_acquire)) == 0
                           ? "MutationBoundary/outermost"
                           : "MutationBoundary/inner";
            case YieldReason::Explicit:
                return "Explicit";
            case YieldReason::SchedulerSteal:
                return "SchedulerSteal";
            case YieldReason::OperationBoundary:
                return "OperationBoundary";
            case YieldReason::PassPipeline:
                return "PassPipeline";
        }
        return "Unknown";
    }
    // Issue #451: orchestration observability
    // accessors (read by the (query:orchestration-metrics)
    // primitive via the C-linkage shim or via direct
    // Fiber access). All relaxed-ordering, stats-only.
    [[nodiscard]] std::uint64_t yield_mutation_boundary_count() const noexcept {
        return yield_mutation_boundary_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t yield_explicit_count() const noexcept {
        return yield_explicit_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t yield_scheduler_steal_count() const noexcept {
        return yield_scheduler_steal_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t yield_blocking_io_count() const noexcept {
        return yield_blocking_io_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t yield_operation_boundary_count() const noexcept {
        return yield_operation_boundary_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t steal_success_count() const noexcept {
        return steal_success_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t steal_deferred_mutation_boundary_count() const noexcept {
        return steal_deferred_mutation_boundary_count_.load(std::memory_order_relaxed);
    }
    // Issue #783: refined split (outermost vs inner) for
    // the (query:orchestration-steal-outermost-stats)
    // primitive. Per-Fiber counters; the process-wide
    // aggregate is read via the static C-linkage shim.
    [[nodiscard]] std::uint64_t steal_outermost_mutation_boundary_count() const noexcept {
        return steal_outermost_mutation_boundary_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t steal_inner_mutation_boundary_deferred_count() const noexcept {
        return steal_inner_mutation_boundary_deferred_count_.load(std::memory_order_relaxed);
    }
    // Issue #1492: temporary steal-priority boost after starvation
    // mitigation (inner MutationBoundary defer path). Cleared on
    // successful steal (outermost-safe) so boost is one-shot.
    void apply_steal_priority_boost() noexcept {
        steal_priority_boost_.store(1, std::memory_order_release);
    }
    [[nodiscard]] bool has_steal_priority_boost() const noexcept {
        return steal_priority_boost_.load(std::memory_order_acquire) != 0;
    }
    void clear_steal_priority_boost() noexcept {
        steal_priority_boost_.store(0, std::memory_order_release);
    }
    // Issue #2253: last-hold accessor (microseconds). Set by
    // Scheduler::on_long_mutation_held on outermost Guard dtor.
    [[nodiscard]] std::uint64_t last_hold_us() const noexcept {
        return last_hold_us_.load(std::memory_order_acquire);
    }
    void set_last_hold_us(std::uint64_t us) noexcept {
        last_hold_us_.store(us, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t cross_fiber_mutation_safe_steal_count() const noexcept {
        return cross_fiber_mutation_safe_steal_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t gc_pause_attributed_to_mutation_count() const noexcept {
        return gc_pause_attributed_to_mutation_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t static_gc_pause_attributed_to_mutation_total() noexcept {
        return static_gc_pause_attributed_to_mutation_count_.load(std::memory_order_relaxed);
    }
    // Issue #783: static aggregate accessors for the
    // refined steal counters. Mirror static_gc_pause_...
    // _total(). Read by the C-linkage shim (fiber.cpp)
    // which is called by the
    // (query:orchestration-steal-outermost-stats)
    // primitive.
    [[nodiscard]] static std::uint64_t static_steal_outermost_mutation_boundary_total() noexcept {
        return static_steal_outermost_mutation_boundary_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t
    static_steal_inner_mutation_boundary_deferred_total() noexcept {
        return static_steal_inner_mutation_boundary_deferred_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t static_cross_fiber_mutation_safe_steal_total() noexcept {
        return static_cross_fiber_mutation_safe_steal_count_.load(std::memory_order_relaxed);
    }
    // Issue #451: bump helpers (called by Fiber::yield()
    // + Fiber::check_gc_safepoint() + the work-steal path
    // follow-up).
    void bump_yield_mutation_boundary() noexcept {
        yield_mutation_boundary_count_.fetch_add(1, std::memory_order_relaxed);
        static_yield_mutation_boundary_total_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2119: process-wide MB yield count (all fibers).
    [[nodiscard]] static std::uint64_t static_yield_mutation_boundary_total() noexcept {
        return static_yield_mutation_boundary_total_.load(std::memory_order_relaxed);
    }
    // Issue #2200: process-wide rejects of yield under MutationBoundary
    // held/depth (no swapcontext). Agent / stress tests read this.
    [[nodiscard]] static std::uint64_t yield_while_mutation_held_total() noexcept;
    // Issue #2119: timestamp (steady ns) when last MB yield began; 0 if none.
    void note_mutation_boundary_yield_enter_ns(std::uint64_t ns) noexcept {
        mb_yield_enter_ns_.store(ns, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t mutation_boundary_yield_enter_ns() const noexcept {
        return mb_yield_enter_ns_.load(std::memory_order_relaxed);
    }
    void clear_mutation_boundary_yield_enter_ns() noexcept {
        mb_yield_enter_ns_.store(0, std::memory_order_relaxed);
    }
    void bump_yield_explicit() noexcept {
        yield_explicit_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_yield_scheduler_steal() noexcept {
        yield_scheduler_steal_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_yield_blocking_io() noexcept {
        yield_blocking_io_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_yield_operation_boundary() noexcept {
        yield_operation_boundary_count_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #1085: PassPipeline has its own counter (not Explicit).
    void bump_yield_pass_pipeline() noexcept {
        yield_pass_pipeline_count_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t yield_pass_pipeline_count() const noexcept {
        return yield_pass_pipeline_count_.load(std::memory_order_relaxed);
    }
    void bump_steal_success() noexcept {
        steal_success_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_steal_deferred_mutation_boundary() noexcept {
        steal_deferred_mutation_boundary_count_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #783: bump helpers for the refined split.
    // Each bumps the per-Fiber counter AND the
    // process-wide static aggregate so the primitive
    // can read a global total without walking fibers.
    void bump_steal_outermost_mutation_boundary() noexcept {
        steal_outermost_mutation_boundary_count_.fetch_add(1, std::memory_order_relaxed);
        static_steal_outermost_mutation_boundary_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_steal_inner_mutation_boundary_deferred() noexcept {
        steal_inner_mutation_boundary_deferred_count_.fetch_add(1, std::memory_order_relaxed);
        static_steal_inner_mutation_boundary_deferred_count_.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
    void bump_cross_fiber_mutation_safe_steal() noexcept {
        cross_fiber_mutation_safe_steal_count_.fetch_add(1, std::memory_order_relaxed);
        static_cross_fiber_mutation_safe_steal_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void bump_gc_pause_attributed_to_mutation() noexcept {
        gc_pause_attributed_to_mutation_count_.fetch_add(1, std::memory_order_relaxed);
    }

    // Worker affinity (P2): -1 = any worker, 0..N-1 = specific worker
    int affinity() const { return affinity_; }
    void set_affinity(int worker_id) { affinity_ = worker_id; }
    // Issue #5528: pin a running fiber to the worker executing it so a
    // BlockingIO park resumes on the same OS thread. A fiber can hold a
    // thread-affine recursive mutex (eval M1 #4711 / exec M2 #4717) across
    // a join wait; waking it on another worker turns the eventual unlock
    // into a non-owner no-op and leaves the mutex owned by an idle worker
    // (observed as a host eval blocked after the in-fiber batch returned).
    // Returns true and stores the previous affinity in `prev` when pinned;
    // the caller restores it after the resume.
    bool pin_to_running_worker(int& prev) noexcept;

    // Accessors
    uint64_t id() const { return id_; }
    // Issue #5211: actual PROT_NONE guard region before stack_.
    std::size_t guard_size() const noexcept { return guard_size_; }
    FiberState state() const { return state_.load(std::memory_order_acquire); }
    // Issue #5950: lock_order ranks follow the logical fiber, not the OS
    // thread. Fiber::yield saves here; Fiber::resume restores here.
    std::uint32_t* lock_depth_storage() noexcept { return lock_depths_.data(); }
    // Issue #5950: pointer slot for the active aura_ext ExtCallRootScope.
    // Read by ffi_primitives_impl through an extern C hook so roots follow
    // the logical fiber without relying on worker-thread TLS across switches.
    void** ext_call_roots_slot() noexcept { return &ext_call_roots_; }
    // Issue #6164: pointer slot for the active AuraExtHostFrame so extension
    // host bindings follow the logical fiber across worker thread switches.
    void** ext_host_binding_slot() noexcept { return &ext_host_binding_; }

    // Issue #4883: offload wait generation. A completion carries the
    // generation observed at submit time; a late completion for an older
    // wait (or a reaped fiber) is dropped instead of resuming the wrong park.
    std::uint64_t wait_generation() const noexcept {
        return wait_gen_.load(std::memory_order_acquire);
    }
    std::uint64_t bump_wait_generation() noexcept {
        return wait_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    void set_state(FiberState s) {
        // 2026-12-09 review: a debug-only edge gate. Release keeps the plain
        // release store (no read, no policy change): a state machine bug then
        // still surfaces in debug/ASan runs and chaos soaks, but production
        // cannot newly wedge a worker on a missing edge.
#if !defined(NDEBUG)
        contract_assert(fiber_state_transition_legal(state_.load(std::memory_order_acquire), s));
#endif
        state_.store(s, std::memory_order_release);
    }
    // Issue #5528: a deadline park is only woken by the owner
    // scheduler's run loop (Scheduler::take_expired_park_deadlines). A fiber
    // with no owner scheduler (thread backend) has no deadline consumer, so
    // parking it would strand the fiber forever.
    [[nodiscard]] bool deadline_park_supported() const noexcept { return owner_sched_ != nullptr; }
    // Issue #2554 / #4506: a timed park records the wall-clock deadline at
    // which the scheduler must re-queue this fiber. A fiber parked as
    // Waiting has no attacher to write its eventfd, so without this the
    // deadline would never be re-checked (the #2554 regression).
    //
    // Issue #5449: the deadline is also pushed into the Scheduler's ordered
    // priority queue (min-heap) so the IO loop no longer scans every owned
    // fiber on each turn. The generation lets the heap discard a stale
    // entry when this fiber is woken early, re-arms, or is done.
    void set_park_deadline_ms(int timeout_ms) {
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        const std::uint64_t deadline_ns = static_cast<std::uint64_t>(now_ns) +
                                          static_cast<std::uint64_t>(timeout_ms) * 1000000ULL;
        const std::uint64_t gen = park_deadline_gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
        park_deadline_ns_.store(deadline_ns, std::memory_order_release);
        // Issue #5444: a deadline armed while the IO loop is already inside
        // epoll_wait must kick it out, so the loop recomputes its timeout.
        scheduler_note_park_deadline(this, deadline_ns, gen);
    }
    std::uint64_t park_deadline_ns() const {
        return park_deadline_ns_.load(std::memory_order_acquire);
    }
    // Issue #5449: bump the generation even when no new deadline is armed so
    // a heap entry left from the previous park is recognised as stale.
    void clear_park_deadline() {
        park_deadline_gen_.fetch_add(1, std::memory_order_acq_rel);
        park_deadline_ns_.store(0, std::memory_order_release);
    }
    // Issue #5538 / #4079: session park hand-off. The waiter stores Intend,
    // rechecks the stdin deque, then yields. The producer either enqueues a
    // fiber that has already reached Parked, or stores Owed so the worker
    // requeues a fiber still inside yield. No timed poll.
    void begin_park_handoff() noexcept;
    void cancel_park_handoff() noexcept;
    // True when the caller must enqueue this fiber (it is fully parked).
    [[nodiscard]] bool note_park_handoff_ready() noexcept;
    // True when the worker must requeue immediately (a line arrived during yield).
    [[nodiscard]] bool commit_park_handoff() noexcept;
    // Issue #5657: offload await park hand-off. Separate 0/1/2/3 cell from
    // the stdin hand-off above: an offload completion that lands while the
    // requester is still inside yield must leave an Owed wake instead of
    // being dropped, and two independent producers must not consume each
    // other's marker.
    void begin_offload_park_handoff() noexcept;
    void cancel_offload_park_handoff() noexcept;
    // True when the completion sink must enqueue this fiber (fully parked).
    [[nodiscard]] bool note_offload_park_ready() noexcept;
    // True when the worker must requeue immediately (completion arrived
    // while the fiber was still swapping out).
    [[nodiscard]] bool commit_offload_park_handoff() noexcept;
    // Arbitration for every non-offload wake (stdin broadcast, eventfd,
    // deadline, watchdog). True when the caller may enqueue the fiber:
    // either it is not parked on offload, or the caller exclusively claimed
    // its offload park. False when another waker owns the wake.
    [[nodiscard]] bool claim_alternative_wake() noexcept;
    // Issue #5716: same four-state Intend/Parked/Owed hand-off for epoll wait_fd.
    void begin_io_park_handoff() noexcept;
    void cancel_io_park_handoff() noexcept;
    [[nodiscard]] bool note_io_park_ready() noexcept;
    [[nodiscard]] bool commit_io_park_handoff() noexcept;
    [[nodiscard]] bool epoll_armed() const noexcept {
        return epoll_armed_.load(std::memory_order_acquire);
    }
    void set_epoll_armed(bool on) noexcept { epoll_armed_.store(on, std::memory_order_release); }
    // Returns the previous value. Scheduler waiting_count_ tracks the edges.
    bool exchange_waiting_counted(bool now) noexcept {
        return waiting_counted_.exchange(now, std::memory_order_acq_rel);
    }
    std::uint64_t park_deadline_generation() const {
        return park_deadline_gen_.load(std::memory_order_acquire);
    }
    // Creates the wake eventfd on first use. Completed-fiber teardown must
    // call eventfd_raw() so a fiber that never waited does not allocate one.
    int eventfd() const;
    [[nodiscard]] int eventfd_raw() const noexcept {
        return eventfd_.load(std::memory_order_acquire);
    }
    // Issue #4176: close the wake eventfd as soon as the fiber is done.
    // Completed fibers stay owned by the Scheduler (owned_fibers_, per
    // #3905/#2468) until ~Scheduler, and ~Fiber only runs then — without
    // an explicit close at on_fiber_done every fiber ever spawned leaked
    // one eventfd for the process lifetime (+1 fd per serve-async
    // oneshot; long Soft serves eventually hit RLIMIT_NOFILE). Defined
    // in fiber.cpp (unistd.h is not included here). Idempotent; ~Fiber's
    // `if (eventfd_ >= 0) ::close` stays as the backstop.
    void close_eventfd() noexcept;
    // Issue #4443: the body has returned and the worker is back from
    // resume(). Unmap the guard page and the stack and drop func_ so a
    // process-static Scheduler does not keep two VMAs and the closure
    // until process exit. The Fiber object stays in owned_fibers_
    // (#3905). A live body, including Reclaimed-pending, is kept.
    // Idempotent, and the single owner of the stack / roots / ctx / arena
    // block: the Done edge on the worker and ~Fiber on a reaping thread can
    // run at the same time, so both go through claim_release_resources()
    // (CAS on done_release_state_) and only the winner frees.
    void release_done_resources() noexcept;
    [[nodiscard]] bool claim_release_resources() noexcept;
    void free_claimed_resources() noexcept;
    // Issue #4890: return the per-fiber mutation / yield checkpoint stacks
    // to their pools (idempotent; called at the Done edge and by ~Fiber).
    void release_checkpoint_storage() noexcept;
    [[nodiscard]] bool done_resources_released() const noexcept;
    // Issue #6340: mark script-spawned fibers (g_fiber_spawn -> fiber:spawn)
    // for grace-period retirement on the IO thread after on_fiber_done.
    void set_auto_retire_on_done(bool enable) noexcept {
        auto_retire_on_done_.store(enable, std::memory_order_release);
    }
    [[nodiscard]] bool auto_retire_on_done() const noexcept {
        return auto_retire_on_done_.load(std::memory_order_acquire);
    }
    // Issue #2467: is_done() now strictly requires state_==Done.
    // Previously returned true for force-reclaimed fibers too
    // (Issue #2227 conflated semantics) — but that let joiners
    // call the cleanup hook (aura_evaluator_on_fiber_join) +
    // release shared resources while the body fiber was STILL
    // EXECUTING on a worker (non-yielding tight loop after the
    // cooperative drain window expired). Use-after-free.
    //
    // New semantics: is_done() means "body has actually finished"
    // (state_==Done). Reclaimed-but-still-running is observable
    // via is_reclaimed(). Fiber::join returns JoinStatus::Reclaimed
    // when the target is reclaimed but state_!=Done (no cleanup
    // hook is called; the joiner must defer cleanup). Cleanup of
    // shared resources is deferred until the Fiber's destructor
    // runs after state_==Done (which only happens when the body
    // actually finishes; for non-yielding bodies this may never
    // happen — accept the leak vs the UAF).
    bool is_done() const { return state_.load(std::memory_order_acquire) == FiberState::Done; }

    // ── Issue #1584: structured join ───────────────────
    // Block the current fiber (or host thread) until `target`
    // reaches Done. Uses Scheduler joiner_map + eventfd when
    // running under the fiber scheduler; host-thread join
    // polls with short sleeps.
    //
    // timeout_ms: nullopt = wait indefinitely; 0 = poll once.
    // Cancel: if the *joiner* has request_cancel(), returns Cancelled.
    [[nodiscard]] static JoinResult join(Fiber* target,
                                         std::optional<std::uint64_t> timeout_ms = std::nullopt);
    // Wait until *all* targets are Done (or first timeout/cancel).
    [[nodiscard]] static JoinResult join(std::span<Fiber* const> targets,
                                         std::optional<std::uint64_t> timeout_ms = std::nullopt);

    // Issue #2498: epoch-scoped off-stack orphan-root table. Body code
    // (Fiber::resume context) can register a drop callback for any
    // global table entry it added (EnvFrame ref, mailbox ref, external
    // handle) so that on hard-reclaim (JoinStatus::Reclaimed path) the
    // global entries are released without touching the body's running
    // stack. Body stack copies remain valid; the off-stack global table
    // is the only thing leaked by design. Idempotent: clear + invoke
    // is a no-op on subsequent calls. Thread-safe: registrations from
    // the body's worker thread; release from the joiner thread.
    void register_orphan_root_release(std::function<void()> drop) noexcept;
    // Issue #4854: body-exit hooks. Runtime state that is keyed by this
    // fiber's id and only meaningful while its body runs (the per-fiber
    // string slab of every Evaluator the body minted into) registers a
    // release here; Fiber::trampoline runs the hooks once, on this fiber,
    // right after the body returns (or its exception is contained), and
    // clears them. A fiber whose body never returns keeps them unrun (the
    // owner reclaims its own state on teardown). Registration and the run
    // happen only on this fiber's own stack, so no lock is needed. A
    // (fn, ctx) pair registered twice runs once.
    using BodyExitHook = void (*)(void* ctx, std::uint64_t fiber_id) noexcept;
    void add_body_exit_hook(BodyExitHook fn, void* ctx) noexcept;
    [[nodiscard]] std::size_t body_exit_hook_count() const noexcept {
        return body_exit_hooks_.size();
    }
    // Issue #3438 / #4031: outermost-Guard linear-keep management (see
    // private members below). Set at production Guard outermost enter;
    // consumed (take = move + disarm) by the scoped drain faces; cleared
    // at successful outermost exit. Issue #4031 also lazy-arms from
    // pin_linear_root when still unarmed (snapshot registry).
    void set_outermost_linear_keep(std::unordered_set<void*> keep) noexcept;
    void clear_outermost_linear_keep() noexcept;
    // Armed? move the keep out + disarm (single-consumer drain).
    bool take_outermost_linear_keep(std::unordered_set<void*>& out) noexcept;
    // Issue #4031: if keep unarmed, snapshot linear_roots + arm (idempotent).
    void maybe_lazy_arm_outermost_linear_keep() noexcept;

    // Returns the number of callbacks invoked (for AC1 metrics).
    std::size_t release_orphan_roots() noexcept;
    // True iff the table has any pending callbacks (for tests).
    [[nodiscard]] bool has_orphan_roots() const noexcept;

    // Issue #2498: process-wide counter for orphan-root drops on
    // Reclaimed (counts callbacks invoked when JoinStatus::Reclaimed
    // returns to a joiner). Accessor for tests + query surface.
    [[nodiscard]] static std::uint64_t orphan_roots_dropped_on_reclaim_total() noexcept;
    // Process-wide HWM of pending orphan roots across all fibers
    // (production observability for AC1 root count bound).
    [[nodiscard]] static std::uint64_t orphan_roots_hwm() noexcept;

    // Cooperative cancellation. Target fibers may poll this
    // flag and exit early; joiners observe Cancelled when their
    // own cancel is set during wait.
    void request_cancel() noexcept { cancel_requested_.store(true, std::memory_order_release); }
    [[nodiscard]] bool is_cancel_requested() const noexcept {
        return cancel_requested_.load(std::memory_order_acquire);
    }
    // Issue #2726: per-fiber pending hold-budget cancel flag. Set by the
    // cross-fiber force-degrade path (aura_evaluator_force_degrade_outermost_holder)
    // when the admitter and the holder run on different fibers; holder
    // observes the flag at the outermost MutationBoundaryGuard Phase-5 exit
    // (and at safepoints) so the Guard exits with failure and releases the
    // workspace_mtx_ exclusive hold. Soft / sandbox=off path does NOT set
    // the flag unless AURA_MUTATION_HOLD_BUDGET_HARD=1 — same gating as
    // #2701/#2720 (zero cost on happy path).
    //
    // Issue #2932: aura_fiber_request_hold_budget_cancel also pairs
    // request_force_safepoint so a non-yielding holder still hits
    // check_gc_safepoint, which calls
    // aura_evaluator_try_hold_budget_fail_closed_at_safepoint to consume
    // the flag + mark_outermost_mutation_failed under production.
    //
    // request_hold_budget_cancel: cross-fiber setter (called from the
    // force-degrade ABI; atomic store under release).
    // Issue #3071: out-of-line so cancel-arm timestamp is stamped next
    // to the flag (scheduler watchdog bounds the remaining in-body
    // non-poll window; no preemptive unlock).
    //
    // consume_hold_budget_cancel: one-shot CAS true→false; returns true iff
    // the flag was set, so the caller can fire mark_outermost_mutation_failed
    // exactly once per request. AC3 — only the outermost Guard poll path
    // and the #2932 safepoint fail-closed path call this (nested guards
    // ignore the flag). Out-of-line so consume also clears the #3071 arm.
    //
    // peek_hold_budget_cancel: read-only diagnostic accessor (relaxed load).
    void request_hold_budget_cancel() noexcept;
    [[nodiscard]] bool consume_hold_budget_cancel() noexcept;
    [[nodiscard]] bool peek_hold_budget_cancel() const noexcept {
        return pending_hold_budget_cancel_.load(std::memory_order_acquire);
    }
    // Issue #3223: victim-worker inbody poll nudge. Set by cross-fiber
    // force_degrade (aura_fiber_request_urgent_inbody_poll). Keeps the
    // inbody arm live across an early safepoint consume so the holder
    // thread can force-release past 2×SLO. Foreign thread never unlocks.
    void request_urgent_inbody_poll() noexcept;
    void clear_urgent_inbody_poll() noexcept;
    [[nodiscard]] bool peek_urgent_inbody_poll() const noexcept {
        return urgent_inbody_poll_.load(std::memory_order_acquire);
    }
    // Issue #2727: per-Fiber durable evaluator identity for precise
    // GC-defer + residual checks in steal_safety (#2721 residual).
    // Replaces the prior mutation_stack_ptr() proxy with a stable,
    // non-null handle on every Fiber that has entered a mutation
    // boundary. Set on MutationBoundaryGuard enter by the owning
    // Evaluator; cleared on exit / cancel (or on dtor) so stale
    // steals cannot observe a previous evaluator.
    //
    // evaluator_id: atomic load (acquire) — hot steal path
    // (aura_fiber_evaluator_id_for_steal_safety callsite).
    // set_evaluator_id: atomic store (release) — Guard enter.
    // clear_evaluator_id: atomic store nullptr (release) — Guard
    // exit / cancel / dtor.
    //
    // AC5: same cost as the prior mutation_stack_ptr() proxy
    // (one atomic load on the hot steal path).
    [[nodiscard]] void* evaluator_id() const noexcept {
        return evaluator_id_.load(std::memory_order_acquire);
    }
    void set_evaluator_id(void* ev) noexcept { evaluator_id_.store(ev, std::memory_order_release); }
    void clear_evaluator_id() noexcept { evaluator_id_.store(nullptr, std::memory_order_release); }
    // Issue #2533: force cooperative safepoint after hard-reclaim so non-yield
    // bodies still hit a bound edge (check_gc_safepoint / yield) and retire
    // still_running. Ok join / cooperative yield pays zero extra (flag unset).
    void request_force_safepoint() noexcept {
        force_safepoint_requested_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool is_force_safepoint_requested() const noexcept {
        return force_safepoint_requested_.load(std::memory_order_acquire);
    }
    // Issue #3133: synthetic YieldReason::MutationBoundary injection — pair
    // force_safepoint_requested with last_yield_reason_ = MutationBoundary so
    // the next cooperative edge (check_gc_safepoint / yield) consumes the
    // hold-budget cancel AND the next resume sees the synthetic yield reason
    // (visible to is_at_mutation_boundary_safe / metric sampling). Closes the
    // #3071/#3035 residual window for non-yielding holders — body must still
    // hit a cooperative edge for consume to fire (no preemption; AC1), but
    // synthetic state is set-and-forget so any later edge completes the chain.
    // Soft / sandbox=off contract: caller gates via
    // mutation_hold_budget_reject_enabled() before invoking.
    // Body (fiber.cpp): force_safepoint_requested_.store(true +
    // last_yield_reason_.store(YieldReason::MutationBoundary.
    void inject_synthetic_mutation_boundary_yield() noexcept;
    // Process-wide metrics (#2533).
    [[nodiscard]] static std::uint64_t residual_force_safepoint_total() noexcept;
    [[nodiscard]] static std::uint64_t residual_cpu_budget_exceeded_total() noexcept;
    // Issue #2636: residual reclaim observability — process-wide body-age
    // gauges + samples counter (set at mark_reclaimed, observed at body
    // exit / Fiber dtor abandon). force_safepoint_on_orphan_total tracks
    // the env-opt-in path explicitly (separate from #2533 unconditional
    // residual_force_safepoint_total_). force_safepoint_on_orphan_enabled
    // returns the cached env-flag value (default true = preserve #2533).
    [[nodiscard]] static std::uint64_t join_drain_residual_body_age_ms_max() noexcept;
    [[nodiscard]] static std::uint64_t join_drain_residual_body_age_ms_sum() noexcept;
    [[nodiscard]] static std::uint64_t join_drain_residual_body_age_samples() noexcept;
    [[nodiscard]] static std::uint64_t force_safepoint_on_orphan_total() noexcept;
    [[nodiscard]] static bool force_safepoint_on_orphan_enabled() noexcept;
    // Issue #2636: per-fiber body-age timestamp — steady_clock ns at
    // mark_reclaimed (0 = no active reclaim). Read+cleared at
    // note_body_exit_if_reclaimed and ~Fiber (abandon path).
    [[nodiscard]] std::uint64_t body_reclaim_start_ns() const noexcept {
        return body_reclaim_start_ns_.load(std::memory_order_acquire);
    }
    void set_body_reclaim_start_ns(std::uint64_t ns) noexcept {
        body_reclaim_start_ns_.store(ns, std::memory_order_release);
    }
    void clear_body_reclaim_start_ns() noexcept {
        body_reclaim_start_ns_.store(0, std::memory_order_release);
    }
    // Issue #2227: owner Scheduler back-pointer accessor. Returns
    // nullptr for fibers created outside a Scheduler (test / host
    // thread / static Fibers); the orch join path skips the
    // hard-reclaim orphan path when this is null.
    [[nodiscard]] Scheduler* owner_sched() const noexcept { return owner_sched_; }
    void set_owner_sched(Scheduler* s) noexcept { owner_sched_ = s; }
    // Issue #3369: primary mailbox back-pointer accessors. Set by
    // MultiFiberMailbox::attach (when the fiber is bound to a mailbox
    // for the first time), cleared by detach. The steal-complete strong
    // def reads this to find the mailbox without to a process-global
    // registry. nullptr for fibers that have never attached to a mailbox.
    [[nodiscard]] mf_mailbox::MultiFiberMailbox* mailbox() const noexcept { return mailbox_; }
    void set_mailbox(mf_mailbox::MultiFiberMailbox* m) noexcept { mailbox_ = m; }
    // Issue #3967: steal-complete seq for attach-time held_ref revalidate.
    // Pre-attach steal still notes here (mailbox_ may be null — #3942).
    // Attach walk only clears stamps when seq advanced since last walk.
    [[nodiscard]] std::uint64_t steal_seq() const noexcept {
        return steal_seq_.load(std::memory_order_relaxed);
    }
    void note_steal_complete_for_held_ref() noexcept {
        steal_seq_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t last_held_ref_revalidate_seq() const noexcept {
        return last_held_ref_revalidate_seq_;
    }
    void set_last_held_ref_revalidate_seq(std::uint64_t v) noexcept {
        last_held_ref_revalidate_seq_ = v;
    }
    // Issue #2227: hard-reclaim flag. Set by Scheduler::reap_orphans_now
    // when the fiber's hard_deadline has passed and !is_done(). Once
    // set, is_done() still returns the body-truth state, but the
    // scheduler treats the fiber as "logically done" (removed from
    // wait_map_ / joiner_map_). Issue #3905: owned_fibers_ keeps the
    // object while the body is live so Reclaimed-pending AgentHandle /
    // name-table / mailbox attachers do not UAF. Bodies that yield
    // post-reclaim are NOT re-dispatched; #2533 request_force_safepoint
    // + cancel nudge residual bodies to cooperative edges so still_running
    // converges (true preemption remains out of scope).
    [[nodiscard]] bool is_reclaimed() const noexcept {
        return reclaimed_.load(std::memory_order_acquire);
    }
    // Issue #2468 residual: true while a WorkerThread may still hold
    // this fiber (in its local queue, or popped and being processed).
    // The reaper must not destroy a fiber with this set — destroying
    // it would leave the worker a dangling pointer (resume-on-reclaimed
    // hot loop → UAF, CI batch segfault). Set on push to a worker
    // queue; cleared when the worker finishes with the fiber (done /
    // waiting / dropped).
    [[nodiscard]] bool is_queued() const noexcept {
        return queued_.load(std::memory_order_acquire);
    }
    void set_queued() noexcept { queued_.store(true, std::memory_order_release); }
    void clear_queued() noexcept { queued_.store(false, std::memory_order_release); }
    // Issue #6180: steady-clock ns stamped when the worker commits a
    // Waiting park (after clear_queued, before arm_waiting_fiber). The
    // scheduler IO watchdog reads it to find fibers parked abnormally
    // long whose deadline/fd/eventfd is already ready (lost-wake fallback).
    // Cleared on resume. Zero cost on the fiber execution hot path.
    void note_parked_since(std::uint64_t ns) noexcept {
        park_since_ns_.store(ns, std::memory_order_release);
    }
    void clear_parked_since() noexcept { park_since_ns_.store(0, std::memory_order_release); }
    [[nodiscard]] std::uint64_t parked_since_ns() const noexcept {
        return park_since_ns_.load(std::memory_order_acquire);
    }
    // Issue #2227 / #2397: set reclaimed_ (idempotent). When the body
    // has not yet returned (state_!=Done), bumps process-wide
    // still-running gauge so operators can distinguish logical
    // reclaim from body still burning CPU/stack. Body exit (or
    // Fiber dtor if abandoned) pairs the gauge.
    void mark_reclaimed() noexcept;
    // Issue #2397: body returned after reclaimed — still-running −1,
    // body-retired +1. Safe to call when not reclaimed (no-op).
    void note_body_exit_if_reclaimed() noexcept;
    // Issue #2397: hard-reap abandon when the Fiber object cannot be
    // destroyed yet (still queued / worker-held). Pairs the still-running
    // gauge without bumping retired — same accounting as ~Fiber, so a
    // later dtor does not double-drop. Joiners already observe reclaimed_.
    void abandon_join_drain_still_running() noexcept;
    // Issue #3905: drop this Fiber from its primary mailbox attachers_
    // (no-op if unbound). Hard-reap belt so mailbox notify cannot walk
    // a Fiber* after maps are dropped; object stays owned until Done /
    // ~Scheduler. Safe while the mailbox is still live (handle / spawn
    // shared_ptr). Idempotent.
    void detach_mailbox_if_attached() noexcept;
    // Issue #2885: per-Fiber still-running flag (true between
    // mark_reclaimed and body-retired). Set in mark_reclaimed (per
    // #2636 sample-window protocol), cleared in body-exit. Read by the
    // Aura (orch:agent-join) hash to surface still-running=1 while the
    // body is alive under hard-reclaim.
    [[nodiscard]] bool still_running_after_reclaim_counted() const noexcept {
        return still_running_after_reclaim_counted_.load(std::memory_order_acquire);
    }
    // Issue #2885: per-Fiber reclaim timestamp (steady_clock ns at
    // mark_reclaimed, 0 if not reclaimed). Backed by body_reclaim_start_ns_
    // (#2636) — set in mark_reclaimed, cleared on body-exit / abandon.
    // Read by the Aura (orch:agent-join) hash to surface reclaim-age-ms =
    // best-effort from mark_reclaimed → now.
    [[nodiscard]] std::int64_t mark_reclaimed_steady_clock_ns() const noexcept {
        return static_cast<std::int64_t>(body_reclaim_start_ns_.load(std::memory_order_acquire));
    }

    // Issue #4299: agents_active one-shot transfer (live-abandon → still
    // live body). Set by transfer_agents_active_oneshot_to_fiber.
    void set_agents_active_oneshot_transferred() noexcept {
        agents_active_oneshot_transferred_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool agents_active_oneshot_transferred() const noexcept {
        return agents_active_oneshot_transferred_.load(std::memory_order_acquire);
    }
    // Consume (exchange-clear) — true for exactly one Done/reap edge.
    [[nodiscard]] bool consume_agents_active_oneshot_transferred() noexcept {
        return agents_active_oneshot_transferred_.exchange(false, std::memory_order_acq_rel);
    }

    // Process-wide join metrics (#1584 / #1595).
    [[nodiscard]] static std::uint64_t join_total() noexcept;
    [[nodiscard]] static std::uint64_t join_timeout_total() noexcept;
    [[nodiscard]] static std::uint64_t join_cancel_total() noexcept;
    // Issue #4231: contained fiber-body exception total — one bump per
    // body whose exception was caught at the trampoline instead of
    // terminating the holder (Soft --serve-async sock/holder death).
    [[nodiscard]] static std::uint64_t fiber_body_exception_total() noexcept;
    // Issue #2467: counter for JoinStatus::Reclaimed returns
    // (target force-reclaimed but body still executing).
    [[nodiscard]] static std::uint64_t join_reclaim_total() noexcept;
    // Issue #2397: reclaimed-but-body-not-returned gauge + retired counter.
    [[nodiscard]] static std::uint64_t join_drain_residual_still_running() noexcept;
    [[nodiscard]] static std::uint64_t join_drain_residual_body_retired_total() noexcept;
    // Issue #2533 accessors declared with request_force_safepoint above.
    [[nodiscard]] static std::uint64_t join_wait_us_total() noexcept;
    [[nodiscard]] static std::uint64_t join_wait_us_max() noexcept;
    // Issue #1595: times join Ok path invoked linear/StableNodeRef enforcement.
    [[nodiscard]] static std::uint64_t join_linear_enforcement_total() noexcept;
    // Issue #1597: coarse join latency histogram (5 buckets, µs edges:
    //   [0]=<100, [1]=<1k, [2]=<10k, [3]=<100k, [4]≥100k).
    static constexpr std::size_t kJoinLatencyHistBuckets = 5;
    [[nodiscard]] static std::uint64_t join_latency_hist(std::size_t bucket) noexcept;
    [[nodiscard]] static std::uint64_t join_latency_hist_sum() noexcept;

    // Issue #213 Cycle 3: per-fiber mutation stack. The
    // Evaluator's enter/exit_mutation_boundary reads/writes
    // this stack (via active_mutation_stack()) instead of a
    // thread_local, so a fiber that migrates between threads
    // brings its stack with it.
    //
    // Type: opaque void* to avoid the circular dep between
    // fiber.h and evaluator.ixx. The Evaluator casts it to
    // `std::vector<MutationCheckpoint>*` and operates on
    // it via the pointer.
    // Issue #1992: getters/setters use atomic load/store
    // (acquire/release). The underlying storage is
    // std::atomic<void*> — see private fields below.
    // Plain read/write would be a data race on
    // concurrent ensure_mutation_stack_ptr init during
    // work-stealing handoff (last-writer wins, one
    // pointer leaks, plus use-after-free risk if the
    // fiber resumes on a stack another fiber still
    // holds a reference to).
    void* mutation_stack_ptr() const noexcept {
        return mutation_stack_storage_.load(std::memory_order_acquire);
    }
    void set_mutation_stack_ptr(void* p) noexcept {
        mutation_stack_storage_.store(p, std::memory_order_release);
    }
    // Issue #1992: CAS for concurrent init. Returns
    // true if the exchange succeeded (expected was
    // nullptr, storage now holds desired). On false,
    // `expected` is updated to the current value so the
    // caller can release its allocation back to the pool
    // and use the winner's pointer.
    bool compare_exchange_mutation_stack_ptr(void*& expected, void* desired) noexcept {
        return mutation_stack_storage_.compare_exchange_weak(
            expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    }
    // Issue #2650 / #2649: per-fiber eval C-stack depth + env-lookup depth.
    // Stackful ucontext fibers share one OS thread; a thread_local depth
    // counter would SUM concurrent fibers on the same worker and trip
    // MAX_C_STACK_DEPTH (700) / MAX_ENV_DEPTH even when each fiber is shallow.
    // Depth lives on the Fiber so yield/resume (g_current_fiber switch)
    // automatically isolates stacks without TLS save/restore.
    [[nodiscard]] std::size_t& eval_c_stack_depth_slot() noexcept { return eval_c_stack_depth_; }
    [[nodiscard]] const std::size_t& eval_c_stack_depth_slot() const noexcept {
        return eval_c_stack_depth_;
    }
    [[nodiscard]] std::size_t& env_lookup_depth_slot() noexcept { return env_lookup_depth_; }
    [[nodiscard]] const std::size_t& env_lookup_depth_slot() const noexcept {
        return env_lookup_depth_;
    }

    // Issue #264: per-fiber yield-boundary checkpoint stack.
    void* yield_checkpoint_ptr() const noexcept {
        return yield_checkpoint_storage_.load(std::memory_order_acquire);
    }
    void set_yield_checkpoint_ptr(void* p) noexcept {
        yield_checkpoint_storage_.store(p, std::memory_order_release);
    }
    // Issue #1992: CAS for yield checkpoint stack init.
    bool compare_exchange_yield_checkpoint_ptr(void*& expected, void* desired) noexcept {
        return yield_checkpoint_storage_.compare_exchange_weak(
            expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    // Issue #1580: steal/resume provenance hints captured at yield so
    // post-resume refresh_stale_frames_after_steal can target the
    // fiber's active EnvFrame / bridge_epoch without a full scan.
    void set_resume_refresh_hints(std::uint64_t env_id, std::uint64_t bridge_epoch) noexcept {
        resume_env_hint_ = env_id;
        resume_bridge_epoch_hint_ = bridge_epoch;
    }
    [[nodiscard]] std::uint64_t resume_env_hint() const noexcept { return resume_env_hint_; }
    [[nodiscard]] std::uint64_t resume_bridge_epoch_hint() const noexcept {
        return resume_bridge_epoch_hint_;
    }
    void clear_resume_refresh_hints() noexcept {
        resume_env_hint_ = 0;
        resume_bridge_epoch_hint_ = 0;
    }
    // Issue #2250: LayoutStamp fence captured at outermost Guard Phase 5
    // exit. On Fiber::resume / refresh_stale_frames_after_steal, the
    // stored stamp is hard-compared vs Evaluator::current_layout_stamp();
    // any mismatch -> bump layout_stamp_resume_mismatch_total + force
    // dual-check (must not execute generation-behind AOT native code).
    void set_resume_layout_stamp(std::uint64_t arena_id, std::uint64_t arena_gen,
                                 std::uint64_t flat_gen, std::uint64_t mutation_epoch,
                                 std::uint64_t env_gen, std::uint64_t defuse,
                                 std::uint64_t shape_version,
                                 std::uint64_t ir_soa_generation = 0) noexcept {
        resume_arena_id_ = arena_id;
        resume_arena_gen_ = arena_gen;
        resume_flat_gen_ = flat_gen;
        resume_mutation_epoch_ = mutation_epoch;
        resume_env_gen_ = env_gen;
        resume_defuse_ = defuse;
        resume_shape_version_ = shape_version;
        resume_ir_soa_generation_ = ir_soa_generation;
        resume_layout_stamp_set_ = 1;
    }
    [[nodiscard]] std::uint64_t resume_arena_id() const noexcept { return resume_arena_id_; }
    [[nodiscard]] std::uint64_t resume_arena_gen() const noexcept { return resume_arena_gen_; }
    [[nodiscard]] std::uint64_t resume_flat_gen() const noexcept { return resume_flat_gen_; }
    [[nodiscard]] std::uint64_t resume_mutation_epoch() const noexcept {
        return resume_mutation_epoch_;
    }
    [[nodiscard]] std::uint64_t resume_env_gen() const noexcept { return resume_env_gen_; }
    [[nodiscard]] std::uint64_t resume_defuse() const noexcept { return resume_defuse_; }
    [[nodiscard]] std::uint64_t resume_shape_version() const noexcept {
        return resume_shape_version_;
    }
    // Issue #2432: 8th LayoutStamp field (IR SoA generation fence).
    [[nodiscard]] std::uint64_t resume_ir_soa_generation() const noexcept {
        return resume_ir_soa_generation_;
    }
    [[nodiscard]] bool has_resume_layout_stamp() const noexcept {
        return resume_layout_stamp_set_ != 0;
    }
    void clear_resume_layout_stamp() noexcept {
        resume_arena_id_ = 0;
        resume_arena_gen_ = 0;
        resume_flat_gen_ = 0;
        resume_mutation_epoch_ = 0;
        resume_env_gen_ = 0;
        resume_defuse_ = 0;
        resume_shape_version_ = 0;
        resume_ir_soa_generation_ = 0;
        resume_layout_stamp_set_ = 0;
    }

    // Issue #2491: assigned_tenant_id accessors (atomic for the
    // orch path that stamps at spawn + the resume hook that reads).
    void set_assigned_tenant_id(std::uint64_t t) noexcept {
        assigned_tenant_id_.store(t, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t assigned_tenant_id() const noexcept {
        return assigned_tenant_id_.load(std::memory_order_acquire);
    }
    // Issue #3525: real stamped tenant (not 0, not kUnsetTenant).
    [[nodiscard]] bool has_assigned_tenant() const noexcept {
        const auto t = assigned_tenant_id();
        return t != 0 && t != kUnsetTenant;
    }
    // Issue #3049: tenant charged at fiber-quota reserve so on_fiber_done
    // releases the same key. Distinct from assigned_tenant_id_ (capability
    // principal) because spawn consumes quota before orch stamps principal.
    void set_quota_tenant_id(std::uint64_t t) noexcept {
        quota_tenant_id_.store(t, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t quota_tenant_id() const noexcept {
        return quota_tenant_id_.load(std::memory_order_acquire);
    }
    // Issue #3048: outermost mutation-session mid captured at Guard enter
    // so steal-complete / force-cancel can revoke session_bound grants
    // without depending on the Guard stack. Nested Guards do not overwrite
    // (outermost stamps once; exit clears). 0 = no live session mid.
    void set_session_mid(std::uint64_t mid) noexcept {
        session_mid_.store(mid, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t session_mid() const noexcept {
        return session_mid_.load(std::memory_order_acquire);
    }
    void clear_session_mid() noexcept { session_mid_.store(0, std::memory_order_release); }
    // Issue #2491: process-wide TenantScope mismatch counter (soft observe).
    static void bump_tenant_scope_mismatch() noexcept {
        static_tenant_scope_mismatch_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t tenant_scope_mismatch_total() noexcept {
        return static_tenant_scope_mismatch_total_.load(std::memory_order_relaxed);
    }
    // Issue #2839: production hard-face for principal mismatch at fiber
    // resume / steal handoff / mailbox deliver. Soft path only bumps the
    // #2491 soft counter; production/Restricted also bumps this hard
    // counter + SE (see aura_fiber_install_tenant_scope_for_resume).
    static void bump_tenant_scope_mismatch_hard() noexcept {
        static_tenant_scope_mismatch_hard_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t tenant_scope_mismatch_hard_total() noexcept {
        return static_tenant_scope_mismatch_hard_total_.load(std::memory_order_relaxed);
    }

    // Issue #2883: per-resume hard-face flag. Set in the install hook when
    // a production/Restricted hard mismatch is detected (ambient worker
    // principal diverges from assigned_tenant_id_). Cleared in the release
    // hook on yield. Side-effect entry points (require_effect*, check_and_-
    // record_effect_for_test, grant_effect_*) consult this flag under
    // production defaults and deny the call with SE reason
    // 'fiber-principal-mismatch' rather than silently letting an ambient
    // principal escape through. Per-Fiber (not static) because the flag is
    // per-resume, per-fiber-instance.
    void set_resume_had_mismatch(bool on) noexcept {
        current_resume_had_mismatch_.store(on, std::memory_order_release);
    }
    [[nodiscard]] bool resume_had_mismatch() const noexcept {
        return current_resume_had_mismatch_.load(std::memory_order_acquire);
    }
    static void bump_fiber_principal_mismatch_hard_deny() noexcept {
        static_fiber_principal_mismatch_hard_deny_total_.fetch_add(1, std::memory_order_relaxed);
    }
    [[nodiscard]] static std::uint64_t fiber_principal_mismatch_hard_deny_total() noexcept {
        return static_fiber_principal_mismatch_hard_deny_total_.load(std::memory_order_acquire);
    }

private:
    uint64_t id_;
    std::atomic<bool> current_resume_had_mismatch_{false};
    std::atomic<FiberState> state_{FiberState::Ready};
    // Issue #2554 / #4506: 0 = no timed park armed.
    std::atomic<std::uint64_t> park_deadline_ns_{0};
    // Issue #5449: monotonic arm/clear generation paired with the heap
    // entry (see set_park_deadline_ms / clear_park_deadline).
    std::atomic<std::uint64_t> park_deadline_gen_{0};
    std::atomic<YieldReason> last_yield_reason_{YieldReason::Explicit};
    // Issue #4883: see wait_generation()/bump_wait_generation().
    std::atomic<std::uint64_t> wait_gen_{0};

    // Issue #451: orchestration observability counters
    // (lifetime atomics, per-Fiber — the follow-up can
    // aggregate to GlobalMetrics for cross-fiber view).
    // Bumped in Fiber::yield() + Fiber::check_gc_safepoint
    // + the work-steal path (follow-up).
    //   yield_mutation_boundary_count_  (lifetime # of
    //     yields with reason == MutationBoundary)
    //   yield_explicit_count_  (lifetime # of yields
    //     with reason == Explicit)
    //   yield_scheduler_steal_count_  (lifetime # of
    //     yields with reason == SchedulerSteal)
    //   yield_blocking_io_count_  (lifetime # of yields
    //     with reason == BlockingIO)
    //   yield_operation_boundary_count_  (lifetime # of
    //     yields with reason == OperationBoundary)
    //   steal_success_count_  (lifetime # of successful
    //     work-steal attempts)
    //   steal_deferred_mutation_boundary_count_  (lifetime
    //     # of steal attempts deferred because the victim
    //     held an outermost MutationBoundary)
    //   gc_pause_attributed_to_mutation_count_  (lifetime
    //     # of GC safepoints where the wait was attributed
    //     to an active MutationBoundary)
    // All stats-only (relaxed-ordering). Exposed via
    // (query:orchestration-metrics).
    std::atomic<std::uint64_t> yield_mutation_boundary_count_{0};
    std::atomic<std::uint64_t> yield_explicit_count_{0};
    std::atomic<std::uint64_t> yield_pass_pipeline_count_{0}; // Issue #1085
    std::atomic<std::uint64_t> yield_scheduler_steal_count_{0};
    std::atomic<std::uint64_t> yield_blocking_io_count_{0};
    std::atomic<std::uint64_t> yield_operation_boundary_count_{0};
    std::atomic<std::uint64_t> steal_success_count_{0};
    std::atomic<std::uint64_t> steal_deferred_mutation_boundary_count_{0};
    // Issue #783: refined steal counters (outermost
    // vs inner) — see bump helpers above.
    std::atomic<std::uint64_t> steal_outermost_mutation_boundary_count_{0};
    std::atomic<std::uint64_t> steal_inner_mutation_boundary_deferred_count_{0};
    std::atomic<std::uint64_t> cross_fiber_mutation_safe_steal_count_{0};
    std::atomic<std::uint64_t> gc_pause_attributed_to_mutation_count_{0};
    // Issue #1492: 1 when apply_starvation_mitigation raised steal priority.
    std::atomic<std::uint32_t> steal_priority_boost_{0};
    // Issue #2253: last-hold hint for hold-aware steal scoring. Set
    // by Scheduler::on_long_mutation_held whenever a fiber releases
    // an outermost Guard (the duration of the outermost hold).
    // Read at the steal site to deprioritize long-hold victims when
    // p90 > 100 ms (per AC1 score -40 penalty).
    std::atomic<std::uint64_t> last_hold_us_{0};
    int affinity_ = -1; // -1 = any worker, [0,N) = pinned to specific worker
#if defined(__clang__)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define AURA_FIBER_SANITIZER_SWITCH 1
#endif
#elif defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define AURA_FIBER_SANITIZER_SWITCH 1
#endif
#if defined(__SANITIZE_THREAD__)
#define AURA_FIBER_TSAN_SWITCH 1
#endif
#if defined(__aarch64__) && !defined(AURA_FIBER_SANITIZER_SWITCH)
#define AURA_FIBER_FAST_SWITCH 1
#endif
#if !defined(AURA_FIBER_FAST_SWITCH)
    ucontext_t ctx_;
#endif
    FiberSwitchCtx sw_{};
#if defined(AURA_FIBER_TSAN_SWITCH)
    // Issue #6334: TSan needs explicit fiber identity across swapcontext;
    // without it context switches corrupt TSan's per-thread shadow state.
    void* tsan_fiber_ = nullptr;
    void* tsan_parent_fiber_ = nullptr;
#endif
    void* stack_ = nullptr;
    size_t stack_size_ = 0;
    size_t guard_size_ = 0; // Issue #5211: page/arch-sized, used by unmap
    // Issue #4443: 0 idle, 1 unmap in progress, 2 stack and func_ dropped.
    std::atomic<std::uint8_t> done_release_state_{0};
    void unmap_stack() noexcept;
    mutable std::atomic<int> eventfd_{-1};
    std::atomic<bool> epoll_armed_{false};
    std::atomic<bool> waiting_counted_{false};
    // 0 idle, 1 intend, 2 parked, 3 owed. See begin_park_handoff.
    std::atomic<std::uint8_t> park_handoff_{0};
    // Issue #5657: an offload:await park adds 4 = wake claimed. The claimant
    // enqueues the fiber; the fiber clears the cell after it resumes.
    std::atomic<std::uint8_t> offload_park_handoff_{0};
    // Issue #5716: same four states for epoll wait_fd IO park.
    std::atomic<std::uint8_t> io_park_handoff_{0};
    Func func_;

    static std::atomic<uint64_t> next_id_;

    // Issue #451: per-Fiber orchestration counters are
    // not appropriate for static-method counters (e.g.
    // gc_pause_attributed_to_mutation is called from
    // the static Fiber::check_gc_safepoint()). Use a
    // static atomic for cross-fiber aggregates. The
    // (query:orchestration-metrics) primitive reads
    // the static aggregate + sums the per-Fiber counters
    // for a process-wide total.
    static std::atomic<std::uint64_t> static_gc_pause_attributed_to_mutation_count_;
    // Issue #783: static aggregates for the refined
    // steal metrics (mirror static_gc_pause_..._ count_).
    static std::atomic<std::uint64_t> static_steal_outermost_mutation_boundary_count_;
    static std::atomic<std::uint64_t> static_steal_inner_mutation_boundary_deferred_count_;
    static std::atomic<std::uint64_t> static_cross_fiber_mutation_safe_steal_count_;
    // Issue #2119: process-wide MutationBoundary yield count.
    static std::atomic<std::uint64_t> static_yield_mutation_boundary_total_;

    // Trampoline: called when fiber starts
    static void trampoline(uint32_t high, uint32_t low);

    // Per-fiber state: the mutation stack (Issue #213 Cycle 3).
    // Opaque void* — see mutation_stack_ptr() / set_mutation_stack_ptr().
    //
    // Issue #1992: storage is std::atomic<void*> so that
    // concurrent ensure_mutation_stack_ptr (during work-steal
    // handoff, see evaluator_fiber_mutation.cpp) can use
    // compare_exchange_weak to avoid last-writer-wins / leaks /
    // cross-fiber use-after-free. Plain void* was UB under
    // concurrent read+write. Atomic load/store on getters +
    // compare_exchange on ensure_*_ptr are the only access
    // patterns allowed.
    std::atomic<void*> mutation_stack_storage_{nullptr};
    std::atomic<void*> yield_checkpoint_storage_{nullptr};
    // Issue #4713: this fiber's tree-walker root segment in the process
    // registry. Created in the constructor, installed by Fiber::resume on the
    // thread that runs the fiber, released by Fiber::yield, and unregistered
    // in ~Fiber. The segment itself never moves, so a push/pop pair can never
    // straddle two threads (the #4706 failure).
    void* tw_roots_ = nullptr;
    // Issue #5518: this fiber's pair root chain (bound on resume).
    void* pair_roots_ctx_ = nullptr;
    // Issue #6226: this fiber's stackmap::FrameStack (bound on resume with the
    // pair root chain). Owns the JIT native frame descriptors so push/pop
    // cannot cross fiber boundaries under M:N scheduling.
    void* frame_stack_ = nullptr;
    // Issue #4716: this fiber's evaluator EXECUTION CONTEXT (IRInterpreter
    // active pointer, Guard eval identity, macro hygiene depth/limits, the
    // recursive TypeRegistry lock stack, the quota tenant, the CLI body
    // lock, pipeline cascade roots, PCV checkpoint depth). Created at spawn
    // like tw_roots_, installed by Fiber::resume on the thread that runs the
    // body, and dropped when control returns to the worker. The values never
    // move between threads, so a lock frame / tenant bound before a yield is
    // still the fiber's own after a cross-worker resume (#4716 stress AC).
    void* fiber_ctx_ = nullptr;
    // Issue #5714: per-fiber request-level arena stack (follows fiber across yields/steals).
    void* request_arena_stack_ = nullptr;
    // Issue #2727: per-Fiber evaluator identity (set on Guard enter,
    // cleared on Guard exit / cancel). Replaces the prior
    // mutation_stack_ptr() proxy (see #2721 follow-up note). Atomic
    // so the hot steal path can read with acquire while Guard enter /
    // exit write with release (one extra load — same cost as the
    // mutation_stack_ptr() proxy it replaces).
    std::atomic<void*> evaluator_id_{nullptr};
    // Issue #2650 / #2649: fiber-local recursion depths (see public slots).
    std::size_t eval_c_stack_depth_ = 0;
    std::size_t env_lookup_depth_ = 0;
    // Issue #1580: captured at MutationBoundary yield for post-resume refresh.
    std::uint64_t resume_env_hint_ = 0;
    std::uint64_t resume_bridge_epoch_hint_ = 0;
    // Issue #2250: LayoutStamp fence captured at outermost Guard Phase 5
    // exit (before unlock). 6-field POD + set flag. Compared at Fiber::resume
    // / refresh_stale_frames_after_steal; mismatch -> hard fence path.
    std::uint64_t resume_arena_id_ = 0;
    std::uint64_t resume_arena_gen_ = 0;
    std::uint64_t resume_flat_gen_ = 0;
    std::uint64_t resume_mutation_epoch_ = 0;
    std::uint64_t resume_env_gen_ = 0;
    std::uint64_t resume_defuse_ = 0;
    // Issue #2255: ShapeProfiler monotonic generation captured at
    // outermost Guard Phase 5 exit (before unlock). Read at resume
    // / refresh_stale_frames_after_steal; mismatch on top 6 fields
    // OR this field forces scan_live_closures_for_linear_captures +
    // bumps shape_version_fence_reject_total.
    std::uint64_t resume_shape_version_ = 0;
    std::uint64_t resume_ir_soa_generation_ = 0; // Issue #2432
    std::uint32_t resume_layout_stamp_set_ = 0;
    // Issue #1584: cooperative cancel flag.
    std::atomic<bool> cancel_requested_{false};
    // Issue #2726: per-fiber hold-budget cancel pending flag, polled at
    // outermost Guard Phase-5 exit / safepoints (one-shot CAS consume).
    // Set by aura_evaluator_force_degrade_outermost_holder cross-fiber path
    // (production / AURA_MUTATION_HOLD_BUDGET_HARD=1 only). AC3 — nested
    // guards never observe or clear this flag (consume lives in the
    // outermost dtor Phase-5 exit path only).
    std::atomic<bool> pending_hold_budget_cancel_{false};
    // Issue #3223: victim-worker inbody poll pending (cross-fiber nudge).
    std::atomic<bool> urgent_inbody_poll_{false};
    // Issue #2118: orch agent body soft mutation-boundary window active
    // (per-fiber stack depth registered; steal/GC visibility).
    std::atomic<bool> orch_agent_boundary_active_{false};
    // Issue #4853: this fiber is inside a Fiber::join wait (the explicit
    // yield there may run inside the soft orch agent-body window).
    std::atomic<bool> join_wait_yield_allowed_{false};
    // Issue #2184: fiber-local MutationSafetySnapshot mirrors (seqlock).
    // safety_seq_ even = stable, odd = writer updating held/defuse.
    mutable std::atomic<std::uint64_t> safety_seq_{0};
    std::atomic<std::uint32_t> held_mirror_{0};
    std::atomic<std::uint64_t> defuse_mirror_{0};
    // Issue #2518: steal-sample ticket for resume check (one-shot).
    // Set on successful steal; consumed (cleared) in resume invariant.
    // Independent of LayoutStamp restamp (#2510) — no dual-compute conflict.
    std::uint64_t resume_safety_ticket_ = 0;
    bool has_resume_safety_ticket_ = false;
    // Issue #2554: ticket seq sampled by Fiber::resume before the
    // mutation-stack sync republish (consumed by the resume invariant check).
    std::uint64_t resume_pre_sync_ticket_ = 0;
    bool has_resume_pre_sync_ticket_ = false;
    // Issue #2954: exclusive decision window for residual hard-AND + stamp
    // on this victim only (0 = free, 1 = busy).
    std::atomic<std::uint8_t> steal_decision_busy_{0};
    static std::atomic<std::uint64_t> mutation_steal_snapshot_mismatch_total_;
    // Issue #2310: see bump_steal_snapshot_mismatch_force_deopt().
    // Distinct from mutation_steal_snapshot_mismatch_total_ (observed-only).
    static std::atomic<std::uint64_t> steal_snapshot_mismatch_force_deopt_total_;
    // Issue #2346: resume hard-fail (mark-failed) total.
    static std::atomic<std::uint64_t> steal_snapshot_hard_fail_total_;
    // Issue #2518: ticket mismatch total (sample seq ≠ current seq at resume).
    static std::atomic<std::uint64_t> steal_safety_ticket_mismatch_total_;
    // Issue #2677: LayoutStamp mismatch total (fiber-stored stamp ≠
    // worker current). Bucketed into the consolidated resume-invariants
    // check at Fiber::resume (single call site) — bumped by
    // aura_evaluator_check_resume_layout_stamp (strong def in
    // evaluator_fiber_mutation.cpp) on every fresh-check fail. Mirror
    // the per-CompilerMetrics counter so the primitive query surface
    // can read a process-wide total without walking fibers.
    static std::atomic<std::uint64_t> layout_stamp_resume_mismatch_total_;
    // Issue #2119: steady-clock ns at last MutationBoundary yield enter.
    std::atomic<std::uint64_t> mb_yield_enter_ns_{0};
    // Issue #2227: back-pointer to owner Scheduler so the orch join
    // path can register hard-reclaim orphans without going through
    // a global lookup. Set by Scheduler::spawn; nullptr for
    // out-of-scheduler fibers (test / host-thread / etc.).
    Scheduler* owner_sched_ = nullptr;
    // Issue #3369: back-pointer to the primary MultiFiberMailbox this
    // fiber is attached to (single primary mailbox; one fiber ↔ N
    // attachers on the mailbox side). Maintained by
    // MultiFiberMailbox::attach / detach so the steal-complete strong
    // def (aura_evaluator_on_steal_complete) can walk pending held_ref
    // messages under the mailbox mutex without inventing a process-
    // global AgentRegistry. nullptr for fibers with no mailbox.
    mf_mailbox::MultiFiberMailbox* mailbox_ = nullptr;
    // Issue #3967: steal-complete generation vs last attach-time
    // held_ref walk. Do not bind mailbox_ from the spawner (#3942).
    std::atomic<std::uint64_t> steal_seq_{0};
    std::uint64_t last_held_ref_revalidate_seq_{0};
    // Issue #2227: reclaimed flag — set by Scheduler::reap_orphans_now
    // when the fiber's hard_deadline has passed and !is_done(). The
    // body may still be running (non-yielding tight loop); the flag
    // is a hint to the joiner / metric observer that this fiber has
    // been force-reclaimed and is "logically done" from the
    // scheduler's perspective. Bodies that don't poll is_reclaimed()
    // (or yield) will continue to consume stack until they return —
    // documented limitation, same as #2153 cooperative cancel
    // protocol.
    std::atomic<bool> reclaimed_{false};
    // Issue #2468 residual: see is_queued() — worker-queue / worker-hands marker.
    std::atomic<bool> queued_{false};
    // Issue #6180: park-commit timestamp for the scheduler stale-park watchdog.
    std::atomic<std::uint64_t> park_since_ns_{0};
    std::atomic<const char*> wait_kind_{nullptr};
    std::atomic<std::uint64_t> wait_aux_{0};
    // Issue #2533: cooperative force-safepoint after hard-reclaim.
    std::atomic<bool> force_safepoint_requested_{false};
    // Issue #2491 / #3525: fiber-local assigned tenant id. Stamped at
    // spawn by orch, or inherited from g_current_fiber in Fiber ctor.
    // No parent → kUnsetTenant (not 0) so resume mismatch cannot mute.
    // Resume re-applies TenantScope from a *real* tenant (has_assigned_tenant);
    // kUnsetTenant is a baseline for mismatch, not a TenantScope id.
    // Off still skips the hook before mismatch work (AC5).
    // Issue #5950: 32 slots cover lock_order::Level::kCount with headroom;
    // save/restore only copy kCount entries.
    std::array<std::uint32_t, ::aura::scale::kBits32> lock_depths_{};
    // Issue #5950: active aura_ext ExtCallRootScope pointer while this fiber
    // is running; saved/cleared across switches like lock_depths_.
    void* ext_call_roots_ = nullptr;
    // Issue #6164: active AuraExtHostFrame pointer while this fiber is running.
    void* ext_host_binding_ = nullptr;
    std::atomic<std::uint64_t> assigned_tenant_id_{0};
    // Issue #3049: tenant id charged against ResourceQuota at spawn.
    std::atomic<std::uint64_t> quota_tenant_id_{0};
    // Issue #3048: fiber-local outermost session mid (see set_session_mid).
    std::atomic<std::uint64_t> session_mid_{0};
    // Issue #2491: process-wide counter for TenantScope install
    // mismatch (resume detects current capability_tenant_id_ !=
    // assigned_tenant_id_). Mirrors Fiber::static_*_total() pattern
    // for process-wide aggregates. Accessors are public above.
    static std::atomic<std::uint64_t> static_tenant_scope_mismatch_total_;
    // Issue #2839: production hard-face mismatch total (see bump_tenant_
    // scope_mismatch_hard). Soft path never bumps this.
    static std::atomic<std::uint64_t> static_tenant_scope_mismatch_hard_total_;
    // Out-of-line init in fiber.cpp (static non-integral member — no
    // in-class initializer; GCC rejects under -fpermissive/asan rebuild).
    static std::atomic<std::uint64_t> static_fiber_principal_mismatch_hard_deny_total_;
    // Issue #2397: true iff this fiber contributed +1 to the
    // still-running gauge (mark_reclaimed while !Done). Cleared by
    // note_body_exit_if_reclaimed or ~Fiber (abandon without retired).
    std::atomic<bool> still_running_after_reclaim_counted_{false};
    // Issue #2636: steady_clock ns at mark_reclaimed (0 = no active reclaim).
    // Read+cleared at note_body_exit_if_reclaimed / ~Fiber (abandon path).
    std::atomic<std::uint64_t> body_reclaim_start_ns_{0};

    // Issue #2498: per-fiber off-stack orphan-root table. Protected by
    // orphan_roots_mtx_ — registrations come from the body's worker thread
    // (Fiber::resume context), release calls come from the joiner thread
    // (or from ~Fiber on the destroying thread). Both sides take the mutex;
    // release invokes callbacks OUTSIDE the lock to keep the critical
    // section short and avoid re-entrant lock cycles (drop callbacks may
    // acquire other locks — Evaluator mutex, mailbox mutex, GC root table).
    // The vector is on the heap so the Fiber object stays small and
    // moveable; std::function captures (this, slot) for the unregister
    // callback are safe because the Evaluator outlives all fibers in
    // production (scheduler teardown ensures fibers stop first).
    mutable std::mutex orphan_roots_mtx_;
    std::vector<std::function<void()>> orphan_root_releases_;
    // Issue #4854: see add_body_exit_hook. Owned by the body's own stack.
    std::vector<std::pair<BodyExitHook, void*>> body_exit_hooks_;
    void run_body_exit_hooks() noexcept;

    // Issue #3438: outermost-Guard linear-keep snapshot (siblings' live
    // linear_roots at production Guard enter). Set by MutationBoundaryGuard
    // outermost enter; consumed (take = move + disarm) by the three scoped
    // drain faces (post-join reclaim / outermost fail / steal hard-fail);
    // cleared at successful outermost exit. Unarmed (Soft / never entered
    // a Guard): drains fall back to legacy unpin_all (#3023 contract).
    mutable std::mutex outermost_linear_keep_mtx_;
    std::unordered_set<void*> outermost_linear_keep_;
    bool outermost_linear_keep_armed_ = false;

    // Issue #4299: agents_active one-shot transferred from an abandoned
    // (still-live) AgentHandle. Set exactly once by the orch live-abandon
    // writers (transfer_agents_active_oneshot_to_fiber) when the handle —
    // and its agents_active_held flag — is dropped while !is_done().
    // Consumed once at the Done/reap edge (on_fiber_done /
    // reap_orphans_now) so the gauge decrements without the handle.
    // Trailing field on purpose (#2906 discipline; not an orch stats
    // field, no OrchModuleStats insertion).
    std::atomic<bool> agents_active_oneshot_transferred_{false};
    std::atomic<bool> auto_retire_on_done_{false};

    // Issue #1584 / #1595 join metrics (process-wide).
    static std::atomic<std::uint64_t> join_total_;
    static std::atomic<std::uint64_t> join_timeout_total_;
    static std::atomic<std::uint64_t> join_cancel_total_;
    // Issue #4231: contained body-exception total (trampoline catch).
    static std::atomic<std::uint64_t> fiber_body_exception_total_;
    // Issue #2467: counter for JoinStatus::Reclaimed returns.
    static std::atomic<std::uint64_t> join_reclaim_total_;
    // Issue #2397: process-wide still-running gauge + body-retired counter.
    static std::atomic<std::uint64_t> join_drain_residual_still_running_;
    static std::atomic<std::uint64_t> join_drain_residual_body_retired_total_;
    static std::atomic<std::uint64_t> join_wait_us_total_;
    static std::atomic<std::uint64_t> join_wait_us_max_;
    static std::atomic<std::uint64_t> join_linear_enforcement_total_;
    // Issue #2498: process-wide orphan-root drops + HWM.
    static std::atomic<std::uint64_t> orphan_roots_dropped_on_reclaim_total_;
    static std::atomic<std::uint64_t> orphan_roots_hwm_;
    // Issue #2533: force-safepoint / residual CPU budget metrics.
    static std::atomic<std::uint64_t> residual_force_safepoint_total_;
    static std::atomic<std::uint64_t> residual_cpu_budget_exceeded_total_;
    // Issue #2636: residual reclaim observability — process-wide body-age
    // + force-safepoint opt-in counters (max via CAS under contention).
    static std::atomic<std::uint64_t> join_drain_residual_body_age_ms_max_;
    static std::atomic<std::uint64_t> join_drain_residual_body_age_ms_sum_;
    static std::atomic<std::uint64_t> join_drain_residual_body_age_samples_;
    static std::atomic<std::uint64_t> force_safepoint_on_orphan_total_;
    // Issue #1597 join latency histogram (process-wide).
    static std::atomic<std::uint64_t> join_latency_hist_[kJoinLatencyHistBuckets];
    // Issue #4862: this fiber may run a yield inside the soft orch
    // agent-body window (the user-visible fiber:yield).
    std::atomic<bool> soft_window_yield_allowed_{false};
    // Issue #4873: an in-body orch:agent-recv :wait #t inside the soft
    // orch agent-body window may take an EXPLICIT yield so the worker runs
    // sibling agents instead of sleeping on the thread. Only the mailbox
    // recv path sets this; the yield re-queues the fiber as Ready, so it
    // never parks and the #4721 untimed-park contract is untouched.
    std::atomic<bool> mailbox_wait_yield_allowed_{false};
};

// Issue #3071: scheduler idle poll of the in-body cancel window.
// Returns 1 when production detected an exceeded bound (re-armed
// force-safepoint via aura_evaluator_force_degrade_outermost_holder;
// no workspace_mtx_ unlock). Soft: 0 (observe only). Happy path:
// one acquire of armed_ns == 0.
extern "C" int aura_hold_budget_poll_inbody_window(void) noexcept;
// Issue #3588: busy-path (post-swap) poll. Soft/Off: 0. Happy path
// (hold ≤ 2×SLO): one snapshot. Over 2×SLO: arm #2726 cancel then
// reuse #3071/#3325 inbody-window poll.
// Issue #3764: if no-edge still held after that poll, same-fiber
// force_release; else Cancel+Done / mark_reclaimed (join must not hang).
extern "C" int aura_hold_budget_poll_busy_path(void) noexcept;
extern "C" int aura_hold_budget_cancel_armed(void) noexcept;
// Issue #3194: same-fiber force-release past inbody window (weak in fiber_bridge).
extern "C" void aura_evaluator_force_release_outermost_holder(std::uint64_t fiber_id) noexcept;
// Issue #3222: sketch-named alias of force_release (poll cannot spell
// "unlock" — #3160 AC12). Weak in fiber_bridge.
extern "C" void aura_evaluator_force_unlock_outermost_holder(std::uint64_t fiber_id) noexcept;
// Issue #3223: cross-fiber force_degrade nudge — inject synthetic yield
// + urgent inbody poll on the victim Fiber. Does not unlock.
extern "C" int aura_fiber_request_urgent_inbody_poll(std::uint64_t fiber_id) noexcept;
extern "C" void aura_evaluator_force_degrade_outermost_holder(std::uint64_t fiber_id) noexcept;
// Issue #3988: opcode-stride / JIT Jump poll. Soft: 0. Production:
// honors is_force_safepoint_requested like check_gc_safepoint, then
// force_release_hold_budget_inbody. Weak 0 in fiber_bridge / stubs.
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;

// Issue #213 Cycle 3: function pointers that the Evaluator
// registers at startup, to avoid the circular include between
// fiber.h and evaluator.ixx. The setter is called by
// Fiber::resume() to update the Evaluator's thread_local
// "current fiber" pointer. The deleter is called by
// ~Fiber() to free the per-fiber storage owned by the
// Evaluator. Both are void(void*) and void*(Fiber*) —
// the function signatures are minimal so the fiber side
// doesn't need to know about Evaluator internals.
extern void* (*g_fiber_setter_)(void*);
// Issue #588: sync per-fiber mutation stack on resume.
extern void (*g_fiber_sync_mutation_stack_)(void*);
extern void (*g_fiber_storage_deleter_)(void*);
// Issue #264: yield-boundary checkpoint hooks (registered by
// evaluator_fiber_mutation.cpp). Called before yield swapcontext
// and after resume swapcontext returns.
extern void (*g_fiber_yield_checkpoint_)(uint8_t reason);
extern void (*g_fiber_resume_validate_)();
extern void (*g_fiber_yield_checkpoint_deleter_)(void*);

// Issue #618: GC safepoint frequency tuning. The
// (mutate :tune-gc-frequency ratio) primitive writes
// a 0..100 ratio here; the scheduler can opt-in to consult
// it when deciding whether to trigger a safepoint on the
// next allocation. P0 ships write/read/return; the actual
// scheduler-side consult is a separate follow-up.
//
// 0   = never safepoint (debug-only; will hurt tail latency
//       in production multi-agent workloads)
// 100 = safepoint on every allocation (very conservative;
//       maximizes GC responsiveness at the cost of throughput)
// 50  = the default (P0 ships this as the initial value;
//       matches the historical "every Nth allocation" heuristic)
extern std::atomic<std::uint32_t>& gc_frequency_tune_ratio() noexcept;

// ── GCPhase — GC safepoint state machine (P2) ────────
enum class GCPhase : uint8_t {
    None,      // 正常执行
    Requested, // GC 已请求，等待 fiber 到达安全点
    Sweeping,  // 同步 sweep 进行中
    Complete,  // GC 完成
};

// ── WorkerGCState — per-worker GC state (P2) ──────────
struct WorkerGCState {
    std::atomic<GCPhase> phase{GCPhase::None};
    std::atomic<int32_t> fibers_at_safepoint{0};
    std::atomic<int64_t> gc_epoch{0};

    // Issue #115: count of fibers currently executing on this
    // worker (i.e., the worker is inside fiber->resume() and
    // hasn't returned yet). A fiber that's actively running
    // holds the worker's stack with live references to the
    // heap; the GC must wait for it to either yield or complete
    // before proceeding, otherwise those stack references would
    // be missed during root collection.
    //
    // The fiber's own `check_gc_safepoint` increments
    // `fibers_at_safepoint` when it next yields/allocates.
    // The running-fiber counter is incremented by the worker
    // just before `fiber->resume()` and decremented after.
    // `Scheduler::wait_for_safepoint` considers the worker
    // quiescent only when BOTH counters are zero (or the
    // worker has no fibers at all).
    std::atomic<int32_t> running_fiber_count{0};

    // Issue #1256: safepoint wait latency under MutationBoundary hold.
    std::atomic<std::int64_t> eventfd_wakeup_latency_us{0};
    std::atomic<std::int64_t> safepoint_wait_while_mutation_held{0};
    std::atomic<std::int64_t> safepoint_blocked_by_long_mutation{0};

    // Spin-wait until phase returns to None (safepoint resume)
    void wait_for_resume() {
        while (phase.load(std::memory_order_acquire) != GCPhase::None) {
#if defined(__x86_64__)
            __builtin_ia32_pause();
#elif defined(__aarch64__)
            asm volatile("yield" ::: "memory");
#else
            asm volatile("" ::: "memory");
#endif
        }
    }
};

// ── Worker context (thread-local) ─────────────────────
// Each WorkerThread sets this before running fibers.
// Fiber::yield() swaps back to this context.
// Fiber::resume() swaps from this context to the fiber.
struct WorkerContext {
    ucontext_t uctx;                   // worker's dispatch loop context
    FiberSwitchCtx sw{};               // #5538 fast switch (aarch64)
    WorkerGCState* gc_state = nullptr; // set by worker thread (P2)
};
extern thread_local WorkerContext* g_worker_ctx;

// ── Global scheduler reference ─────────────────────────
// Set during --serve-async init. Used for fiber spawn.
class Scheduler;
extern Scheduler* g_scheduler;
extern thread_local Fiber* g_current_fiber;

// Issue #3438 / #4031: scoped linear-root drain (single audit face).
// Armed keep -> unpin_linear_roots_except(keep): this fiber's leftovers
// drain, sibling fibers' live linear roots survive. Unarmed (Soft / no
// Guard history / steal-before-enter): owner-scoped
// unpin_linear_roots_owned_by(f) only — NEVER process-wide clear for a
// live fiber (#4031). Soft empty = one lock + empty check. No second
// registry, no new query key.
std::size_t unpin_linear_roots_scoped_for_fiber(Fiber* f) noexcept;

// Issue #2650 / #2649: recursion depth slots for eval_flat / env lookup.
// When a Fiber is current, returns that Fiber's slots; otherwise host
// thread_local (non-fiber CompilerService / test paths).
// Defined out-of-line in fiber.cpp (same TU as g_current_fiber).
[[nodiscard]] std::size_t& aura_eval_c_stack_depth_slot() noexcept;
[[nodiscard]] std::size_t& aura_env_lookup_depth_slot() noexcept;

// Issue #2184 / ubsan-smoke: publish held/defuse mirrors for the *current*
// fiber only. Defined out-of-line in fiber.cpp (same TU as g_current_fiber)
// so the null check + member call cannot be split across a TLS reload that
// UBSAN reports as "load of null pointer of type 'struct Fiber *'" when
// callers in the evaluator module use `if (g) g->publish...` (double-load)
// or even a local capture under some x86_64 -fsanitize=undefined builds.
// No-op when g_current_fiber is null (host thread / test_ir set-code path).
void publish_current_fiber_mutation_safety(std::size_t depth, bool held,
                                           std::uint64_t defuse_version) noexcept;

// Issue #3048: TLS-safe current-fiber session-mid accessors. Defined
// out-of-line in fiber.cpp (same TU as g_current_fiber) so the evaluator
// module does not double-load TLS under UBSAN (same pattern as
// publish_current_fiber_mutation_safety). No-op / 0 when no current fiber.
void set_current_fiber_session_mid(std::uint64_t mid) noexcept;
void clear_current_fiber_session_mid() noexcept;
[[nodiscard]] std::uint64_t current_fiber_session_mid() noexcept;

// Issue #3048: registry lookup of a fiber's session mid (cross-fiber
// force-degrade). Returns 0 when the fiber is gone / id==0.
extern "C" std::uint64_t aura_fiber_session_mid(std::uint64_t fiber_id) noexcept;
// Issue #3209: cross-fiber clear after steal/abort revoke (victim, not TLS).
extern "C" void aura_fiber_clear_session_mid(std::uint64_t fiber_id) noexcept;

// Issue #2310 / #2346 / #2372: AURA_STEAL_SNAPSHOT_SOFT=1 keeps metric-only
// mode for unit tests. Production default is fail-closed (force-deopt + full
// refresh under exclusive recovery). Under production security defaults
// (apply_production_security_defaults, sandbox != off) Soft env is IGNORED
// (production lock — mirror #2338 gc_defer). Test override wins over lock
// (set_steal_snapshot_soft_for_test) for unit Soft-path ergonomics.
// Happy path cost: one relaxed load of the production-locked flag, then
// getenv only when unlocked. Only consulted on the rare mismatch path.
//
// Decision table (steal Soft + resume Hard):
//
// | Mode / lock | Trigger | Soft (steal force-deopt) | Resume Hard |
// | Soft env    | AURA_STEAL_SNAPSHOT_SOFT=1 && !production_locked | metric-only continue |
// overrides Hard | | Soft test   | set_steal_snapshot_soft_for_test(true) | metric-only continue |
// overrides Hard | | Production lock | set_steal_snapshot_soft_production_locked(true) | Soft env
// ignored | Hard canary | | Soft default | neither HARD nor production canary | (not Soft) | Soft
// continue | | Hard env    | AURA_STEAL_SNAPSHOT_HARD=1 && !Soft | force-deopt | mark Done/cancel |
// | Production canary | production_defaults probe && !Soft | force-deopt | same as Hard |
// | Hard+abort  | AURA_STEAL_SNAPSHOT_HARD_ABORT=1 under Hard | force-deopt | std::abort |
// | Missing ABI | production_locked && force-deopt symbol null/weak-noop | std::abort (#2372) | n/a
// |
//
// Steal path (#2310 force-deopt / #2372 production ABI) is separate from
// Fiber::resume hard-invariant (#2346). Implementation in fiber.cpp.
[[nodiscard]] bool is_steal_snapshot_soft_mode() noexcept;
// Issue #2372: production Soft lock (set by apply_production_security_defaults).
void set_steal_snapshot_soft_production_locked(bool v) noexcept;
[[nodiscard]] bool steal_snapshot_soft_production_locked() noexcept;
// Issue #2372: test override — when set Soft, Soft wins over production lock
// (mirror set_gc_defer_overflow_policy_for_test). reset clears override.
void set_steal_snapshot_soft_for_test(bool soft) noexcept;
void reset_steal_snapshot_soft_for_test() noexcept;

// Issue #2346: resume MutationSafetySnapshot hard-invariant (see table above).
// Implementation in fiber.cpp (production canary via typed_mutation_audit).
[[nodiscard]] bool is_steal_snapshot_hard_mode() noexcept;

// Issue #2853: residual-defer Soft test override — mirrors
// set_steal_snapshot_soft_for_test. When set, residual defer Phase-5
// policy picks Soft regardless of env or production lock (unit-test
// ergonomics). reset clears override.
// Production lock (sandbox != off + production_defaults_active):
// AURA_RESIDUAL_DEFER_POLICY=soft is IGNORED. Only Clear (default)
// or Hard (AURA_RESIDUAL_DEFER_POLICY=hard / AURA_HARD_RESIDUAL_DEFER=1)
// applies under the lock — Soft path requires sandbox=off OR test override.
[[nodiscard]] bool is_residual_defer_soft_for_test() noexcept;
void set_residual_defer_soft_for_test(bool soft) noexcept;
void reset_residual_defer_soft_for_test() noexcept;

// Issue #2853: hold-SLO Soft test override — mirrors
// set_steal_snapshot_soft_for_test. When set, mutation_hold_slo_soft_mode()
// returns true (Soft path: metric only, no force-fail). reset clears.
[[nodiscard]] bool is_hold_slo_soft_for_test() noexcept;
void set_hold_slo_soft_for_test(bool soft) noexcept;
void reset_hold_slo_soft_for_test() noexcept;

// Issue #2853: production residual policy lock — set when sandbox != off
// and production_defaults_active(). Test override wins (bypasses lock).
// Soft env (AURA_RESIDUAL_DEFER_POLICY=soft, AURA_MUTATION_HOLD_SLO_SOFT=1)
// is ignored under the lock. AURA_SANDBOX=off also bypasses the lock.
// Production lock state is derived from typed_audit::production_defaults_active()
// (gated by AURA_SANDBOX=off) — no separate atomic needed; the gauge below
// surfaces the lock activity to Agents via query:mutation-boundary-hold-stats.
// Defined out-of-line in fiber.cpp (typed_mutation_audit.h is a compiler
// header — keep serve/fiber.h free of compiler/ includes for cycle safety).
[[nodiscard]] bool production_residual_policy_locked() noexcept;

// Issue #2702: file-scope atomics for the resume hard-fail surface.
// Mirror the #2693/#2694/#2695/#2696/#2697/#2698/#2700/#2701 pattern
// (file-scope atomics in the relevant header; light binaries get the
// file-level fallback when no per-CompilerMetrics wired).
inline std::atomic<std::uint64_t> g_resume_hard_fail_total{0};
inline std::atomic<std::uint64_t> g_resume_soft_observe_total{0};
inline std::atomic<std::uint32_t> g_resume_hard_fail_wired{1};
inline constexpr int kResumeHardFailIssue = 2702;
// Issue #2779: aggregate resume fence fail (#2677 triple fence).
inline constexpr int kResumeFenceFailAggregateIssue = 2779;

[[nodiscard]] inline std::uint64_t resume_hard_fail_total_v_read() noexcept {
    return g_resume_hard_fail_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t resume_soft_observe_total_v_read() noexcept {
    return g_resume_soft_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t resume_hard_fail_wired_v_read() noexcept {
    return g_resume_hard_fail_wired.load(std::memory_order_relaxed);
}

// Test reset.
inline void clear_resume_hard_fail_for_test() noexcept {
    g_resume_hard_fail_total.store(0, std::memory_order_relaxed);
    g_resume_soft_observe_total.store(0, std::memory_order_relaxed);
}
[[nodiscard]] bool is_steal_snapshot_hard_abort() noexcept;

// Issue #2853: file-scope atomics for the production residual policy gauge.
// Mirror g_resume_hard_fail_total pattern (#2693/#2702). Bumped each
// Phase-5 outermost-success residual check where production lock was
// active (sandbox != off + production_defaults_active() and not test
// override). Surfaces to query:mutation-boundary-hold-stats as
// production-residual-policy-lock-active-total so Agents can assert
// the lock is engaged under production defaults.
inline std::atomic<std::uint64_t> g_production_residual_policy_lock_active_total{0};
inline std::atomic<std::uint32_t> g_production_residual_policy_lock_wired{1};
inline constexpr int kProductionResidualPolicyLockIssue = 2853;

[[nodiscard]] inline std::uint64_t production_residual_policy_lock_active_total_v_read() noexcept {
    return g_production_residual_policy_lock_active_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t production_residual_policy_lock_wired_v_read() noexcept {
    return g_production_residual_policy_lock_wired.load(std::memory_order_relaxed);
}
inline void clear_production_residual_policy_lock_for_test() noexcept {
    g_production_residual_policy_lock_active_total.store(0, std::memory_order_relaxed);
}

} // namespace aura::serve

#endif // AURA_SERVE_FIBER_H
