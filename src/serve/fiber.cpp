#include "core/scale_constants.hh"
// serve/fiber.cpp — Stackful fiber implementation
//
// Hot-Update MVP scope (Issue #1943): fiber steal + bridge_epoch
// (g_bridge_epoch_ on Worker) is **out of scope** for the MVP —
// hot-update during stolen-fiber / complex-agent-orchestration paths
// are deferred. See docs/hot-update.md and #1929 / #1931 / #1947 /
// #1950 / #1953 / #1954 for the deferred correctness work.
#include "compiler/lock_order_audit.h"
#include "core/runtime_config.hh"
#include "fiber.h"
#include "scheduler.h"
#include "metrics.h"                          // Issue #2119: adaptive_steal_stats yield/hold
#include "../compiler/messaging_bridge.h"     // Issue #285: g_flush_mutation_boundary
#include "../compiler/shape.h"                // Issue #570: record_shape_fiber_refresh
#include "../compiler/typed_mutation_audit.h" // Issue #2853: production_residual_policy_locked()
#include "../compiler/mutation_hold_budget.h" // Issue #3071: in-body cancel-arm watchdog
#include "multi_fiber_mailbox.h"              // Issue #3485: mailbox_hold_slo_live_signal SSOT
#include "runtime_production_abi.h"           // Issue #3325: production multi-worker latch
#include "steal_safety.h"                     // Issue #3826: Ready residual sticky gate
#include "aura_platform.h"
#include "core/gc_hooks.h"              // Issue #1364
#include "core/lifetime_pin.hh"         // Issue #3023: post-join linear_roots unpin
#include "core/fiber_context.hh"        // Issue #4716: per-fiber evaluator execution context
#include "core/request_arena.hh"        // Issue #5714: per-fiber request arena stack migration
#include "core/ownership.hh"            // Issue #4936: immortal<T>
#include "core/atomic_fence_port.h"     // Issue #6348: seq_cst hand-off fences
#include "observability/aura_probes.hh" // Issue #5409: USDT fiber probes

#include <sys/mman.h>
#include <thread>  // Issue #5827: plain-thread fallback for the require-gate wait
#include <cassert> // Issue #354 / #2200: assert for yield-during-boundary check
#include <unistd.h>
#include <cstdlib>

import std;
#if AURA_HAVE_EVENTFD
#include <sys/eventfd.h>
#endif

namespace aura::compiler {

// Issue #3485: mailbox p99/SLO live face for mutation_hold_budget_check.
// p99==0: one relaxed load, no hist walk, no throttle consult (throttle
// already denies new admit at #2587). p99 hot: #3002 SSOT signal.
bool mutation_hold_mailbox_slo_live() noexcept {
    using aura::serve::mf_mailbox::g_mf_mailbox_stats;
    using aura::serve::mf_mailbox::mailbox_hold_slo_live_signal;
    using aura::serve::mf_mailbox::sample_mailbox_hold_slo_live;
    const auto p99 =
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.load(std::memory_order_relaxed);
    if (p99 == 0)
        return false;
    std::uint64_t sampled_p99 = p99;
    std::uint64_t slo = 0;
    bool throttled = false;
    sample_mailbox_hold_slo_live(sampled_p99, throttled, slo);
    return mailbox_hold_slo_live_signal(sampled_p99, slo, throttled);
}

} // namespace aura::compiler

#if defined(AURA_FIBER_TSAN_SWITCH)
extern "C" {
void* __tsan_get_current_fiber(void);
void* __tsan_create_fiber(unsigned flags);
void __tsan_destroy_fiber(void* fiber);
void __tsan_switch_to_fiber(void* fiber, unsigned flags);
}
#endif

namespace aura::serve {

// Issue #810: process-wide Fiber/Scheduler init path counters.
// Exceptions still used for true resource failures (mmap/eventfd);
// successful construction records AuraResult-style ok path.
static std::atomic<std::uint64_t> g_fiber_init_aura_result_ok{0};
static std::atomic<std::uint64_t> g_fiber_init_aura_result_err{0};
static std::atomic<std::uint64_t> g_scheduler_init_aura_result_ok{0};
static std::atomic<std::uint64_t> g_scheduler_init_aura_result_err{0};

extern "C" void aura_evaluator_resume_fiber_migration();
extern "C" void aura_evaluator_post_resume_refresh(); // Issue #1490
// Issue #1595: host-side post-join linear + StableNodeRef enforcement.
extern "C" void aura_evaluator_on_fiber_join(void* joined_fiber);
extern "C" void aura_evaluator_on_fiber_join_session_revoke(void* joined_fiber);
// Issue #2677: LayoutStamp resume check (C ABI shim). Strong def in
// evaluator_fiber_mutation.cpp compares fiber-stored LayoutStamp
// against worker-side Evaluator::current_layout_stamp() and bumps both
// per-CompilerMetrics + Fiber::bump_layout_stamp_resume_mismatch on
// mismatch. Weak no-op in fiber_bridge.cpp keeps light link units
// resolving without the full module. Returns 0 = fresh / 1 = mismatch
// (mismatch already counted; the Hard/Soft cancel-or-continue decision
// lives in Fiber::check_and_enforce_resume_invariants — single call site
// from Fiber::resume that reuses the existing #2346/#2372 path).
extern "C" int aura_evaluator_check_resume_layout_stamp(void* fiber_ptr) noexcept;

// Issue #2721: per-victim evaluator_id getter for the steal_safety
// transaction hard-AND (predicate (d) — GC-defer arm state for the
// victim's evaluator).
// Issue #2727: Fiber now stores a durable evaluator_id_ field
// (set on MutationBoundaryGuard enter, cleared on Guard exit /
// cancel). This strong def returns that stored id, replacing the
// prior mutation_stack_ptr() proxy (#2721 follow-up note — the stack
// pointer was a pragmatic but indirect handle and could be null when
// no stack was bound yet). residual checks (LayoutStamp ownership,
// ticket provenance, GC-defer arm state, etc.) read the precise
// victim evaluator without indirection.
//
// Returns nullptr when the fiber has no Guard entered (cold-path test
// setup or post-exit). steal_safety.cpp already handles nullptr
// (skips the GC defer check).
//
// Strong def here; weak no-op stub in fiber_bridge.cpp keeps
// non-evaluator link units building (returns nullptr).
extern "C" void* aura_fiber_evaluator_id_for_steal_safety(void* fiber_ptr) noexcept {
    if (!fiber_ptr) [[unlikely]]
        return nullptr;
    auto* fb = static_cast<Fiber*>(fiber_ptr);
    return fb->evaluator_id();
}
// Issue #2955: strong-identity marker for fiber evaluator_id steal safety.
// Weak stub in fiber_bridge returns 0; strong wins when fiber.cpp is linked.
extern "C" int aura_abi_strong_fiber_eval_id_v(void) noexcept {
    return 1;
}

std::atomic<uint64_t> Fiber::next_id_{1};
std::atomic<std::uint64_t> Fiber::static_gc_pause_attributed_to_mutation_count_{0};
std::atomic<std::uint64_t> Fiber::join_total_{0};
std::atomic<std::uint64_t> Fiber::join_timeout_total_{0};
std::atomic<std::uint64_t> Fiber::join_cancel_total_{0};
std::atomic<std::uint64_t> Fiber::join_wait_us_total_{0};
std::atomic<std::uint64_t> Fiber::join_wait_us_max_{0};
// Issue #2467: counter for JoinStatus::Reclaimed returns
// (target was force-reclaimed via Scheduler::reap_orphans_now
// but body is still executing). Joiner returned Reclaimed
// without calling aura_evaluator_on_fiber_join cleanup hook
// to avoid UAF on shared resources the body may still touch.
std::atomic<std::uint64_t> Fiber::join_reclaim_total_{0};
// Issue #2397: reclaimed-but-body-not-returned gauge + retired counter.
// Bumped in mark_reclaimed / note_body_exit_if_reclaimed / ~Fiber.
// Mirrored into OrchModuleStats via weak C hooks when orch is linked.
std::atomic<std::uint64_t> Fiber::join_drain_residual_still_running_{0};
std::atomic<std::uint64_t> Fiber::join_drain_residual_body_retired_total_{0};
// Issue #2533: residual force-safepoint / CPU budget metrics.
std::atomic<std::uint64_t> Fiber::residual_force_safepoint_total_{0};
std::atomic<std::uint64_t> Fiber::residual_cpu_budget_exceeded_total_{0};
// Issue #1595 process-wide join-path linear enforcement attempts (even without Evaluator).
std::atomic<std::uint64_t> Fiber::join_linear_enforcement_total_{0};
// Issue #2491 / #3525: process-wide TenantScope install mismatch
// (resume detects current capability_tenant_id_ != assigned_tenant_id_;
// kUnsetTenant is a real baseline so assigned==0 no longer mutes).
std::atomic<std::uint64_t> Fiber::static_tenant_scope_mismatch_total_{0};
// Issue #2839: production hard-face mismatch total.
std::atomic<std::uint64_t> Fiber::static_tenant_scope_mismatch_hard_total_{0};
// Issue #2883: process-wide counter for hard-deny at side-effect entry
// when the current fiber resume had a hard principal mismatch under
// production/Restricted. Distinct from the existing hard-mismatch
// counter (which fires on detection); this one fires only when a
// require_effect* / check_and_record_effect / grant_effect_* call
// actually denies. Agent dashboards chart both.
std::atomic<std::uint64_t> Fiber::static_fiber_principal_mismatch_hard_deny_total_{0};
// Issue #2498: process-wide orphan-root drops on Reclaimed (summed
// across all fibers). Accessor Fiber::orphan_roots_dropped_on_reclaim_total().
// HWM tracks the peak count of pending orphan roots across all fibers
// (snapshot when register adds; cleared when release drops). Surface
// for AC1 root count bound + dashboards.
std::atomic<std::uint64_t> Fiber::orphan_roots_dropped_on_reclaim_total_{0};
std::atomic<std::uint64_t> Fiber::orphan_roots_hwm_{0};
// Issue #2636: residual reclaim observability — process-wide body-age
// + force-safepoint opt-in counters (max via CAS under contention).
std::atomic<std::uint64_t> Fiber::join_drain_residual_body_age_ms_max_{0};
std::atomic<std::uint64_t> Fiber::join_drain_residual_body_age_ms_sum_{0};
std::atomic<std::uint64_t> Fiber::join_drain_residual_body_age_samples_{0};
std::atomic<std::uint64_t> Fiber::force_safepoint_on_orphan_total_{0};

// Issue #2397: optional orch dashboard mirror (weak no-op when orch not linked;
// strong defs in evaluator_fiber_mutation.cpp bump OrchModuleStats).
extern "C" void aura_orch_note_join_drain_reclaim_still_running() __attribute__((weak));
extern "C" void aura_orch_note_join_drain_reclaim_body_retired() __attribute__((weak));
extern "C" void aura_orch_note_join_drain_reclaim_still_running_drop() __attribute__((weak));
// Issue #2636: residual reclaim observability — env flag + orch mirror hooks.
// Weak no-op when orch module not linked; strong defs in
// evaluator_fiber_mutation.cpp read AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN
// (default ON = preserve #2533 production behavior) and bump the
// OrchModuleStats counters for body-age + env-opt-in force-safepoint path.
extern "C" int aura_force_safepoint_on_orphan_enabled_default() __attribute__((weak));

extern "C" void** aura_ext_current_roots_slot() noexcept {
    return g_current_fiber != nullptr ? g_current_fiber->ext_call_roots_slot() : nullptr;
}
extern "C" void** aura_ext_current_host_slot() noexcept {
    return g_current_fiber != nullptr ? g_current_fiber->ext_host_binding_slot() : nullptr;
}
extern "C" void aura_orch_note_residual_body_age_ms(std::uint64_t age_ms) __attribute__((weak));
extern "C" void aura_orch_bump_force_safepoint_on_orphan_total() __attribute__((weak));

namespace {
    // Saturating decrement for still-running gauge (never wraps under 0).
    void still_running_dec_one(std::atomic<std::uint64_t>& g) noexcept {
        auto cur = g.load(std::memory_order_relaxed);
        while (cur > 0 && !g.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
        }
    }
} // namespace
// Issue #1597 join latency histogram.
std::atomic<std::uint64_t> Fiber::join_latency_hist_[Fiber::kJoinLatencyHistBuckets]{};

// Issue #618: GC safepoint frequency tuning atomic. Initialized to
// 50 (matches historical every-Nth-allocation heuristic). The
// (mutate :tune-gc-frequency ratio) primitive writes here;
// the scheduler can opt-in to consult it (follow-up).
namespace {
    std::atomic<std::uint32_t> g_gc_frequency_tune_ratio_{::aura::scale::kFifty};
} // namespace
std::atomic<std::uint32_t>& gc_frequency_tune_ratio() noexcept {
    return g_gc_frequency_tune_ratio_;
}

// Issue #1493: C ABI for CompilerMetrics / evaluator hold-time adaptive
// (avoids module GMF forward-declare of C++ namespace symbols).
extern "C" std::uint32_t aura_gc_frequency_tune_ratio_load(void) {
    return g_gc_frequency_tune_ratio_.load(std::memory_order_relaxed);
}
extern "C" void aura_gc_frequency_tune_ratio_store(std::uint32_t v) {
    g_gc_frequency_tune_ratio_.store(v, std::memory_order_relaxed);
}

// TLS: current running fiber (nullptr = worker loop context)
thread_local Fiber* g_current_fiber = nullptr;
// Issue #5925: true while every script fiber is pinned to one worker (the
// Soft scheduler face). A pinned fiber cannot migrate, so its suspended IR
// providers stay on the worker that can collect them; the tree-walker may
// then sweep with a local parent driver instead of standing down.
std::atomic<int> g_scheduler_fibers_pinned{0};
extern "C" void aura_set_scheduler_fibers_pinned(int pinned) noexcept {
    g_scheduler_fibers_pinned.store(pinned != 0 ? 1 : 0, std::memory_order_release);
}
extern "C" int aura_scheduler_fibers_pinned() noexcept {
    return g_scheduler_fibers_pinned.load(std::memory_order_acquire);
}

// Issue #4031: register owner + lazy-arm hooks for pin_linear_root
// (lifetime_pin.hh cannot include fiber.h). Runs before main().
namespace {
    void* linear_root_current_owner_impl() noexcept {
        return static_cast<void*>(g_current_fiber);
    }
    void linear_root_maybe_lazy_arm_impl(void* owner) noexcept {
        if (!owner)
            return;
        static_cast<Fiber*>(owner)->maybe_lazy_arm_outermost_linear_keep();
    }
    struct LinearRootFiberHooksInit final {
        LinearRootFiberHooksInit() noexcept {
            aura::core::lifetime::set_linear_root_fiber_hooks(&linear_root_current_owner_impl,
                                                              &linear_root_maybe_lazy_arm_impl);
        }
    };
    static LinearRootFiberHooksInit g_linear_root_fiber_hooks_init{};
} // namespace
// TLS: current worker's dispatch loop context
thread_local WorkerContext* g_worker_ctx = nullptr;

// Issue #2726: process-wide Fiber* registry for cross-fiber force-degrade
// cancel (admitter fiber → holder fiber). The cross-fiber path of
// aura_evaluator_force_degrade_outermost_holder resolves the recorded
// holder fiber_id via this registry; same-fiber path
// (g_current_fiber->id() == snap.fiber_id) skips the lookup. Mutex-
// guarded unordered_map keyed by Fiber::id() — single critical section
// on register/unregister/lookup. Lookups dominate under force-degrade
// (rare path); registrations dominate under spawn. Hash collisions on
// Fiber::id() are negligible (id_ is monotonic u64).
//
// Register at construction (post id_ init, pre resume exposure);
// unregister at destruction (pre mutation_stack release, while Fiber*
// is still valid for any in-flight force-degrade reference). The
// erase on unregister happens before ~Fiber clears mutation_stack_
// and yield_checkpoint_storage_ so an in-flight force-degrade that
// resolves after unregister simply sees nullptr (no-op), which is
// the desired behavior (the fiber is gone, no cancel target).
namespace {
    // Issue #4845 follow-up: the process-lifetime orch scheduler can destroy
    // Fibers while static destruction is already running (~Fiber unregisters
    // through this registry). A namespace-scope map/mutex is torn down before
    // those late Fibers, so ~Fiber dereferenced a destroyed bucket array
    // (SIGSEGV at si_addr 0x8). Leak the registry on purpose so it outlives
    // every Fiber regardless of static destruction order.
    struct FiberRegistry {
        std::mutex mtx;
        std::unordered_map<std::uint64_t, Fiber*> fibers;
    };
    FiberRegistry& fiber_registry() noexcept {
        static aura::core::immortal<FiberRegistry> registry;
        return *registry;
    }
    // Issue #2726 pins these names (check_cross_fiber_hold_budget_cancel_2726
    // AC1). Keep them as aliases to the leaky registry so the pinned shape
    // stays greppable while a late ~Fiber still sees live storage.
    [[maybe_unused]] std::mutex& g_fiber_registry_mtx = fiber_registry().mtx;
    [[maybe_unused]] std::unordered_map<std::uint64_t, Fiber*>& g_fiber_registry =
        fiber_registry().fibers;

    void register_fiber_in_registry(Fiber* f) noexcept {
        if (!f)
            return;
        std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
        fiber_registry().fibers.emplace(f->id(), f);
    }

    std::atomic<std::uint64_t> g_pressure_isolated_fibers_total{0};

    void unregister_fiber_from_registry(Fiber* f) noexcept {
        if (!f)
            return;
        std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
        fiber_registry().fibers.erase(f->id());
    }

    Fiber* find_fiber_by_id_locked_held(std::uint64_t id) noexcept {
        // Caller already holds fiber_registry().mtx (used by the C-linkage
        // shim below). Returns the registered Fiber* or nullptr when the
        // id is 0 or no longer registered.
        if (id == 0)
            return nullptr;
        auto it = fiber_registry().fibers.find(id);
        return it != fiber_registry().fibers.end() ? it->second : nullptr;
    }

    struct DumpedFiberState {
        std::uint64_t id = 0;
        std::uint8_t state = 0;
        std::int32_t affinity = -1;
        std::uint64_t tenant = 0;
        bool reclaimed = false;
        bool done = false;
    };

    // Issue #4069: true only while `owner` is still in the registry and
    // Reclaimed && !Done. Called without linear_roots_mtx held. The
    // registry lock keeps ~Fiber (unregister-then-destroy) from freeing
    // the Fiber* for the duration of the flag read.
    bool registered_fiber_reclaimed_not_done(void* owner) noexcept {
        if (!owner)
            return false;
        std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
        for (const auto& kv : fiber_registry().fibers) {
            if (kv.second != owner)
                continue;
            return kv.second->is_reclaimed() && !kv.second->is_done();
        }
        return false;
    }

