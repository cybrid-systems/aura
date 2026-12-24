#include "core/scale_constants.hh"
// Issue #2858: stub for test_concurrent to avoid C++20 module
// compilation cascade. The real definition lives in
// src/compiler/evaluator_fiber_mutation.cpp (a C++20 module
// implementation unit that requires aura_target_cxx_modules() +
// evaluator.ixx BMI to compile). test_concurrent does NOT compile
// the full evaluator module, so we provide a weak no-op stub here
// (only compiled into the test_concurrent target, not the main
// aura binary which gets the real definition).
//
// Listed in target_sources(test_concurrent ...) and the other
// light-link standalone targets (test_shape / test_spec_jit /
// test_shape_profiler_concurrency / test_jit_metrics — added
// 2026-09-18, #3868 full-tree rebuild surfaced their link rot) —
// never in target_sources(aura ...). All defs are weak: strong
// definitions in module TUs keep winning wherever compiled.

#include "compiler/aura_jit_bridge.h" // for the C-linkage declaration
#include <cstddef>
#include <cstdint>

extern "C" int aura_evaluator_bump_macro_provenance_repin_on_steal(void* /*ev_ptr*/) noexcept {
    return 0; // stub: no-op for test_concurrent
}

// Issue #2370: PerEval storm TLS lives in spec_jit_controller.cpp.
// test_concurrent does not compile that TU (or aura_jit_bridge_stub.cpp);
// the first-DSO weak stubs were removed from
// aura_jit_prim_dispatch_stub.cpp so full-JIT DSOs keep the strong TLS.
// Light-link only: nullptr means Global / process-window storm path.
extern "C" __attribute__((weak)) void aura_set_storm_eval_context(void* /*eval_ptr*/) noexcept {}
extern "C" __attribute__((weak)) void* aura_get_storm_eval_context(void) noexcept {
    return nullptr;
}

// Strong definition lives in ir_cache_pure.ixx (full-module binaries).
// test_concurrent does not compile that module.
extern "C" __attribute__((weak)) void aura_clear_partial_relower_threshold_force(void) {}

// Issue #2263 / #2964: linear_fast_path_ok() in typed_mutation_audit.h
// calls this. Strong def is typed_mutation_audit_hooks.cpp (full-module
// binaries). test_concurrent does not compile that TU — without a stub
// asan-build fails: undefined symbol aura_escape_move_gate_active.
extern "C" __attribute__((weak)) int aura_escape_move_gate_active() noexcept {
    return 0; // stub: no escape gate in the concurrent-fiber binary
}
extern "C" __attribute__((weak)) void aura_escape_move_gate_clear() noexcept {}

// typed_mutation_audit.h inlines call these. Strong defs live in
// ownership_rebind.cpp / typed_mutation_audit_hooks.cpp (full-module
// binaries). test_concurrent does not compile those TUs — without
// stubs asan-build / build-test / ubsan-smoke fail at link:
//   linear_or_dirty_roots_count_for_rebind
//   maybe_persist_typed_summary
namespace aura::compiler {
__attribute__((weak)) std::size_t linear_or_dirty_roots_count_for_rebind() noexcept {
    return 0; // stub: no live rebind roots in the concurrent-fiber binary
}
} // namespace aura::compiler

// Issue #3346: stamp last-look CS consult. Strong def lives in
// evaluator_mutation_boundary.cpp (TypeChecker-using). Light-link
// test_concurrent does not compile that TU — last-look reports match
// so builders still instantiate (Soft/Off never calls this anyway).
extern "C" __attribute__((weak)) int
aura_stamp_last_look_cs_matches(void* /*tc_handle*/, std::uint64_t /*expected_goals*/,
                                std::uint64_t /*expected_fp*/) noexcept {
    return 1; // stub: match (no TypeChecker in this binary)
}

// Last-look reject inlines clear_occurrence_persist_buffer → this C ABI.
// Strong def: evaluator_mutation_boundary.cpp. Light-link: nothing to drop.
extern "C" __attribute__((weak)) std::uint64_t
aura_clear_occurrence_persist_snapshot_tc(void* /*tc_handle*/) noexcept {
    return 0;
}

// Issue #3482: Evaluator persist clear. Strong def:
// evaluator_mutation_boundary.cpp. Light-link: no persist log to drop.
extern "C" __attribute__((weak)) void
aura_clear_occurrence_persist_buffer(void* /*ev_ptr*/) noexcept {}

// Issue #3347: live_policy / grant remirror residual CastOp persist.
// Strong def: dirty_propagation.ixx. Light-link: no persist, no pending.
extern "C" __attribute__((weak)) std::size_t
aura_force_residual_castop_undermark_into_cone() noexcept {
    return 0;
}
extern "C" __attribute__((weak)) int aura_residual_castop_undermark_pending() noexcept {
    return 0;
}
extern "C" __attribute__((weak)) void aura_reset_residual_castop_persist_for_test() noexcept {}
// Issue #3294 CI: light-link has no lifetime pin state to disarm.
extern "C" __attribute__((weak)) void aura_reset_general_object_pin_required_for_test() noexcept {}

