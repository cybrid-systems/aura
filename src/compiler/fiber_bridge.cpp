// fiber_bridge.cpp — C-linkage shims for the
// per-fiber migration / GC safepoint / mutation
// boundary hooks used by Fiber::check_gc_safepoint
// (from src/serve/fiber.cpp) + Fiber::resume().
//
// This file is intentionally NOT a module partition —
// it's a standalone .cpp so non-module binaries
// (test_concurrent, test_issue_*) can include it
// directly via the CMake source list.
//
// Module binaries (aura, test_ir, aura_test_objects)
// also link this file; the weak no-op stubs below are
// overridden by the strong implementations in
// evaluator_fiber_mutation.cpp.
//
// Issue #451's aura_fiber_static_gc_pause_attributed_to_mutation
// lives in fiber.cpp (next to the static counter).


#include "core/gc_hooks.h" // Issue #2377: steal_complete_entry_missing

#include <cstdio>
#include <cstdlib>

import std;

// Issue #2372 / #2377: weak force-deopt / steal-complete no-ops must not
// silently continue under production (multi-worker builds must resolve
// the strong ABI in evaluator_fiber_mutation.cpp / aura_jit_bridge.cpp).
// Forward declare the production Soft lock probe (defined in serve/fiber.cpp).
namespace aura::serve {
[[nodiscard]] bool steal_snapshot_soft_production_locked() noexcept;
}