    // Issue #3764: no-edge holder disposition (busy-path / join).
    // Never drops unique_lock from this thread. Running: mark_reclaimed
    // so join returns Reclaimed without UAF (#2467). Not Running:
    // Cancel+Done so join does not wait forever (steal-drop is sibling).
    enum class NoEdgeHolderDispose : std::uint8_t { None, Reclaimed, Done };
    NoEdgeHolderDispose dispose_no_edge_holder(Fiber* f) noexcept {
        if (!f || f->is_done())
            return NoEdgeHolderDispose::None;
        if (f->state() == FiberState::Running) {
            if (!f->is_reclaimed()) {
                f->mark_reclaimed();
                // Issue #6003: same joiner_map_ cleanup/wake as the reaper;
                // this path can mark a target reclaimed outside reap_orphans.
                if (g_scheduler != nullptr)
                    g_scheduler->detach_reclaimed_joiners(f);
            }
            return NoEdgeHolderDispose::Reclaimed;
        }
        f->request_cancel();
        f->set_state(FiberState::Done);
        return NoEdgeHolderDispose::Done;
    }
} // namespace

// Issue #2726: C-linkage accessor for the cross-fiber force-degrade
// path (evaluator_fiber_mutation.cpp calls this with the recorded
// holder fiber_id). Returns 1 when the holder was found and the
// pending cancel flag was set, 0 when the holder is gone (no-op).
// Lookup is a single mutex critical section + unordered_map find
// (O(1) amortized). Production gates the caller (mutation_hold_budget_
// reject_enabled); Soft / sandbox=off → counter-only, no flag set.
//
// Issue #2932: pair request_hold_budget_cancel with request_force_safepoint
// so a non-yielding holder still hits a cooperative edge
// (check_gc_safepoint / yield) that can force outermost fail-closed and
// release workspace_mtx_ / MutationHold without waiting for voluntary
// Phase-5 exit alone.
extern "C" int aura_fiber_request_hold_budget_cancel(std::uint64_t fiber_id) noexcept {
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    Fiber* f = find_fiber_by_id_locked_held(fiber_id);
    if (!f)
        return 0;
    f->request_hold_budget_cancel(); // #3071: stamps cancel-arm time
    f->request_force_safepoint();    // #2932: pair force-safepoint with cancel
    return 1;
}

// Issue #3223: cross-fiber force_degrade nudge. Sets urgent inbody-poll
// on the victim Fiber + injects synthetic MutationBoundary yield so the
// holder's own check_gc_safepoint runs the same force-release path as
// same-fiber (#3222). Does not unlock from this thread (unique_lock
// owner is the holder). Soft callers never reach here (reject_enabled
// gate on force_degrade).
extern "C" int aura_fiber_request_urgent_inbody_poll(std::uint64_t fiber_id) noexcept {
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    Fiber* f = find_fiber_by_id_locked_held(fiber_id);
    if (!f)
        return 0;
    f->request_urgent_inbody_poll();
    f->inject_synthetic_mutation_boundary_yield();
    return 1;
}

// Issue #3071: stamp / clear cancel-arm next to the pending flag so the
// scheduler watchdog can bound the remaining in-body non-poll window.
// Do not unlock workspace_mtx_ here (topology stays consistent; AC2).
void Fiber::request_hold_budget_cancel() noexcept {
    pending_hold_budget_cancel_.store(true, std::memory_order_release);
    aura::compiler::mutation_hold_budget_note_cancel_armed(id());
}

void Fiber::request_urgent_inbody_poll() noexcept {
    urgent_inbody_poll_.store(true, std::memory_order_release);
}

void Fiber::clear_urgent_inbody_poll() noexcept {
    urgent_inbody_poll_.store(false, std::memory_order_release);
}

bool Fiber::consume_hold_budget_cancel() noexcept {
    bool expected = true;
    if (!pending_hold_budget_cancel_.compare_exchange_strong(
            expected, false, std::memory_order_acq_rel, std::memory_order_acquire))
        return false;
    // Issue #3223: keep the inbody arm live while urgent poll is set so
    // a later same-fiber safepoint can still force-release past 2×SLO.
    // Cleared when poll exceeds or the holder is gone.
    if (!peek_urgent_inbody_poll())
        aura::compiler::mutation_hold_budget_note_cancel_consumed(id());
    return true;
}

// Issue #3133: synthetic YieldReason::MutationBoundary injection. Pair
// force_safepoint_requested with last_yield_reason_ = MutationBoundary so
// the next cooperative edge (check_gc_safepoint / yield) consumes the
// hold-budget cancel AND the next resume sees the synthetic yield reason
// (visible to is_at_mutation_boundary_safe / metric sampling). Closes the
// #3071/#3035 residual window for non-yielding holders — body must still
// hit a cooperative edge for consume to fire (no preemption; AC1), but
// synthetic state is set-and-forget so any later edge completes the chain.
// Soft / sandbox=off contract: caller gates via mutation_hold_budget_
// reject_enabled() before invoking.
void Fiber::inject_synthetic_mutation_boundary_yield() noexcept {
    force_safepoint_requested_.store(true, std::memory_order_release);
    last_yield_reason_.store(YieldReason::MutationBoundary, std::memory_order_release);
}

// Issue #2932: hold-budget forced fail-closed at cooperative edges
// (strong def in evaluator_fiber_mutation.cpp; weak no-op in fiber_bridge).
// Declared early so #3071 poll can escalate via the existing degrade ABI.
extern "C" void aura_evaluator_force_degrade_outermost_holder(std::uint64_t fiber_id) noexcept;

// Issue #3071: diagnostic — cancel-arm timestamp still live.
extern "C" int aura_hold_budget_cancel_armed(void) noexcept {
    return aura::compiler::g_hold_budget_cancel_armed_ns.load(std::memory_order_acquire) != 0 ? 1
                                                                                              : 0;
}

// Issue #3071: production watchdog for the in-body non-poll window after
// cancel+force-safepoint. If the holder is still outermost-held past a
// bounded multiple of the hold SLO, bump inbody-window-exceeded and
// escalate via aura_evaluator_force_degrade_outermost_holder (re-arms
// force-safepoint; no workspace_mtx_ unlock — AC2). Soft: observe only.
// Happy path (armed_ns == 0): one acquire.
extern "C" int aura_hold_budget_poll_inbody_window(void) noexcept {
    using namespace aura::compiler;
    const auto armed_ns = g_hold_budget_cancel_armed_ns.load(std::memory_order_acquire);
    if (armed_ns == 0)
        return 0; // Issue #3071 happy path: one acquire
    const auto bound_us = mutation_hold_inbody_window_bound_us();
    if (bound_us == 0)
        return 0; // env 0 disables
    // #5474: the window ends with the holder, not with the timestamp. A
    // peer busy-path can re-stamp the arm between two polls (the snapshot
    // may be stale by a few instructions); the gone-holder branch must win
    // over the elapsed/now early returns so the quarantine clock clears.
    const auto snap = mutation_hold_live_snapshot();
    const auto armed_fiber = g_hold_budget_cancel_armed_fiber.load(std::memory_order_acquire);
    if (!snap.held || (armed_fiber != 0 && snap.fiber_id != 0 && snap.fiber_id != armed_fiber)) {
        // Holder gone or a different outermost holder — window no longer applies.
        mutation_hold_budget_note_cancel_consumed(armed_fiber);
        // Issue #3859: window ended — clear the no-edge quarantine clock.
        g_hold_budget_no_edge_first_seen_ns.store(0, std::memory_order_release);
        g_hold_budget_no_edge_quarantine_latched.store(0, std::memory_order_release);
        return 0;
    }
    const auto now = mutation_hold_steady_ns_now();
    if (now <= armed_ns)
        return 0;
    const auto elapsed_us = (now - armed_ns) / 1000ULL;
    // Issue #3285: 1×SLO inject tier (I1 residual of #3254/#3222) —
    // inject the synthetic MutationBoundary edge as soon as the cancel
    // has been armed for ≥1×SLO, so a body that DOES hit a cooperative
    // edge (check_gc_safepoint / yield / Phase-5) consumes the pending
    // cancel early and runs the same-fiber dual-restore + drop-hold
    // force-release within the 2×SLO inbody window — not only at the
    // 2×SLO hard bound. Cross-fiber never drops the foreign holder lock
    // (AC2); it only sets pending-cancel + urgent inbody poll (via the
    // #3223 helper) so the victim's next edge matches same-fiber. Soft /
    // sandbox=off: observe only (reject_enabled gate, zero behavioural
    // change). Counters: reuse the existing forced-release pair + the
    // inbody-window-exceeded counter — no new keys.
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    if (slo_us != 0 && elapsed_us > slo_us &&
        aura::compiler::mutation_hold_budget_reject_enabled()) {
        const auto snap_early = aura::compiler::mutation_hold_live_snapshot();
        const auto fid_early =
            snap_early.fiber_id != 0
                ? snap_early.fiber_id
                : aura::compiler::g_hold_budget_cancel_armed_fiber.load(std::memory_order_acquire);
        if (fid_early != 0) {
            if (auto* cur = g_current_fiber; cur && cur->id() == fid_early) {
                cur->inject_synthetic_mutation_boundary_yield();
            } else {
                // Cross-fiber: urgent inbody poll nudge (sets pending-
                // cancel + synthetic yield on the victim; the foreign
                // thread never drops the holder's lock — AC2).
                (void)aura_fiber_request_urgent_inbody_poll(fid_early);
            }
        }
    }
    if (elapsed_us <= bound_us)
        return 0;
    g_mutation_hold_budget_inbody_window_exceeded_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #3325: production multi-worker no-edge residual metric.
    // Soft still returns below (metric-only). Foreign unique_lock stays
    // with the holder — poll never drops it from this thread.
    const bool no_edge_latched =
        g_production_multi_worker_latched.load(std::memory_order_acquire) != 0;
    if (no_edge_latched)
        g_hold_budget_no_edge_force_total.fetch_add(1, std::memory_order_relaxed);
    if (!mutation_hold_budget_reject_enabled())
        return 0; // Soft / sandbox=off: metric-only (AC1/AC2)
    const auto fid = snap.fiber_id != 0 ? snap.fiber_id : armed_fiber;
    if (fid == 0)
        return 0;
    // First exceed per arm: existing force-degrade (re-arms cancel +
    // force-safepoint). Later polls re-arm force-safepoint AND inject
    // synthetic YieldReason::MutationBoundary so the next cooperative
    // edge (check_gc_safepoint / yield) fires the consume path AND the
    // next resume sees the synthetic yield state (#3133 close of the
    // #3071/#3035 residual for non-yielding holders). holder-degrade
    // totals stay one-shot per window via the escalated flag.
    if (g_hold_budget_cancel_escalated.exchange(1, std::memory_order_acq_rel) == 0) {
        aura_evaluator_force_degrade_outermost_holder(fid);
    } else {
        std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
        if (Fiber* f = find_fiber_by_id_locked_held(fid)) {
            // Issue #3133: inject synthetic yield reason alongside the
            // existing force_safepoint re-arm. The synthetic state
            // travels with the holder; when it next hits a cooperative
            // edge, check_gc_safepoint consumes force_safepoint_requested_
            // AND aura_evaluator_try_hold_budget_fail_closed_at_safepoint
            // runs the outermost Guard exit / Phase-5 consume.
            f->inject_synthetic_mutation_boundary_yield();
        }
    }
    // Issue #3194 / #3222 / Issue #3254: past inbody window, same-fiber
    // injects a synthetic MutationBoundary yield then consumes it
    // (dual restore + depth 0 + drop hold). Body need not accidentally
    // poll check_gc_safepoint. Cross-fiber helper only re-arms
    // pending-cancel + injects so the victim's next edge matches
    // same-fiber (foreign thread never drops the holder mutex). Soft
    // already returned.
    if (auto* cur = g_current_fiber; cur && cur->id() == fid)
        cur->inject_synthetic_mutation_boundary_yield();
    aura_evaluator_force_release_outermost_holder(fid);
    // Issue #3325: under production multi-worker, re-inject the synthetic
    // MutationBoundary yield + force_safepoint on the live holder so the
    // residual for steal/mailbox observers is bounded by one idle/park
    // poll interval. Same-fiber consume already ran above. Cross-fiber
    // never drops unique_lock (TLS Guard only). Soft already returned.
    //
    // Issue #3826: edge-free long holds under multi-worker latch are gated
    // — never unlock foreign unique_lock. After force_release, if the hold
    // is still live (foreign / no cooperative edge), arm Ready residual
    // sticky so soak/admit deny + steal RejectHard within bound; join uses
    // dispose_no_edge_holder → Reclaimed (#3764). Soft already returned.
    if (no_edge_latched) {
        {
            std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
            if (Fiber* f = find_fiber_by_id_locked_held(fid))
                f->inject_synthetic_mutation_boundary_yield();
        }
        // Issue #3826: arm Ready residual sticky outside registry lock when
        // the hold is still live (foreign / edge-free). Soft already returned.
        if (g_hold_budget_no_edge_force_total.load(std::memory_order_relaxed) != 0 &&
            mutation_hold_live_snapshot().held)
            (void)steal_safety_production_residual_zero_v_read();
        // Issue #3859: quarantine-latency SLO — an edge-free busy-spin
        // holder keeps join_drain_residual_still_running visible until the
        // #3764 next-enter dispose; bound that face. First no-edge sighting
        // of the window stamps the clock; past 4× the inbody window bound,
        // bump the quarantine counter (one latch per window) so soak/admit
        // see a bounded, explicit quarantine instead of an open-ended
        // still-running. Dispose (#3764) + dual-restore-before-unlock stay
        // the only unlock paths. Soft already returned above.
        const auto now_ns = mutation_hold_steady_ns_now();
        auto first_ns = g_hold_budget_no_edge_first_seen_ns.load(std::memory_order_acquire);
        if (first_ns == 0) {
            if (g_hold_budget_no_edge_first_seen_ns.compare_exchange_strong(
                    first_ns, now_ns, std::memory_order_acq_rel, std::memory_order_acquire))
                first_ns = now_ns;
        }
        const auto quarantine_ns = kMutationHoldBudgetNoEdgeQuarantineSloMultiple *
                                   mutation_hold_inbody_window_bound_us() * 1000ULL;
        if (now_ns >= first_ns && (now_ns - first_ns) >= quarantine_ns &&
            g_hold_budget_no_edge_quarantine_latched.exchange(1, std::memory_order_acq_rel) == 0) {
            g_hold_budget_no_edge_quarantine_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #4158: P0 edge-free starvation — quarantine age means the
            // holder kept workspace_mtx_ past 4x the inbody window bound with
            // no cooperative / JIT / eval_flat / aura_jit_poll_hold_budget_
            // safepoint edge. The #3764/#3826 busy-path peer dispose rarely
            // fires under Agent load (every worker sits inside its own body),
            // so the quarantine was open-ended: join waited, sticky stayed,
            // starve/GC/mailbox never progressed. Bound it from THIS poll
            // (the mailbox SLO poll face — multi_fiber_mailbox.h calls
            // aura_hold_budget_poll_inbody_window under backpressure):
            // foreign holder -> dispose_no_edge_holder (Running ->
            // mark_reclaimed so join returns Reclaimed; else Cancel+Done) +
            // arm the residual sticky via the SSOT reader so new admits deny
            // with the structured edge-free-hold-unsupported reason
            // (evaluator_mutation_boundary.cpp). Foreign thread NEVER unlocks
            // the unique_lock (#4032/#3826/#3859 contract); same-fiber needs
            // nothing here — aura_evaluator_force_release_outermost_holder
            // already ran above with the dual-restore + unlock arm.
            if (auto* cur = g_current_fiber; !(cur && cur->id() == fid)) {
                (void)steal_safety_production_residual_zero_v_read();
                std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
                if (Fiber* f = find_fiber_by_id_locked_held(fid))
                    (void)dispose_no_edge_holder(f);
            }
        }
    }
    return 1;
}

// Issue #3619: strong def below; busy-path / resume consult it.
extern "C" int aura_mutation_hold_no_edge_still_held(void) noexcept;

// Issue #3588: busy-path holder check (worker run loop after swap-back).
// Park/idle already poll (#3071/#3325). All-busy + edge-free never parks.
// Soft / Off: reject_enabled skip. Happy path: one snapshot.
// Issue #3764: after inbody, if no-edge still held — same-fiber
// force_release; else Cancel+Done / mark_reclaimed (join must not hang).
// Issue #3826: under latched multi-worker, peer poll of an edge-free
// holder past budget arms Ready residual sticky (admit deny) before
// foreign dispose → Reclaimed. Never unlock foreign unique_lock.
// Same-fiber consume → depth0/!held. Soft / !reject_enabled: metric-only.
extern "C" int aura_hold_budget_poll_busy_path(void) noexcept {
    using namespace aura::compiler;
    if (!mutation_hold_budget_reject_enabled())
        return 0;
    const auto snap = mutation_hold_live_snapshot();
    const auto slo = mutation_hold_slo_us();
    if (!snap.held || slo == 0 || snap.duration_us <= slo * 2ULL)
        return 0;
    if (g_hold_budget_cancel_armed_ns.load(std::memory_order_acquire) == 0 && snap.fiber_id != 0) {
        const int armed = aura_fiber_request_hold_budget_cancel(snap.fiber_id);
        if (armed != 0) {
            // Registry hit: re-stamp the arm from the hold start so the
            // 2×SLO inbody window is measured from the instant the holder
            // entered (request_hold_budget_cancel stamped "now").
            if (snap.start_ns != 0)
                g_hold_budget_cancel_armed_ns.store(snap.start_ns, std::memory_order_release);
        } else if (snap.start_ns != 0 && mutation_hold_owner_is_non_fiber(snap.fiber_id)) {
            // Issue #3620: host-thread / CLI thread-fiber owner — outside
            // the scheduler fiber registry, so the registry arm above is a
            // no-op and an edge-free hold owned by it never armed a
            // residual (GC/steal/admit could not fail closed on it). Arm
            // the owner token + window directly; the owner observes the
            // token on its own poll / Guard dtor and a foreign thread still
            // never unlocks (#3826/#5274).
            mutation_hold_request_cancel(snap.fiber_id);
            mutation_hold_budget_note_cancel_armed_at(snap.fiber_id, snap.start_ns);
            // The hold can exit between the snapshot and the stamp. The
            // owner key is stable across holds on the same thread, so a
            // stale window would force-release the NEXT Guard instantly —
            // drop it if this hold is already gone.
            const auto live = mutation_hold_live_snapshot();
            if (!live.held || live.fiber_id != snap.fiber_id || live.start_ns != snap.start_ns)
                mutation_hold_budget_note_cancel_consumed(snap.fiber_id);
        }
        // Registry miss for a retired fiber id: leave armed_fiber at 0. Do
        // not stamp start_ns or the next real Guard looks past 2×SLO and is
        // force-released.
    }
    const int exceeded = aura_hold_budget_poll_inbody_window();
    if (aura_mutation_hold_no_edge_still_held() == 0)
        return exceeded;
    const auto live = mutation_hold_live_snapshot();
    if (live.fiber_id == 0)
        return exceeded;
    if (auto* cur = g_current_fiber; cur && cur->id() == live.fiber_id) {
        aura_evaluator_force_release_outermost_holder(live.fiber_id);
        return exceeded;
    }
    // Issue #3826: foreign edge-free — gate Ready via residual sticky, then
    // dispose (Reclaimed/Done). unique_lock stays with the holder until
    // same-fiber Guard exit / consume.
    (void)steal_safety_production_residual_zero_v_read();
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    if (Fiber* f = find_fiber_by_id_locked_held(live.fiber_id))
        (void)dispose_no_edge_holder(f);
    return exceeded;
}

// Issue #3619: production residual probe — a no-edge force has fired
// (holder starved past the 2×SLO inbody window) and the hold snapshot is
// STILL held (no cooperative edge consumed the force). The residual-zero
// reader consults this under latch → Ready/admit fail closed via the
// existing sticky bus (#3288 continuous fail-closed + try_acquire
// production-residual-sticky reject). Issue #3826: peer busy/inbody poll
// under multi-worker latch arms that sticky so edge-free long holds are
// gated within bound (join Reclaimed / same-fiber consume) — never unlock
// foreign unique_lock. Weak stub in fiber_bridge.cpp keeps non-evaluator
// link units building (returns 0 = observe-only).
extern "C" int aura_mutation_hold_no_edge_still_held(void) noexcept {
    return (aura::compiler::g_hold_budget_no_edge_force_total.load(std::memory_order_relaxed) !=
                0 &&
            aura::compiler::mutation_hold_live_snapshot().held)
               ? 1
               : 0;
}

// Issue #2726: read-only diagnostic accessor (peek, no consume).
// Used by tests + observability; weak no-op when fiber not found.
extern "C" int aura_fiber_peek_hold_budget_cancel(std::uint64_t fiber_id) noexcept {
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    Fiber* f = find_fiber_by_id_locked_held(fiber_id);
    if (!f)
        return 0;
    return f->peek_hold_budget_cancel() ? 1 : 0;
}

// Issue #2650 / #2649: host-only depth when no fiber is current.
// Fibers store depth on Fiber (see eval_c_stack_depth_slot).
thread_local std::size_t g_host_eval_c_stack_depth = 0;
thread_local std::size_t g_host_env_lookup_depth = 0;

std::size_t& aura_eval_c_stack_depth_slot() noexcept {
    Fiber* f = g_current_fiber;
    if (f != nullptr)
        return f->eval_c_stack_depth_slot();
    return g_host_eval_c_stack_depth;
}

std::size_t& aura_env_lookup_depth_slot() noexcept {
    Fiber* f = g_current_fiber;
    if (f != nullptr)
        return f->env_lookup_depth_slot();
    return g_host_env_lookup_depth;
}

void publish_current_fiber_mutation_safety(std::size_t depth, bool held,
                                           std::uint64_t defuse_version) noexcept {
    // Single TLS load in the defining TU — see fiber.h. Keep noinline-ish
    // via out-of-line definition so optimizers cannot re-load g_current_fiber
    // as the `this` for publish_mutation_safety_mirrors under UBSAN.
    Fiber* f = g_current_fiber;
    if (f == nullptr)
        return;
    f->publish_mutation_safety_mirrors(depth, held, defuse_version);
}

void set_current_fiber_session_mid(std::uint64_t mid) noexcept {
    Fiber* f = g_current_fiber;
    if (f == nullptr)
        return;
    f->set_session_mid(mid);
}

void clear_current_fiber_session_mid() noexcept {
    Fiber* f = g_current_fiber;
    if (f == nullptr)
        return;
    f->clear_session_mid();
}

std::uint64_t current_fiber_session_mid() noexcept {
    Fiber* f = g_current_fiber;
    if (f == nullptr)
        return 0;
    return f->session_mid();
}

// Issue #3048: cross-fiber session-mid probe for force-degrade abort revoke.
extern "C" std::uint64_t aura_fiber_session_mid(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return 0;
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    Fiber* f = find_fiber_by_id_locked_held(fiber_id);
    if (!f)
        return 0;
    return f->session_mid();
}

// Issue #3209: clear victim fiber session mid after steal/abort revoke.
extern "C" void aura_fiber_clear_session_mid(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return;
    std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
    Fiber* f = find_fiber_by_id_locked_held(fiber_id);
    if (f)
        f->clear_session_mid();
}

// Issue #213 Cycle 3: function pointers that the Evaluator
// registers at startup. See fiber.h for the rationale.
void* (*g_fiber_setter_)(void*) = nullptr;
void (*g_fiber_sync_mutation_stack_)(void*) = nullptr;
void (*g_fiber_storage_deleter_)(void*) = nullptr;
void (*g_fiber_yield_checkpoint_)(uint8_t) = nullptr;

// Issue #439: C-linkage forward declarations for the
// GC safepoint coordination hooks (defined in
// evaluator_fiber_mutation.cpp). The P0 check_gc_safepoint
// calls aura_evaluator_request_gc_safepoint() to bump
// the requests counter and check whether a guard is
// held (in which case the request is deferred).
extern "C" int aura_evaluator_request_gc_safepoint();
extern "C" void aura_evaluator_wait_for_safepoint(std::uint64_t timeout_ms);
// Issue #2932: hold-budget forced fail-closed at cooperative edges
// (strong def in evaluator_fiber_mutation.cpp; weak no-op in fiber_bridge).
extern "C" int aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept;
void (*g_fiber_resume_validate_)() = nullptr;
void (*g_fiber_yield_checkpoint_deleter_)(void*) = nullptr;

// Issue #195: per-fiber exception state requires a way to
// query the current fiber's id from the runtime (the JIT
// personality function and aura_exception_* use it). We
// install a hook here that returns the current fiber's id
// (or 0 if no fiber is active). The hook is set up once
// at static-init time.
extern "C" std::uint64_t aura_fiber_current_id() {
    return g_current_fiber ? g_current_fiber->id() : 0;
}

// Issue #5827: wait shape for a require-gate waiter. On a fiber this hands
// the worker back with the same always-resumes EXPLICIT yield the mailbox
// recv path uses (the soft-orch-window gate is opened for the duration);
// a plain thread sleeps instead of spinning.
extern "C" void aura_fiber_yield_explicit_for_wait() noexcept {
    if (g_current_fiber == nullptr) {
        std::this_thread::sleep_for(std::chrono::microseconds(::aura::scale::kTwoHundred));
        return;
    }
    auto* f = g_current_fiber;
    const bool prev = f->soft_window_yield_allowed();
    f->set_soft_window_yield_allowed(true);
    Fiber::yield(YieldReason::Explicit);
    f->set_soft_window_yield_allowed(prev);
}

// Issue #451: C-linkage shim for the static aggregate
// counter bumped in check_gc_safepoint(). The
// (query:orchestration-metrics) primitive reads this
// from evaluator_primitives_query.cpp.
extern "C" std::uint64_t aura_fiber_static_gc_pause_attributed_to_mutation() {
    return Fiber::static_gc_pause_attributed_to_mutation_total();
}

// Issue #783: C-linkage shims for the refined work-steal
// metrics (outermost vs inner MutationBoundary split +
// cross-fiber safe steal). Read by the
// (query:orchestration-steal-outermost-stats) primitive.
extern "C" std::uint64_t aura_fiber_static_steal_outermost_mutation_boundary_total() {
    return Fiber::static_steal_outermost_mutation_boundary_total();
}
extern "C" std::uint64_t aura_fiber_static_steal_inner_mutation_boundary_deferred_total() {
    return Fiber::static_steal_inner_mutation_boundary_deferred_total();
}

// Issue #2184: process-wide MutationSafetySnapshot mismatch total.
extern "C" void aura_dump_fiber_states() {
    std::vector<DumpedFiberState> rows;
    {
        std::scoped_lock<std::mutex> lock(fiber_registry().mtx);
        rows.reserve(fiber_registry().fibers.size());
        for (const auto& [id, fiber] : fiber_registry().fibers) {
            if (fiber == nullptr)
                continue;
            rows.push_back(DumpedFiberState{
                .id = id,
                .state = static_cast<std::uint8_t>(fiber->state()),
                .affinity = fiber->affinity(),
                .tenant = fiber->quota_tenant_id(),
                .reclaimed = fiber->is_reclaimed(),
                .done = fiber->is_done(),
            });
        }
    }
    std::println(stderr, "GC_WATCHDOG: fibers={}", rows.size());
    for (const auto& row : rows) {
        std::println(stderr,
                     "GC_WATCHDOG: fiber id={} state={} affinity={} tenant={} reclaimed={} done={}",
                     row.id, static_cast<unsigned>(row.state), row.affinity, row.tenant,
                     row.reclaimed ? 1 : 0, row.done ? 1 : 0);
    }
}

extern "C" std::uint64_t aura_pressure_isolated_fibers_total() {
    return g_pressure_isolated_fibers_total.load(std::memory_order_relaxed);
}

extern "C" bool aura_isolate_current_fiber_for_memory_pressure() {
    Fiber* fiber = g_current_fiber;
    if (fiber == nullptr)
        return false;
    fiber->request_cancel();
    fiber->mark_reclaimed();
    g_pressure_isolated_fibers_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}

extern "C" std::uint64_t aura_fiber_static_mutation_steal_snapshot_mismatch_total() {
    return Fiber::mutation_steal_snapshot_mismatch_total();
}
// Issue #2310: process-wide force-deopt total (fail-closed
// enforcement). Bumped by aura_force_deopt_on_steal_snapshot_mismatch
// in worker.cpp try_steal_from success path + refresh_after_fiber_migration
// resume-path re-sample fence (AC2 defense-in-depth).
extern "C" std::uint64_t aura_fiber_static_steal_snapshot_mismatch_force_deopt_total() {
    return Fiber::steal_snapshot_mismatch_force_deopt_total();
}
extern "C" std::uint64_t aura_fiber_static_cross_fiber_mutation_safe_steal_total() {
    return Fiber::static_cross_fiber_mutation_safe_steal_total();
}

// Issue #783: static aggregate atomic definitions.
// Mirrors Fiber::static_gc_pause_attributed_to_mutation_count_.
// Default-initialized to 0; bumped from the per-Fiber
// bump helpers (which bump both per-Fiber and static).
std::atomic<std::uint64_t> Fiber::static_steal_outermost_mutation_boundary_count_{0};
std::atomic<std::uint64_t> Fiber::static_steal_inner_mutation_boundary_deferred_count_{0};
std::atomic<std::uint64_t> Fiber::static_cross_fiber_mutation_safe_steal_count_{0};
std::atomic<std::uint64_t> Fiber::static_yield_mutation_boundary_total_{0};
// Issue #2184: MutationSafetySnapshot mismatch under steal/resume.
std::atomic<std::uint64_t> Fiber::mutation_steal_snapshot_mismatch_total_{0};
// Issue #2310: process-wide force-deopt counter (fail-closed
// enforcement). Distinct from mutation_steal_snapshot_mismatch_total_
// which is observed-only.
std::atomic<std::uint64_t> Fiber::steal_snapshot_mismatch_force_deopt_total_{0};
// Issue #2346: resume hard-fail (mark-failed) total.
std::atomic<std::uint64_t> Fiber::steal_snapshot_hard_fail_total_{0};
// Issue #2518: resume safety ticket mismatch total.
std::atomic<std::uint64_t> Fiber::steal_safety_ticket_mismatch_total_{0};
// Issue #2677: LayoutStamp mismatch total (fiber-stored stamp ≠ worker
// current). Bumped by aura_evaluator_check_resume_layout_stamp on every
// fresh-check fail. Mirrors the per-CompilerMetrics
// layout_stamp_resume_mismatch_total so query keys can read a global
// total without walking fibers.
std::atomic<std::uint64_t> Fiber::layout_stamp_resume_mismatch_total_{0};

// Issue #2346: C ABI for hard-fail total (query / tests without Fiber type).
extern "C" std::uint64_t aura_fiber_static_steal_snapshot_hard_fail_total() {
    return Fiber::steal_snapshot_hard_fail_total();
}
// Issue #2518: C ABI for safety ticket mismatch total.
extern "C" std::uint64_t aura_fiber_static_steal_safety_ticket_mismatch_total() {
    return Fiber::steal_safety_ticket_mismatch_total();
}
// Issue #2677: C ABI for LayoutStamp mismatch total (process-wide
// aggregate so the primitive query surface can read a global total
// without walking fibers). Mirrors the per-CompilerMetrics
// layout_stamp_resume_mismatch_total counter.
extern "C" std::uint64_t aura_fiber_static_layout_stamp_resume_mismatch_total() {
    return Fiber::layout_stamp_resume_mismatch_total();
}
// Issue #2779: C ABI for the sum of the three #2677 resume fence
// counters (hard-fail + ticket mismatch + layout stamp). One alert
// key for the shared operator playbook.
extern "C" std::uint64_t aura_fiber_static_resume_fence_fail_total() {
    return Fiber::resume_fence_fail_total();
}

// Issue #2346 production canary: strong def in typed_mutation_audit_hooks.cpp
// overrides this weak no-op when the audit TU is linked.
extern "C" __attribute__((weak)) int aura_production_defaults_active_probe() noexcept {
    return 0;
}

// Issue #3948: weak no-op when evaluator_eval_flat is not linked (light
// JIT / fiber_bridge). Strong def wraps production_apply_closure_densify_
// hard_refuse. Soft callers never take the native production branch.
extern "C" __attribute__((weak)) int aura_production_densify_stale_refuse(void*) noexcept {
    return 0;
}
extern "C" __attribute__((weak)) void aura_note_temporary_moving_live_ptr(void*) noexcept {}
extern "C" __attribute__((weak)) void aura_unnote_temporary_moving_live_ptr(void*) noexcept {}

// Issue #3801: weak no-op — strong def in typed_mutation_audit_hooks.cpp.
// Returns Mutation epoch so core IsolationDeny keeps #3594 mid=0 when the
// audit TU is not linked (light-link / Soft).
extern "C" __attribute__((weak)) std::uint64_t aura_isolation_deny_se_mid() noexcept {
    return ::aura::core::current_mutation_epoch();
}

extern "C" __attribute__((weak)) std::uint64_t aura_join_audit_and_se_mid(std::uint64_t) noexcept {
    return ::aura::core::current_mutation_epoch();
}


extern "C" __attribute__((weak)) void aura_evaluator_enforce_linear_on_densify(void*) noexcept {}

// Issue #3195: weak no-op (single-worker / light-link). Strong def in
// runtime_production_abi.cpp returns 1 after multi-worker Ready.
extern "C" __attribute__((weak)) int aura_runtime_multi_worker_production_latched() noexcept {
    return 0;
}

// Issue #2372: production Soft lock + test override.
// production_locked: set by apply_production_security_defaults when
// sandbox != off — Soft env is ignored under the lock.
// test_override: 0 = consult env/lock, 1 = force Soft, 2 = force non-Soft.
// Test override wins (mirror set_gc_defer_overflow_policy_for_test).
namespace {
    std::atomic<std::uint8_t> g_steal_snapshot_soft_production_locked{0};
    std::atomic<std::uint8_t> g_steal_snapshot_soft_test_override{0};
} // namespace

void set_steal_snapshot_soft_production_locked(bool v) noexcept {
    g_steal_snapshot_soft_production_locked.store(v ? 1 : 0, std::memory_order_release);
}

bool steal_snapshot_soft_production_locked() noexcept {
    return g_steal_snapshot_soft_production_locked.load(std::memory_order_acquire) != 0;
}

void set_steal_snapshot_soft_for_test(bool soft) noexcept {
    g_steal_snapshot_soft_test_override.store(soft ? 1 : 2, std::memory_order_release);
}

void reset_steal_snapshot_soft_for_test() noexcept {
    g_steal_snapshot_soft_test_override.store(0, std::memory_order_release);
}

bool is_steal_snapshot_soft_mode() noexcept {
    // Issue #2372 AC3: test override wins over production lock + env.
    const auto ov = g_steal_snapshot_soft_test_override.load(std::memory_order_acquire);
    if (ov == 1)
        return true;
    if (ov == 2)
        return false;
    // Issue #2372 AC1: under production lock Soft env is ignored.
    if (g_steal_snapshot_soft_production_locked.load(std::memory_order_acquire) != 0)
        return false;
    const char* v = ::aura::config::raw(::aura::config::Key::AURA_STEAL_SNAPSHOT_SOFT);
    return v && v[0] == '1';
}

bool is_steal_snapshot_hard_mode() noexcept {
    if (is_steal_snapshot_soft_mode())
        return false;
    const char* hard = ::aura::config::raw(::aura::config::Key::AURA_STEAL_SNAPSHOT_HARD);
    if (hard && hard[0] == '1')
        return true;
    // Production canary (strong probe when audit hooks linked).
    if (aura_production_defaults_active_probe() != 0)
        return true;
    return false;
}

bool is_steal_snapshot_hard_abort() noexcept {
    if (!is_steal_snapshot_hard_mode())
        return false;
    const char* v = ::aura::config::raw(::aura::config::Key::AURA_STEAL_SNAPSHOT_HARD_ABORT);
    return v && v[0] == '1';
}

// Issue #2853: residual-defer + hold-SLO Soft test overrides + production
// residual policy lock — mirror set_steal_snapshot_soft_for_test /
// set_steal_snapshot_soft_production_locked pattern (#2372).
//
// production_locked is DERIVED from typed_audit::production_defaults_active()
// + AURA_SANDBOX=off bypass (no separate atomic — the gauge
// g_production_residual_policy_lock_active_total in fiber.h is bumped each
// Phase-5 check where it is active so Agents can assert via
// query:mutation-boundary-hold-stats). Test overrides win over production
// lock + env (same as steal-snapshot helpers).
namespace {
    std::atomic<std::uint8_t> g_residual_defer_soft_for_test{0};
    std::atomic<std::uint8_t> g_hold_slo_soft_for_test{0};
} // namespace

bool is_residual_defer_soft_for_test() noexcept {
    return g_residual_defer_soft_for_test.load(std::memory_order_acquire) != 0;
}
void set_residual_defer_soft_for_test(bool soft) noexcept {
    g_residual_defer_soft_for_test.store(soft ? 1 : 0, std::memory_order_release);
}
void reset_residual_defer_soft_for_test() noexcept {
    g_residual_defer_soft_for_test.store(0, std::memory_order_release);
}

bool is_hold_slo_soft_for_test() noexcept {
    return g_hold_slo_soft_for_test.load(std::memory_order_acquire) != 0;
}
void set_hold_slo_soft_for_test(bool soft) noexcept {
    g_hold_slo_soft_for_test.store(soft ? 1 : 0, std::memory_order_release);
}
void reset_hold_slo_soft_for_test() noexcept {
    g_hold_slo_soft_for_test.store(0, std::memory_order_release);
}

bool production_residual_policy_locked() noexcept {
    // Issue #2853 AC1: production lock = production_defaults_active() AND sandbox != off.
    // sandbox=off always bypasses (matches #2546/#2667/#2756/#2852 lineage).
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    const char* sandbox = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    const bool dev_off = sandbox && sandbox[0] != '\0' && std::string_view(sandbox) == "off";
    return !dev_off;
}

// Issue #2346 / #2518: post-sync resume invariant (Soft metric / Hard mark-failed).
// See decision table on is_steal_snapshot_hard_mode() in fiber.h.
// Issue #2518: if steal stamped resume_safety_ticket_, current even seq must
// match — Guard enter/exit between sample and resume advances safety_seq_ and
// is treated as inconsistent (closes the sample→resume window).
// Issue #2702 AC4: set_resume_safety_ticket is the ONE-AND-ONLY stamping
// entry-point and is invoked from steal_safety.cpp in the Ok branch of
// steal_safety_transaction (never on RejectHard). Resume never sees a
// ticket from a RejectHard path; the read-side clear_resume_safety_ticket
// calls below keep the ticket one-shot across steals.
bool Fiber::check_and_enforce_resume_snapshot_invariant() noexcept {
    // Single snapshot sample (happy path: one seqlock read; ticket compare
    // is a plain load of the one-shot flag + field — AC4).
    const auto snap = mutation_safety_snapshot();
    bool ticket_miss = false;
    if (has_resume_safety_ticket_) {
        // Compare against ticket captured in this snap (same even seq as
        // current_safety_ticket on happy path). Mismatch ⇒ mid-window publish.
        if (snap.ticket != resume_safety_ticket_)
            ticket_miss = true;
        // One-shot: consume so non-steal resumes and re-tries are clean.
        clear_resume_safety_ticket();
    }
    if (!mutation_safety_snapshot_inconsistent(snap) && !ticket_miss)
        return true; // consistent — continue
    // Soft always bumps the observed mismatch counter first.
    bump_mutation_steal_snapshot_mismatch();
    if (ticket_miss)
        bump_steal_safety_ticket_mismatch();
    if (!is_steal_snapshot_hard_mode())
        return true; // Soft: continue resume
    // Hard: mark-failed so orch can drain (prefer over silent continue).
    bump_steal_snapshot_hard_fail();
    request_cancel();
    set_state(FiberState::Done);
    if (is_steal_snapshot_hard_abort()) {
        std::fprintf(stderr,
                     "FATAL: Fiber::resume MutationSafetySnapshot inconsistent "
                     "(AURA_STEAL_SNAPSHOT_HARD_ABORT=1, fiber=%llu depth=%zu yield=%u "
                     "ticket_miss=%d)\n",
                     static_cast<unsigned long long>(id_), snap.depth,
                     static_cast<unsigned>(snap.last_yield), ticket_miss ? 1 : 0);
        std::abort();
    }
    return false; // caller must not swapcontext
}
// Issue #2677: consolidated resume invariant — single call site from
// Fiber::resume. Checks BOTH resume-safety-ticket (via
// check_and_enforce_resume_snapshot_invariant) AND LayoutStamp fence
// (via aura_evaluator_check_resume_layout_stamp C ABI). Mismatch on
// either fails-closed under Hard / bumps mismatch counter under Soft.
// Replaces the previous two-fence split (ticket at L791, LayoutStamp
// mirrored at evaluator_fiber_mutation.cpp:1739-1763 + 1871-1889). CLI
// test override (set_steal_snapshot_soft_for_test) keeps Soft ergonomics.
// Happy path: 1 snapshot sample + 1 ticket compare + 1 LayoutStamp probe
// (zero extra atomics beyond the existing sample).
[[nodiscard]] bool Fiber::check_and_enforce_resume_invariants() noexcept {
    // Snapshot / ticket path (existing #2346 / #2518).
    const auto snap = mutation_safety_snapshot();
    bool ticket_miss = false;
    if (has_resume_safety_ticket_) {
        // Issue #2554: Fiber::resume samples the ticket before its own
        // mirror republish; other callers fall back to the live sample.
        const auto observed = has_resume_pre_sync_ticket_ ? resume_pre_sync_ticket_ : snap.ticket;
        if (observed != resume_safety_ticket_)
            ticket_miss = true;
        clear_resume_safety_ticket();
    }
    has_resume_pre_sync_ticket_ = false;
    const bool snap_inconsistent = mutation_safety_snapshot_inconsistent(snap);
    // LayoutStamp path (new #2677). C ABI shim reads worker-side
    // current_layout_stamp + bumps per-CompilerMetrics + Fiber static
    // counter on mismatch (returns 1). Returns 0 on fresh / no-stamp.
    const bool layout_mismatch = aura_evaluator_check_resume_layout_stamp(this) != 0;
    if (!snap_inconsistent && !ticket_miss && !layout_mismatch)
        return true; // consistent — continue
    // Soft always bumps the observed mismatch counter first.
    bump_mutation_steal_snapshot_mismatch();
    if (ticket_miss)
        bump_steal_safety_ticket_mismatch();
    // layout_mismatch already counted in the C ABI shim (per-CompilerMetrics
    // + Fiber::bump_layout_stamp_resume_mismatch); no extra bump here.
    if (!is_steal_snapshot_hard_mode())
        return true; // Soft: continue resume
    // Hard: mark-failed so orch can drain (prefer over silent continue).
    bump_steal_snapshot_hard_fail();
    request_cancel();
    set_state(FiberState::Done);
    if (is_steal_snapshot_hard_abort()) {
        std::fprintf(stderr,
                     "FATAL: Fiber::resume invariant inconsistent "
                     "(AURA_STEAL_SNAPSHOT_HARD_ABORT=1, fiber=%llu depth=%zu yield=%u "
                     "ticket_miss=%d layout_mismatch=%d)\n",
                     static_cast<unsigned long long>(id_), snap.depth,
                     static_cast<unsigned>(snap.last_yield), ticket_miss ? 1 : 0,
                     layout_mismatch ? 1 : 0);
        std::abort();
    }
    return false; // caller must not swapcontext
}
// The runtime-side hook installer (defined in
// aura_jit_runtime.cpp).
extern "C" void aura_set_current_fiber_id_fn(std::uint64_t (*)());
// One-time hook installer via a static initializer.
// Issue #4936: noexcept initializer (static init must not throw).
[[maybe_unused]] static const int s_fiber_hook_init = []() noexcept {
    aura_set_current_fiber_id_fn(&aura_fiber_current_id);
    return 0;
}();

Scheduler* g_scheduler = nullptr;

// ── GC safepoint check ────────────────────────────────

extern "C" void aura_host_fiber_check_gc_safepoint(void) {
    Fiber::check_gc_safepoint();
}

void Fiber::check_gc_safepoint() {
    // Issue #5510: the collector thread itself must never park in the pause
    // it owns (mark/sweep allocates; that edge spins in wait_for_resume).
    if (aura::gc_hooks::t_gc_safepoint_owner)
        return;
    // Issue #2533: residual hard-reclaim poll at cooperative edges.
    // mark_reclaimed already set cancel + force_safepoint. Do NOT call
    // yield() from here (yield → check_gc_safepoint would recurse). Yield
    // path and GC wait continue; reclaimed bodies are not re-dispatched
    // by the scheduler. Pure C++ tight loops without edges remain
    // quarantine-visible via join_drain_residual_still_running.
    //
    // Issue #2932: hold-budget overtime force-fail-closed. When the
    // cross-fiber force-degrade path (#2726) set pending_hold_budget_
    // cancel_ (+ force_safepoint), the next cooperative edge must drive
    // the same outermost-failure marking used by Phase-5 so Guard dtor
    // releases workspace_mtx_ + MutationHold + residual closed-loop
    // (#2846) even if the body is a non-yielding tight loop that never
    // reaches Phase-5 on its own. Soft / sandbox=off: metric-only
    // (reject_enabled gate inside the C ABI). Nested guards never
    // independently force-fail (outermost success flag only).
    // Issue #2999: dtor consume is the *exit* half if this edge never
    // ran. In-body still needs this force-safepoint poll to *enter*
    // dtor. Issue #3071 bounds the remaining window: after cancel is
    // armed, the scheduler idle path polls and re-arms force-safepoint
    // if the holder is still outermost-held past 2× SLO (no unlock).
    // Issue #3222: idle poll is always cross-fiber (pending-cancel
    // only). Same-fiber inbody poll from this edge force-releases
    // hold + depth past the bound so steal/GC are not starved until
    // dtor. Issue #3223: cross-fiber force_degrade sets urgent inbody
    // poll so this edge still runs after an early consume. Issue #3254:
    // poll injects a synthetic yield and consumes it on the holder so
    // a non-cooperative body need not accidentally call this. Soft:
    // poll is metric-only. Poll first while the cancel-arm timestamp
    // is still live.
    if (auto* cur = g_current_fiber) {
        if (cur->peek_hold_budget_cancel() || cur->peek_urgent_inbody_poll()) {
            const int exceeded = aura_hold_budget_poll_inbody_window();
            (void)aura_evaluator_try_hold_budget_fail_closed_at_safepoint();
            if (exceeded) {
                cur->clear_urgent_inbody_poll();
                aura::compiler::mutation_hold_budget_note_cancel_consumed(cur->id());
            }
        }
        if (cur->is_force_safepoint_requested()) {
            cur->force_safepoint_requested_.store(false, std::memory_order_release);
            // Under MutationBoundary hold, residual body cannot yield yet —
            // count budget exceeded (join still Reclaimed). Also re-try
            // hold-budget fail-closed after clearing force flag (covers
            // race where cancel was set after the peek above).
            if (aura_evaluator_mutation_boundary_held() != 0 ||
                aura_evaluator_mutation_boundary_depth() > 0) {
                residual_cpu_budget_exceeded_total_.fetch_add(1, std::memory_order_relaxed);
                (void)aura_evaluator_try_hold_budget_fail_closed_at_safepoint();
            }
        }
    }
    auto* wctx = g_worker_ctx;
    if (!wctx)
        return;
    auto* gc = wctx->gc_state;
    if (!gc)
        return;
    auto phase = gc->phase.load(std::memory_order_acquire);
    // Issue #439: bump the requests counter + check
    // whether the current thread holds an outermost
    // MutationBoundary guard. The C-linkage shim
    // returns 1 if the request is deferred (caller
    // should yield + retry). The P0 records the
    // request + the deferral; the follow-up wires
    // the actual yield+retry into the wait path.
    // Issue #5527: the depth call is a cross-TU hook. It only feeds the
    // Requested branch below, so a phase of None (the common yield)
    // must not pay it.
    const bool holding_mutation =
        phase == GCPhase::Requested && aura_evaluator_mutation_boundary_depth() > 0;
    if (phase == GCPhase::Requested) {
        (void)aura_evaluator_request_gc_safepoint();
        // Issue #451 + #1256: attribute the safepoint wait to
        // a MutationBoundary if one is currently held
        // by the active thread.
        if (holding_mutation) {
            static_gc_pause_attributed_to_mutation_count_.fetch_add(1, std::memory_order_relaxed);
            gc->safepoint_wait_while_mutation_held.fetch_add(1, std::memory_order_relaxed);
            // Issue #1364: process-wide + optional CompilerMetrics mirror
            aura::gc_hooks::note_safepoint_yield_on_mutation();
        }
    }
    if (phase == GCPhase::Requested) {
        // Arrive at safepoint: increment counter
        gc->fibers_at_safepoint.fetch_add(1, std::memory_order_release);
        // Issue #1256: high-res timer around eventfd / spin wait
        // so production can see GC tail latency under mutation hold.
        const auto t0 = std::chrono::steady_clock::now();
        gc->wait_for_resume();
        const auto dt = std::chrono::steady_clock::now() - t0;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(dt).count();
        const auto uus = static_cast<std::uint64_t>(us > 0 ? us : 0);
        gc->eventfd_wakeup_latency_us.fetch_add(static_cast<std::int64_t>(uus),
                                                std::memory_order_relaxed);
        if (holding_mutation) {
            // Issue #1493: export wait duration while mutation-held
            // (process-wide + per-worker long-block signal).
            aura::gc_hooks::note_safepoint_wait_while_mutation(uus);
            if (uus > 1'000) {
                // >1ms wait while holding mutation → long-mutation GC block signal.
                gc->safepoint_blocked_by_long_mutation.fetch_add(1, std::memory_order_relaxed);
                // Issue #3555: also track max latency for chaos soak deploy
                // gate p99 SLO (kMailboxP99SLO_us). Relaxed CAS — file-scope
                // sibling of the per-GC counter; soft / sandbox=off still
                // bumps (gate is observe-only off-production).
                aura::serve::record_safepoint_blocked_by_long_mutation_us(
                    static_cast<std::int64_t>(uus));
            }
        }
    }
}

// ── Constructor ───────────────────────────────────────

// Issue #5538: glibc getcontext/swapcontext each issue rt_sigprocmask.
// Sanitizer builds keep swapcontext so the runtime's fiber hooks run.
#if defined(AURA_FIBER_FAST_SWITCH)
// GCC ignores `naked` on this C++ function (-Werror=attributes). The
// sequence is the ABI of FiberSwitchCtx: x19–x30, sp, then d8–d15.
extern "C" void aura_fiber_switch(aura::serve::FiberSwitchCtx* from,
                                  aura::serve::FiberSwitchCtx* to) noexcept;
__asm__(".text\n"
        ".global aura_fiber_switch\n"
        ".type aura_fiber_switch, %function\n"
        ".balign 4\n"
        "aura_fiber_switch:\n"
        "\tstp x19, x20, [x0, #0]\n"
        "\tstp x21, x22, [x0, #16]\n"
        "\tstp x23, x24, [x0, #32]\n"
        "\tstp x25, x26, [x0, #48]\n"
        "\tstp x27, x28, [x0, #64]\n"
        "\tstp x29, x30, [x0, #80]\n"
        "\tmov x9, sp\n"
        "\tstr x9, [x0, #96]\n"
        "\tstp d8, d9, [x0, #112]\n"
        "\tstp d10, d11, [x0, #128]\n"
        "\tstp d12, d13, [x0, #144]\n"
        "\tstp d14, d15, [x0, #160]\n"
        "\tldp x19, x20, [x1, #0]\n"
        "\tldp x21, x22, [x1, #16]\n"
        "\tldp x23, x24, [x1, #32]\n"
        "\tldp x25, x26, [x1, #48]\n"
        "\tldp x27, x28, [x1, #64]\n"
        "\tldp x29, x30, [x1, #80]\n"
        "\tldr x9, [x1, #96]\n"
        "\tmov sp, x9\n"
        "\tldp d8, d9, [x1, #112]\n"
        "\tldp d10, d11, [x1, #128]\n"
        "\tldp d12, d13, [x1, #144]\n"
        "\tldp d14, d15, [x1, #160]\n"
        "\tret\n"
        ".size aura_fiber_switch, .-aura_fiber_switch\n");
#endif

namespace {