// Stamp builders also instantiate commit_readiness_live_policy /
// commit_readiness (header-inline). Strong defs live in
// evaluator_mutation_boundary.cpp. Fail-closed: no live TC, no recover.
namespace aura::compiler::typed_audit {
struct CommitReadinessInput;
}
extern "C" __attribute__((weak)) void aura_typed_audit_fill_from_live_tc(
    void* /*ev*/, aura::compiler::typed_audit::CommitReadinessInput* /*out*/) noexcept {}
extern "C" __attribute__((weak)) bool
aura_typed_audit_try_occurrence_hard_face_full_solve_recover() noexcept {
    return false;
}
extern "C" __attribute__((weak)) void* aura_typed_audit_current_commit_type_checker() noexcept {
    return nullptr;
}

// Issue #4170: post-recover solve-status re-sample — light-link sentinel
// (kAuraTypedAuditSolveStatusUnknown; callers keep their snapshot).
extern "C" __attribute__((weak)) std::uint8_t
aura_typed_audit_recover_live_solve_status() noexcept {
    return ::aura::scale::kMaskFF;
}
extern "C" __attribute__((weak)) void
aura_typed_audit_test_seed_commit_solve_status(int /*status*/) noexcept {}

// Issue #4174: commit_readiness rollback of the truncation clear staged by
// the last recover-true (post-recover gate forces recovered=false, #3108
// re-gate sites). Strong def lives in evaluator_mutation_boundary.cpp
// (full-module binaries). test_concurrent does not compile that TU —
// without a stub asan-build fails at link: undefined reference to
// aura_typed_audit_recover_truncation_rollback (typed_mutation_audit.h
// commit_readiness_mutable call sites). No-op-safe per the ABI
// contract: no live commit TC / nothing pending → false, zero side effects.
extern "C" __attribute__((weak)) bool aura_typed_audit_recover_truncation_rollback() noexcept {
    return false;
}

// Issue #3547: light-link has no TLS Evaluator / workspace FlatAST.
extern "C" __attribute__((weak)) std::uint32_t
aura_tls_workspace_type_id(std::uint32_t /*node*/) noexcept {
    return 0;
}

// Issue #3544: aura_macro_provenance_repin_on_steal (in aura_jit_bridge.cpp)
// unwinds per-fiber hygiene slot on steal/repin. Strong def lives in
// aura_jit_bridge_stub.cpp (weak, no-op) for full/light JIT DSOs, and
// macro_expansion.cpp for module-aware builds. test_concurrent does NOT
// pull in either TU — without this stub asan-build fails to link:
//   undefined reference to `aura_unwind_fiber_hygiene_on_steal'
// (test_concurrent_clone_hygiene_depth.cpp exercises it directly).
extern "C" __attribute__((weak)) void
aura_unwind_fiber_hygiene_on_steal(std::uint32_t /*fiber_id*/) noexcept {}

namespace aura::compiler::typed_audit {
struct TypedMutationAuditEvent;
__attribute__((weak)) void maybe_persist_typed_summary(const TypedMutationAuditEvent&) noexcept {
    // stub: no mutation WAL persist (Soft / zero extra)
}
} // namespace aura::compiler::typed_audit

// ── 2026-09-18: light-link closures for the standalone shape/jit
//    metrics targets (#3868 full-tree rebuild). Strong defs live in
//    src/serve/fiber.cpp (module TU — cannot compile standalone);
//    light binaries get inert weak stubs (fail-closed / no-fiber).
extern "C" __attribute__((weak)) std::uint64_t aura_fiber_current_id() noexcept {
    return 0; // stub: no fiber context in light binaries
}
extern "C" __attribute__((weak)) int aura_production_defaults_active_probe() noexcept {
    return 0; // stub: production defaults inactive in light binaries
}
extern "C" __attribute__((weak)) int aura_production_hard_face_active_probe() noexcept {
    return 0; // Issue #3987: light-link quiet freeze-cap stays Soft
}
extern "C" __attribute__((weak)) int aura_production_densify_stale_refuse(void*) noexcept {
    return 0; // Issue #3948: light-link native densify-stale is a no-op
}
extern "C" __attribute__((weak)) void aura_note_temporary_moving_live_ptr(void*) noexcept {}
extern "C" __attribute__((weak)) void aura_unnote_temporary_moving_live_ptr(void*) noexcept {}
extern "C" __attribute__((weak)) int
aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept {
    return 0; // Issue #3951: light-link native hold-budget poll is a no-op
}
extern "C" __attribute__((weak)) int aura_jit_poll_hold_budget_safepoint() noexcept {
    return 0; // Issue #3988: light-link opcode-stride poll is a no-op
}
extern "C" __attribute__((weak)) void aura_jit_safepoint_poll() noexcept {
    // Issue #6215: light-link JIT frame STW park poll is a no-op
}
extern "C" __attribute__((weak)) std::uint64_t
aura_hot_update_force_jit_regions_mask(void) noexcept {
    return 0; // stub: no forced JIT regions in light binaries
}
extern "C" __attribute__((weak)) std::uint64_t
aura_hot_update_last_reemit_success_region_mask(void) noexcept {
    return 0; // stub: no reemit-success regions in light binaries
}
extern "C" __attribute__((weak)) int aura_hot_update_relower_success_define_active(void) noexcept {
    return 0; // stub: no relower-success define tracking in light binaries
}