extern "C" {

// Issue #5561: host-frame owner. Strong def in aot_host_abi.cpp overrides
// this when the host AOT ABI is linked. Embeds keep the no-op.
__attribute__((weak)) void aura_host_bind_owner(void*) {}

// Issue #438: per-thread mutation boundary depth.
// Issue #3619: weak stub — light-link units treat the no-edge+held
// residual as clear (observe-only). Strong def in fiber.cpp.
__attribute__((weak)) int aura_mutation_hold_no_edge_still_held(void) {
    return 0;
}

__attribute__((weak)) std::size_t aura_evaluator_mutation_boundary_depth() {
    return 0;
}

// Issue #4870: soft orch boundary depth (weak stub; strong def in
// evaluator_fiber_mutation.cpp). Light-link hosts have no soft frame.
__attribute__((weak)) std::size_t aura_evaluator_soft_boundary_depth() {
    return 0;
}

// Issue #2114: outermost MutationBoundaryGuard held flag (weak stub).
__attribute__((weak)) int aura_evaluator_mutation_boundary_held() {
    return 0;
}

// Issue #4721: real-vs-soft boundary split for the messaging gates (weak
// stubs). Light-link hosts have no Evaluator, hence no mutation stack:
// nothing is "real", and the soft-only window cannot exist — both 0 keeps
// every gate on its pre-#4721 quiet path.
__attribute__((weak)) std::size_t
aura_evaluator_mutation_stack_real_depth_from_ptr(void* /*mutation_stack_storage*/) noexcept {
    return 0;
}
__attribute__((weak)) int aura_evaluator_mutation_boundary_this_fiber_real() noexcept {
    return 0;
}
__attribute__((weak)) int aura_evaluator_mutation_boundary_held_nonlocal() noexcept {
    return 0;
}

// Issue #2849: process-wide held enter/exit weak no-ops (Evaluator not linked).
__attribute__((weak)) void aura_process_mutation_boundary_held_enter() noexcept {}
__attribute__((weak)) void aura_process_mutation_boundary_held_exit() noexcept {}
// Issue #2956: mirror canary weak stubs (light-link without evaluator_fiber_mutation).
__attribute__((weak)) std::uint32_t aura_process_mutation_boundary_held_count() noexcept {
    return 0;
}
__attribute__((weak)) int aura_mutation_boundary_assert_mirrors_consistent(int, int, int) noexcept {
    return 1; // consistent / no-op
}
__attribute__((weak)) std::uint64_t aura_mutation_mirror_inconsistency_hard_total() noexcept {
    return 0;
}
__attribute__((weak)) std::uint64_t aura_mutation_mirror_inconsistency_soft_total() noexcept {
    return 0;
}

// Issue #2347: weak no-op when Evaluator not linked (mailbox Strict force path).
extern "C" __attribute__((weak)) void aura_evaluator_mark_outermost_mutation_failed() noexcept {}

// Issue #3485: mailbox SLO live face for hold-budget. Strong def in
// fiber.cpp (includes mailbox). Light-link: p99 face absent → not over.
namespace aura::compiler {
    __attribute__((weak)) bool mutation_hold_mailbox_slo_live() noexcept {
        return false;
    }
} // namespace aura::compiler

// Issue #2720: P0 holder-degrade weak stub (same pattern as
// aura_evaluator_mark_outermost_mutation_failed above — provided when
// fiber_bridge.cpp is linked without evaluator_fiber_mutation.cpp).
extern "C" __attribute__((weak)) void
aura_evaluator_force_degrade_outermost_holder(std::uint64_t) noexcept {}

// Issue #2726 / #2958: hold-budget cancel weak no-op (strong in fiber.cpp).
extern "C" __attribute__((weak)) int aura_fiber_request_hold_budget_cancel(std::uint64_t) noexcept {
    return 0;
}

// Issue #3223: urgent inbody poll weak no-op (strong in fiber.cpp).
extern "C" __attribute__((weak)) int aura_fiber_request_urgent_inbody_poll(std::uint64_t) noexcept {
    return 0;
}

// Issue #3048: session-mid lookup weak no-op (strong in fiber.cpp).
extern "C" __attribute__((weak)) std::uint64_t aura_fiber_session_mid(std::uint64_t) noexcept {
    return 0;
}

extern "C" __attribute__((weak)) void aura_fiber_clear_session_mid(std::uint64_t) noexcept {}

// Issue #2932: hold-budget forced fail-closed at safepoint weak no-op
// (strong def in evaluator_fiber_mutation.cpp).
extern "C" __attribute__((weak)) int
aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept {
    return 0;
}
// Issue #3988: light-link opcode-stride poll is a no-op.
extern "C" __attribute__((weak)) int aura_jit_poll_hold_budget_safepoint() noexcept {
    return 0;
}
// Issue #6215: light-link JIT frame STW park poll is a no-op.
extern "C" __attribute__((weak)) void aura_jit_safepoint_poll() noexcept {}

// Issue #3948: light-link native densify-stale refuse is a no-op (TW
// helper lives in evaluator_eval_flat.cpp).
extern "C" __attribute__((weak)) int aura_production_densify_stale_refuse(void*) noexcept {
    return 0;
}
extern "C" __attribute__((weak)) void aura_note_temporary_moving_live_ptr(void*) noexcept {}
extern "C" __attribute__((weak)) void aura_unnote_temporary_moving_live_ptr(void*) noexcept {}

// Issue #3071: in-body window watchdog weak no-op (strong in fiber.cpp).
extern "C" __attribute__((weak)) int aura_hold_budget_poll_inbody_window(void) noexcept {
    return 0;
}
// Issue #3588: busy-path poll weak no-op (strong in fiber.cpp).
extern "C" __attribute__((weak)) int aura_hold_budget_poll_busy_path(void) noexcept {
    return 0;
}
// Issue #3194: weak no-op when Evaluator not linked.
extern "C" __attribute__((weak)) void
aura_evaluator_force_release_outermost_holder(std::uint64_t) noexcept {}
// Issue #3222: sketch-named alias; weak no-op when Evaluator not linked.
extern "C" __attribute__((weak)) void
aura_evaluator_force_unlock_outermost_holder(std::uint64_t) noexcept {}
extern "C" __attribute__((weak)) int aura_hold_budget_cancel_armed(void) noexcept {
    return 0;
}

// Issue #2721: per-victim evaluator_id getter weak stub (returns
// nullptr — steal_safety.cpp already handles nullptr by skipping the
// GC defer check). Strong def lives in src/serve/fiber.cpp.
extern "C" __attribute__((weak)) void* aura_fiber_evaluator_id_for_steal_safety(void*) noexcept {
    return nullptr;
}

// Issue #588: per-fiber stack depth probe (weak stub).
__attribute__((weak)) std::size_t
aura_evaluator_mutation_stack_depth_from_ptr(void* /*mutation_stack_storage*/) {
    return 0;
}

// Issue #439: GC safepoint request.
__attribute__((weak)) int aura_evaluator_request_gc_safepoint() {
    return 0;
}

// Issue #439: GC safepoint wait.
__attribute__((weak)) void aura_evaluator_wait_for_safepoint(std::uint64_t /*timeout_ms*/) {}

// Issue #683 / #3343: linear ownership probe on fiber steal.
// Weak no-op is Soft / light-link only. Under the production lock the
// empty body MUST NOT silently return (that skips ownership probe +
// escape clear + invalidate_gen). Abort so a mis-linked production
// binary fails closed — same shape as steal-complete (#2377).
__attribute__((weak, used)) void aura_evaluator_probe_linear_on_steal() {
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr, "FATAL: weak aura_evaluator_probe_linear_on_steal resolved under "
                             "production (#3343); multi-worker builds must link the strong "
                             "linear-on-steal ABI (ownership probe + escape clear + invalidate)\n");
        std::abort();
    }
}

