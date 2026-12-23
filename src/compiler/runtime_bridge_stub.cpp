#include "core/scale_constants.hh"
// runtime_bridge_stub.cpp — weak bridge-hook stubs compiled into
// libaura_test_objects.so itself.
//
// Same class of bug as g_current_fiber_id_fn (fixed in runtime_ssot.cpp,
// 1ca6c8bc): libaura_test_objects.so's TUs (service.ixx, evaluator_ctor.cpp,
// scheduler.cpp, macro_expansion.cpp, ...) reference JIT-lib symbols
// (AuraJIT ctor, aura_cleanup_aot_state, aura_set_long_mutation_scheduler_hook,
// aura_macro_provenance_repin_on_steal). The strong definitions live in the
// JIT SOs (aura_jit.cpp / aura_jit_bridge.cpp) which libaura_test_objects.so
// does NOT NEEDED-link. On x86_64 CI, mold --as-needed strips the JIT lib
// from test_issue_* binaries that don't directly reference it, so the loader
// fails at load time:
//   symbol lookup error: libaura_test_objects.so: undefined symbol: _ZN4aura3jit7AuraJITC1Ev
// (rc=127; local arm64 lld keeps DT_NEEDED so it passes locally).
//
// These weak stubs live in the same .so that references the symbols, so the
// loader always resolves them. When a real JIT lib IS linked (full / light
// JIT tests), its strong definitions interpose the weak stubs and real
// behavior is preserved. Mirrors the existing weak stubs in
// aura_jit_bridge_stub.cpp (which is compiled into the JIT libs, not here).

#include "aura_jit_bridge.h"
#include "aura_jit.h"

#include <atomic>
#include <cstdint>
#include <vector>

extern "C" __attribute__((weak)) void aura_cleanup_aot_state(void* /*eval*/) {}

extern "C" __attribute__((weak)) void
aura_set_long_mutation_scheduler_hook(aura_long_mutation_scheduler_hook_fn /*fn*/) {}

// Issue #3260: process-wide stub atomics so fiber_mutation dual-write
// resolves when the full JIT bridge is not DT_NEEDED. Strong defs in
// aura_jit_bridge.cpp interpose these.
static std::atomic<std::uint64_t> g_repin_runtime_stub_total{0};
static std::atomic<std::uint64_t> g_hygiene_runtime_stub_total{0};
extern "C" __attribute__((weak)) void
aura_bump_macro_provenance_repin_on_steal_total(std::uint64_t n) {
    if (n != 0)
        g_repin_runtime_stub_total.fetch_add(n, std::memory_order_relaxed);
}
extern "C" __attribute__((weak)) void
aura_bump_hygiene_violation_prevented_on_boundary_total(std::uint64_t n) {
    if (n != 0)
        g_hygiene_runtime_stub_total.fetch_add(n, std::memory_order_relaxed);
}
extern "C" __attribute__((weak)) std::uint64_t aura_macro_provenance_repin_on_steal_total(void) {
    return g_repin_runtime_stub_total.load(std::memory_order_relaxed);
}
extern "C" __attribute__((weak)) std::uint64_t
aura_hygiene_violation_prevented_on_boundary_total(void) {
    return g_hygiene_runtime_stub_total.load(std::memory_order_relaxed);
}
extern "C" __attribute__((weak)) int
aura_macro_provenance_repin_on_steal(void* /*ev_ptr*/, std::uint64_t /*cloned_marker*/,
                                     int was_violation) {
    aura_bump_macro_provenance_repin_on_steal_total(1);
    if (was_violation)
        aura_bump_hygiene_violation_prevented_on_boundary_total(1);
    return 1;
}

// Issue #1368: aura_set_aot_metrics lives in runtime_ssot.cpp
// (libaura_tl_arena.so) so this DSO resolves it at load time. A weak
// stub here would preempt the SSOT pointer and zero-out counter
// assertions (same class as aura_aot_bump_func_table_epoch).

// Issue #1522: batch-deopt target registration. service.ixx registers the
// AuraJIT* at boot; strong def lives in aura_jit_bridge.cpp. Weak stub so
// the loader resolves it when the JIT libs are stripped (mold --as-needed).
extern "C" __attribute__((weak)) void aura_set_jit_batch_deopt_target(void* /*jit*/) {}
extern "C" __attribute__((weak)) void aura_clear_jit_batch_deopt_target(void* /*jit*/) {}