    // Issue #5211: the guard must cover the compiler's stack-clash probe
    // assumption, not just one page.  GCC probes frames larger than
    // stack-clash-protection-guard-size; on AArch64 that default is 64 KiB, so a
    // 4 KiB PROT_NONE page lets a 4-63 KiB frame walk straight into the next
    // mapping.  x86-64 assumes 4 KiB.  On 16K/64K-page arm64 kernels sysconf is
    // larger and wins, so stack_ never lands inside the protected page.
    std::size_t fiber_guard_size() {
#if defined(__aarch64__)
        constexpr std::size_t probe = 64u * 1024u;
#else
        constexpr std::size_t probe = 4u * 1024u;
#endif
        const long page = ::sysconf(_SC_PAGESIZE);
        const std::size_t page_sz = page > 0 ? static_cast<std::size_t>(page) : probe;
        return page_sz > probe ? page_sz : probe;
    }

    // Issue #5538: reuse the default mapping across spawn→done. The guard
    // page stays PROT_NONE. No MADV_FREE: that would add a syscall on the
    // path the lifecycle budget is measured against. Cap bounds RSS when
    // stacks are returned faster than they are reused.
    struct PooledStack {
        void* base = nullptr;
        std::size_t guard = 0;
        std::size_t stack_size = 0;
        int err = 0;
        bool guard_failed = false;
    };