// Issue #2203 / #2377: steal-complete single entry (strong def in
// evaluator_fiber_mutation.cpp runs Panic clear → residual → LayoutStamp
// → linear/outermost as one transaction). Weak stub keeps light test
// binaries resolving without the evaluator TU.
//
// Issue #2377 AC1/AC3: under production Soft lock the weak no-op MUST
// NOT silently return (that skips residual #2314 + stamp #2351). Abort
// so mis-linked multi-worker production builds fail closed. Light /
// AURA_SANDBOX=off binaries bump steal_complete_entry_missing_total.
__attribute__((weak, used)) void aura_evaluator_on_steal_complete(void* /*fiber_ptr*/) {
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr, "FATAL: weak aura_evaluator_on_steal_complete resolved under "
                             "production (#2377); multi-worker builds must link the strong "
                             "steal-complete ABI (Panic clear + residual + LayoutStamp)\n");
        std::abort();
    }
    aura::gc_hooks::bump_steal_complete_entry_missing_total();
}

// Issue #2955: weak strong-identity markers (return 0 = not production-strong).
// Strong defs live next to the real steal/mutation implementations.
// Production self-check requires all markers == 1 before multi-worker Ready.
extern "C" __attribute__((weak, used)) int aura_abi_strong_steal_complete_v(void) noexcept {
    return 0;
}
extern "C" __attribute__((weak, used)) int aura_abi_strong_fiber_eval_id_v(void) noexcept {
    return 0;
}
extern "C" __attribute__((weak, used)) int aura_abi_strong_mutation_held_v(void) noexcept {
    return 0;
}
extern "C" __attribute__((weak, used)) int
aura_abi_strong_mutation_depth_from_ptr_v(void) noexcept {
    return 0;
}
// Issue #3343: weak marker for steal linear-probe ABI (0 = not strong).
extern "C" __attribute__((weak, used)) int aura_abi_strong_probe_linear_on_steal_v(void) noexcept {
    return 0;
}
// Issue #3419: weak marker for JIT typed-entry ABI (0 = stub / not strong).
extern "C" __attribute__((weak, used)) int aura_abi_strong_ir_typed_entry_v(void) noexcept {
    return 0;
}