// fn-pointer hooks service.ixx / evaluator.ixx wire during boot. Strong defs
// live in aura_jit_bridge.cpp / runtime_shared.h providers; weak no-ops keep
// libaura_test_objects.so loadable standalone (CI mold --as-needed).
extern "C" __attribute__((weak)) void
aura_set_jit_unhandled_invalidate_fn(aura_jit_unhandled_invalidate_fn_t /*fn*/) {}

extern "C" __attribute__((weak)) void
aura_jit_set_macro_deopt_restore_fn(std::uint64_t (* /*fn*/)() noexcept) {}

extern "C" __attribute__((weak)) void
aura_set_linear_post_mutate_enforce_fn(aura_linear_post_mutate_enforce_fn_t /*fn*/,
                                       void* /*user_data*/) {}

extern "C" __attribute__((weak)) void
aura_set_linear_live_closure_scan_fn(aura_linear_live_closure_scan_fn_t /*fn*/,
                                     void* /*user_data*/) {}

extern "C" __attribute__((weak)) void aura_set_linear_ownership_epoch(std::uint64_t /*v*/) {}

extern "C" __attribute__((weak)) void
aura_set_lock_hooks(void (* /*lock_read*/)(void*), void (* /*unlock_read*/)(void*),
                    void (* /*lock_write*/)(void*), void (* /*unlock_write*/)(void*),
                    std::uint64_t (* /*get_version*/)(void*), void (* /*yield_boundary*/)(void*),
                    void* /*user_data*/) {}

// aura_clear_evaluator_runtime_hooks lives in runtime_ssot.cpp
// (libaura_tl_arena.so). A weak stub here would preempt the SSOT
// callback (same class as aura_set_aot_metrics).

extern "C" __attribute__((weak)) void
aura_set_top_cell_getter(std::int64_t (* /*fn*/)(void*, std::int64_t), void* /*user_data*/) {}

// Issue #4321: strong body is aura_jit_runtime.cpp. Non-JIT links
// of service.ixx need this no-op; do not stub aura_intern_keyword
// here (a weak def in test_objects would preempt the JIT body).
extern "C" __attribute__((weak)) void
aura_set_keyword_hooks(std::int64_t (* /*intern*/)(void*, const char*),
                       const char* (* /*name*/)(void*, std::int64_t), void* /*user_data*/) {}

// Issue #4603: strong body is aura_jit_runtime.cpp. A non-JIT link of the
// evaluator partition still registers the error-display arm; the no-op
// keeps that link resolvable, and the raw-dump fallback stays.
extern "C" __attribute__((weak)) void
aura_set_jit_error_display(void (* /*fn*/)(void*, std::int64_t), void* /*user*/) {}

// Issue #5176: strong body is aura_jit_runtime.cpp. A non-JIT link of the
// evaluator partition still registers the vector walk; the no-op keeps that
// link resolvable (display then keeps the raw-word fallback).
extern "C" __attribute__((weak)) void
aura_set_jit_vector_walk(int (* /*fn*/)(void*, std::int64_t, void (*)(std::int64_t, void*), void*),
                         void* /*user*/) {}

// Issue #4855: strong bodies are aura_jit_runtime.cpp. A non-JIT link of
// the evaluator partition still registers the hash-miss arm; the no-op
// keeps that link resolvable (the JIT then answers the void sentinel).
extern "C" __attribute__((weak)) void
aura_set_jit_hash_miss_error(std::int64_t (* /*fn*/)(void*, std::int64_t), void* /*user*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_hash_ref_miss_error(std::int64_t /*key_val*/) {
    return 11; // void sentinel (no evaluator wired)
}