    std::atomic<std::uint64_t> g_fiber_stack_tls_hits{0};
    std::atomic<std::uint64_t> g_fiber_stack_global_hits{0};
    std::atomic<std::uint64_t> g_fiber_stack_mmaps{0};
    std::atomic<std::uint64_t> g_fiber_stack_reuses{0};

    class FiberStackPool;
    void return_tls_stack_on_thread_exit(void* base, std::size_t guard,
                                         std::size_t stack_size) noexcept;

    // Issue #6175 / #6234: one-slot thread-local RAII cache removes the pool
    // mutex for the common spawn->join pair on the same scheduler thread and
    // returns (or unmaps) any cached stack cleanly when a short-lived OS
    // thread exits.
    struct FiberStackTlsSlot {
        PooledStack stack{};
        bool full = false;
        FiberStackTlsSlot() = default;
        ~FiberStackTlsSlot() noexcept {
            if (full && stack.base != nullptr) {
                const PooledStack owned = stack;
                stack = PooledStack{};
                full = false;
                return_tls_stack_on_thread_exit(owned.base, owned.guard, owned.stack_size);
            }
        }
        FiberStackTlsSlot(const FiberStackTlsSlot&) = delete;
        FiberStackTlsSlot& operator=(const FiberStackTlsSlot&) = delete;
    };
    thread_local FiberStackTlsSlot t_fiber_stack_tls{};

    class FiberStackPool {
    public:
        static FiberStackPool& instance() {
            // Issue #5849: never destroyed. The pool is first touched by the
            // first spawn, which runs after the orch scheduler holder has
            // registered its atexit join (#4831). A function-local static
            // registered later is destroyed earlier (LIFO), so at exit the
            // pool's vector was freed while the orch workers were still
            // finishing fibers and pushing their stacks into it (ASan
            // heap-use-after-free in release(); "double free or corruption"
            // when the worker's tcache was torn down). The mappings it holds
            // go with the process anyway.
            static FiberStackPool* const pool = new FiberStackPool();
            return *pool;
        }

        PooledStack acquire(std::size_t stack_size, std::size_t guard) {
            if (t_fiber_stack_tls.full && t_fiber_stack_tls.stack.guard == guard &&
                t_fiber_stack_tls.stack.stack_size == stack_size &&
                t_fiber_stack_tls.stack.base != nullptr) {
                PooledStack got = t_fiber_stack_tls.stack;
                t_fiber_stack_tls.stack = PooledStack{};
                t_fiber_stack_tls.full = false;
                g_fiber_stack_tls_hits.fetch_add(1, std::memory_order_relaxed);
                g_fiber_stack_reuses.fetch_add(1, std::memory_order_relaxed);
                return got;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (std::size_t i = 0; i < free_.size(); ++i) {
                    if (free_[i].guard == guard && free_[i].stack_size == stack_size) {
                        PooledStack got = free_[i];
                        free_[i] = free_.back();
                        free_.pop_back();
                        g_fiber_stack_global_hits.fetch_add(1, std::memory_order_relaxed);
                        g_fiber_stack_reuses.fetch_add(1, std::memory_order_relaxed);
                        return got;
                    }
                }
            }
            PooledStack fresh;
            fresh.guard = guard;
            fresh.stack_size = stack_size;
            const std::size_t alloc = guard + stack_size;
            void* base =
                ::mmap(nullptr, alloc, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (base == MAP_FAILED) {
                fresh.err = errno;
                return fresh;
            }
            if (::mprotect(base, guard, PROT_NONE) != 0) {
                fresh.err = errno;
                fresh.guard_failed = true;
                ::munmap(base, alloc);
                return fresh;
            }
            fresh.base = base;
            g_fiber_stack_mmaps.fetch_add(1, std::memory_order_relaxed);
            return fresh;
        }

        void release(void* base, std::size_t guard, std::size_t stack_size) noexcept {
            if (!base)
                return;
            // Issue #6175: keep the most recent stack on this thread so the
            // next spawn->join reuses it without taking the pool mutex.
            if (!t_fiber_stack_tls.full) {
                t_fiber_stack_tls.stack = PooledStack{base, guard, stack_size, 0, false};
                t_fiber_stack_tls.full = true;
                return;
            }
            release_to_global(base, guard, stack_size);
        }

        void release_to_global(void* base, std::size_t guard, std::size_t stack_size) noexcept {
            if (!base)
                return;
            bool drop = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                // Issue #6319: cap global pool at 16 stacks and purge dirty physical pages
                // before pooling so post-peak fiber stacks return RSS to the OS.
                static constexpr std::size_t kMaxGlobalPooledStacks = 16;
                if (free_.size() >= kMaxGlobalPooledStacks) {
                    drop = true;
                } else {
                    ::madvise(static_cast<char*>(base) + guard, stack_size, MADV_DONTNEED);
                    free_.push_back(PooledStack{base, guard, stack_size, 0, false});
                }
            }
            if (drop)
                ::munmap(base, guard + stack_size);
        }

    private:
        std::mutex mu_;
        std::vector<PooledStack> free_;
    };