// Issue #2310 / #2372: fail-closed force-deopt on steal snapshot
// inconsistency. Strong def in evaluator_fiber_mutation.cpp (with
// Evaluator module access — bumps per-CompilerMetrics counter + runs
// refresh). aura_jit_bridge.cpp provides a file-level atomic fallback
// when the module TU is not linked. This weak stub keeps non-evaluator
// link units (test_concurrent / test_issue_*) resolving without dragging
// the full module into their link unit.
//
// Issue #2372 AC2: under production Soft lock the weak no-op MUST NOT
// silently return (that would resume generation-behind code after a
// mismatch bump). Abort so mis-linked multi-worker production builds
// fail closed. Light/test binaries without production lock still get
// the empty no-op for link ergonomics.
__attribute__((weak, used)) void
aura_force_deopt_on_steal_snapshot_mismatch(void* /*fiber_ptr*/) noexcept {
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr, "FATAL: weak aura_force_deopt_on_steal_snapshot_mismatch resolved "
                             "under production (#2372); multi-worker builds must link the "
                             "strong force-deopt ABI\n");
        std::abort();
    }
}

// Issue #485: deferred steal violation + resume migration.
__attribute__((weak)) void aura_evaluator_bump_steal_deferred_violation() {}
__attribute__((weak)) void aura_evaluator_bump_mutation_steal_attempt() {}
__attribute__((weak)) void aura_evaluator_resume_fiber_migration() {}
// Issue #2677: LayoutStamp resume check (weak no-op for light link units).
// Strong def in evaluator_fiber_mutation.cpp compares fiber-stored
// LayoutStamp against worker-side Evaluator::current_layout_stamp() and
// bumps per-CompilerMetrics + Fiber::bump_layout_stamp_resume_mismatch
// on mismatch. Returns 0 = fresh / 1 = mismatch (already counted).
__attribute__((weak, used)) int
aura_evaluator_check_resume_layout_stamp(void* /*fiber_ptr*/) noexcept {
    return 0; // no evaluator → always fresh
}
// Issue #1490: post-yield EnvFrame/bridge_epoch refresh (strong def in
// evaluator_fiber_mutation.cpp).
__attribute__((weak, used)) void aura_evaluator_post_resume_refresh() {}

// Issue #812: steal + arena/GC safepoint coordination (worker.cpp).
// Strong defs live in evaluator_fiber_mutation.cpp; weak no-ops keep
// test_concurrent / other non-evaluator link units happy.
// `used` prevents --gc-sections from dropping empty weak stubs before
// resolution (observed as undefined symbol under ASAN+lld rebuilds).
__attribute__((weak, used)) void aura_evaluator_bump_steal_arena_yield() {}
__attribute__((weak, used)) void aura_evaluator_bump_steal_outermost_enforced() {}

// aura_evaluator_on_fiber_join (referenced from src/serve/fiber.cpp:606
// in Fiber::join lambda). Strong definition lives in
// evaluator_fiber_mutation.cpp (module). Weak no-op here so non-module
// binaries (test_concurrent, test_issue_*) link without dragging the
// full module into their link unit.
__attribute__((weak, used)) void aura_evaluator_on_fiber_join(void* /*joined_fiber*/) {}
// Issue #3563: Reclaimed / fiber-stack join session revoke. Weak no-op
// when evaluator is not linked.
__attribute__((weak, used)) void
aura_evaluator_on_fiber_join_session_revoke(void* /*joined_fiber*/) {}