extern "C" __attribute__((weak)) void aura_set_jit_fixnum_overflow(std::int64_t (* /*hook*/)(void*),
                                                                   void* /*user*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_fixnum_overflow_error(void) {
    return ::aura::scale::kThirtyThree; // RefError 0 when the evaluator hook is not
                                        // linked
}

// Issue #5933: no evaluator wired → generic RefError.
extern "C" __attribute__((weak)) void
aura_set_jit_cast_error(std::int64_t (* /*hook*/)(void*, std::int64_t, std::int64_t, std::int64_t),
                        void* /*user*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_cast_boundary_error(std::int64_t /*type_tag*/,
                                                                       std::int64_t /*blame*/,
                                                                       std::int64_t /*value*/) {
    return ::aura::scale::kThirtyThree; // RefError 0
}

extern "C" __attribute__((weak)) void aura_set_jit_arith_error(
    std::int64_t (* /*hook*/)(void*, std::int64_t, std::int64_t, std::int64_t, std::int64_t),
    void* /*user*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_jit_arith_type_error(std::int64_t /*op*/,
                                                                        std::int64_t /*a*/,
                                                                        std::int64_t /*b*/,
                                                                        std::int64_t /*blame*/) {
    return ::aura::scale::kThirtyThree; // RefError 0
}

// Issue #5558: strong bodies are aura_jit_runtime.cpp. A non-JIT link of
// the evaluator partition still registers the catch-cause arm; the no-op
// keeps that link resolvable (Local then copies the error word).
extern "C" __attribute__((weak)) void
aura_set_jit_error_cause(std::int64_t (* /*hook*/)(void*, std::int64_t), void* /*user*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_jit_error_cause(std::int64_t val) {
    return val;
}

// aura_get_aot_metrics / aura_set_aot_metrics live in runtime_ssot.cpp.
// aura_aot_func_table_epoch / aura_aot_bump_func_table_epoch /
// aura_set/get_aot_live_env_frame_version /
// aura_set/get_aot_live_linear_state_fingerprint live in runtime_ssot.cpp
// (same class: a weak stub here would preempt the SSOT atomic).

// Issue #2544 note: do NOT stub aura_set_aot_defuse_version here. Same class
// as aura_set_aot_metrics (comment above): an empty weak stub in
// libaura_test_objects.so preempts the strong definition in the JIT lib, so
// tests that set host defuse (e.g. exhausted-min-dirty reload paths) write
// into a no-op stub and the reload defuse check observes zero drift. Light
// JIT tests resolve this from libaura_jit_light_test_objects.so (weak stub
// in aura_jit_bridge_stub.cpp); full JIT tests get the strong definition
// from aura_jit_bridge.cpp.

extern "C" __attribute__((weak)) void aura_set_current_bridge_epoch(std::uint64_t /*v*/) {}

// aura_set_epoch_invariant_mode / aura_epoch_invariant_mode live in
// runtime_ssot.cpp (libaura_tl_arena.so).

// epoch-invariant note_* / must_deopt / v_read live in runtime_ssot.cpp.
//
// Do NOT stub aura_aot_count_live_generation_behind_slots here. A weak
// 0-return in libaura_test_objects.so is found before the strong
// runtime_ssot.cpp body in libaura_tl_arena.so (DT_NEEDED order) and
// every epoch-invariant inject AC sees behind=0. The SSOT dispatches
// through the registered JIT hook (or returns 0 when unregistered).

// Do NOT stub aura_reemit_aot_for_dirty or the owner-eval TLS accessors
// here. Same class as aura_set_aot_defuse_version above: a weak definition
// in libaura_test_objects.so is found first in ELF search order and
// preempts the strong body in libaura_jit_test_objects.so. Full-JIT tests
// then see set_reemit_candidate_fn (JIT) + reemit-returns-0 (stub) —
// split-brain, every incremental-reemit AC fails. Light/full JIT SOs
// already provide the symbol (stub vs real). Non-JIT binaries leave it
// undefined; mold --as-needed + lazy bind only fault if a path calls it.

// aura_aot_invalidate_all_stale_slots_for_eval lives in runtime_ssot.cpp.

extern "C" __attribute__((weak)) void aura_invalidate_all_closure_caches(void) {}

extern "C" __attribute__((weak)) void aura_jit_macro_introduced_lost_inc(std::uint64_t /*n*/) {}
extern "C" __attribute__((weak)) void aura_jit_macro_introduced_preserved_inc(std::uint64_t /*n*/) {
}
extern "C" __attribute__((weak)) void
aura_multi_eval_macro_marker_preserved_inc(std::uint64_t /*n*/) {}