    void return_tls_stack_on_thread_exit(void* base, std::size_t guard,
                                         std::size_t stack_size) noexcept {
        // FiberStackPool::instance() is intentionally immortal (#5849), so
        // returning the stack to the global pool (or unmapping when full) is
        // safe even during process teardown.
        FiberStackPool::instance().release_to_global(base, guard, stack_size);
    }

} // namespace

extern "C" {
std::uint64_t aura_fiber_stack_pool_tls_hits() {
    return g_fiber_stack_tls_hits.load(std::memory_order_relaxed);
}
std::uint64_t aura_fiber_stack_pool_global_hits() {
    return g_fiber_stack_global_hits.load(std::memory_order_relaxed);
}
std::uint64_t aura_fiber_stack_pool_mmaps() {
    return g_fiber_stack_mmaps.load(std::memory_order_relaxed);
}
std::uint64_t aura_fiber_stack_pool_reuses() {
    return g_fiber_stack_reuses.load(std::memory_order_relaxed);
}
}

size_t Fiber::default_stack_size() noexcept {
    static const size_t resolved = []() -> size_t {
        if (const char* env_kb = std::getenv("AURA_FIBER_STACK_KB")) {
            char* end = nullptr;
            const long parsed = std::strtol(env_kb, &end, 10);
            if (end != env_kb && *end == '\0' && parsed >= 64 && parsed <= 16384) {
                const size_t raw = static_cast<size_t>(parsed) * ::aura::scale::kOneK;
                const size_t page = fiber_guard_size();
                return ((raw + page - 1) / page) * page;
            }
        }
        return kDefaultStackSize;
    }();
    return resolved;
}

Fiber::Fiber(Func func, size_t stack_size)
    : id_(next_id_++)
    , stack_size_(stack_size)
    , func_(std::move(func)) {
    // Issue #3525: inherit parent fiber principal, or kUnsetTenant when
    // no parent / parent still 0. orch::spawn_agent overwrites with a
    // real tenant when spawn_tenant != 0. Off resume still no-ops.
    {
        const auto parent = g_current_fiber ? g_current_fiber->assigned_tenant_id() : 0;
        assigned_tenant_id_.store(parent == 0 ? kUnsetTenant : parent, std::memory_order_relaxed);
    }

    // 1. Stack: pooled mapping when one is free, else mmap + guard (Issue #5211).
    // The eventfd is not created here. A fiber that never waits pays no
    // eventfd / epoll_ctl (Issue #5538).
    guard_size_ = fiber_guard_size();
    const bool injected =
        ::aura::config::raw(::aura::config::Key::AURA_TEST_FIBER_MPROTECT_FAIL) != nullptr;
    if (injected) {
        const size_t alloc_size = guard_size_ + stack_size_;
        void* base =
            ::mmap(nullptr, alloc_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            g_fiber_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
            throw std::system_error(errno, std::generic_category(), "fiber mmap stack");
        }
        ::munmap(base, alloc_size);
        g_fiber_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
        throw std::system_error(ENOMEM, std::generic_category(), "fiber mprotect guard");
    }
    {
        PooledStack mem = FiberStackPool::instance().acquire(stack_size_, guard_size_);
        if (!mem.base) {
            g_fiber_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
            const int err = mem.err != 0 ? mem.err : ENOMEM;
            const char* what = mem.guard_failed ? "fiber mprotect guard" : "fiber mmap stack";
            throw std::system_error(err, std::generic_category(), what);
        }
        stack_ = static_cast<char*>(mem.base) + guard_size_;
    }

    // 2. Entry context. aarch64 uses the register file; other arches (and
    // sanitizer builds) keep ucontext. makecontext's (int, int) id arguments
    // are unused — the trampoline reads g_current_fiber.
#if defined(AURA_FIBER_FAST_SWITCH)
    sw_ = {};
    const auto top = reinterpret_cast<std::uintptr_t>(stack_) + stack_size_;
    sw_.sp = top & ~std::uintptr_t{15};
    sw_.x30 = reinterpret_cast<std::uint64_t>(reinterpret_cast<void (*)()>(&trampoline));
#else
    if (::getcontext(&ctx_) == -1) {
        const int err = errno;
        unmap_stack();
        g_fiber_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
        throw std::system_error(err, std::generic_category(), "fiber getcontext");
    }
    ctx_.uc_stack.ss_sp = stack_;
    ctx_.uc_stack.ss_size = stack_size_;
    ctx_.uc_link = nullptr;
    uint32_t id_high = static_cast<uint32_t>(id_ >> ::aura::scale::kBits32);
    uint32_t id_low = static_cast<uint32_t>(id_ & 0xFFFFFFFF);
    ::makecontext(&ctx_, reinterpret_cast<void (*)()>(&trampoline), 2, id_high, id_low);
#endif
    // Issue #2726: register Fiber* in the process-wide registry so the
    // cross-fiber force-degrade path can resolve holder fiber_id →
    // Fiber*. Registration happens after id_ is published (atomic id
    // increment is the only ordering) and before the fiber is exposed
    // to any spawn/steal path (so a force-degrade that races construction
    // either sees the fiber in the registry or sees it via
    // g_current_fiber on the same-fiber path).
    register_fiber_in_registry(this);
    // Issue #4713: register this fiber's tree-walker root segment with the
    // process-level registry at spawn (not at first yield), so a reclaim on
    // any thread can mark it for the fiber's whole life. It starts quiescent
    // (kTwQuiescent), which is exactly right before the first resume.
    tw_roots_ = aura_tw_roots_new();
    // Issue #4716: the fiber's evaluator EXECUTION CONTEXT is created here
    // (not at first resume) so a body that is spawned and immediately parked
    // still owns its own context. nullptr on OOM -> the body runs on the
    // thread's plain fallback context (degraded, never crashes).
    fiber_ctx_ = aura::core::fiber_ctx::aura_fiber_ctx_create(id_);
    g_fiber_init_aura_result_ok.fetch_add(1, std::memory_order_relaxed);
}

// Issue #810 C-linkage readers for observability queries.
extern "C" std::uint64_t aura_fiber_init_aura_result_ok_total() {
    return g_fiber_init_aura_result_ok.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_fiber_init_aura_result_err_total() {
    return g_fiber_init_aura_result_err.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_scheduler_init_aura_result_ok_total() {
    return g_scheduler_init_aura_result_ok.load(std::memory_order_relaxed);
}
extern "C" std::uint64_t aura_scheduler_init_aura_result_err_total() {
    return g_scheduler_init_aura_result_err.load(std::memory_order_relaxed);
}
extern "C" void aura_fiber_init_record_err() {
    g_fiber_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_scheduler_init_record_ok() {
    g_scheduler_init_aura_result_ok.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_scheduler_init_record_err() {
    g_scheduler_init_aura_result_err.fetch_add(1, std::memory_order_relaxed);
}

// ── Issue #2397: reclaimed vs body-still-running ─────

void Fiber::mark_reclaimed() noexcept {
    // Idempotent: only the first transition reclaimed_ false→true
    // may bump still-running (avoids double-count on repeated reap).
    const bool was = reclaimed_.exchange(true, std::memory_order_acq_rel);
    if (was)
        return;
    // Issue #2636: record body-age start timestamp (steady_clock ns).
    // Read+cleared at note_body_exit_if_reclaimed / ~Fiber (abandon).
    const auto now_ns =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    body_reclaim_start_ns_.store(now_ns, std::memory_order_release);
    // Issue #2533: nudge residual body to cooperative edges (cancel +
    // force-safepoint). Ok/done path above returns early — zero cost.
    // Issue #2636: env-gated — default ON preserves #2533 production
    // behavior; env AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN=0 enables
    // Soft/Off metric-only mode (cancel still fires, force-safepoint
    // skipped, body-age still observed).
    request_cancel();
    const bool force_safepoint_on = aura_force_safepoint_on_orphan_enabled_default
                                        ? (aura_force_safepoint_on_orphan_enabled_default() != 0)
                                        : true; // weak default = preserve #2533 behavior
    if (force_safepoint_on) {
        request_force_safepoint();
        residual_force_safepoint_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #2636: env-opt-in path counter (separate from #2533
        // unconditional residual_force_safepoint_total_ semantic; tracks
        // the actual env-ON force-safepoint calls).
        force_safepoint_on_orphan_total_.fetch_add(1, std::memory_order_relaxed);
        if (aura_orch_bump_force_safepoint_on_orphan_total)
            aura_orch_bump_force_safepoint_on_orphan_total();
    }
    // Body already returned — logical reclaim of a finished fiber
    // is a no-op for the still-running gauge (zero extra cost beyond
    // the exchange already paid by the reclaim path).
    if (state_.load(std::memory_order_acquire) == FiberState::Done)
        return;
    still_running_after_reclaim_counted_.store(true, std::memory_order_release);
    join_drain_residual_still_running_.fetch_add(1, std::memory_order_relaxed);
    if (aura_orch_note_join_drain_reclaim_still_running)
        aura_orch_note_join_drain_reclaim_still_running();
}

std::uint64_t Fiber::residual_force_safepoint_total() noexcept {
    return residual_force_safepoint_total_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::residual_cpu_budget_exceeded_total() noexcept {
    return residual_cpu_budget_exceeded_total_.load(std::memory_order_relaxed);
}
// Issue #2636: residual reclaim observability accessors.
std::uint64_t Fiber::join_drain_residual_body_age_ms_max() noexcept {
    return join_drain_residual_body_age_ms_max_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_drain_residual_body_age_ms_sum() noexcept {
    return join_drain_residual_body_age_ms_sum_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_drain_residual_body_age_samples() noexcept {
    return join_drain_residual_body_age_samples_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::force_safepoint_on_orphan_total() noexcept {
    return force_safepoint_on_orphan_total_.load(std::memory_order_relaxed);
}
bool Fiber::force_safepoint_on_orphan_enabled() noexcept {
    // Weak default = preserve #2533 production behavior (no env set = on).
    return aura_force_safepoint_on_orphan_enabled_default
               ? (aura_force_safepoint_on_orphan_enabled_default() != 0)
               : true;
}

void Fiber::note_body_exit_if_reclaimed() noexcept {
    if (!reclaimed_.load(std::memory_order_acquire))
        return;
    // Issue #2636: finalize body-age — compute elapsed ms from
    // mark_reclaimed → now, update max (CAS) / sum / samples, mirror
    // via weak hook to OrchModuleStats, clear timestamp.
    {
        const auto start_ns = body_reclaim_start_ns_.load(std::memory_order_acquire);
        if (start_ns != 0) {
            const auto now_ns =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now().time_since_epoch())
                                               .count());
            const auto age_ms = (now_ns > start_ns) ? ((now_ns - start_ns) / 1000000ull) : 0ull;
            auto cur = join_drain_residual_body_age_ms_max_.load(std::memory_order_relaxed);
            while (age_ms > cur) {
                if (join_drain_residual_body_age_ms_max_.compare_exchange_weak(
                        cur, age_ms, std::memory_order_acq_rel, std::memory_order_relaxed))
                    break;
            }
            join_drain_residual_body_age_ms_sum_.fetch_add(age_ms, std::memory_order_relaxed);
            join_drain_residual_body_age_samples_.fetch_add(1, std::memory_order_relaxed);
            if (aura_orch_note_residual_body_age_ms)
                aura_orch_note_residual_body_age_ms(age_ms);
            body_reclaim_start_ns_.store(0, std::memory_order_release);
        }
    }
    // Pair the still-running +1 from mark_reclaimed (exactly once).
    const bool counted =
        still_running_after_reclaim_counted_.exchange(false, std::memory_order_acq_rel);
    if (!counted)
        return;
    still_running_dec_one(join_drain_residual_still_running_);
    join_drain_residual_body_retired_total_.fetch_add(1, std::memory_order_relaxed);
    if (aura_orch_note_join_drain_reclaim_body_retired)
        aura_orch_note_join_drain_reclaim_body_retired();
}

void Fiber::abandon_join_drain_still_running() noexcept {
    if (still_running_after_reclaim_counted_.exchange(false, std::memory_order_acq_rel)) {
        still_running_dec_one(join_drain_residual_still_running_);
        if (aura_orch_note_join_drain_reclaim_still_running_drop)
            aura_orch_note_join_drain_reclaim_still_running_drop();
    }
}

void Fiber::detach_mailbox_if_attached() noexcept {
    // Issue #3905: hard-reap belt. Mailbox::detach is idempotent and
    // clears mailbox_ when this was the primary. No-op if unbound.
    if (auto* mb = mailbox_)
        mb->detach(this);
}

std::uint64_t Fiber::join_drain_residual_still_running() noexcept {
    return join_drain_residual_still_running_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_drain_residual_body_retired_total() noexcept {
    return join_drain_residual_body_retired_total_.load(std::memory_order_relaxed);
}

// ── Destructor ───────────────────────────────────────

// Issue #4176: close the fiber's wake eventfd once, idempotently. Called
// from Scheduler::on_fiber_done (fd budget: completed fibers stay owned
// by the Scheduler until ~Scheduler, so the fd must be released at
// done-time, not dtor-time) and as the ~Fiber backstop.
void Fiber::close_eventfd() noexcept {
    const int fd = eventfd_.exchange(-1, std::memory_order_acq_rel);
    if (fd >= 0)
        ::close(fd);
    epoll_armed_.store(false, std::memory_order_release);
}

int Fiber::eventfd() const {
    const int cur = eventfd_.load(std::memory_order_acquire);
    if (cur >= 0)
        return cur;
#if AURA_HAVE_EVENTFD
    const int fd = ::eventfd(0, EFD_NONBLOCK);
    if (fd < 0)
        return -1;
    int expected = -1;
    if (eventfd_.compare_exchange_strong(expected, fd, std::memory_order_release,
                                         std::memory_order_acquire))
        return fd;
    ::close(fd);
    return expected;
#else
    return -1;
#endif
}

namespace {

    // Issue #6348: park/wake hand-off is a Dekker pattern — the suspender
    // publishes Intend then rechecks readiness, while the waker publishes ready
    // then reads the hand-off cell. Both sides need a StoreLoad barrier between
    // the store and the following load. seq_cst store/loads alone compile to
    // stlr/ldar on arm64 (no StoreLoad), so the explicit seq_cst fences below are
    // load-bearing. Allowed transitions:
    //   0->1 (begin), 1->0 (cancel before park), 1->2 (commit parked),
    //   1->3 (note owed), 2->0 (note enqueue / cancel), 3->0 (commit requeue).
    inline void handoff_assert_transition(std::uint8_t from, std::uint8_t to) noexcept {
        contract_assert(from == to || (from == 0 && to == 1) || (from == 1 && to == 0) ||
                        (from == 1 && to == 2) || (from == 1 && to == 3) ||
                        (from == 2 && to == 0) || (from == 3 && to == 0));
    }

    inline void handoff_begin(std::atomic<std::uint8_t>& cell) noexcept {
        const auto prev = cell.load(std::memory_order_relaxed);
        handoff_assert_transition(prev, 1);
        cell.store(1, std::memory_order_seq_cst); // Intend
        aura::util::thread_fence(std::memory_order_seq_cst);
    }

    inline void handoff_cancel(std::atomic<std::uint8_t>& cell) noexcept {
        const auto prev = cell.load(std::memory_order_relaxed);
        handoff_assert_transition(prev, 0);
        cell.store(0, std::memory_order_release); // Idle
    }

    inline bool handoff_note_ready(std::atomic<std::uint8_t>& cell) noexcept {
        aura::util::thread_fence(std::memory_order_seq_cst);
        auto s = cell.load(std::memory_order_seq_cst);
        for (;;) {
            if (s == 2) { // Parked → caller enqueues
                if (cell.compare_exchange_weak(s, 0, std::memory_order_seq_cst,
                                               std::memory_order_seq_cst)) {
                    handoff_assert_transition(2, 0);
                    return true;
                }
                continue;
            }
            if (s == 1) { // Intend → worker requeues
                if (cell.compare_exchange_weak(s, 3, std::memory_order_seq_cst,
                                               std::memory_order_seq_cst)) {
                    handoff_assert_transition(1, 3);
                    return false;
                }
                continue;
            }
            handoff_assert_transition(s, s);
            return false;
        }
    }

    inline bool handoff_commit(std::atomic<std::uint8_t>& cell) noexcept {
        auto s = cell.load(std::memory_order_seq_cst);
        for (;;) {
            if (s == 3) { // Owed → requeue
                if (cell.compare_exchange_weak(s, 0, std::memory_order_seq_cst,
                                               std::memory_order_seq_cst)) {
                    handoff_assert_transition(3, 0);
                    return true;
                }
                continue;
            }
            if (s == 1) { // Intend → fully parked
                if (cell.compare_exchange_weak(s, 2, std::memory_order_seq_cst,
                                               std::memory_order_seq_cst)) {
                    handoff_assert_transition(1, 2);
                    return false;
                }
                continue;
            }
            handoff_assert_transition(s, s);
            return false;
        }
    }

} // namespace

void Fiber::begin_park_handoff() noexcept {
    handoff_begin(park_handoff_);
}

void Fiber::cancel_park_handoff() noexcept {
    handoff_cancel(park_handoff_);
}

bool Fiber::note_park_handoff_ready() noexcept {
    return handoff_note_ready(park_handoff_);
}

bool Fiber::commit_park_handoff() noexcept {
    return handoff_commit(park_handoff_);
}

// Issue #5657: offload await park hand-off. The completion sink runs on the
// scheduler IO thread and used to drop a completion whenever the requester
// was not in the exact Waiting/!queued state — but the worker clears queued_
// only after the fiber has swapped out, so a job finishing in that window
// lost its only wake and the fiber slept forever (scheduler and pool idle).
// The four-state handshake closes the window: a completion that lands while
// the fiber is still inside yield stores Owed and the worker requeues it
// instead of arming EPOLLONESHOT.
void Fiber::begin_offload_park_handoff() noexcept {
    handoff_begin(offload_park_handoff_);
}

// Offload parks can be woken by the completion itself or by a generic
// scheduler wake (stdin broadcast, fiber eventfd, deadline, watchdog).
// Exactly one of them must enqueue the fiber. Claimed (4) records that a
// waker already took this responsibility, until the resumed fiber clears it.
void Fiber::cancel_offload_park_handoff() noexcept {
    const auto prev = offload_park_handoff_.exchange(0, std::memory_order_acq_rel);
    if (prev != 4)
        handoff_assert_transition(prev, 0);
}

bool Fiber::note_offload_park_ready() noexcept {
    aura::util::thread_fence(std::memory_order_seq_cst);
    auto s = offload_park_handoff_.load(std::memory_order_seq_cst);
    for (;;) {
        if (s == 2) { // Parked → caller enqueues
            if (offload_park_handoff_.compare_exchange_weak(s, 4, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return true;
            continue;
        }
        if (s == 1) { // Intend → worker requeues
            if (offload_park_handoff_.compare_exchange_weak(s, 3, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return false;
            continue;
        }
        contract_assert(s == 0 || s == 3 || s == 4);
        return false;
    }
}

bool Fiber::commit_offload_park_handoff() noexcept {
    auto s = offload_park_handoff_.load(std::memory_order_seq_cst);
    for (;;) {
        if (s == 3) { // Owed → worker requeues
            if (offload_park_handoff_.compare_exchange_weak(s, 4, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return true;
            continue;
        }
        if (s == 1) { // Intend → fully parked
            if (offload_park_handoff_.compare_exchange_weak(s, 2, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return false;
            continue;
        }
        contract_assert(s == 0 || s == 2 || s == 4);
        return false;
    }
}

bool Fiber::claim_alternative_wake() noexcept {
    auto s = offload_park_handoff_.load(std::memory_order_acquire);
    if (s == 0)
        return true;
    aura::util::thread_fence(std::memory_order_seq_cst);
    s = offload_park_handoff_.load(std::memory_order_seq_cst);
    for (;;) {
        if (s == 0)
            return true;
        if (s == 2) {
            if (offload_park_handoff_.compare_exchange_weak(s, 4, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return true;
            continue;
        }
        if (s == 1) {
            // Still switching out: the worker requeues after the switch.
            if (offload_park_handoff_.compare_exchange_weak(s, 3, std::memory_order_seq_cst,
                                                            std::memory_order_seq_cst))
                return false;
            continue;
        }
        contract_assert(s == 3 || s == 4);
        return false;
    }
}

// Issue #5716: lock-free Intend/Parked/Owed hand-off for epoll wait_fd.
void Fiber::begin_io_park_handoff() noexcept {
    handoff_begin(io_park_handoff_);
}

void Fiber::cancel_io_park_handoff() noexcept {
    handoff_cancel(io_park_handoff_);
}

bool Fiber::note_io_park_ready() noexcept {
    return handoff_note_ready(io_park_handoff_);
}

bool Fiber::commit_io_park_handoff() noexcept {
    return handoff_commit(io_park_handoff_);
}

void Fiber::unmap_stack() noexcept {
    if (!stack_)
        return;
    // stack_ is the usable start. The mmap base is the guard page before it.
    auto* base = static_cast<char*>(stack_) - guard_size_;
    FiberStackPool::instance().release(base, guard_size_, stack_size_);
    stack_ = nullptr;
#if !defined(AURA_FIBER_FAST_SWITCH)
    ctx_.uc_stack.ss_sp = nullptr;
    ctx_.uc_stack.ss_size = 0;
#endif
}

bool Fiber::claim_release_resources() noexcept {
    // Issue #4443 / #4873: the Done edge (worker that came back from
    // resume) and ~Fiber (a reaping thread) can both reach the stack,
    // the root segments, the fiber ctx and the request-arena stack. A
    // plain "free, then null" pair is not enough: both callers can read
    // a non-null pointer before either stores null, and the second free
    // corrupts the heap ("double free or corruption (out)" at exit, seen
    // on x86_64/glibc 2.39 under the cross-mode fibre tests). Whoever
    // wins this CAS owns the block; the other side only touches its own
    // fields.
    std::uint8_t expected = 0;
    return done_release_state_.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                                       std::memory_order_acquire);
}

void Fiber::release_done_resources() noexcept {
    // Issue #4443: only after the body has returned. The caller is the
    // worker that just came back from resume(), so this stack is not
    // under swapcontext. A second caller loses the CAS in
    // claim_release_resources(), including ~Fiber on another thread.
    if (!is_done())
        return;
    if (!claim_release_resources())
        return;
    free_claimed_resources();
}

void Fiber::free_claimed_resources() noexcept {
    // Issue #4713: drop the root segment from the process registry BEFORE the
    // stack is unmapped — a reclaim on another thread may hold a snapshot of
    // it, and the segment's frame pointers point into this stack.
    aura_tw_roots_free(tw_roots_);
    tw_roots_ = nullptr;
    // Issue #6226: drop the per-fiber FrameStack while the pair-root chain
    // still exists (free asserts depth == 0; a non-empty stack would still
    // need the chain for a balanced fallback pop).
    aura_fiber_frame_stack_free(frame_stack_);
    frame_stack_ = nullptr;
    // Issue #5518: same for the pair root chain (idempotent with ~Fiber).
    aura_pair_roots_ctx_free(pair_roots_ctx_);
    pair_roots_ctx_ = nullptr;
    // Issue #4716: drop the fiber's execution context with the stack it
    // belongs to. A body that is still parked never resumes, so the cached
    // pointer (if any thread still had it) is dropped defensively inside
    // destroy.
    aura::core::fiber_ctx::aura_fiber_ctx_destroy(
        static_cast<aura::core::fiber_ctx::Context*>(fiber_ctx_));
    fiber_ctx_ = nullptr;
    if (request_arena_stack_) {
        delete static_cast<aura::req_arena::RequestArenaStack*>(request_arena_stack_);
        request_arena_stack_ = nullptr;
    }
    unmap_stack();
    func_ = nullptr;
    // Issue #4890: the body has returned and resume() is back on the
    // worker, so nothing pushes a mutation / yield checkpoint for this fiber
    // again. Return both stacks to their pools now instead of at ~Fiber: a
    // Done agent that is never joined kept ~20 KB of checkpoint stack (the
    // lazily reserved MutationCheckpoint vector) until its handle was reaped.
    release_checkpoint_storage();
    done_release_state_.store(2, std::memory_order_release);
}

bool Fiber::done_resources_released() const noexcept {
    return done_release_state_.load(std::memory_order_acquire) == 2;
}

Fiber::~Fiber() {
#if defined(AURA_FIBER_TSAN_SWITCH)
    if (tsan_fiber_ != nullptr) {
        __tsan_destroy_fiber(tsan_fiber_);
        tsan_fiber_ = nullptr;
    }
#endif
    // Issue #4443 / #4873: the same single owner as release_done_resources().
    // The worker that came back from resume() and the thread that destroys
    // the object can run these frees at the same time; whoever wins the CAS
    // drops the root segments, the fiber ctx, the request arena and the
    // stack, and the loser leaves them alone. Without that, both sides read
    // a non-null pointer before either stores null and the second free
    // corrupts the heap.
    if (claim_release_resources()) {
        free_claimed_resources();
    } else {
        // The worker that came back from resume() owns the block and is
        // finishing it on another thread. It only frees and stores 2, so
        // wait for that write before this object goes away: the owner
        // still touches this object's members. Bounded so a wedged owner
        // cannot hang teardown; the release work itself is a handful of
        // frees.
        for (int spin = 0; spin < 100000; ++spin) {
            if (done_release_state_.load(std::memory_order_acquire) == 2)
                break;
            std::this_thread::yield();
        }
    }
    // Issue #2726: unregister Fiber* from the process-wide registry
    // first (before any teardown that might race an in-flight
    // force-degrade reference). After this point, any concurrent
    // aura_fiber_request_hold_budget_cancel(id) returns 0 (no-op).
    // Idempotent w.r.t. partial construction (register may not have
    // fired if a ctor path threw — the destructor still runs).
    unregister_fiber_from_registry(this);
    // Issue #2636: finalize body-age for the abandon path (no
    // note_body_exit_if_reclaimed in this case). Same CAS-update as
    // note_body_exit_if_reclaimed — body may have been reclaimed
    // then Fiber destroyed before body returned.
    {
        const auto start_ns = body_reclaim_start_ns_.load(std::memory_order_acquire);
        if (start_ns != 0) {
            const auto now_ns =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               std::chrono::steady_clock::now().time_since_epoch())
                                               .count());
            const auto age_ms = (now_ns > start_ns) ? ((now_ns - start_ns) / 1000000ull) : 0ull;
            auto cur = join_drain_residual_body_age_ms_max_.load(std::memory_order_relaxed);
            while (age_ms > cur) {
                if (join_drain_residual_body_age_ms_max_.compare_exchange_weak(
                        cur, age_ms, std::memory_order_acq_rel, std::memory_order_relaxed))
                    break;
            }
            join_drain_residual_body_age_ms_sum_.fetch_add(age_ms, std::memory_order_relaxed);
            join_drain_residual_body_age_samples_.fetch_add(1, std::memory_order_relaxed);
            if (aura_orch_note_residual_body_age_ms)
                aura_orch_note_residual_body_age_ms(age_ms);
            body_reclaim_start_ns_.store(0, std::memory_order_release);
        }
    }
    // Issue #2397: reaper destroyed Fiber while body never returned
    // (or body never started). Drop still-running gauge without
    // bumping retired — body did not exit cleanly after reclaim.
    abandon_join_drain_still_running();
    // Issue #2498: safety-net release. If the Fiber reaches dtor
    // without ever being joined (test fixture dropped the pointer,
    // scheduler owning_fibers_.clear path, etc.), any pending orphan
    // root callbacks still need to fire — otherwise the global table
    // entries they wrap (EnvFrame refs, mailbox refs) leak until the
    // Evaluator / mailbox itself is destroyed. Idempotent: if the
    // join paths already invoked release_orphan_roots(), the table is
    // empty and this is a no-op. Same fail-safe shape as the Reclaimed
    // path inside Fiber::join.
    release_orphan_roots();
    // Issue #4176: backstop close. A scheduler-driven fiber already had
    // its eventfd closed at Scheduler::on_fiber_done (fd budget: a done
    // fiber's wake fd is never used again); this guards every other
    // teardown path. close_eventfd() is idempotent (stores -1).
    close_eventfd();
    // The stack (and the checkpoint storage) are dropped by
    // free_claimed_resources(); only the release owner touches them.
}

// Issue #4890: hand the per-fiber mutation / yield checkpoint stacks back to
// their pools. The pointer is swapped out first, so a late reader sees
// nullptr (depth 0) instead of a pooled vector, and a second caller is a
// no-op.
void Fiber::release_checkpoint_storage() noexcept {
    if (void* p = mutation_stack_storage_.exchange(nullptr, std::memory_order_acq_rel)) {
        if (g_fiber_storage_deleter_)
            g_fiber_storage_deleter_(p);
    }
    if (void* p = yield_checkpoint_storage_.exchange(nullptr, std::memory_order_acq_rel)) {
        if (g_fiber_yield_checkpoint_deleter_)
            g_fiber_yield_checkpoint_deleter_(p);
    }
}

// ── Resume — worker → fiber ───────────────────────────
// Called from a WorkerThread's dispatch loop.
// Saves the worker's loop context into g_worker_ctx->uctx,
// then swaps to the fiber's context.
// When the fiber yields (or finishes), control returns here.

void Fiber::resume() {
    ::aura::observability::SdtFiberResume sdt_resume;
    auto* wctx = g_worker_ctx;
    if (!wctx) {
        std::fprintf(stderr, "fiber[%lu]: resume called with no worker context\n",
                     (unsigned long)id_);
        return;
    }
    // Issue #2468: pre-check state to prevent UB on Done/Reclaimed
    // fibers. ~Fiber() unmaps the stack (stack_ via munmap) when the
    // fiber is destroyed (e.g., owned_fibers_.clear() in ~Scheduler()).
    // If a caller invokes resume() on a fiber whose state_==Done
    // (body already finished) or reclaimed_==true (hard-reclaimed by
    // Scheduler::reap_orphans_now), swapcontext would be called on
    // unmapped memory → undefined behavior (typically SIGSEGV).
    // Early-return with a stderr message so the misuse is visible in
    // logs but doesn't crash the process. The WorkerThread dispatch
    // loop and Fiber::join host-thread path are the documented callers.
    if (state_.load(std::memory_order_acquire) == FiberState::Done) {
        std::fprintf(stderr, "fiber[%lu]: resume on Done fiber (no-op, UB guard #2468)\n",
                     (unsigned long)id_);
        return;
    }
    if (reclaimed_.load(std::memory_order_acquire)) {
        std::fprintf(stderr, "fiber[%lu]: resume on reclaimed fiber (no-op, UB guard #2468)\n",
                     (unsigned long)id_);
        ::aura::compiler::lock_order::clear_depth();
        return;
    }

    // Issue #2119: close MutationBoundary yield hold-time sample.
    if (last_yield_reason() == YieldReason::MutationBoundary) {
        const auto enter = mutation_boundary_yield_enter_ns();
        if (enter != 0) {
            using namespace std::chrono;
            const auto now = static_cast<std::uint64_t>(
                duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
            if (now >= enter) {
                metrics::adaptive_steal_stats().yield_mutation_boundary_hold_ns_total.fetch_add(
                    now - enter, std::memory_order_relaxed);
            }
            clear_mutation_boundary_yield_enter_ns();
        }
    }

    // Issue #2554: sample the steal ticket seq BEFORE the resume-side
    // mutation-stack sync below. sync_per_fiber_mutation_stack republishes
    // the held/defuse mirrors (one seqlock write, seq += 2) on every resume,
    // so comparing the steal-stamped ticket after it always missed and
    // hard-failed every successfully stolen fiber (Done+cancel, body never
    // finishes → chaos "no hang" + hard-fail delta). The resume's own
    // republish is not a Guard enter/exit inside the steal→resume window.
    if (has_resume_safety_ticket_) {
        resume_pre_sync_ticket_ = current_safety_ticket();
        has_resume_pre_sync_ticket_ = true;
    }
    auto prev = g_current_fiber;
    g_current_fiber = this;
    // Issue #213 Cycle 3: also update the Evaluator's
    // thread_local current_fiber pointer so the
    // active_mutation_stack() accessor can find the
    // per-fiber stack. We use a function pointer that the
    // Evaluator registers at startup (avoids the circular
    // include between fiber.h and evaluator.ixx).
    auto prev_fiber_void = g_fiber_setter_ ? g_fiber_setter_(this) : nullptr;
    // Issue #588: bind per-fiber mutation stack on worker resume.
    // Issue #1992: storage is std::atomic<void*>; load
    // the pointer before passing to the sync callback
    // (plain field read would be UB on a non-atomic
    // read of an atomic field).
    if (g_fiber_sync_mutation_stack_)
        g_fiber_sync_mutation_stack_(mutation_stack_storage_.load(std::memory_order_acquire));
    // Issue #2491: install TenantScope from assigned_tenant_id (when set
    // + production sandbox active). Bridge is a C-linkage shim that the
    // Evaluator module overrides; weak no-op when not linked.
    // Issue #4716: install this fiber's evaluator execution context BEFORE
    // the tenant install / mutation-stack sync, so every item the resume
    // path (re)binds lands in the FIBER's context, not in the worker's
    // plain fallback. The pointer swap is the whole mechanism: the values
    // never move between threads.
    if (!fiber_ctx_)
        fiber_ctx_ = aura::core::fiber_ctx::aura_fiber_ctx_create(id_);
    aura::core::fiber_ctx::aura_fiber_ctx_attach(
        static_cast<aura::core::fiber_ctx::Context*>(fiber_ctx_));
    if (!request_arena_stack_)
        request_arena_stack_ = new aura::req_arena::RequestArenaStack();
    auto* prev_arena_stack = aura::req_arena::swap_active_stack(
        static_cast<aura::req_arena::RequestArenaStack*>(request_arena_stack_));
    aura_fiber_install_tenant_scope_for_resume(this);
    // Issue #2184 / #2346 / #2518 / #2677: post-sync resume invariant.
    // #2677 consolidation: single call site checks BOTH resume-safety-ticket
    // AND LayoutStamp fence (when set). Soft → bump mismatch counter, continue.
    // Hard → mark-failed (Done+cancel), skip swapcontext so inconsistent
    // code never runs (orch can drain). The legacy
    // check_and_enforce_resume_snapshot_invariant (ticket-only) is kept for
    // callers that don't need LayoutStamp; Fiber::resume uses the
    // consolidated check_and_enforce_resume_invariants.
    if (!check_and_enforce_resume_invariants()) {
        // Hard-fail: restore TLS and return without parking the body.
        // Issue #6011: release the TenantScope/quota installed above on
        // this early return too, matching the normal yield cleanup.
        aura_fiber_release_tenant_scope_after_yield();
        if (g_fiber_setter_)
            g_fiber_setter_(prev_fiber_void);
        g_current_fiber = prev;
        // Issue #4716: this resume never ran the body — drop the context
        // pointer so the worker keeps running on its plain fallback.
        (void)aura::req_arena::swap_active_stack(prev_arena_stack);
        (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();
        return;
    }
    // Issue #485: transfer mutation stack + bump migration stats.
    aura_evaluator_resume_fiber_migration();
    state_.store(FiberState::Running, std::memory_order_release);

    // Issue #3764: next-enter same-fiber consume (no-edge still held).
    if (aura_mutation_hold_no_edge_still_held() != 0) {
        const auto hs = aura::compiler::mutation_hold_live_snapshot();
        if (hs.held && hs.fiber_id == id_)
            aura_evaluator_force_release_outermost_holder(id_);
    }

    // Issue #4098: this thread is about to run the fiber. A steal leaves
    // the previous fiber's boundary note on the source thread; drop it
    // when it is not this fiber's session mid. The resumed fiber still
    // carries session_mid and is re-noted here on the destination thread.
    // Runs after the steal-ticket revoke so a cleared session mid is not
    // noted again.
    aura_fiber_reconcile_boundary_audit_on_resume(this);

    // Issue #4713: point this thread at the fiber's registered root segment
    // (the segment itself never moves; see the resume handshake in
    // aura_tw_roots_attach).
    if (!tw_roots_)
        tw_roots_ = aura_tw_roots_new();
    aura_tw_roots_attach(tw_roots_);
    // Issue #5518: bind this fiber's pair root chain for the swapped-in body;
    // the worker's fallback is restored when control comes back below.
    if (!pair_roots_ctx_)
        pair_roots_ctx_ = aura_pair_roots_ctx_new();
    aura_pair_roots_bind(pair_roots_ctx_);
    aura_host_bind_owner(pair_roots_ctx_);
    // Issue #6226: bind this fiber's FrameStack next to the pair root chain.
    // Without this, M:N yield/migrate leaves the worker thread_local FrameStack
    // holding another fiber's frames; the next native pop then drains the wrong
    // pair-root chain (aura_pair_roots_pop depth underflow). Restore the
    // previous active stack (usually nullptr → worker TLS) after yield returns.
    if (!frame_stack_)
        frame_stack_ = aura_fiber_frame_stack_new();
    void* const prev_frame_stack = aura_fiber_frame_stack_bind(frame_stack_);

    // Issue #5950: lock_order ranks are logical-fiber state. Replace the
    // worker's TLS table with this fiber's saved table before entering it.
    ::aura::compiler::lock_order::restore_depth(lock_depths_.data());
#if defined(AURA_FIBER_TSAN_SWITCH)
    if (tsan_fiber_ == nullptr)
        tsan_fiber_ = __tsan_create_fiber(0);
    tsan_parent_fiber_ = __tsan_get_current_fiber();
    __tsan_switch_to_fiber(tsan_fiber_, 0);
#endif
    // Swap from worker's loop context to fiber's context.
#if defined(AURA_FIBER_FAST_SWITCH)
    aura_fiber_switch(&wctx->sw, &sw_);
#else
    if (::swapcontext(&wctx->uctx, &ctx_) == -1) {
        std::fprintf(stderr, "fiber[%lu]: resume swapcontext failed: %s\n", (unsigned long)id_,
                     std::strerror(errno));
    }
#endif
    // Issue #6180: the fiber yielded back to the worker; clear the
    // stale-park watchdog timestamp (a new Waiting park re-stamps it).
    park_since_ns_.store(0, std::memory_order_release);

    // Issue #5950: do not leak the yielded fiber's ranks/root scope into the worker.
    ::aura::compiler::lock_order::clear_depth();
    // Issue #6226: restore the worker's previous FrameStack before dropping
    // the pair-root binding (push/pop must stay paired on one context).
    (void)aura_fiber_frame_stack_bind(prev_frame_stack);
    // Issue #5518: back on the worker — drop the fiber's chain binding.
    aura_pair_roots_bind(nullptr);
    aura_host_bind_owner(nullptr);
    // Issue #264: validate yield-boundary checkpoint after resume.
    if (g_fiber_resume_validate_)
        g_fiber_resume_validate_();
    // Issue #2491: release TenantScope after the fiber yields back to the
    // worker. Restores the previous principal so a subsequent resume of a
    // different fiber on the same worker starts from a clean baseline.
    aura_fiber_release_tenant_scope_after_yield();
    // Issue #4716: control is back on the worker, and the TenantScope has
    // already restored its snapshot into the FIBER's context, so this is the
    // point where the cached pointer goes back to the worker's fallback. A
    // later resume of this fiber (possibly on another worker) attaches the
    // same context again.
    (void)aura::req_arena::swap_active_stack(prev_arena_stack);
    (void)aura::core::fiber_ctx::aura_fiber_ctx_detach();

    // Issue #453: panic checkpoint transfer on fiber migration.
    // After the resume returns, check whether a pending panic
    // checkpoint exists on the resumed fiber's evaluator. If so,
    // call the transfer trampoline (bumps the metric; re-stamps
    // per-fiber storage as a follow-up). The trampoline is a
    // no-op when the bridge hook is null.
    if (aura::messaging::g_pending_panic_checkpoint &&
        aura::messaging::g_pending_panic_checkpoint() &&
        aura::messaging::g_transfer_panic_checkpoint) {
        aura::messaging::g_transfer_panic_checkpoint();
    }

    // Issue #1490 / #1580 / #1592 / #1608 / #1612 / #1631 / #2194: MANDATE
    // EnvFrame / bridge_epoch refresh + linear re-pin + MacroIntroduced
    // marker/provenance + orphan GC-defer clear after resume validate.
    // #1631/#2194: non-optional on resume main path — steal + GC + concurrent
    // mutate must not leave version_/bridge_epoch / pins / defer dangling.
    // Path: aura_evaluator_post_resume_refresh → refresh_after_fiber_migration
    //   → clear_gc_defer (orphan prev host) + refresh_stale_frames_after_steal
    //   → probe_and_repin_linear_on_steal + restamp_pinned StableNodeRefs
    //   → refresh_stale_macro_frames + clear_resume_refresh_hints.
    aura_evaluator_post_resume_refresh();

    // Issue #3764: swap-back same-fiber consume before TLS restore.
    if (aura_mutation_hold_no_edge_still_held() != 0) {
        const auto hs = aura::compiler::mutation_hold_live_snapshot();
        if (hs.held && hs.fiber_id == id_)
            aura_evaluator_force_release_outermost_holder(id_);
    }

    // Issue #4098: the fiber has left this CPU. Clear mid, noted, and
    // tenant before the worker schedules the next fiber. The yielded
    // fiber keeps session_mid; the next resume notes it again.
    aura_fiber_clear_boundary_audit_after_yield();

    if (g_fiber_setter_)
        g_fiber_setter_(prev_fiber_void);
    g_current_fiber = prev;
}

// ── Yield — fiber → worker ────────────────────────────
// ── Issue #2200: production hard-block yield under MutationBoundary ──
//
// #354 only DEBUG-assert / release-fprintf and still called swapcontext.
// That left a generic yield-inside-Guard hole (mailbox #2188 is separate).
// Production policy: while held (or depth>0), never park / stealable yield.
// Mutate bodies must finish or mark_failed — long work exits boundary first.
namespace {
    std::atomic<std::uint64_t> g_yield_while_mutation_held_total{0};

    // swapcontext does not reliably round-trip thread_local under
    // -fsanitize=undefined (x86_64 ubsan-smoke: member call on null
    // Fiber* at the first load after BlockingIO yield returns).
    // `fb` / `wctx` live on the fiber stack and survive the park.
    // Only rebind when TLS is empty — intact TLS on a steal-resume
    // already points at the resuming worker.
    // Must not be inlined into the yielding function: the compiler caches
    // TLS addresses across the context switch, and a fiber resumed by a
    // different worker would then read and write the previous worker's TLS,
    // corrupting the current-fiber pointer of another running fiber.
    [[gnu::noinline]] void rebind_tls_after_swap(Fiber* fb, WorkerContext* wctx) noexcept {
        if (!g_current_fiber && fb)
            g_current_fiber = fb;
        if (!g_worker_ctx && wctx)
            g_worker_ctx = wctx;
        // Resolve the worker-local state again inside this out-of-line call.
        contract_assert(!fb || g_current_fiber != nullptr);
        contract_assert(!wctx || g_worker_ctx != nullptr);
    }

    // why: 1 = held flag, 2 = depth>0 (defense in depth)
    // Issue #4514: this gate is THIS-FIBER truth only. The #2849 process-wide
    // held count (aura_evaluator_mutation_boundary_held) stays the push
    // Backpressure signal (note_mailbox_deferred_under_boundary) and the
    // eventfd wake force-safepoint signal (Scheduler epoll path) — it must
    // NOT gate Fiber::yield. Treating another fiber's outermost Guard as
    // this fiber's hold made a depth-0 peer return from yield without
    // swapcontext, so an empty MultiFiberMailbox::recv busy-looped its
    // worker and starved Ready siblings until the holder exited. Same
    // this-fiber split as the #3694 safepoint fail-closed ABI (which
    // ignores process-held and returns 0 at this-fiber depth 0).
    [[nodiscard]] bool yield_blocked_by_mutation_boundary(std::uint8_t* why_out,
                                                          bool explicit_reason = false) noexcept {
        // Issue #5991: never allow a swap/migrate while this fiber still owns
        // the workspace rank. Guard exit clears its held mirror/pop stack before
        // the physical unlock, so stack/mirror alone let the lock follow the
        // wrong OS thread on resume. The lock-order depth is held until unlock.
        if (aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace)) {
            if (why_out)
                *why_out = 3;
            return true;
        }

        const bool hook_held = aura::messaging::g_mutation_boundary_held &&
                               aura::messaging::g_mutation_boundary_held();
        const bool this_fiber_depth = aura_evaluator_mutation_boundary_depth() > 0;
        // Soft orch agent-body window (#2118 / #1881) does not hold
        // workspace_mtx_. Steal/GC still see depth via fiber mirrors.
        // Blocking yield here busy-loops keepalive / join-fail bodies
        // (#3208 / #2161) and starves cancel.
        // Issue #4721: the soft-ONLY orch window (depth>0, no real frame)
        // keeps #2200/#4514 park rejection on purpose — a body must not
        // swapcontext inside the window (a two-parked-body pool proved
        // unreliable to re-wake). MultiFiberMailbox::recv instead delivers
        // queued messages and returns empty without parking
        // (soft_orch_no_park), so in-body orch:agent-recv is usable without
        // re-opening the park contract.
        if (g_current_fiber && g_current_fiber->orch_agent_boundary_active()) {
            if (!hook_held && !this_fiber_depth)
                return false;
            // Issue #4853: a join WAIT inside the soft orch agent-body
            // window must hand the turn to the scope children it waits for.
            // With the yield blocked, the wait busy-spun this worker
            // thread and the children assigned to that worker never ran, so
            // the inner scope-join-all timed out with short/random counts.
            // The window is soft (no workspace_mtx_, no rollback
            // checkpoint), so this cannot deadlock the way a real
            // MutationBoundaryGuard park can. Only the join's own EXPLICIT
            // yield is allowed (it re-queues the fiber as Ready, so it
            // always resumes); the park path stays blocked — a parked
            // fiber was not re-woken at shutdown and hung the stop.
            // Issue #4862: the user-visible (fiber:yield) inside the soft
            // orch agent-body window must be allowed to hand the turn back.
            // It used to be rejected, so a polling body hot-spun and pinned
            // its worker (the parked asker of orch:agent-ask then never
            // resumed -> permanent hang). Only the caller that sets
            // soft_window_yield_allowed (the fiber:yield bridge) is affected;
            // the mailbox park path keeps the #4721 contract. An EXPLICIT
            // yield re-queues the fiber as Ready (it never parks) and the soft
            // window holds no workspace_mtx_ / rollback checkpoint.
            // Issue #4873: a blocking orch:agent-recv inside the soft
            // window must hand the worker to sibling agents. It takes the
            // same always-resumes EXPLICIT yield as the join wait above
            // (re-queued Ready at the FIFO tail, never parked), which is why
            // the mailbox path may run it without re-opening the #4721
            // untimed-park contract.
            if (!hook_held && explicit_reason &&
                (g_current_fiber->join_wait_yield_allowed() ||
                 g_current_fiber->soft_window_yield_allowed() ||
                 g_current_fiber->mailbox_wait_yield_allowed()) &&
                g_current_fiber->mutation_safety_snapshot().real_depth == 0)
                return false;
        }
        // Prefer messaging bridge (set while Evaluator yield-hook is live).
        // This-thread trampoline: reads only yield_hook_evaluator() on the
        // calling thread, so peer fibers correctly observe false (#4514).
        if (hook_held) {
            if (why_out)
                *why_out = 1;
            return true;
        }
        // This fiber's own mutation stack depth (per-fiber mirror via
        // g_current_fiber). Covers the held_ + depth fallback window when
        // the yield hook is unbound mid-teardown.
        if (this_fiber_depth) {
            if (why_out)
                *why_out = 2;
            return true;
        }
        return false;
    }

    void note_yield_rejected_under_mutation_boundary(std::uint8_t why) noexcept {
        g_yield_while_mutation_held_total.fetch_add(1, std::memory_order_relaxed);
        auto& s = metrics::adaptive_steal_stats();
        s.yield_while_mutation_held_total.fetch_add(1, std::memory_order_relaxed);
        s.last_yield_rejected_reason.store(why, std::memory_order_relaxed);
        // Issue #2324: removed the debug-mode assert(false) here. Test
        // #2200 deliberately triggers Fiber::yield under a live
        // MutationBoundary to verify the rejection contract (counter
        // bumps, no swapcontext). The metric bump above is sufficient
        // signal; production forensics remains opt-in via the env-var-
        // gated hard abort below (AURA_YIELD_HELD_ABORT=1).
        // Optional hard abort for production forensics.
        static const bool abort_on_reject = []() noexcept {
            const char* e = ::aura::config::raw(::aura::config::Key::AURA_YIELD_HELD_ABORT);
            return e != nullptr && e[0] != '\0' && e[0] != '0' && e[0] != 'f' && e[0] != 'F';
        }();
        if (abort_on_reject) {
            std::fprintf(stderr,
                         "FATAL: Fiber::yield rejected under MutationBoundary "
                         "(AURA_YIELD_HELD_ABORT=1, why=%u)\n",
                         static_cast<unsigned>(why));
            std::abort();
        }
    }
} // namespace

// Process-wide reject total (tests / C ABI without metrics module).
std::uint64_t Fiber::yield_while_mutation_held_total() noexcept {
    return g_yield_while_mutation_held_total.load(std::memory_order_relaxed);
}

// Static: called from within a fiber's execution.
// Swaps back to g_worker_ctx (the current worker's dispatch loop).
// After this, the fiber is suspended. The worker's loop will
// re-enqueue or wait depending on the fiber's state.

void Fiber::yield() {
    ::aura::observability::SdtFiberYield sdt_yield;
    {
        // Issue #6197: a yield must never carry named-let stack-pointer
        // accelerator scopes across a context switch.
        const auto& fc = aura::core::fiber_ctx::active();
        contract_assert(fc.tls_invar_p == nullptr && fc.tls_vecref_p == nullptr &&
                        fc.tls_extcall_p == nullptr);
    }
    auto* wctx = g_worker_ctx;
    if (!wctx) {
        std::fprintf(stderr, "fiber: yield called with no worker context\n");
        return;
    }

    // Check GC safepoint before yielding (P2)
    check_gc_safepoint();

    auto* fb = g_current_fiber;
    if (!fb)
        return;

    // Issue #354 / #2200: hard-block yield while MutationBoundary is
    // live. Guard holds workspace write lock; park/steal here deadlocks
    // multi-agent orchestration. Production: early-return (no swapcontext).
    // Debug: assert. Optional AURA_YIELD_HELD_ABORT=1 aborts in release.
    {
        std::uint8_t why = 0;
        // Issue #4853: the no-reason overload is the (fiber:yield) primitive
        // path; it stays blocked inside the soft orch window (#4721). Only
        // Fiber::yield(YieldReason::Explicit) from a join wait may run there.
        if (yield_blocked_by_mutation_boundary(&why, /*explicit_reason=*/false)) {
            note_yield_rejected_under_mutation_boundary(why);
            // Issue #2554: callers that park (mailbox recv / BlockingIO) set
            // Waiting *before* yielding. A rejected yield never swaps out, so
            // the body keeps running — restore Running. Otherwise the stale
            // Waiting survives to the next accepted yield and the worker
            // drops the fiber off-queue with no waker (lost fiber → hang).
            if (fb->state() == FiberState::Waiting)
                fb->set_state(FiberState::Running);
            return; // no swapcontext — AC1
        }
    }

    // Mark as explicit yield (safe to steal)
    fb->set_yield_reason(YieldReason::Explicit);

    if (g_fiber_yield_checkpoint_)
        g_fiber_yield_checkpoint_(static_cast<uint8_t>(YieldReason::Explicit));

    // Issue #4713: the segment stays with the fiber; this only drops the
    // thread's cached pointer and publishes the segment quiescent, so the
    // resuming thread (possibly a different one) sees it markable.
    (void)aura_tw_roots_detach();
    // Issue #5950: save this fiber's ranks and clear the worker's table.
    ::aura::compiler::lock_order::save_depth(fb->lock_depth_storage());
    ::aura::compiler::lock_order::clear_depth();
    // Swap from fiber's context back to worker's loop context
#if defined(AURA_FIBER_TSAN_SWITCH)
    if (fb->tsan_parent_fiber_ != nullptr) {
        __tsan_switch_to_fiber(fb->tsan_parent_fiber_, 0);
        fb->tsan_parent_fiber_ = nullptr;
    }
#endif
#if defined(AURA_FIBER_FAST_SWITCH)
    aura_fiber_switch(&fb->sw_, &wctx->sw);
#else
    if (::swapcontext(&fb->ctx_, &wctx->uctx) == -1) {
        std::fprintf(stderr, "fiber: yield swapcontext failed: %s\n", std::strerror(errno));
    }
#endif
    rebind_tls_after_swap(fb, wctx);
    // Issue #5950: Fiber::resume() already restored this fiber's depth table on
    // the worker it resumed on. Do not touch TLS here: the compiler may cache
    // the pre-switch TLS base (mrs tpidr_el0) in a callee-saved register
    // across aura_fiber_switch; after a worker migration that stale base
    // writes this fiber's saved table into the old worker's TLS, wiping the
    // lock ranks of whatever guard is live there (EDEADLK).
}

// ── yield(YieldReason) — yield with reason ────────────

void Fiber::yield(YieldReason reason) {
    ::aura::observability::SdtFiberYield sdt_yield;
    {
        // Issue #6197: no named-let stack-pointer accelerator may cross yield.
        const auto& fc = aura::core::fiber_ctx::active();
        contract_assert(fc.tls_invar_p == nullptr && fc.tls_vecref_p == nullptr &&
                        fc.tls_extcall_p == nullptr);
    }
    auto* wctx = g_worker_ctx;
    if (!wctx) {
        std::fprintf(stderr, "fiber: yield called with no worker context\n");
        return;
    }

    auto* fb = g_current_fiber;
    if (!fb)
        return;

    // Check GC safepoint before yielding (P2)
    check_gc_safepoint();

    // Issue #354 / #2200: same hard gate for all YieldReason overloads
    // (Explicit / MutationBoundary / OperationBoundary / PassPipeline / …).
    // Must run before per-reason counters so rejected attempts are not
    // counted as successful yields.
    {
        std::uint8_t why = 0;
        // Issue #4853: only the join wait's EXPLICIT yield may run inside the
        // soft orch agent-body window (it re-queues the fiber as Ready, so
        // it always resumes). Every other reason (BlockingIO park, ...)
        // stays blocked there (#4721).
        if (yield_blocked_by_mutation_boundary(&why, /*explicit_reason=*/reason ==
                                                         YieldReason::Explicit)) {
            note_yield_rejected_under_mutation_boundary(why);
            // Issue #2554: callers that park (mailbox recv / BlockingIO) set
            // Waiting *before* yielding. A rejected yield never swaps out, so
            // the body keeps running — restore Running. Otherwise the stale
            // Waiting survives to the next accepted yield and the worker
            // drops the fiber off-queue with no waker (lost fiber → hang).
            if (fb->state() == FiberState::Waiting)
                fb->set_state(FiberState::Running);
            return; // no swapcontext — AC1
        }
    }

    // Record the yield reason for scheduler inspection
    fb->set_yield_reason(reason);

    // Issue #451: bump the per-reason orchestration
    // observability counter. The (query:orchestration-metrics)
    // primitive reads these to compute yield breakdown.
    switch (reason) {
        case YieldReason::BlockingIO:
            fb->bump_yield_blocking_io();
            break;
        case YieldReason::MutationBoundary:
            fb->bump_yield_mutation_boundary();
            // Issue #2119: process-wide total + hold-time start (resume closes).
            {
                using namespace std::chrono;
                const auto ns = static_cast<std::uint64_t>(
                    duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
                fb->note_mutation_boundary_yield_enter_ns(ns);
                metrics::adaptive_steal_stats().yield_mutation_boundary_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            aura::compiler::shape::record_shape_fiber_refresh();
            break;
        case YieldReason::Explicit:
            fb->bump_yield_explicit();
            break;
        case YieldReason::SchedulerSteal:
            fb->bump_yield_scheduler_steal();
            break;
        case YieldReason::OperationBoundary:
            fb->bump_yield_operation_boundary();
            break;
        case YieldReason::PassPipeline:
            // Issue #1085: dedicated counter (was incorrectly bumping Explicit).
            fb->bump_yield_pass_pipeline();
            break;
    }

    // If blocking IO, set state to Waiting unless a wake producer already
    // flipped it to Ready between the caller's park preparation and here.
    // Overwriting Ready would discard that wake and rely on a later epoll
    // re-arm, which is the stale-park watcher's slow recovery path.
    if (reason == YieldReason::BlockingIO) {
        if (fb->state() != FiberState::Ready)
            fb->set_state(FiberState::Waiting);
    }

    // Issue #285: explicit mutation-boundary flush before swapcontext
    // when yielding from inside a mutation boundary. This makes the
    // version bump + per-fiber stack commit visible to other fibers
    // at the precise yield point, eliminating the last race window.
    // The flush is a no-op when no boundary is active (the trampoline
    // inside evaluator_fiber_mutation.cpp checks yield_hook_evaluator
    // and returns early if nullptr).
    if (reason == YieldReason::MutationBoundary && aura::messaging::g_flush_mutation_boundary) {
        aura::messaging::g_flush_mutation_boundary();
    }

    // Issue #453 / #1489: when yielding from a mutation boundary
    // AND a pending panic checkpoint exists, arm process-wide GC
    // defer (via block_gc trampoline → gc_hooks depth) so
    // GCCollector / compact_sweep skip reclaim until recovery.
    // Cheap: one bridge call + thread-local read; no-op without
    // an active guard checkpoint.
    if (reason == YieldReason::MutationBoundary && aura::messaging::g_pending_panic_checkpoint &&
        aura::messaging::g_pending_panic_checkpoint() &&
        aura::messaging::g_block_gc_for_pending_checkpoint) {
        aura::messaging::g_block_gc_for_pending_checkpoint();
    }

    if (g_fiber_yield_checkpoint_)
        g_fiber_yield_checkpoint_(static_cast<uint8_t>(reason));

    // Issue #4713: the segment stays with the fiber; this only drops the
    // thread's cached pointer and publishes the segment quiescent, so the
    // resuming thread (possibly a different one) sees it markable.
    (void)aura_tw_roots_detach();
    // Issue #5950: save this fiber's ranks and clear the worker's table.
    ::aura::compiler::lock_order::save_depth(fb->lock_depth_storage());
    ::aura::compiler::lock_order::clear_depth();
    // Swap from fiber's context back to worker's loop context
#if defined(AURA_FIBER_TSAN_SWITCH)
    if (fb->tsan_parent_fiber_ != nullptr) {
        __tsan_switch_to_fiber(fb->tsan_parent_fiber_, 0);
        fb->tsan_parent_fiber_ = nullptr;
    }
#endif
#if defined(AURA_FIBER_FAST_SWITCH)
    aura_fiber_switch(&fb->sw_, &wctx->sw);
#else
    if (::swapcontext(&fb->ctx_, &wctx->uctx) == -1) {
        std::fprintf(stderr, "fiber: yield swapcontext failed: %s\n", std::strerror(errno));
    }
#endif
    rebind_tls_after_swap(fb, wctx);
    // Issue #5950: depth table restore happens in Fiber::resume() on the
    // current worker; touching TLS here can target the pre-migration worker's
    // stale TLS base (see Fiber::yield() above).
}

// Issue #4853: unconditional completion hand-back (see header). Mirrors the
// swap half of yield() but skips the mutation-boundary gate: after the body
// returns the fiber is Done, so a swap here always resumes the worker loop.
void Fiber::yield_completion() {
    auto* wctx = g_worker_ctx;
    auto* fb = g_current_fiber;
    if (!wctx || !fb)
        return;
    fb->set_yield_reason(YieldReason::Explicit);
    fb->bump_yield_explicit();
    if (g_fiber_yield_checkpoint_)
        g_fiber_yield_checkpoint_(static_cast<uint8_t>(YieldReason::Explicit));
    // Issue #4713: publish the root segment quiescent for a cross-thread
    // resume; the fiber is done, so the next owner only needs to reclaim it.
    (void)aura_tw_roots_detach();
    // Issue #5950: the completion hand-back never resumes this fiber.
    ::aura::compiler::lock_order::save_depth(fb->lock_depth_storage());
    ::aura::compiler::lock_order::clear_depth();
#if defined(AURA_FIBER_TSAN_SWITCH)
    if (fb->tsan_parent_fiber_ != nullptr) {
        __tsan_switch_to_fiber(fb->tsan_parent_fiber_, 0);
        fb->tsan_parent_fiber_ = nullptr;
    }
#endif
#if defined(AURA_FIBER_FAST_SWITCH)
    aura_fiber_switch(&fb->sw_, &wctx->sw);
#else
    if (::swapcontext(&fb->ctx_, &wctx->uctx) == -1) {
        std::fprintf(stderr, "fiber: completion swapcontext failed: %s\n", std::strerror(errno));
    }
#endif
    rebind_tls_after_swap(fb, wctx);
}

// ── Trampoline — first entry point when fiber starts ──

void Fiber::trampoline(uint32_t /*high*/, uint32_t /*low*/) {
    Fiber* self = g_current_fiber;
    if (self) {
        self->set_state(FiberState::Running);
        // Issue #4231: a C++ exception escaping a fiber body must never
        // cross the fiber boundary into the worker dispatch loop. The
        // ucontext resume path has no unwinding contract, so the escape
        // reached std::terminate and killed the WHOLE serve-async holder
        // (Soft --serve-async: serve.sock vanished and the holder PID
        // changed mid set-code scoring batch — one throwing denseness/
        // explorer fiber cold-deathed the process and all 64 explorers
        // collapsed to sock_transient). The throw and this catch share the
        // fiber's own stack (no swapcontext in between), so the RAII unwind
        // through the body is well-defined; contain here, record the
        // contract violation, and let the holder serve the remaining
        // explorers — degrade to a contained fiber failure, never process
        // death.
        try {
            self->func_();
        } catch (const std::exception& e) {
            fiber_body_exception_total_.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "fiber[%lu]: #4231 body exception contained: %s\n",
                         static_cast<unsigned long>(self->id_), e.what());
        } catch (...) {
            fiber_body_exception_total_.fetch_add(1, std::memory_order_relaxed);
            std::fprintf(stderr, "fiber[%lu]: #4231 body exception contained (non-standard type)\n",
                         static_cast<unsigned long>(self->id_));
        }
        // Function returned — fiber is done. Rebind if ucontext/sanitizer
        // dropped TLS during the body (ubsan-smoke member-call-on-null).
        // The body may have migrated to another worker; resolve TLS out of
        // line so the write cannot land on the worker that started the fiber.
        rebind_tls_after_swap(self, nullptr);
        // Issue #4854: release body-scoped state (per-fiber string slabs)
        // while still on this fiber, before it is observable as Done.
        self->run_body_exit_hooks();
        // Issue #6040: the completing body is `self`. Marking
        // g_current_fiber here can mark a peer (e.g. the ws/webhook
        // accept-loop fiber) Done when TLS is stale after nested context
        // handling, silently killing long-lived service fibers.
        self->set_state(FiberState::Done);
        // Issue #2397: if hard-reclaimed while body was still
        // executing, pair still-running gauge + bump retired.
        self->note_body_exit_if_reclaimed();
    }
    // Yield back to worker's loop context. Issue #4853: completion is
    // unconditional — a rejected yield here fell off the ucontext entry
    // (uc_link == nullptr) and exited the process mid-join.
    Fiber::yield_completion();
}

// Issue #4854: body-exit hooks (see fiber.h). Only this fiber's own stack
// touches the vector, so no lock.
void Fiber::add_body_exit_hook(BodyExitHook fn, void* ctx) noexcept {
    if (!fn)
        return;
    for (const auto& h : body_exit_hooks_) {
        if (h.first == fn && h.second == ctx)
            return;
    }
    try {
        body_exit_hooks_.emplace_back(fn, ctx);
    } catch (...) {
        // [SILENCE-PRIM-#4936] OOM: the hook's owner still reclaims its
        // state on teardown.
    }
}

void Fiber::run_body_exit_hooks() noexcept {
    // A hook may (re)register while running; swap and loop until stable.
    for (int round = 0; round < 4 && !body_exit_hooks_.empty(); ++round) {
        std::vector<std::pair<BodyExitHook, void*>> hooks;
        hooks.swap(body_exit_hooks_);
        for (const auto& h : hooks)
            h.first(h.second, id_);
    }
    body_exit_hooks_.clear();
}

// Issue #4231: process-wide contained body-exception total (tests /
// metrics). One bump per fiber body whose exception was contained at the
// trampoline instead of terminating the holder.
std::atomic<std::uint64_t> Fiber::fiber_body_exception_total_{0};
std::uint64_t Fiber::fiber_body_exception_total() noexcept {
    return fiber_body_exception_total_.load(std::memory_order_relaxed);
}

// ── Issue #1584: structured Fiber::join ─────────────────

std::uint64_t Fiber::join_total() noexcept {
    return join_total_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_timeout_total() noexcept {
    return join_timeout_total_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_cancel_total() noexcept {
    return join_cancel_total_.load(std::memory_order_relaxed);
}
// Issue #2467: accessor for join_reclaim_total_ counter
// (JoinStatus::Reclaimed returns when target force-reclaimed
// but body still executing — joiner must defer cleanup).
std::uint64_t Fiber::join_reclaim_total() noexcept {
    return join_reclaim_total_.load(std::memory_order_relaxed);
}

// Issue #2498: epoch-scoped off-stack orphan-root table. Body code
// (running under Fiber::resume) registers a drop callback for each
// global table entry it adds (EnvFrame ref, mailbox ref, external
// handle). The callback captures the slot pointer + owning Evaluator
// (or just the unregister fn + ctx). On hard-reclaim (JoinStatus::
// Reclaimed) or natural Done, the Fiber invokes the callbacks to
// release the global table entries WITHOUT touching the body's running
// stack. The body keeps its stack copies; only the global table
// entries (which the body isn't directly accessing anymore) are
// released. This breaks the design leak from #2467/#2468/#2469
// (non-yielding body after hard-reclaim → join cleanup deferred
// forever → global table entries accumulate).
//
// Thread safety: registrations come from the body's worker thread
// (the Fiber's executing thread); release calls come from the
// joiner thread (or from ~Fiber on the destroying thread). Both
// sides take orphan_roots_mtx_; release invokes callbacks OUTSIDE
// the lock to keep the critical section short and avoid re-entrant
// lock cycles (drop callbacks may acquire other locks).
void Fiber::register_orphan_root_release(std::function<void()> drop) noexcept {
    if (!drop)
        return;
    std::scoped_lock<std::mutex> lk(orphan_roots_mtx_);
    orphan_root_releases_.push_back(std::move(drop));
    // Bump HWM (snapshot of pending count across all fibers when
    // the table grows). Decay happens on release; HWM is monotonic
    // until reset (orchestrator reset hook).
    const auto cur = orphan_root_releases_.size();
    auto prev = orphan_roots_hwm_.load(std::memory_order_relaxed);
    while (static_cast<std::uint64_t>(cur) > prev &&
           !orphan_roots_hwm_.compare_exchange_weak(prev, static_cast<std::uint64_t>(cur),
                                                    std::memory_order_relaxed)) {
    }
}

// Returns the number of callbacks invoked. Idempotent: subsequent
// calls on the same Fiber return 0 (the table is cleared on first
// release). Bumps orphan_roots_dropped_on_reclaim_total_ on every
// successful invocation (for AC1 metrics + dashboards).
std::size_t Fiber::release_orphan_roots() noexcept {
    std::vector<std::function<void()>> drops;
    {
        std::scoped_lock<std::mutex> lk(orphan_roots_mtx_);
        if (!orphan_root_releases_.empty())
            drops.swap(orphan_root_releases_);
    }
    // Invoke OUTSIDE the lock. A drop callback may acquire other
    // locks (Evaluator mutex, mailbox mutex, GC root table) — holding
    // orphan_roots_mtx_ across the call would risk re-entrant cycles.
    std::size_t n = 0;
    for (auto& d : drops) {
        if (d) {
            d();
            ++n;
        }
    }
    orphan_roots_dropped_on_reclaim_total_.fetch_add(n, std::memory_order_relaxed);
    // Issue #3438 / #4031: post-join reclaim drains SCOPED — the fiber's
    // outermost-Guard keep snapshot (set at production Guard enter or
    // lazy-armed on pin_linear_root) preserves sibling fibers' live
    // linear roots. Unarmed: owner-scoped only (never process-wide).
    // Empty registry is one lock + empty check. post-densify verify
    // never unpins.
    // Issue #4069: Reclaimed && !Done means the body is still on a
    // worker. Taking the keep (or owner-draining) here drops roots that
    // pin_linear_root installed for this Guard; ~Fiber would then drop
    // the ones the first call spared. Linear unpin waits until Done
    // (destructor, abort, or steal hard-fail). Orphan-table callbacks
    // above still run. Soft empty-registry check on the Done path is
    // unchanged.
    if (!(is_reclaimed() && !is_done()))
        (void)unpin_linear_roots_scoped_for_fiber(this);
    return n;
}

// Issue #3438: outermost-Guard linear-keep management + scoped drain face.
void Fiber::set_outermost_linear_keep(std::unordered_set<void*> keep) noexcept {
    std::scoped_lock<std::mutex> lk(outermost_linear_keep_mtx_);
    outermost_linear_keep_ = std::move(keep);
    outermost_linear_keep_armed_ = true;
}

void Fiber::clear_outermost_linear_keep() noexcept {
    std::scoped_lock<std::mutex> lk(outermost_linear_keep_mtx_);
    outermost_linear_keep_.clear();
    outermost_linear_keep_armed_ = false;
}

bool Fiber::take_outermost_linear_keep(std::unordered_set<void*>& out) noexcept {
    std::scoped_lock<std::mutex> lk(outermost_linear_keep_mtx_);
    if (!outermost_linear_keep_armed_)
        return false;
    out = std::move(outermost_linear_keep_);
    outermost_linear_keep_.clear();
    outermost_linear_keep_armed_ = false;
    return true;
}

// Issue #4031: lazy-arm outermost keep from pin_linear_root when the
// fiber has not yet published a Guard-enter snapshot. Snapshot under
// linear_roots_mtx (via snapshot_linear_roots) WITHOUT holding the
// keep mutex — lock order matches Guard enter (snapshot then set).
void Fiber::maybe_lazy_arm_outermost_linear_keep() noexcept {
    {
        std::scoped_lock<std::mutex> lk(outermost_linear_keep_mtx_);
        if (outermost_linear_keep_armed_)
            return;
    }
    std::unordered_set<void*> snap;
    aura::core::lifetime::snapshot_linear_roots(snap);
    std::scoped_lock<std::mutex> lk(outermost_linear_keep_mtx_);
    if (outermost_linear_keep_armed_)
        return;
    outermost_linear_keep_ = std::move(snap);
    outermost_linear_keep_armed_ = true;
}

std::size_t unpin_linear_roots_scoped_for_fiber(Fiber* f) noexcept {
    if (!f)
        return 0;
    std::unordered_set<void*> keep;
    if (f->take_outermost_linear_keep(keep)) {
        // Issue #4069: except-keep is this fiber's Guard-enter / lazy-arm
        // snapshot. A sibling can pin a body root after that snapshot, and
        // Moving remaps it off the old address, so process-wide except
        // drops it from ~sibling. The owner's ~Fiber skips its own drain
        // while Reclaimed && !Done, so fold those roots into keep. Done
        // and unregistered owners still drain (#3438 leftover path).
        std::vector<std::pair<void*, void*>> pairs;
        aura::core::lifetime::snapshot_linear_root_owner_pairs(pairs);
        for (const auto& [root, owner] : pairs) {
            if (!owner || owner == static_cast<void*>(f))
                continue;
            if (keep.find(root) != keep.end())
                continue;
            if (registered_fiber_reclaimed_not_done(owner))
                keep.insert(root);
        }
        return aura::core::lifetime::unpin_linear_roots_except(keep);
    }
    // Issue #4031: owner-scoped fallback — only this fiber's tagged
    // roots. NEVER process-wide unpin_all_linear_roots for a live fiber
    // (sibling Moving remap channel must survive). Soft empty = one
    // lock + empty check (#3023 counter still bumps on non-empty).
    return aura::core::lifetime::unpin_linear_roots_owned_by(static_cast<void*>(f));
}

[[nodiscard]] bool Fiber::has_orphan_roots() const noexcept {
    std::scoped_lock<std::mutex> lk(orphan_roots_mtx_);
    return !orphan_root_releases_.empty();
}

std::uint64_t Fiber::orphan_roots_dropped_on_reclaim_total() noexcept {
    return orphan_roots_dropped_on_reclaim_total_.load(std::memory_order_relaxed);
}

std::uint64_t Fiber::orphan_roots_hwm() noexcept {
    return orphan_roots_hwm_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_wait_us_total() noexcept {
    return join_wait_us_total_.load(std::memory_order_relaxed);
}
std::uint64_t Fiber::join_wait_us_max() noexcept {
    return join_wait_us_max_.load(std::memory_order_relaxed);
}

std::uint64_t Fiber::join_linear_enforcement_total() noexcept {
    return join_linear_enforcement_total_.load(std::memory_order_relaxed);
}

std::uint64_t Fiber::join_latency_hist(std::size_t bucket) noexcept {
    if (bucket >= kJoinLatencyHistBuckets)
        return 0;
    return join_latency_hist_[bucket].load(std::memory_order_relaxed);
}

std::uint64_t Fiber::join_latency_hist_sum() noexcept {
    std::uint64_t s = 0;
    for (std::size_t i = 0; i < kJoinLatencyHistBuckets; ++i)
        s += join_latency_hist_[i].load(std::memory_order_relaxed);
    return s;
}

// C ABI for observability primitives (avoid pulling fiber.h into obs partitions).
extern "C" std::uint64_t aura_fiber_join_linear_enforcement_total() {
    return Fiber::join_linear_enforcement_total();
}

// Issue #5528: see fiber.h. A timed join parks the joiner; the IO loop
// re-queues a woken fiber on any worker unless affinity pins it. The eval
// mutex (M1) / exec mutex (M2) are thread-affine recursive mutexes, so a
// cross-worker resume would make their unlock a non-owner no-op and leave
// the mutex stuck on the worker that ran before the park.
bool Fiber::pin_to_running_worker(int& prev) noexcept {
    if (affinity_ >= 0 || g_scheduler == nullptr)
        return false;
    const int n = g_scheduler->num_workers();
    for (int i = 0; i < n; ++i) {
        auto* w = g_scheduler->worker(i);
        if (w != nullptr && w->runs_on_this_thread()) {
            prev = affinity_;
            affinity_ = i;
            return true;
        }
    }
    return false;
}

JoinResult Fiber::join(Fiber* target, std::optional<std::uint64_t> timeout_ms) {
    join_total_.fetch_add(1, std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    auto finish = [&](JoinStatus st) -> JoinResult {
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        join_wait_us_total_.fetch_add(us, std::memory_order_relaxed);
        auto prev = join_wait_us_max_.load(std::memory_order_relaxed);
        while (us > prev &&
               !join_wait_us_max_.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
        }
        // Issue #1597: coarse join latency histogram buckets (µs).
        {
            std::size_t b = 4;
            if (us < ::aura::scale::kHundred)
                b = 0;
            else if (us < ::aura::scale::kThousand)
                b = 1;
            else if (us < ::aura::scale::kTenThousand)
                b = 2;
            else if (us < 100000)
                b = 3;
            join_latency_hist_[b].fetch_add(1, std::memory_order_relaxed);
        }
        if (st == JoinStatus::Timeout)
            join_timeout_total_.fetch_add(1, std::memory_order_relaxed);
        else if (st == JoinStatus::Cancelled)
            join_cancel_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #2467: bumped when joiner returns Reclaimed (target
        // force-reclaimed but body still executing). Surfaces in
        // (query:fiber-metrics) + dashboards so operators can see
        // when the UAF-prone path triggers.
        else if (st == JoinStatus::Reclaimed)
            join_reclaim_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #1595: successful join → process counter + host-side probe/repin.
        // Skip deep Evaluator work when called from a fiber stack (small stacks);
        // process counter still advances so dashboards see join-path liveness.
        if (st == JoinStatus::Ok && target != nullptr) {
            join_linear_enforcement_total_.fetch_add(1, std::memory_order_relaxed);
            if (g_current_fiber == nullptr)
                aura_evaluator_on_fiber_join(static_cast<void*>(target));
            else
                // Issue #3563: fiber-stack join skips linear enforcement
                // (small stacks) but still revokes session grants.
                aura_evaluator_on_fiber_join_session_revoke(static_cast<void*>(target));
        }
        return JoinResult{st, us};
    };

    if (!target || target == g_current_fiber)
        return finish(JoinStatus::Invalid);
    // Issue #3764: no-edge holder past 2×SLO — join must not wait forever.
    // Running: mark_reclaimed (no UAF). Not Running: Cancel+Done.
    // Same-fiber unique_lock drop stays in force_release. Soft: skip.
    if (aura::compiler::mutation_hold_budget_reject_enabled() &&
        aura_mutation_hold_no_edge_still_held() != 0) {
        const auto hs = aura::compiler::mutation_hold_live_snapshot();
        if (hs.held && hs.fiber_id == target->id()) {
            const auto d = dispose_no_edge_holder(target);
            if (d == NoEdgeHolderDispose::Reclaimed) {
                target->release_orphan_roots();
                aura_evaluator_on_fiber_join_session_revoke(static_cast<void*>(target));
                return finish(JoinStatus::Reclaimed);
            }
            if (d == NoEdgeHolderDispose::Done)
                return finish(JoinStatus::Cancelled);
        }
    }
    // Issue #2467: reclaimed-but-not-done path. The body fiber is
    // STILL EXECUTING on a worker (non-yielding tight loop after
    // the cooperative drain window expired). Return Reclaimed
    // WITHOUT calling aura_evaluator_on_fiber_join — that hook
    // releases shared resources (mailbox refs, env frames,
    // external handles) which the body may still dereference.
    // Cleanup is deferred until Fiber destructor runs after
    // state_==Done. For non-yielding bodies this may never happen
    // (accept the leak vs the UAF).
    if (target->is_reclaimed() && !target->is_done()) {
        // Issue #2498: drop off-stack orphan roots (EnvFrame/mailbox refs
        // the body registered globally) without touching the body's running
        // stack. Body stack copies remain valid; the global table entries
        // (which the body isn't directly accessing anymore) are released
        // here. Same fail-safe shape as pin_contract_held at #2266.
        target->release_orphan_roots();
        // Issue #3563: registry-only session revoke is safe on Reclaimed
        // (does not free mailbox/env the body may still touch).
        aura_evaluator_on_fiber_join_session_revoke(static_cast<void*>(target));
        return finish(JoinStatus::Reclaimed);
    }
    if (target->is_done())
        return finish(JoinStatus::Ok);

    const bool has_deadline = timeout_ms.has_value();
    const auto deadline = has_deadline ? t0 + std::chrono::milliseconds(*timeout_ms)
                                       : std::chrono::steady_clock::time_point::max();

    // Fiber-context path: register on scheduler joiner_map and park.
    if (g_current_fiber != nullptr && g_scheduler != nullptr) {
        // Issue #4176: capture the joiner identity ONCE, before any yield.
        // Re-reading the thread_local g_current_fiber after a BlockingIO
        // park is unsafe: the compiler may cache the TLS base
        // (mrs tpidr_el0) across Fiber::yield, and the joiner can be woken
        // on a DIFFERENT worker after work-stealing migration. The stale
        // base then reads null (or another fiber), so
        // add_joiner(..., nullptr) returns false and the join silently
        // degrades to Invalid — or a caller loop busy-spins. `self` is an
        // ordinary local and is migration-invariant.
        Fiber* self = g_current_fiber;
        // Fast re-check under race with completion.
        if (target->is_done())
            return finish(JoinStatus::Ok);
        // Issue #2467: same Reclaimed check under fiber-context path —
        // avoids infinite spin when target is reclaimed but body
        // hasn't yielded (state_ never reaches Done).
        if (target->is_reclaimed() && !target->is_done()) {
            // Issue #2498: drop off-stack orphan roots (see top-level
            // Reclaimed path above for rationale). Idempotent + safe
            // to call from the scheduler pre-check.
            target->release_orphan_roots();
            return finish(JoinStatus::Reclaimed);
        }
        // This first registration happens before any yield, so the TLS read
        // is fresh; every POST-yield access below uses `self`. (#4230
        // source-cite pins this exact call shape.)
        if (!g_scheduler->add_joiner(target->id(), g_current_fiber)) {
            // Target vanished or not registered — recheck Done.
            if (target->is_done())
                return finish(JoinStatus::Ok);
            return finish(JoinStatus::Invalid);
        }

        // Issue #4853: mark this fiber as being inside a join wait, so the
        // explicit yield below may run inside the soft orch agent-body
        // window (the park path stays blocked).
        const bool prev_join_wait = self->join_wait_yield_allowed();
        self->set_join_wait_yield_allowed(true);
        struct JoinWaitYieldFlag : ::aura::core::NoCopy {
            Fiber* f;
            bool prev;
            ~JoinWaitYieldFlag() { f->set_join_wait_yield_allowed(prev); }
        } join_wait_flag{{}, self, prev_join_wait};

        // Wait loop: BlockingIO yield parks until target Done wakes us
        // (or we poll for timeout/cancel via Explicit yields when deadline).
        while (!target->is_done()) {
            // Issue #3764: no-edge holder — do not park forever.
            if (aura::compiler::mutation_hold_budget_reject_enabled() &&
                aura_mutation_hold_no_edge_still_held() != 0) {
                const auto hs = aura::compiler::mutation_hold_live_snapshot();
                if (hs.held && hs.fiber_id == target->id()) {
                    const auto d = dispose_no_edge_holder(target);
                    g_scheduler->remove_joiner(target->id(), self);
                    if (d == NoEdgeHolderDispose::Reclaimed) {
                        target->release_orphan_roots();
                        return finish(JoinStatus::Reclaimed);
                    }
                    return finish(JoinStatus::Cancelled);
                }
            }
            // Issue #2467: bail out on reclaim to avoid infinite spin.
            // body will keep running until it eventually yields/returns,
            // but our join is done — caller handles Reclaimed status.
            if (target->is_reclaimed()) {
                // Issue #6003: we registered on joiner_map_ above and a
                // reclaimed target may never run on_fiber_done; remove
                // ourselves before returning so no stale raw Fiber* remains.
                g_scheduler->remove_joiner(target->id(), self);
                // Issue #2498: drop off-stack orphan roots (see top-level
                // Reclaimed path above for rationale). Idempotent.
                target->release_orphan_roots();
                return finish(JoinStatus::Reclaimed);
            }
            if (self->is_cancel_requested()) {
                g_scheduler->remove_joiner(target->id(), self);
                return finish(JoinStatus::Cancelled);
            }
            if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
                g_scheduler->remove_joiner(target->id(), self);
                return finish(JoinStatus::Timeout);
            }
            // Issue #4897: inside the soft orch agent-body window the
            // BlockingIO park below is rejected (#4721), so an untimed join
            // (orch:run-workflow -> parallel-intend in an agent body)
            // returned from every "park" at once and busy-spun the worker.
            // With a single worker (--serve-async-bench Soft auto, #4877)
            // the joined task sat on that same worker and never ran: the
            // whole process hung. Take the always-resumes Explicit yield
            // there (allowed by the join-wait flag above, #4853), exactly
            // like the deadline path.
            // Issue #5528: parking is only legal where Fiber::yield accepts
            // BlockingIO — no soft orch window (#4721), no real Guard frame,
            // no held mirror. Elsewhere keep the Explicit hand-off so the
            // loop cannot arm a deadline the gate would reject.
            const auto join_snap = self->mutation_safety_snapshot();
            const bool can_park_join = has_deadline && self->deadline_park_supported() &&
                                       !self->orch_agent_boundary_active() && !join_snap.held &&
                                       join_snap.depth == 0 && join_snap.real_depth == 0;
            if (can_park_join) {
                // Issue #5528: park on the scheduler deadline instead of
                // Explicit-yield spinning. on_fiber_done writes the joiner's
                // eventfd (Scheduler::on_fiber_done joiner pass), so the park
                // is woken by target completion; the deadline re-queues it at
                // timeout. A joiner that used to occupy a full worker for the
                // whole wait now costs one wakeup.
                const auto now_park = std::chrono::steady_clock::now();
                if (now_park >= deadline) {
                    g_scheduler->remove_joiner(target->id(), self);
                    return finish(JoinStatus::Timeout);
                }
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now_park)
                        .count();
                // Clamp to a bounded slice: set_park_deadline_ms takes an int
                // and a spurious early wake simply re-parks. 60 s covers every
                // realistic join while staying far from int overflow.
                const long long park_ms = std::clamp<long long>(remaining, 1, 60000);
                // Keep a joiner that holds a thread-affine eval/exec mutex
                // on its own worker across the park (see fiber.h). The
                // window is small: pinned only while parked and restored on
                // the first resume.
                int prev_affinity = -1;
                const bool pinned = self->pin_to_running_worker(prev_affinity);
                // State Waiting before arming the deadline (see wait_fd).
                self->set_wait_kind("fiber-join", target->id());
                self->set_state(FiberState::Waiting);
                self->set_park_deadline_ms(static_cast<int>(park_ms));
                Fiber::yield(YieldReason::BlockingIO);
                self->clear_park_deadline();
                int evfd = self->eventfd();
                if (evfd >= 0) {
                    std::uint64_t val = 0;
                    while (::read(evfd, &val, sizeof(val)) > 0) {
                    }
                }
                self->set_state(FiberState::Running);
                if (pinned)
                    self->set_affinity(prev_affinity);
            } else if (has_deadline || self->orch_agent_boundary_active()) {
                // Soft orch agent-body window: BlockingIO is rejected (#4721),
                // so the deadline path falls back to Explicit yields (the
                // join-wait flag above permits them, #4853).
                Fiber::yield(YieldReason::Explicit);
            } else {
                self->set_wait_kind("fiber-join", target->id());
                self->set_state(FiberState::Waiting);
                Fiber::yield(YieldReason::BlockingIO);
                // After resume: drain eventfd (non-blocking).
                int evfd = self->eventfd();
                if (evfd >= 0) {
                    std::uint64_t val = 0;
                    while (::read(evfd, &val, sizeof(val)) > 0) {
                    }
                }
                self->set_state(FiberState::Running);
            }
        }
        g_scheduler->remove_joiner(target->id(), self);
        return finish(JoinStatus::Ok);
    }

    // Host-thread path (tests without active fiber context).
    while (!target->is_done()) {
        // Issue #3764: no-edge holder — do not sleep forever.
        if (aura::compiler::mutation_hold_budget_reject_enabled() &&
            aura_mutation_hold_no_edge_still_held() != 0) {
            const auto hs = aura::compiler::mutation_hold_live_snapshot();
            if (hs.held && hs.fiber_id == target->id()) {
                const auto d = dispose_no_edge_holder(target);
                if (d == NoEdgeHolderDispose::Reclaimed) {
                    target->release_orphan_roots();
                    return finish(JoinStatus::Reclaimed);
                }
                return finish(JoinStatus::Cancelled);
            }
        }
        // Issue #2467: same Reclaimed check on host-thread path.
        if (target->is_reclaimed()) {
            // Issue #2498: drop off-stack orphan roots (see top-level
            // Reclaimed path above for rationale). Idempotent; host
            // thread path doesn't go through scheduler but the drop
            // is independent of scheduler state.
            target->release_orphan_roots();
            return finish(JoinStatus::Reclaimed);
        }
        if (g_current_fiber && g_current_fiber->is_cancel_requested())
            return finish(JoinStatus::Cancelled);
        if (has_deadline && std::chrono::steady_clock::now() >= deadline)
            return finish(JoinStatus::Timeout);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return finish(JoinStatus::Ok);
}

JoinResult Fiber::join(std::span<Fiber* const> targets, std::optional<std::uint64_t> timeout_ms) {
    if (targets.empty())
        return JoinResult{JoinStatus::Ok, 0};

    const auto t0 = std::chrono::steady_clock::now();
    JoinResult last{JoinStatus::Ok, 0};
    for (Fiber* t : targets) {
        std::optional<std::uint64_t> remaining = timeout_ms;
        if (timeout_ms.has_value()) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - t0)
                                     .count();
            if (elapsed >= static_cast<std::int64_t>(*timeout_ms)) {
                // Issue #3050: the shared deadline can expire BETWEEN
                // per-fiber joins under load (CI jobs>1, busy hosts). A
                // remaining target may already be reclaimed-live — report
                // the real worst-case status instead of a blanket Timeout.
                // State-flag read ONLY: join(t, 0) would fire the single-
                // join reclaimed path (orphan-root release + session
                // revoke) on a body that may still be executing, and this
                // aggregate poll must stay side-effect-free — per-handle
                // cleanup in join_agents owns those (#3600 follow-up:
                // test_agent_scope join_all drained-after-release). A
                // live / done target keeps the blanket Timeout (#2153
                // wall-clock contract).
                if (t->is_reclaimed() && !t->is_done()) {
                    join_reclaim_total_.fetch_add(1, std::memory_order_relaxed);
                    last.status = JoinStatus::Reclaimed;
                    last.wait_us = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count());
                    return last;
                }
                join_timeout_total_.fetch_add(1, std::memory_order_relaxed);
                last.status = JoinStatus::Timeout;
                last.wait_us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count());
                return last;
            }
            remaining =
                static_cast<std::uint64_t>(*timeout_ms - static_cast<std::uint64_t>(elapsed));
        }
        last = join(t, remaining);
        if (last.status != JoinStatus::Ok)
            return last;
    }
    // Aggregate wait time for the batch.
    last.wait_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    return last;
}

} // namespace aura::serve