// Issue #4697: pending thread-fiber body root (CLI thread backend).
// Strong definition in evaluator_fiber_mutation.cpp: it raises the
// evaluator's pinned-closure watermark over the pending fiber's body
// closure id so the tree-walker reclaim cannot erase it before the worker
// thread applies it (body never ran / fiber:join returned void). Weak
// no-op keeps link units without the evaluator module happy; the used
// attribute prevents --gc-sections from dropping the empty weak body
// before resolution.
__attribute__((weak, used)) void aura_fiber_root_pending_body(void* evaluator,
                                                              std::uint64_t closure_id,
                                                              std::uint64_t fiber_id) noexcept {
    (void)evaluator;
    (void)closure_id;
    (void)fiber_id;
}
__attribute__((weak, used)) void aura_fiber_release_pending_body(void* evaluator,
                                                                 std::uint64_t fiber_id) noexcept {
    (void)evaluator;
    (void)fiber_id;
}
// Issue #4698: pending scheduler-backend fiber body root (serve-async).
// Strong definition in evaluator_fiber_mutation.cpp: it raises the
// evaluator's pinned-closure watermark over every closure allocated so
// far (the pending body closure is the newest tree-walker closure), so
// the tree-walker reclaim cannot erase it before the worker thread
// applies it (body never ran / fiber:join returned void). Weak no-op
// keeps link units without the evaluator module happy.
__attribute__((weak, used)) void aura_fiber_root_pending_body_latest(void* evaluator) noexcept {
    (void)evaluator;
}
__attribute__((weak, used)) void aura_fiber_release_pending_body_latest(void* evaluator) noexcept {
    (void)evaluator;
}
__attribute__((weak, used)) void aura_fiber_note_spawn_body(std::uint64_t closure_id) noexcept {
    (void)closure_id;
}
__attribute__((weak, used)) std::uint64_t aura_fiber_take_spawn_body() noexcept {
    return 0;
}
__attribute__((weak, used)) std::uint64_t
aura_fiber_root_pending_closure(void* evaluator, std::uint64_t closure_id) noexcept {
    (void)evaluator;
    return closure_id;
}
__attribute__((weak, used)) void
aura_fiber_release_pending_closure(void* evaluator, std::uint64_t closure_id) noexcept {
    (void)evaluator;
    (void)closure_id;
}
__attribute__((weak, used)) void
aura_collect_pending_body_closures(const void* evaluator,
                                   std::vector<std::uint64_t>& out) noexcept {
    (void)evaluator;
    (void)out;
}
// Issue #4706: tree-walker root segment hand-off (strong definitions in
// evaluator_eval_flat.cpp). Without the evaluator module there are no
// walker roots, so detach reports an empty segment and attach/free are
// no-ops; the fiber path then behaves exactly as before.
// Issue #4713: a fiber's root segment lives in the evaluator's process
// registry; without the evaluator there is nothing to register.
__attribute__((weak, used)) void* aura_tw_roots_new() noexcept {
    return nullptr;
}
__attribute__((weak, used)) void* aura_tw_roots_detach() noexcept {
    return nullptr;
}
__attribute__((weak, used)) void aura_tw_safepoint() noexcept {}
// Issue #4747: no evaluator linked -> no plain tree-walker thread to defer to.
__attribute__((weak, used)) int aura_tw_plain_walkers_other() noexcept {
    return 0;
}
__attribute__((weak, used)) std::uint64_t aura_tw_registry_reclaim_total() noexcept {
    return 0;
}
__attribute__((weak, used)) std::uint64_t aura_tw_registry_cross_marks_total() noexcept {
    return 0;
}
__attribute__((weak, used)) void aura_tw_roots_attach(void* /*state*/) noexcept {}
__attribute__((weak, used)) void aura_tw_roots_free(void* /*state*/) noexcept {}

// Issue #6226: per-fiber FrameStack hand-off (strong definitions in stackmap.cpp).
// Without the stackmap TU, fibers keep the worker thread_local FrameStack.
__attribute__((weak, used)) void* aura_fiber_frame_stack_new() {
    return nullptr;
}
__attribute__((weak, used)) void aura_fiber_frame_stack_free(void*) {}
__attribute__((weak, used)) void* aura_fiber_frame_stack_bind(void*) {
    return nullptr;
}

// Issue #1880 / #2118: orch agent body try_acquire (strong defs in evaluator_fiber_mutation.cpp).
__attribute__((weak, used)) int aura_orch_agent_body_try_acquire() {
    return 0; // no evaluator → allow body
}
__attribute__((weak, used)) int aura_orch_agent_body_try_acquire_ex(int /*register_soft*/) {
    return 0;
}
__attribute__((weak, used)) void aura_orch_agent_body_release_guard() {}
__attribute__((weak, used)) void aura_orch_note_agent_steal_skipped_boundary() {}

// Issue #2884: agent_send_safe handoff hook (strong def in
// evaluator_fiber_mutation.cpp). Weak no-op: without an evaluator, treat
// handoff as failed so callers still get HandoffRequired (not silent Ok).
__attribute__((weak, used)) int
aura_orch_agent_send_handoff(void* /*evaluator*/, std::uint64_t /*node_id*/,
                             std::uint64_t* /*out_token*/) noexcept {
    return 0;
}