extern "C" __attribute__((weak)) std::int64_t aura_alloc_string(const char* /*s*/) {
    return 0;
}
extern "C" __attribute__((weak)) std::int64_t aura_alloc_string_len(const char* /*bytes*/,
                                                                    std::size_t /*len*/) {
    return 0;
}
extern "C" __attribute__((weak)) const char* aura_jit_pool_string(std::size_t /*idx*/) {
    return nullptr;
}
extern "C" __attribute__((weak)) const char* aura_jit_pool_string_len(std::size_t /*idx*/,
                                                                      std::size_t* out_len) {
    if (out_len != nullptr)
        *out_len = 0;
    return nullptr;
}
extern "C" __attribute__((weak)) const char* aura_jit_string_content(std::int64_t /*val*/) {
    return nullptr;
}

// Weak AuraJIT stub ctor (+ companion symbols) so service.ixx's jit_ value
// member links when no JIT lib is present. Strong definitions in
// aura_jit.cpp interpose when a JIT lib is linked.
namespace aura::jit {

struct AuraJIT::Impl {};

__attribute__((weak)) AuraJIT::AuraJIT()
    : impl_(nullptr) {}
__attribute__((weak)) AuraJIT::~AuraJIT() = default;
__attribute__((weak)) bool AuraJIT::available() const {
    return false;
}

// service.ixx lowers via run_escape_analysis. Strong body lives in
// aura_jit.cpp (JIT SOs). Conservative all-ESCAPED when mold
// --as-needed strips the JIT lib (CI x86_64). Full/light JIT
// prepended on those test binaries interposes the real analysis.
__attribute__((weak)) void
run_escape_analysis(const std::vector<std::vector<FlatInstruction>>& /*flat_instrs*/,
                    std::uint32_t local_count, std::vector<std::uint8_t>& escape_map) {
    escape_map.assign(local_count, 1);
}

} // namespace aura::jit

// Issue-wave link rescue (lane16, at bda315cef): evaluator_fiber_mutation.cpp,
// aura_jit.cpp and evaluator_primitives_obs_eval.cpp are compiled into this SO
// and call three C bridges whose strong definitions live in the JIT TUs
// (aura_jit_bridge.cpp / aura_jit_runtime.cpp) that this SO intentionally does
// NOT compile (same class as the AuraJIT weak ctor above; full-JIT binaries
// link the strong defs and they interpose). Weak Soft-allow stubs so
// libaura_test_objects.so resolves at load time:
//  - aura_note_steal_restore_fallback: steal-restore fallback telemetry
//    note (no-op here; strong body notes the occurrence).
//  - reemit_owner_missing_reject_total_v_read: reemit owner-missing reject
//    counter read (0 here; strong body reads the live atomic).
//  - aura_macro_hygiene_production_fail_closed (Issue #3475): 0 here — the
//    Soft/Off face (consult + dirty-only deopt); strong body consults the
//    production-defaults/Full strategy atomics.
extern "C" __attribute__((weak)) void aura_note_steal_restore_fallback(void) {}
extern "C" __attribute__((weak)) std::uint64_t reemit_owner_missing_reject_total_v_read(void) {
    return 0;
}
extern "C" __attribute__((weak)) int aura_macro_hygiene_production_fail_closed(void) noexcept {
    return 0;
}
// Link round 2 (same wave, same class): four more JIT-lib bridges referenced
// from TUs compiled into this SO (root_remap_pass.ixx, hot_update_registry.cpp,
// evaluator_primitives_obs_eval.cpp) whose strong defs live in the JIT TUs this
// SO does not compile. Same Soft-allow stub semantics as the round-1 block:
extern "C" __attribute__((weak)) void aura_clear_densify_candidates(void) {}
extern "C" __attribute__((weak)) std::uint64_t aura_get_aot_emit_region_mask_preferred(void) {
    return 0;
}
extern "C" __attribute__((weak)) std::uint64_t
aura_epoch_invariant_soft_fuse_heal_no_owner_total_v_read(void) {
    return 0;
}
extern "C" __attribute__((weak)) int aura_get_require_stable_id_for_aot(void) noexcept {
    return 0;
}