// Issue #4046: aura_closure_dispatch_native_checked (aura_jit_runtime.cpp)
// consults the production densify-refuse path via these two C-linkage
// hooks. Strong defs live in arena.ixx (module unit) and
// evaluator_mutation_boundary.cpp — test_concurrent compiles neither,
// so build-test / asan-build fail at link without stubs. Fallback
// semantics mirror aura_jit_bridge_stub.cpp: no current eval identity,
// nothing resolves through a live arena → no production refuse.
extern "C" __attribute__((weak)) void* aura_current_eval_identity(void) noexcept {
    return nullptr;
}
extern "C" __attribute__((weak)) int aura_any_live_arena_resolves_object(void* /*p*/) noexcept {
    return 0;
}
// Issue #4124: NativeMovingCanary (aura_jit_runtime.cpp) calls the extern
// "C" bridge aura_bind_temporary_moving_live_ptr_any_arena, whose strong
// definition lives in arena.ixx (module unit — bind under the #3210
// inventory mutex after last_object_remap_ resolution). test_concurrent
// compiles neither arena.ixx nor its consumers, so asan-build fails at
// link without a stub. NULL is exactly the documented no-arena fallback:
// the canary skips bind and proceeds unnoted (no Moving densify here).
extern "C" __attribute__((weak)) void*
aura_bind_temporary_moving_live_ptr_any_arena(void* /*p*/) noexcept {
    return nullptr;
}
// Issue #4110: runtime_ssot.cpp's aura_hash_stamp_new_table_owner (the
// hash stamp helper) consults aura_jit_owner_capability_tenant, whose
// strong definition lives in service.ixx (module unit). test_shape /
// test_shape_profiler_concurrency compile runtime_ssot.cpp + these stubs
// without service.ixx — stub returns tenant 0 (no principal), matching
// the unstamped resize default the tables already use.
extern "C" __attribute__((weak)) std::uint64_t aura_jit_owner_capability_tenant(void) noexcept {
    return 0;
}

// Float-pool owner / mint hooks: light-link fallback (no service.ixx) →
// tenant 0, no window charge. Strong defs in service.ixx.
extern "C" __attribute__((weak)) std::uint64_t aura_jit_float_owner_tenant(void) noexcept {
    return 0;
}
extern "C" __attribute__((weak)) void aura_jit_note_float_mint(void) noexcept {}

// Issue #4567: aura_jit.cpp registers aura_check_shape_guard as a JIT
// runtime symbol; the strong def lives in spec_jit_controller.cpp,
// which the light-link targets do not compile — without this stub
// asan-build / ubsan-smoke fail at link (undefined reference from
// AuraJIT::Impl::init). These binaries never compile a function with
// a shape map, and a null/absent map is defined to match, so the
// stub reports "guard passes".
extern "C" __attribute__((weak)) int aura_check_shape_guard(const std::int64_t* /*args*/,
                                                            std::uint32_t /*arg_count*/,
                                                            const std::uint8_t* /*shape_map*/,
                                                            std::uint32_t /*map_size*/) {
    return 1;
}

// Issue #5791: aura_jit_bridge.cpp brackets a compiler waitpid with
// aura::compiler::TwPlainPark (declared in compiler/tw_plain_park.h). The
// strong definition lives in evaluator_eval_flat.cpp (a module-adjacent
// typed-audit TU the light-link targets do not compile), so test_concurrent
// failed to link:
//   mold: error: undefined symbol: aura_tw_plain_park_begin/_end
// The park certifies the plain tree-walker segment across a blocking wait;
// these binaries run no evaluator walker, so begin() has nothing to certify
// and returns 0. Strong definitions still win wherever the evaluator is
// linked (test_ir / the aura binary).
extern "C" __attribute__((weak)) int aura_tw_plain_park_begin() noexcept {
    return 0; // stub: no plain tree-walker segment in this binary
}
extern "C" __attribute__((weak)) void aura_tw_plain_park_end(int /*parked*/) noexcept {}