// Issue #2010: mailbox backpressure → orch dashboard (strong def in
// evaluator_fiber_mutation.cpp when evaluator/orch is linked).
__attribute__((weak, used)) void aura_orch_note_mailbox_backpressure() {}

// Issue #2397: reclaimed still-running / body-retired → orch dashboard
// (strong defs in evaluator_fiber_mutation.cpp when orch is linked).
__attribute__((weak, used)) void aura_orch_note_join_drain_reclaim_still_running() {}
__attribute__((weak, used)) void aura_orch_note_join_drain_reclaim_body_retired() {}
__attribute__((weak, used)) void aura_orch_note_join_drain_reclaim_still_running_drop() {}

// Issue #2491: install TenantScope at Fiber::resume entry from the
// fiber's assigned_tenant_id (when set + production sandbox active).
// Strong def in evaluator_fiber_mutation.cpp installs the RAII scope
// and bumps tenant_scope_mismatch_total when current capability_tenant_id_
// != assigned_tenant_id_. Weak no-op keeps non-evaluator link units
// (test_concurrent / test_issue_*) resolving without dragging the full
// module into their link unit.
//
// Issue #3275: under the production lock the weak no-op MUST NOT silently
// return — a production multi-tenant binary that links serve / orch without
// the Evaluator strong symbols would run fiber resumes under the worker's
// ambient capability_tenant_id_ (assigned_tenant never rebound), silently
// skipping principal isolation. Abort so mis-linked production builds fail
// closed. Soft / AURA_SANDBOX=off / light-link binaries bump
// tenant_scope_resume_missing_total and no-op (contract preserved).
__attribute__((weak, used)) void aura_fiber_install_tenant_scope_for_resume(void* /*fiber_ptr*/) {
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr,
                     "FATAL: weak aura_fiber_install_tenant_scope_for_resume resolved under "
                     "production (#3275); multi-tenant builds must link the strong TenantScope "
                     "ABI (evaluator_fiber_mutation.cpp)\n");
        std::abort();
    }
    aura::gc_hooks::bump_tenant_scope_resume_missing_total();
}
// Issue #2491 / #3275: release TenantScope after fiber yields back to worker
// (scope dtor restores previous principal). Weak no-op keeps test binaries
// linking without Evaluator module; under the production lock it aborts
// (same fail-closed shape as install — a production binary resolving this
// weak body would leave the worker principal un-restored after resume).
__attribute__((weak, used)) void aura_fiber_release_tenant_scope_after_yield() {
    if (aura::serve::steal_snapshot_soft_production_locked()) {
        std::fprintf(stderr,
                     "FATAL: weak aura_fiber_release_tenant_scope_after_yield resolved under "
                     "production (#3275)\n");
        std::abort();
    }
    aura::gc_hooks::bump_tenant_scope_resume_missing_total();
}

// Issue #4098: boundary-note reconcile / yield clear. Strong defs in
// evaluator_fiber_mutation.cpp. Weak no-op when the evaluator is not
// linked (light-link); those units do not publish a boundary note.
__attribute__((weak, used)) void
aura_fiber_reconcile_boundary_audit_on_resume(void* /*fiber_ptr*/) noexcept {}
__attribute__((weak, used)) void aura_fiber_clear_boundary_audit_after_yield() noexcept {}

// Issue #3275: strong-identity marker for the tenant-scope resume ABI.
// Weak stub returns 0 (not production-strong); the strong def in
// evaluator_fiber_mutation.cpp returns 1. Production self-check
// (runtime_production_abi.cpp) requires this marker == 1 before
// multi-worker / production Ready, so a link set that resolves the weak
// no-op fails at startup instead of silently bypassing principal rebind.
extern "C" __attribute__((weak, used)) int aura_abi_strong_tenant_scope_resume_v(void) noexcept {
    return 0;
}

} // extern "C"