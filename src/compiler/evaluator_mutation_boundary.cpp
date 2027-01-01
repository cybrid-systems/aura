// evaluator_mutation_boundary.cpp — Wave 3a/4: MutationBoundaryGuard + enter/exit_mutation_boundary
// out-of-line aura.compiler.evaluator module partition.
//
// Nested class declaration remains in evaluator.ixx (needs private Evaluator
// access). Heavy RAII paths (try_acquire, AcquireTag ctor, dtor, move,
// enable_fine_rollback) and enter/exit_mutation_boundary live here so
// evaluator.ixx stays a thinner interface.
//
// ═══════════════════════════════════════════════════════════════════════════
// OWNERSHIP BOUNDARY (Issue #2678)
// ═══════════════════════════════════════════════════════════════════════════
// This file is fragile to accidental truncation under C++20 module merge.
// Module import block MUST be contiguous after `module aura.compiler.evaluator;`
// (see module_import_contiguity.py). Critical-path sections:
//
//   1. try_acquire / try_acquire_for_region    (~L1024-1272)
//   2. enter/exit_mutation_boundary             (~L155-987)
//   3. MutationBoundaryGuard methods            (~L1024-1848)
//   4. Phase-5 densify + layout-stamp fence    (~L2083-3278)
//   5. restamp_all_pins_for_arena (call site)  (~L1848)
//
// DO NOT split this file unless adding an explicit ownership boundary marker
// at the top of each new TU. LifetimePin SSOT is lifetime_pin.hh (sharded
// registry, #2342/#2375); lifetime_pin.ixx only re-exports. Do not both
// #include and import the pin API in this TU (GCC module ambiguity).
// See module_import_contiguity.py for lint gate.
//
// Issue #3217 deny-path stamp order (all abort variants, including
// composite / nested / lockless-child / linear-synth / densify force /
// AOT hot-update fail):
//   1. structural restore / dual-topology abort
//   2. coercion / occurrence / proof clear
//   3. THEN record_boundary_deny_after_restore / capture_* / SE
// Forbidden: Success stamp then rollback; SE deny before restore completes.
// ═══════════════════════════════════════════════════════════════════════════
module;
#include "core/scale_constants.hh"
// Issue #221: PCV header in GMF (same as evaluator.ixx) so enter_mutation_boundary
// can name PersistentChildVector in the checkpoint snapshot type.
#include "../core/persistent_child_vector.hh"
#include "../core/layout_stamp.hh"        // Issue #2170: LayoutStamp capture + publisher
#include "../reflect/hygiene_validate.hh" // Issue #3637: MutationReflectHealth boundary backstop
#include "hash_meta.h"                    // FNV constants (#901)
// lifetime_pin.hh omitted: import aura.core.lifetime_pin provides
// restamp_all_pins_for_arena; dual include+import makes the call ambiguous.
#include "../core/workspace_epoch.hh"    // Issue #2170: current_mutation_epoch() for capture
#include "coercion_provenance_policy.hh" // Issue #2640: g_coercion_provenance_miss_force_audit_total + blame_soft_escalate_* + consume_provenance_miss_for_boundary
#include "observability_metrics.h"
#include "workspace_concurrent_policy.hh" // Issue #2990 ConcurrentMutationPolicy
#include "lock_order_audit.h"
#include <atomic>           // Issue #3268: atomic_ref on caller-owned success flag
#include "gc_coord_scope.h" // Issue #2131: pin → cascade → audit
#include "core/gc_hooks.h"
#include "core/resource_quota.hh"
#include "../core/lifetime_consistency_proof.hh" // Issue #2888: unified proof
#include "security_capabilities.h"               // aura_fiber_current_id
#include "aura_jit_bridge.h"                     // aura_invoke_long_mutation_scheduler_hook
#include "ownership_escape_lowering_gate.h" // Issue #2309: aura_escape_move_gate_clear + rollback counter
#include "compiler/ownership_rebind.h" // Issue #2695: unified OwnershipEnv rebind API post-densify/steal/Agent
                                       // + aura_aot_func_table_epoch +
                                       //   aura_jit_batch_deopt_for (+ empty-name
                                       //   deopt-all, Issue #2162)
#include "compiler/hot_update_registry.hh"   // Issue #2090: AuraJITHotUpdateRegistry
                                             //   C-linkage shims —
                                             // aura_hot_update_should_throttle_reemit
                                             // aura_hot_update_on_reemit_throttled
                                             // aura_hot_update_notify_epoch_bump
                                             // aura_hot_update_reemit_provider_wired
                                             // aura_reemit_aot_for_dirty
                                             // Issue #3026 observe_residual_force_stale
#include "typed_mutation_audit.h"            // Issue #1589 / #1614 / #1894 / #2145 / #2964
#include "compiler/mutate_type_gate.hh"      // Issue #4357: light rebind refuses hard gate
#include "compiler/dce_elided_deopt_meta.h"  // Issue #3547: invalidate_elided_cast_deopt_meta
#include "linear_occurrence_mutate_stats.h"  // Issue #2964: record_revalidate_hit on force
#include "core/sandbox.hh"                   // Issue #2145 Strict hard-gate
#include "core/provenance_tracker.hh"        // Issue #2222: boundary LinearEnforce Strict hold
#include "core/arena_auto_policy_stats.h"    // in_render_hotpath
#include "core/address_bits.hh"              // Issue #4936: moving pointer slots
#include "core/densify_consistency_report.h" // Issue #2341: DensifyConsistencyReport + counter
#include "core/moving_densify_health.hh"     // Issue #2619: Agent Moving densify health
#include "mutation_boundary_shared_exit.h"   // Issue #2600: shared exit helper (soft + full Guard)
#include "core/post_compact_lifecycle.hh"    // Issue #2436: canonical post-compact order
#include "compiler/frame_budget.hh"          // Issue #2137 frame-budget cascade isolation
#include "compiler/mutation_hold_budget.h"   // Issue #2313: mutation_hold_budget_us()
#include "serve/fiber.h"                     // Issue #2184: publish MutationSafetySnapshot
#include "serve/steal_safety.h" // Issue #3288: production residual sticky-fail continuous gate
#include "serve/multi_fiber_mailbox.h"             // Issue #2347: clear recv boundary reject window
#include "compiler/shape_profiler.h"               // Issue #2255: current_global_shape_version
#include "orch/security_schedule_gate.h"           // Issue #2630: evaluate_security_schedule admit
#include "compiler/mutation_concurrency_health.hh" // Issue #2985: health admit gate
#include "compiler/castop_density_policy.hh" // Issue #3699: density streak gate reject pending
#include "core/ownership.hh"                 // Issue #4936: NoCopy
// Issue #3102: import aura.compiler.dirty_propagation. The 3 abort sites plus
// boundary enter call aura::compiler::dirty::truncate_type_cone_to_size plus
// force_dead_coercion_elim_into_cone plus bump_dead_coercion_decision_invalidate.
// Every other .cpp in this project already imports it. Without this import
// the aura.compiler.dirty namespace is undeclared and the ASAN build fails.
import aura.compiler.dirty_propagation;
#include "core/cpp26_contract_stats.h"
#include <chrono>
#include <ranges>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <array>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "ir_cache_boundary_restamp.hh" // Issue #4377: post-exit defuse on stores
#include "core/runtime_config.hh"
module aura.compiler.evaluator;
// Issue #2678: module import block MUST be contiguous after
// `module aura.compiler.evaluator;` — see module_import_contiguity.py.
// Do NOT add blank lines between import statements (triggers module contiguity
// rule violation + linter reject). Inline comments on the same line are OK.
import aura.core.lifetime_pin;
import aura.compiler.coercion_map;            // Issue #2102: provenance-miss force-audit
import aura.compiler.root_remap_pass;         // Issue #2341: last_root_remap_any_fail
import aura.compiler.ir_soa;                  // Issue #2432: current_ir_soa_generation_fence
import aura.compiler.type_checker;            // Issue #2608: maybe_persist_occurrence_snapshot
import aura.compiler.optimization_passes;     // Issue #2674: layered evidence-coherence
#include "compiler/mutation_guard_helpers.hh" // Issue #3122: structured abort result
// Issue #2724 / #2754 counters + regions_disjoint (+ cone mask-AND) live
// in mutation_hold_budget.h (shared with query:mutation-boundary-hold-stats).
extern "C" void aura_periodic_epoch_invariant_walk_if_due(void);
// Issue #2928: residual remount tick (aura_jit_runtime.cpp; weak stub light-link).
extern "C" std::uint64_t aura_residual_remount_budget_default() noexcept;
extern "C" void aura_residual_live_closure_remount_tick(std::uint64_t budget);
extern "C" int aura_residual_remount_tick_coalesce(std::uint64_t budget);
extern "C" void aura_residual_remount_note_boundary_exit();
// Issue #2950: pure-anon bg remount drain (BoundaryExit safe site).
extern "C" void aura_pure_anon_bg_remount_drain(std::uint64_t max_n) noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_pending() noexcept;
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_base() noexcept;
// Issue #3342: production heal amortize on outermost failure.
extern "C" void aura_pure_anon_maybe_heal_starved(void) noexcept;
// Issue #3194: TLS outermost Guard so same-fiber inbody poll can
// reuse #3118 force_release_hold_after_cancel_ (unlock + depth 0)
// without a process-wide Guard pointer (cross-fiber unique_lock
// unlock is UB). Nested / inert never publish.
static thread_local aura::compiler::Evaluator::MutationBoundaryGuard* g_tls_outermost_guard =
    nullptr;
// Issue #5274: CLI thread-fiber body id lives in primitives_detail
// (evaluator_primitives_messaging.cpp). Same module, that namespace.
namespace aura::compiler::primitives_detail {
std::int64_t fiber_body_id() noexcept;
} // namespace aura::compiler::primitives_detail
extern "C" std::uint64_t aura_mutation_hold_owner_key_now() noexcept {
    if (auto* f = aura::serve::g_current_fiber) {
        const auto id = f->id();
        return id == 0 ? 1ull : id;
    }
    const auto body = aura::compiler::primitives_detail::fiber_body_id();
    if (body > 0)
        return static_cast<std::uint64_t>(body);
    return aura::compiler::mutation_hold_host_thread_key();
}
// Defined after force_release_hold_budget_inbody (needs the guard method).
extern "C" int aura_mutation_hold_poll_host_thread() noexcept;
extern "C" int aura_mutation_hold_release_before_block() noexcept;
// Issue #5274: a new admit that is over budget must name the recorded
// owner. Scheduler fibers still get the registry cancel. Host and
// thread-fiber owners are not in that registry — the cancel token is
// what their own poll / dtor observes. Same-thread: drop it now.
static void admit_over_budget_degrade_holder(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return;
    aura::compiler::mutation_hold_request_cancel(fiber_id);
    if (fiber_id < 0x40000000ull)
        aura_evaluator_force_degrade_outermost_holder(fiber_id);
    if (aura::compiler::mutation_hold_tls_owner_key() == fiber_id)
        (void)aura_mutation_hold_poll_host_thread();
}
// Issue #3780: outermost pre-persist structural WAL append succeeded —
// skip the post-success duplicate emit in exit_mutation_boundary.
// Nested boundaries never set this (they still late-emit). Soft/WAL-off
// never set it. Cleared on consume in the success emit path.
static thread_local bool g_tls_mutation_audit_wal_precommitted = false;
// Issue #3312: nested log-from captured at nested success so Guard dtor
// can re-seed the thin cone after exit_mutation_boundary (cascade /
// wrap restamp_all refill the full-tree eager face).
static thread_local std::size_t g_tls_nested_hot_cone_from = ~std::size_t{0};
// Issue #4259: returns nodes restamped. Production widens thin-cone when
// nested log delta exceeds cap (covers nested-touched before authority-gap
// deny storm). Soft/Off: historical (delta > cap → 0).
[[nodiscard]] static std::size_t restamp_nested_thin_hot_cone(aura::ast::FlatAST& ws,
                                                              std::size_t log_from) {
    const auto delta = ws.mutation_log_size() > log_from ? ws.mutation_log_size() - log_from : 0;
    const auto budget = aura::ast::restamp_budget_nodes_effective();
    const auto cap = aura::ast::restamp_hot_cone_budget(budget == 0 ? 64u : budget);
    std::uint32_t use = 0;
    if (delta > 0) {
        if (delta <= static_cast<std::uint64_t>(cap)) {
            use = cap;
        } else if (aura::compiler::typed_audit::production_defaults_active()) {
            const auto bound = static_cast<std::uint64_t>(ws.size()) + 1ull;
            const auto widen = delta < bound ? delta : bound;
            use = static_cast<std::uint32_t>(widen > 0xffffffffull ? 0xffffffffu : widen);
        }
    }
    return ws.restamp_hot_cone_after_budget(use, log_from);
}
// Issue #2640: production Restricted default periodic epoch-invariant soft walk
// (gated by mode=Soft + production_defaults_active + steady_ms rate limit;
// cheap on the quiet path, runs the existing #2541 soft walk when due).
// Note: do NOT stub TypeChecker here — module import aura.compiler.type_checker
// is authoritative (#2641 / f0d7ca50).
// Issue #2021: snapshot macro depth / concurrent peak into CompilerMetrics
// on outermost MutationBoundaryGuard exit (module-safe C entry).
extern "C" void aura_macro_hygiene_snapshot_metrics(void* metrics_ptr) noexcept;
// Issue #2210: JIT/Interpreter equivalence oracle (C ABI from ir_cache_pure).
extern "C" int aura_jit_equivalence_enabled(void) noexcept;
extern "C" int aura_check_primcall_equivalence(std::uint64_t interp_bits,
                                               std::uint64_t jit_bits) noexcept;
extern "C" std::uint64_t aura_jit_equivalence_runs_v_read(void) noexcept;
extern "C" std::uint64_t aura_jit_equivalence_ok_v_read(void) noexcept;
extern "C" std::uint64_t aura_jit_equivalence_mismatch_v_read(void) noexcept;
extern "C" std::uint64_t aura_jit_equivalence_deopt_force_v_read(void) noexcept;
// Issue #2842: freeze Occurrence truth (live_goal_count + bounded fingerprint)
// from commit TypeChecker CS at stamp sites. Quiet path (no TC / empty goals):
// both 0, zero extra cost. Fingerprint mixes up to kProofGoalFingerprintMaxGoals
// live goals so Agents detect densify/steal content drift without N-key join.
// Declared before outermost-success persist so #2938 can stamp post-persist.
[[nodiscard]] static aura::compiler::typed_audit::ProofGoalTruth
freeze_proof_goal_truth_from_type_checker(void* tc_handle) noexcept {
    using aura::compiler::typed_audit::kProofGoalFingerprintMaxGoals;
    using aura::compiler::typed_audit::mix_occurrence_goal_into_fingerprint;
    using aura::compiler::typed_audit::ProofGoalTruth;
    ProofGoalTruth t{};
    if (!tc_handle)
        return t; // from_cs=false → builder may gauge-fallback under production
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    const auto& goals = tc->constraint_system().occurrence_goals_for_test();
    t.live_goal_count = static_cast<std::uint64_t>(goals.size());
    t.from_cs = true;
    t.fingerprint_overflow = goals.size() > kProofGoalFingerprintMaxGoals;
    if (goals.empty()) {
        t.goal_fingerprint = 0;
        return t;
    }
    std::uint64_t h = ::aura::compiler::hash::kFnvOffsetBasis; // FNV offset basis
    const std::size_t n =
        goals.size() < kProofGoalFingerprintMaxGoals ? goals.size() : kProofGoalFingerprintMaxGoals;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& g = goals[i];
        h = mix_occurrence_goal_into_fingerprint(
            h, g.var.index, g.refined.index, g.predicate_cond_node, g.source_mutation_id, g.epoch);
    }
    // Non-empty goals always produce a non-zero fingerprint (Agent drift).
    t.goal_fingerprint = (h != 0) ? h : 1;
    return t;
}
// Issue #3170: C ABI so typed_mutation_audit.h stays TypeChecker-free
// (global-module header included from contract_handler / value_tags).
extern "C" std::uint64_t aura_occurrence_goal_fingerprint_tc(void* tc_handle) noexcept {
    return freeze_proof_goal_truth_from_type_checker(tc_handle).goal_fingerprint;
}
// Issue #3346: re-read live CS fingerprint + live_goal_count for the
// stamp last-look. SSOT is freeze_proof_goal_truth_from_type_checker.
extern "C" int aura_stamp_last_look_cs_matches(void* tc_handle, std::uint64_t expected_goals,
                                               std::uint64_t expected_fp) noexcept {
    const auto t = freeze_proof_goal_truth_from_type_checker(tc_handle);
    return (t.live_goal_count == expected_goals && t.goal_fingerprint == expected_fp) ? 1 : 0;
}
extern "C" std::uint64_t aura_clear_occurrence_persist_snapshot_tc(void* tc_handle) noexcept {
    if (!tc_handle)
        return 0;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    return static_cast<std::uint64_t>(tc->clear_occurrence_persist_snapshot());
}
// Issue #3379: live TypeChecker fill for commit_readiness_live_policy.
// The header stays TypeChecker-free (same separation as
// aura_occurrence_goal_fingerprint_tc above); this TU owns the cast
// + the field-by-field copy. Quiet when the live TC handle is null
// (today's face-only fill stays; no extra CS walk).
// Issue #3380: static TLS for the test-only recover override (see
// aura_typed_audit_test_install_recover_override / _clear_recover_override
// below). Production code paths never set these — only hermetic unit tests
// that previously called install_occurrence_full_solve_recover(fn, ctx).
static thread_local bool (*g_tls_test_recover_fn)(void* ctx) noexcept = nullptr;
static thread_local void* g_tls_test_recover_ctx = nullptr;
extern "C" void aura_typed_audit_note_readiness_evaluator(void* ev) noexcept {
    // Variable lives at global scope in typed_mutation_audit.h
    // (above the namespace aura::compiler::typed_audit block).
    ::g_tls_audit_commit_readiness_evaluator = ev;
}
// Issue #3547: live FlatAST type_id for DeadCoercion dirty-cone re-verify.
extern "C" std::uint32_t aura_tls_workspace_type_id(std::uint32_t node) noexcept {
    auto* ev = static_cast<aura::compiler::Evaluator*>(::g_tls_audit_commit_readiness_evaluator);
    if (!ev)
        return 0;
    auto* flat = ev->workspace_flat();
    if (!flat)
        return 0;
    return flat->type_id(node);
}
extern "C" void aura_typed_audit_clear_readiness_evaluator() noexcept {
    ::g_tls_audit_commit_readiness_evaluator = nullptr;
}
extern "C" void aura_typed_audit_fill_from_live_tc(
    void* ev, aura::compiler::typed_audit::CommitReadinessInput* out) noexcept {
    if (ev == nullptr || out == nullptr)
        return;
    auto* evaluator = static_cast<aura::compiler::Evaluator*>(ev);
    void* tc_handle = evaluator->commit_type_checker_handle();
    if (tc_handle == nullptr)
        return;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    // solve_status: cast SolveResult enum (0=SOLVED, 1=CONFLICT, 2=TIMEOUT)
    // to the uint8_t slot CommitReadinessInput expects.
    out->solve_status = static_cast<std::uint8_t>(tc->last_delta_solve_status());
    // linear_ok: gate on TC partial revalidate + Evaluator sticky synth
    // hard-fail. Both contribute to a force-rollback in commit_readiness.
    out->linear_ok =
        !tc->last_partial_linear_revalidate_fail() && !evaluator->linear_synth_hard_fail_pending();
    // cs_has_work: commit_cs_has_work covers dirty / pending / touched /
    // occurrence / let_poly. Spec text says "dirty_count || pending_full_solve_roots"
    // but the existing accessor already folds both plus the wider CS work
    // set so use it (strictly stronger gate — never under-marks).
    // Filled BEFORE blame_ok: the #4171 mutated face reads this value.
    out->cs_has_work = tc->commit_cs_has_work();
    // blame_ok: rich-triple complete OR vacuous. Issue #4171: vacuous
    // (frames.empty()) is only sound when no mutation is in flight — after
    // a real mutate (txn_dirty) with CS work (cs_has_work), an empty chain
    // means blame frames were never recorded, not that blame is moot;
    // treating it as OK let Production blame_hard green a commit with a
    // silently broken provenance chain. The mutated face now reads
    // blame_ok=false (hard reject under blame_hard); Soft keeps today's
    // vacuous empty→ok via the #2221 Soft observe arm in commit_readiness
    // step 4. Mirrors DeltaBlameChain::is_complete.
    // Route through constraint_system() because the
    // `last_blame_chain()` accessor the wrapper exposes delegates to
    // cs_.last_blame_chain(); going straight to ConstraintSystem
    // sidesteps a module-export visibility mismatch that gcc 26 flags
    // as `no member named 'last_blame_chain'` when the wrapper is
    // forward-declared only.
    const auto& bc = tc->constraint_system().last_blame_chain();
    // Issue #4171 hotfix withdrawal (bisect-proven): the mutated-gated
    // vacuous arm keyed on txn_dirty / cs_has_work — latches that persist
    // across the whole non-composite eval flow — kept blame_ok=false for
    // EVERY post-mutation consult. The deny rode
    // commit_readiness_live_policy() into
    // build_type_linear_commit_proof_from_live
    // (p.would_allow_commit=false) and the #3224/#3130 IR/JIT entry gates,
    // which then served stale pre-mutation closures for the rest of the
    // process: test_shape_soa_storm_batch #3583 AC1 eval freeze (f/g frozen
    // at the first mutation's value from iter 3 on; probe — forcing
    // blame_ok=true → 14/14 members green; first bad 96fc3f0c3, bisected;
    // boundary-depth keying does NOT help — the freeze-causing consults all
    // run in-boundary). Restores the vacuous face. #4171's hole (empty blame
    // chain at Agent audit-join commits) must be re-landed scoped to the
    // commit-audit consumer only — it must not ride the eval-serving
    // license.
    out->blame_ok = bc.is_complete() || bc.frames.empty();
    // truncated_reverify: from the same DeltaBlameChain face used by
    // commit_readiness()'s truncate branch (#2458). Quiet (no blame
    // chain) → face bit false → commit_readiness path unchanged.
    out->truncated_reverify = bc.truncated_reverify;
    // truncated_full_solve_recovered: leave at the live_policy default
    // (false) unless the CS owns an explicit recover stamp. Test-only
    // site (type_checker_impl.cpp:3289) bumps the process-wide counter
    // but does not currently stamp the per-input flag; full-fidelity
    // recover signal stays at the counter level (Agent-observable).
    // The issue's "from existing CS flags" maps cleanly onto
    // truncated_reverify alone for the live_policy path; the recover
    // bit is a per-commit decision owned by the caller's hook.
}
// Issue #3380: live commit TypeChecker lookup + full-solve recover.
// Replaces the previous process-global g_occurrence_full_solve_recover_fn /
// _ctx slot, which was last-TC-wins: a stack TypeChecker built in
// run_post_mutate_typecheck_no_lock / steal × dual-Evaluator would overwrite
// the slot and a vacuous SOLVED on the wrong CS would clear the victim's
// faces — half-green close of #2962. Recover is now bound to the commit
// TypeChecker used by persist (the same handle #3379 reads for live_policy
// fill). Quiet path: no TLS or no live TC handle → returns null / false
// (AC2: treat as recover fail, never silent green).
//
// Header stays TypeChecker-free (C ABI owns the cast + recover fn call —
// same separation as aura_occurrence_goal_fingerprint_tc /
// aura_typed_audit_fill_from_live_tc above).
extern "C" void* aura_typed_audit_current_commit_type_checker() noexcept {
    void* ev = ::g_tls_audit_commit_readiness_evaluator;
    if (ev == nullptr)
        return nullptr;
    auto* evaluator = static_cast<aura::compiler::Evaluator*>(ev);
    return evaluator->commit_type_checker_handle();
}
extern "C" bool aura_typed_audit_try_occurrence_hard_face_full_solve_recover() noexcept {
    // Test override takes precedence so hermetic unit tests (which previously
    // called install_occurrence_full_solve_recover(fn, ctx)) can drive
    // "recover true" / "recover null" without constructing a real Evaluator
    // + commit TC. Production path: live commit TC. When the test override is
    // null, the live TC lookup runs — no production change in observable
    // behavior beyond the (intentional) loss of the process-global fn/ctx
    // slot.
    if (g_tls_test_recover_fn != nullptr)
        return g_tls_test_recover_fn(g_tls_test_recover_ctx);
    void* tc_handle = aura_typed_audit_current_commit_type_checker();
    if (tc_handle == nullptr)
        return false;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    return tc->try_occurrence_hard_face_full_solve_recover();
}
// Issue #4170: post-recover solve-status re-sample for commit_readiness's
// #3108 re-gate. A real full-solve recover that reached SOLVED stamps
// last_delta_solve_status_ = SOLVED on the live commit TC (type_checker.ixx),
// so the pre-recover CommitReadinessInput snapshot is stale — re-read it
// here. Stateless validity gate: a test override never touches the live TC
// (its "true" must not inherit the TC's SOLVED default — #2962 AC1 / #3108
// fail-closed stays snapshot-driven), and no live commit TC means there is
// nothing to re-read. Both return the 0xFF sentinel; callers keep their
// snapshot.
extern "C" std::uint8_t aura_typed_audit_recover_live_solve_status() noexcept {
    if (g_tls_test_recover_fn != nullptr)
        return kAuraTypedAuditSolveStatusUnknown;
    void* tc_handle = aura_typed_audit_current_commit_type_checker();
    if (tc_handle == nullptr)
        return kAuraTypedAuditSolveStatusUnknown;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    return static_cast<std::uint8_t>(tc->last_delta_solve_status());
}
// Issue #4170: test-only seed for the live-path ACs — stamps the delta solve
// status a prior TIMEOUT/CONFLICT delta solve would have left. Production
// code paths never call this.
extern "C" void aura_typed_audit_test_seed_commit_solve_status(int status) noexcept {
    void* tc_handle = aura_typed_audit_current_commit_type_checker();
    if (tc_handle == nullptr)
        return;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    tc->note_last_delta_solve_status_for_test(static_cast<aura::compiler::SolveResult>(status));
}
// Issue #4174: commit_readiness calls this whenever a post-recover gate
// (#3108 re-gate sites) forces recovered=false after the recover fn already
// returned true — the recover cleared the CS truncation stamps on the live
// commit TC before returning, so the forced-false must roll that clear back
// or the denied commit leaves a half-clean CS (retry vacuous-SOLVEs leftover
// EQUALs / misses the truncate hard face). Returns true when a pending
// snapshot was consumed. No TLS / no live commit TC / nothing pending →
// false, zero side effects (hermetic override-recover tests stay no-op here
// — an override never touches real stamps, so there is nothing to restore).
extern "C" bool aura_typed_audit_recover_truncation_rollback() noexcept {
    void* tc_handle = aura_typed_audit_current_commit_type_checker();
    if (tc_handle == nullptr)
        return false;
    auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_handle);
    if (tc == nullptr)
        return false;
    return tc->rollback_occurrence_recover_truncation_clear();
}
// Test-only: install / clear a recover fn override. Production code paths
// never call these — only test suites (test_typed_audit_commit_readiness_*,
// test_partial_cone_commit_gate, test_type_linear_commit_health) that
// previously called install_occurrence_full_solve_recover. Override is
// process-wide TLS, scoped per-test (clear on teardown).
extern "C" void aura_typed_audit_test_install_recover_override(bool (*fn)(void* ctx) noexcept,
                                                               void* ctx) noexcept {
    g_tls_test_recover_fn = fn;
    g_tls_test_recover_ctx = ctx;
}
extern "C" void aura_typed_audit_test_clear_recover_override() noexcept {
    g_tls_test_recover_fn = nullptr;
    g_tls_test_recover_ctx = nullptr;
}
// Issue #3361 / #3313: densify-entry revalidate without a complete Evaluator
// type in typed_mutation_audit.h (hot TUs / light-link). Weak no-op lives
// in fiber.cpp. Path matches the in-header call this C ABI replaced.
extern "C" void aura_evaluator_enforce_linear_on_densify(void* ev) noexcept {
    if (!ev)
        return;
    auto* evaluator = static_cast<aura::compiler::Evaluator*>(ev);
    (void)evaluator->enforce_linear_boundary_consistency(
        aura::compiler::Evaluator::kLinearGcRootAuditTypedMutate, /*mark_all_linear=*/false);
}
// Issue #3545: persist-reject undo of apply_coercion_map identity /
// Dynamic elision. Defined here (Evaluator + CoercionMap + dirty cone
// already in this TU). Soft/Off: take-and-discard journal (zero extra
// beyond the existing tracker take on abort).
extern "C" void aura_undo_apply_coercion_map_recent(void* ev_ptr, std::uint64_t mid) noexcept {
    (void)mid;
    using aura::compiler::typed_audit::AuditStrategy;
    using aura::compiler::typed_audit::g_last_proof_stamper_eval;
    using aura::compiler::typed_audit::get_strategy;
    using aura::compiler::typed_audit::production_defaults_active;
    auto journal = ::aura::compiler::coercion_map_apply_journal_take();
    auto coerced = ::aura::compiler::coerced_nodes_tracker_take();
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard)
        return;
    auto sat_sub = [](std::atomic<std::uint64_t>& a, std::uint64_t n) noexcept {
        if (n == 0)
            return;
        auto v = a.load(std::memory_order_relaxed);
        while (v > 0) {
            const auto dec = v < n ? v : n;
            if (a.compare_exchange_weak(v, v - dec, std::memory_order_relaxed))
                return;
        }
    };
    sat_sub(::aura::compiler::g_dead_coercion_ast_elided_total, journal.ast_elided);
    sat_sub(::aura::compiler::g_dead_coercion_ast_elided_with_evidence_total,
            journal.ast_elided_with_evidence);
    if (ev_ptr) {
        auto* ev = static_cast<::aura::compiler::Evaluator*>(ev_ptr);
        if (auto* tc =
                static_cast<::aura::compiler::TypeChecker*>(ev->commit_type_checker_handle()))
            tc->unmark_eliminated_recent(journal.eliminated);
        if (!coerced.empty())
            (void)::aura::compiler::dirty::force_dead_coercion_elim_into_cone(coerced);
    }
    ::aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
    ::aura::compiler::dce_deopt::invalidate_elided_cast_deopt_meta(0);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    if ((journal.ast_elided > 0 || journal.eliminated > 0) && journal.last_narrow_evidence == 0)
        ::aura::compiler::g_coercion_provenance_miss_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #3440 / #3545 / #3687 / #3818: shared persist-reject / post-persist
// deny undo. AST dual-topology (#3687) + CoercionMap journal (#3545) in
// one transaction. Soft/Off: topology helper no-ops; undo take-and-discards
// the journal (zero extra). exit_mutation_boundary no-ops dual-topology
// when the checkpoint is already restored. Used by in-helper persist-reject
// (note_restore) and by #3472 post-persist linear deny (#3818).
static void aura_persist_reject_undo(aura::compiler::Evaluator* ev,
                                     std::uint64_t mutation_id) noexcept {
    if (!ev)
        return;
    // Issue #3687: AST dual-topology restore in the same transaction as
    // CoercionMap undo (before return / any observer).
    ev->restore_checkpoint_topology_for_persist_reject();
    // Issue #3545: CoercionMap / DeadCoercion / stamper undo (do not wait
    // for dtor abort_restore — abort takes coerced nodes but does not
    // reverse eliminated_count_ / g_dead_coercion_ast_elided_*).
    aura::compiler::typed_audit::undo_apply_coercion_map_recent(ev, mutation_id);
}
// Issue #4666: the #3102 CoercionMap / DeadCoercion / type-cone rewind,
// factored into one helper so the #3376 fail-closed persist-reject exits
// run it as well.
//
// Why the reject path needs it: a persist-reject exit clears the
// Occurrence buffer / TypeLinearCommitProof / export authority and then
// calls note_restore(). That note restores the AST dual-topology
// (#3687 restore_checkpoint_topology_for_persist_reject) and therefore
// sets cp.topology_restored -- so the later outermost !success abort
// path SKIPS its whole `if (!cp.topology_restored)` block, which is
// where the #3102 rewind lives (truncate_type_cone_to_size + force-dirty
// of the coerced nodes + DeadCoercion decision invalidate gen + coercion
// commit_readiness clear). The AST is rolled back but the type cone /
// coercion decision faces keep the rejected mutation's state -- a
// half-rolled-back type state.
//
// The sequence below is the abort path's sequence: same order, same
// helpers, same production/Full gate + Soft observe branch. It runs
// BEFORE the buffer / proof / export clears and before
// note_restore() so the coerced-node tracker is still populated
// when the force-dirty step runs (the reject undo takes it right
// after). Production/Full only; Soft / Off unchanged (observe only).
static void rollback_type_state_after_reject(aura::compiler::Evaluator* ev) noexcept {
    if (!ev)
        return;
    auto& stk = ev->active_mutation_stack();
    if (stk.empty())
        return;
    const auto entry_size = stk.back().coercion_cone_size_at_entry;
    if (aura::compiler::typed_audit::production_defaults_active() ||
        aura::compiler::typed_audit::get_strategy() ==
            aura::compiler::typed_audit::AuditStrategy::Full) {
        // AC1: truncate the type cone back to the boundary-entry size.
        aura::compiler::dirty::truncate_type_cone_to_size(entry_size);
        // AC2: force-dirty the nodes coerced in this window so the next
        // incremental typecheck re-derives them from live type.
        auto coerced = aura::compiler::coerced_nodes_tracker_take();
        if (!coerced.empty()) {
            const auto added = aura::compiler::dirty::force_dead_coercion_elim_into_cone(coerced);
            aura::compiler::g_coercion_map_abort_forced_dirty_total.fetch_add(
                added, std::memory_order_relaxed);
        }
        // AC3: bump the DeadCoercion decision invalidate gen (drops stale IR).
        aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
        // AC4: clear the coercion commit_readiness face (sibling of the
        // TypeLinearCommitProof clear).
        aura::compiler::typed_audit::clear_coercion_commit_readiness_on_abort();
        aura::compiler::g_coercion_map_abort_rewind_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        aura::compiler::g_coercion_map_abort_rewind_observe_total.fetch_add(
            1, std::memory_order_relaxed);
        (void)aura::compiler::coerced_nodes_tracker_take(); // discard
    }
}
// Issue #2641 / #2938: C ABI for outermost-success OccurrenceGoal persist
// (tests + dtor). Soft / env=0 / no type-checker / empty goals → zero cost
// inside maybe_persist_occurrence_snapshot. Issue #2938: successful commit
// is sole authority that freezes Occurrence truth — on write, bump
// occurrence-commit-snapshot counters and stamp TypeLinearCommitProof with
// the **post-persist** fingerprint (not a pre-persist hint). Reject paths
// never call this helper (AC3).
extern "C" void aura_outermost_success_persist_occurrence(void* ev_ptr,
                                                          std::uint64_t mutation_id) noexcept {
    if (!ev_ptr)
        return;
    auto* ev = static_cast<aura::compiler::Evaluator*>(ev_ptr);
    auto* tc = static_cast<aura::compiler::TypeChecker*>(ev->commit_type_checker_handle());
    if (!tc)
        return;
    // Issue #3440: persist-reject under outermost && success must flip
    // success so exit_mutation_boundary's existing !success abort_restore
    // stays SSOT. Soft/Off: note is a no-op (flag stays false).
    auto note_restore = [ev, mutation_id]() noexcept {
        aura::compiler::typed_audit::note_outermost_persist_reject_needs_restore();
        // Issue #3687 / #3545 / #3818: shared reject-undo (AST + journal).
        aura_persist_reject_undo(ev, mutation_id);
    };
    // Issue #3170: outermost-success fingerprint guard (I4 from 2026-08)
    // type-system review -- 半解不得出厂). Compute the fingerprint of the
    // live occurrence goals NOW; if it differs from the snapshot that was
    // staged for write (tracked via expected_occurrence_fp_), the goals
    // drifted mid-mutate and we must NOT freeze the half-correct snapshot.
    // Instead: clear the persist buffer + bump the mismatch counter +
    // return early (skip persist + linear proof + health + grant).
    // Production-only; Soft / Off: zero extra work (guard never fires
    // because production_defaults_active() == false -> fingerprint stays
    // 0 -> fp matches expected 0).
    const auto live_truth = freeze_proof_goal_truth_from_type_checker(tc);
    const auto live_fp = live_truth.goal_fingerprint;
    // Issue #5321: under a scoped-clean delta the live goal truth IS this
    // boundary's truth; re-stage it so the #3170/#3431 drift guards compare
    // like with like instead of rejecting on the unscoped staging.
    if (aura::compiler::typed_audit::g_delta_scope_proof_clean.load()) {
        ev->clear_expected_occurrence_snapshot_fp();
        ev->stage_expected_occurrence_snapshot_fp(live_fp);
    }
    // Issue #3418: n>16 prefix mix matches even when the tail drifted.
    // Production/Full fail-closed (reuse force_reason 16) before the
    // 16-prefix equality check. Soft/Off: mix 16, observe only.
    {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (hard && (live_truth.fingerprint_overflow ||
                     live_truth.live_goal_count >
                         aura::compiler::typed_audit::kProofGoalFingerprintMaxGoals)) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            ev->bump_occurrence_persist_fingerprint_mismatch();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            ev->clear_type_export_authority();
            note_restore();
            return;
        }
    }
    // Issue #3431: unstaged expected (0) is abort under Production/Full
    // when live goals exist. Soft keeps expected==0 skip (0==0). Residual
    // of #3170: `expected != 0 && live != expected` never fired when
    // staging never ran (expected stays 0) so persist wrote anyway.
    {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        const auto expected = ev->expected_occurrence_snapshot_fp();
        if (hard && expected == 0 && live_truth.live_goal_count > 0) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            ev->bump_occurrence_persist_fingerprint_mismatch();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            ev->clear_type_export_authority();
            note_restore();
            return;
        }
    }
    // Issue #3556: production hard-reject expected_fp==0 unstaged persist
    // (residual #G1). The last stamped proof goal fingerprint is the
    // STAGED-side signal (set by build_type_linear_commit_proof_from_live).
    // If it's still 0 under production hard face, no prior proof was
    // stamped -- the persist buffer would be frozen with an empty
    // fingerprint, Agent's mutation becomes invisible to query:type.
    // Hard reject: bump counter, clear buffer, stamp reject proof
    // (force_reason 16), publish kTypeLinearProofOutcomeReject, restore.
    // Soft/Off: skip (keeps #3431/#3512 empty-live clear behavior).
    {
        // Issue #3556 residual: only hard-reject when live goals exist but
        // no proof was staged (fingerprint 0 == "unstaged", mirror of the
        // #3431 guard above). A mutate with zero occurrence goals has a
        // legitimately empty fingerprint; rejecting it leaves a bare Reject
        // outcome that the depth==0 typed-entry gate then applies to the
        // NEXT unrelated warm eval (mass eval refusal after Full mutates).
        // Issue #5279: freeze_proof_goal_truth forces a non-zero fingerprint
        // whenever live goals exist. The process-global last proof stays 0
        // until this helper stamps it, so a solved first commit (car/cdr
        // if, list recursion) must not be treated as an empty snapshot.
        // Issue #5280: a refused rebind does not stamp that proof either, so
        // the next solved rebind of a different name is also a first stamp.
        // Rejecting it abort-restores a body the primitive already linked,
        // and the following call reports a stale node id. Goals whose own
        // fingerprint is still 0 keep the reject.
        if (aura::compiler::typed_audit::production_hard_face_active() &&
            live_truth.live_goal_count > 0 &&
            aura::compiler::typed_audit::last_proof_goal_fingerprint_v_read() == 0 &&
            live_truth.goal_fingerprint == 0) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            aura::compiler::typed_audit::bump_occurrence_persist_reject_expected_fp_zero_total();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            ev->clear_type_export_authority();
            note_restore();
            return;
        }
    }
    // Issue #3819: Full audit dual-track for fingerprint mismatch reject —
    // was production_defaults_active() only; align with #3788/#3794/#3431/#3556
    // (production ∥ Full via production_hard_face_active). Soft/Off unchanged.
    if (aura::compiler::typed_audit::production_hard_face_active() &&
        ev->expected_occurrence_snapshot_fp() != 0 &&
        live_fp != ev->expected_occurrence_snapshot_fp()) {
        // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
        rollback_type_state_after_reject(ev);
        // Mismatch -> treat as abort: clear persist + bump mismatch counter.
        (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
        ev->bump_occurrence_persist_fingerprint_mismatch();
        // Issue #3376: half-green fix — the previous green
        // TypeLinearCommitProof stays eligible for IR Move/Drop elision
        // (linear_fast_path_ok + ir_typed_entry_commit_readiness_ok at
        // depth==0) if we just return. Stamp reject proof (force_reason 16
        // — fingerprint drift is an abort-class face) + clear the
        // previous green proof + drop any stale query:type grant.
        (void)aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
            ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
            /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
            /*goal_fingerprint=*/0, /*from_cs=*/false,
            /*force_reason=*/::aura::scale::kBits16);
        aura::compiler::typed_audit::publish_type_linear_proof_outcome(
            aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
        aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
        ev->clear_type_export_authority();
        note_restore();
        return; // skip persist + proof + health + grant
    }
    // Issue #3281 AC2: no green stamp on torn state — outermost-success
    // persist + TypeLinearCommitProof stamp only after fingerprint match
    // AND no outstanding abort-restore for that mid. If an abort restore
    // for the current join mid is still mid-flight (mid-bound authority
    // slot held), refuse to freeze green: clear buffer + stamp REJECT
    // (existing force_reason family) + bump the mismatch total. Soft:
    // slot never armed → outstanding returns 0 → zero extra.
    {
        const auto join_mid = aura::compiler::typed_audit::join_audit_and_se_mid(0);
        if (aura::compiler::typed_audit::mid_abort_authority_outstanding(join_mid)) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            ev->bump_occurrence_persist_fingerprint_mismatch();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            aura::compiler::typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(
                1, std::memory_order_relaxed);
            // Issue #3376: half-green fix — clear the previous green
            // TypeLinearCommitProof so IR Move/Drop elision cannot ride
            // the stale proof after mid-abort authority reject.
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            ev->clear_type_export_authority();
            note_restore();
            return;
        }
    }
    // (1) Issue #3190 / #4250 (order, not a missing drain): drain
    // pending_full_solve / locality residual BEFORE the outermost Occurrence
    // persist write. #3190 originally ran this drain AFTER the helper's
    // Occurrence persist write, so the buffer froze the
    // pre-drain narrowing while the TypeLinearCommitProof stamped below was
    // built from the post-drain CS. The drain's escalate_if_production() full
    // solve can re-narrow live goals even when it returns SOLVED, so a
    // concurrent densify/steal rehydrate restored the pre-drain snapshot under
    // a post-drain proof (half-green Occurrence vs proof). The freeze must
    // observe the drained CS: drain → persist → stamp, the same phase order
    // #3031 (composite_txn_commit) and #3512 (stage expected after SDO+drain)
    // already use. Sibling #3031 covers the composite_txn_commit / lockless
    // batch paths; this site closes the residual SOLVED-with-dirty window the
    // outermost stamp could otherwise observe after a deferred delta.
    // Production/Full/Strict: force escalate → if still unsolved, hard-reject
    // with force_reason 16 (do NOT stamp green proof). Soft: observe only.
    // Quiet (no residual): two size reads, zero extra atomics.
    {
        auto* pre_stamp_cs = &tc->constraint_system();
        std::vector<aura::compiler::Constraint> drain_unresolved;
        auto drain = pre_stamp_cs->drain_pending_full_solve_before_commit(&drain_unresolved);
        if (aura::compiler::typed_audit::g_delta_scope_proof_clean.load()) {
            // Issue #5321: the residual marks are outside this mutation's
            // scope (they come from re-typed caller bodies); the delta infer
            // already returned SOLVED. Commit on the scoped proof.
            drain = aura::compiler::SolveResult::SOLVED;
            drain_unresolved.clear();
        }
        if (drain != aura::compiler::SolveResult::SOLVED) {
            const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                              aura::compiler::typed_audit::get_strategy() ==
                                  aura::compiler::typed_audit::AuditStrategy::Full;
            if (hard) {
                // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
                rollback_type_state_after_reject(ev);
                // Hard-reject: stamp reject proof with force_reason 16 (sibling
                // #3031 face_name "pending_full_solve_residual"). Clear the
                // persist buffer + bump fingerprint mismatch counter (treat as
                // abort — half-solve not allowed to ship).
                // Issue #3316: drop any stale query:type grant BEFORE the
                // reject proof so a later face-clear cannot re-green a
                // half-solved CS.
                ev->clear_type_export_authority();
                (void)aura::compiler::typed_audit::
                    build_type_linear_commit_proof_from_live_with_outcome(
                        ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                        /*linear_ok=*/false,
                        aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                        /*goal_fingerprint=*/0, /*from_cs=*/false,
                        /*force_reason=*/::aura::scale::kBits16);
                aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                    aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
                // Issue #3376: half-green fix — clear the previous green
                // TypeLinearCommitProof so IR Move/Drop elision cannot ride
                // the stale proof after drain non-SOLVED reject.
                aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
                (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
                ev->bump_occurrence_persist_fingerprint_mismatch();
                note_restore();
                return; // skip stamp + health + grant
            }
            // Soft: observe only, commit may succeed (drain already bumped
            // g_pending_full_solve_residual_observe_total in the helper).
        }
    }
    // (2) Persist live goals into the long-lived side buffer when enabled.
    // Issue #3225: append seqlocks the persist log (production) so a
    // concurrent densify/steal rehydrate cannot freeze a torn fingerprint.
    // Issue #4250: the freeze now observes the drained CS from (1), so the
    // snapshot fingerprint matches the post-drain proof stamped below.
    const auto written = tc->maybe_persist_occurrence_snapshot(mutation_id);
    // (3) Issue #2938: note commit-snapshot write (production/Full + non-empty).
    if (written > 0) {
        aura::compiler::typed_audit::note_occurrence_commit_snapshot_written(
            mutation_id, static_cast<std::uint64_t>(written));
    }
    // Issue #3237: concurrent densify / nested abort recovery can latch
    // pending_full_solve residual AFTER drain SOLVED. Production/Full
    // must not stamp a green TypeLinearCommitProof or grant query:type.
    // Soft: face never latches. Quiet: one relaxed load of 0.
    // Issue #3316: clear any stale grant BEFORE publishing the reject
    // proof so a later face-clear cannot re-green a half-solved CS.
    // Grant/query seqlock-resample the face (#3225); this site must not
    // treat another fiber's odd persist seq as residual.
    if (!aura::compiler::typed_audit::g_delta_scope_proof_clean.load() &&
        aura::compiler::typed_audit::pending_full_solve_residual_face_hit()) {
        const bool hard = aura::compiler::typed_audit::production_defaults_active() ||
                          aura::compiler::typed_audit::get_strategy() ==
                              aura::compiler::typed_audit::AuditStrategy::Full;
        if (hard) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            ev->clear_type_export_authority();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            // Issue #3376: half-green fix — clear the previous green
            // TypeLinearCommitProof so IR Move/Drop elision cannot ride
            // the stale proof after pending face hit.
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            ev->bump_occurrence_persist_fingerprint_mismatch();
            note_restore();
            return; // skip green stamp + health + grant
        }
    }
    // Issue #3317: concurrent variant add / arm delete can under-seed
    // match sites so #3236's composite_txn_commit recheck never saw
    // them. After drain SOLVED + residual face clear, Production/Full
    // force-complete-recheck every live match whose subject ADT is in
    // the mutated set (reuse force_adt_exhaust_*). Soft: observe only.
    // Quiet empty mutated-ADT set: zero extra. Reject reuses force_reason
    // 16 and must drop stale query:type grant before the proof (#3316).
    {
        auto* flat = ev->workspace_flat();
        auto* pool = ev->workspace_pool();
        const bool scope_skip_adt = aura::compiler::typed_audit::g_delta_scope_proof_clean.load();
        if (!scope_skip_adt && !aura::compiler::recheck_all_live_adt_exhaust_before_proof(
                                   flat, pool, ev->type_registry_ptr(), &tc->constraint_system(),
                                   ev->compiler_metrics())) {
            // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
            rollback_type_state_after_reject(ev);
            ev->clear_type_export_authority();
            (void)
                aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                    /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                    /*force_reason=*/::aura::scale::kBits16);
            aura::compiler::typed_audit::publish_type_linear_proof_outcome(
                aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
            // Issue #3376: half-green fix — clear the previous green
            // TypeLinearCommitProof so IR Move/Drop elision cannot ride
            // the stale proof after ADT-exhaust recheck reject.
            aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
            (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
            ev->bump_occurrence_persist_fingerprint_mismatch();
            note_restore();
            return; // no green stamp / no grant
        }
    }
    // Issue #3318: restamp leftover CoercionMap blame onto the live
    // TLS session mid so Agent query:type cannot join a finished mutate.
    // Quiet empty map / no TLS: zero extra.
    tc->restamp_coercion_epoch_blame();
    // (3) Stamp TypeLinearCommitProof from post-persist CS truth so Agents
    // holding the proof across densify/steal match the durable snapshot.
    // Soft + empty goals: freeze returns 0/0; stamp records the join mid
    // (#3778 SSOT — same as Occurrence persist / Typed trail / SE). Soft
    // observe may still pass a non-join stamp when join mid is 0.
    // Issue #3346: note commit TC for last-look (do not note inside freeze —
    // fingerprint_tc tests use stack TypeCheckers).
    aura::compiler::typed_audit::note_stamp_last_look_tc(tc);
    const auto truth = freeze_proof_goal_truth_from_type_checker(tc);
    // Issue #3984: Production/Full stamps epoch/fingerprint but does not
    // publish observer-visible green would_allow until Guard post-persist
    // deny arms (#3472 linear, density, persist-reject) have passed.
    // Soft/Off: existing live stamp (zero extra).
    const bool defer_green = aura::compiler::typed_audit::production_defaults_active() ||
                             aura::compiler::typed_audit::get_strategy() ==
                                 aura::compiler::typed_audit::AuditStrategy::Full;
    // Issue #4533: the first parameter is the EPOCH slot
    // (p.defuse_or_epoch_stamp / g_last_type_linear_commit_proof_stamp) —
    // feed the workspace mutation epoch, not the session audit mid (the
    // #3964 session mid is deliberately unequal to the process epoch).
    (void)aura::compiler::typed_audit::build_type_linear_commit_proof_from_live(
        ::aura::core::current_mutation_epoch(), truth.live_goal_count, truth.goal_fingerprint,
        truth.from_cs, /*publish_green_face=*/!defer_green);
    // Issue #3346 AC1: last-look inside the builder can still reject if
    // fingerprint / live_goal_count / linear_root_count drifted or
    // mid_abort_authority is outstanding. Do not grant query:type on a
    // torn green — clear persist already happened in the reject helper.
    // Live-policy would_allow_commit=false is NOT last-look: recover
    // (#3376 ensure_occurrence_commit_or_recover) must still run.
    if (aura::compiler::typed_audit::stamp_last_look_rejected()) {
        // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
        rollback_type_state_after_reject(ev);
        aura::compiler::typed_audit::drop_deferred_outermost_green_proof();
        ev->clear_type_export_authority();
        aura::compiler::typed_audit::publish_type_linear_proof_outcome(
            aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
        note_restore();
        return; // skip health + grant
    }
    // Issue #2995: single-shot OccurrenceCommitHealth after persist +
    // post-persist stamp. Does not write persist (sole writer remains
    // this helper — #2938). Soft empty → evaluate only; production
    // faces → existing try_occurrence_hard_face_full_solve_recover.
    // Issue #3376: half-green fix — the previous (void) discarded the
    // recover return. Failure leaves cone_outside / empty_after_fence /
    // refined_drift faces, then grant_type_export_authority still runs
    // and only consults type_export_residual_faces_clear() (which is
    // pending_full_solve_residual_face, NOT the occurrence recover
    // faces). Stamp reject + clear previous green proof + drop any
    // stale query:type grant; reuse force_reason 16 (abort-class) as
    // the generic stamp — the face code 10/11/15 lives in the
    // publish_occurrence_commit_health bitmask for Agent observability.
    if (!tc->ensure_occurrence_commit_or_recover()) {
        // Issue #4666: #3102 coercion / type-cone rewind on the reject path.
        rollback_type_state_after_reject(ev);
        aura::compiler::typed_audit::drop_deferred_outermost_green_proof();
        ev->clear_type_export_authority();
        (void)aura::compiler::typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
            ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
            /*linear_ok=*/false, aura::compiler::typed_audit::kProofLiveGoalCountHintAuto,
            /*goal_fingerprint=*/0, /*from_cs=*/false,
            /*force_reason=*/::aura::scale::kBits16);
        aura::compiler::typed_audit::publish_type_linear_proof_outcome(
            aura::compiler::typed_audit::kTypeLinearProofOutcomeReject);
        aura::compiler::typed_audit::clear_type_linear_commit_proof_on_abort();
        // Issue #3406: residual from #3376 — recover-fail is the odd arm.
        // Drain/fingerprint/mid-abort/pending-face/ADT-exhaust reject paths
        // already clear the persist buffer + bump the mismatch counter;
        // recover-fail only stamped the proof + cleared authority. Without
        // clearing the buffer, a concurrent densify/steal rehydrate copies
        // the just-written snapshot and a later outermost merge freezes the
        // narrowing that ensure_* already declared unrecoverable (I4
        // «过期窄化仍能用» at the persist/rehydrate face, not the query
        // face). Clear buffer + bump mismatch to match the other arms.
        // Soft / Off: production_defaults_active() false → both helpers
        // early-out, zero extra atomics on quiet SOLVED.
        (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
        ev->bump_occurrence_persist_fingerprint_mismatch();
        note_restore();
        return; // skip grant; recover face stamps via publish_occurrence_commit_health
    }
    // Issue #3004: query:type authority only after persist + Full
    // audit success (this helper runs only on outermost && success).
    // Soft: persist is off; grant still marks the post-audit surface
    // so Soft observe matches #3003 SOLVED infer. Production grant
    // is the sole moment persist + linear proof + health are durable.
    // Issue #3082: nested/mid Guards never call this helper — they
    // stamp inflight and leave grant to this outermost success path.
    // Issue #3203: grant_type_export_authority refuses if last infer
    // was TIMEOUT/CONFLICT (persist must not override a half-solved face).
    // Issue #3237: grant also refuses a latched pending_full_solve residual.
    // Issue #4030: Prod/Full align grant with deferred-green commit
    // (#3984 Guard commit helper) rather than granting
    // after recover while live would_allow may still be false. Soft/Off:
    // existing grant (zero extra beyond today's Soft path). Live
    // would_allow=false does not arm deferred TLS, except a #4081
    // remount-last-zero persist whose other arms would allow. That defer
    // stays non-green until commit_deferred publishes. Otherwise clear
    // and skip grant (AST/Occurrence already committed by #3376
    // recover-success design; do not note_restore). Deferred armed
    // → Guard grants after commit.
    if (!defer_green) {
        ev->grant_type_export_authority();
    } else if (!aura::compiler::typed_audit::deferred_outermost_green_pending()) {
        ev->clear_type_export_authority();
    }
}
// Issue #3170: clear the occurrence persist buffer C ABI. Called from
// abort / nested / force-rollback paths and when the outermost-success
// fingerprint guard rejects the staged snapshot (mismatch -> treat as
// abort, I4 from 2026-08 type-system review -- 半解不得出厂). Quiet
// path (no type-checker / no buffer entries / Soft) -> 0. Production-only
// counter bump is folded into clear_occurrence_persist_buffer() wrapper
// under production_defaults_active().
extern "C" void aura_clear_occurrence_persist_buffer(void* ev_ptr) noexcept {
    if (!ev_ptr)
        return;
    auto* ev = static_cast<aura::compiler::Evaluator*>(ev_ptr);
    auto* tc = static_cast<aura::compiler::TypeChecker*>(ev->commit_type_checker_handle());
    if (!tc)
        return;
    (void)aura::compiler::typed_audit::clear_occurrence_persist_buffer(tc);
}
namespace aura::compiler {
// Issue #4357: a one-line Soft rebind already ran finish_mutate_hard_gate
// in the body. Nested guards are composite, so the success exit would
// otherwise always pay composite_txn_commit under Sampled. Full strategy,
// production defaults, and the hard type gate keep the heavy exit.
// Issue #4288: process-wide #3210 temporary-canary probe (one acquire load
// when the inventory is empty — no mutex, no allocation).
static bool moving_temp_canary_live_() noexcept {
    std::vector<void*> temps;
    return aura::ast::snapshot_temporary_moving_live_ptrs(temps) > 0;
}
static bool rebind_light_skip_heavy_exit(const Evaluator& ev) noexcept {
    return ev.rebind_light_path() && !typed_audit::production_defaults_active() &&
           typed_audit::get_strategy() != typed_audit::AuditStrategy::Full &&
           !mutate_type_gate::is_hard();
}
// Issue #3687: persist-reject must restore AST dual-topology in the same
// function as CoercionMap undo (before return / any observer). Soft/Off:
// no extra restore. Idempotent: later exit_mutation_boundary skips
// abort_restore_dual_topology when topology_restored is set.
// Issue #3743: AbortRestore restamp is in this same restore transaction
// so persist-reject / wrapper reset cannot export a green stale pin
// (post-mutate gen against the rolled-back tree) before the Guard dtor
// triad. Soft/Off: this helper already returned (zero extra).
void Evaluator::restore_abort_type_face(MutationCheckpoint& cp) noexcept {
    if (cp.type_face_restored || !cp.type_face_captured)
        return;
    if (!(typed_audit::production_defaults_active() ||
          typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        return;
    if (workspace_flat_ && cp.type_column_snapshot.captured)
        workspace_flat_->restore_type_columns(std::move(cp.type_column_snapshot));
    // Issue #4540: a lightweight checkpoint undoes its journal tail instead
    // (same columns, same single generation bump). A swapped flat is not
    // the one that recorded the journal; leave it alone.
    if (workspace_flat_ && cp.type_face_journal.armed &&
        cp.type_face_journal_flat == static_cast<void*>(workspace_flat_))
        (void)workspace_flat_->rollback_type_face_journal(cp.type_face_journal);
    // Issue #4310: infer writes the persistent TypeChecker's solve_delta_cs_.
    // The commit handle is that same object once stashed, or a second copy.
    // Restore both when they differ. Do not create a checker here.
    if (cp.cs_high_water.captured) {
        auto* persistent = static_cast<TypeChecker*>(persistent_typechecker());
        auto* commit = static_cast<TypeChecker*>(commit_type_checker_handle());
        // Issue #4540: the lazy lightweight copy came from cs_owner. Put it
        // back only into that checker, and only while it is still live.
        if (cp.cs_owner) {
            if (cp.cs_owner == static_cast<void*>(persistent) &&
                cp.cs_owner_gen == persistent_tc_create_total_)
                static_cast<TypeChecker*>(cp.cs_owner)
                    ->constraint_system()
                    .restore_abort_high_water(std::move(cp.cs_high_water));
            cp.type_face_restored = true;
            return;
        }
        if (persistent)
            persistent->constraint_system().restore_abort_high_water(
                ConstraintSystem::AbortCsHighWater{cp.cs_high_water});
        if (commit && commit != persistent)
            commit->constraint_system().restore_abort_high_water(std::move(cp.cs_high_water));
    }
    cp.type_face_restored = true;
}
// Issue #4540: called from ensure_typechecker. Every open lightweight
// production/Full checkpoint on this fiber copies the CS high-water of the
// checker infer is about to write, once per checker. A checker rebuilt
// later in the boundary (flat generation moved) is copied fresh, so abort
// never writes one checker's arrays into another.
void Evaluator::capture_lightweight_abort_cs(void* type_checker_opaque) noexcept {
    if (!type_checker_opaque)
        return;
    auto& stk = active_mutation_stack();
    for (auto& cp : stk) {
        if (!cp.lightweight || !cp.type_face_captured || cp.type_face_restored ||
            (cp.cs_owner == type_checker_opaque && cp.cs_owner_gen == persistent_tc_create_total_))
            continue;
        try {
            cp.cs_high_water = static_cast<TypeChecker*>(type_checker_opaque)
                                   ->constraint_system()
                                   .snapshot_abort_high_water();
            cp.cs_owner = type_checker_opaque;
            cp.cs_owner_gen = persistent_tc_create_total_;
        } catch (...) {
            // [SILENCE-PRIM] no copy: abort falls back to the fail-closed
            // authority clear in abort_lightweight_type_face.
            cp.cs_high_water = {};
            cp.cs_owner = nullptr;
        }
    }
}
// Issue #4540: lightweight !success arm. Same restore helper as the
// GlobalExclusive abort (#4310). If the boundary wrote type columns or a
// checker's CS, the face must not read SOLVED / exported until the next
// infer runs, so the persist grant cannot reuse the failed infer's verdict.
void Evaluator::abort_lightweight_type_face(MutationCheckpoint& cp) noexcept {
    if (cp.type_face_captured && !cp.type_face_restored &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        const bool journal_live =
            workspace_flat_ && cp.type_face_journal.armed &&
            cp.type_face_journal_flat == static_cast<void*>(workspace_flat_) &&
            workspace_flat_->type_face_journal_size() > cp.type_face_journal.entries;
        const bool wrote = journal_live || cp.cs_owner != nullptr;
        restore_abort_type_face(cp);
        if (wrote) {
            note_infer_solve_solved(false);
            clear_type_export_authority();
        }
    }
    end_lightweight_type_face_journal(cp);
}
void Evaluator::end_lightweight_type_face_journal(MutationCheckpoint& cp) noexcept {
    if (!cp.type_face_journal.armed)
        return;
    if (workspace_flat_ && cp.type_face_journal_flat == static_cast<void*>(workspace_flat_))
        workspace_flat_->end_type_face_journal(cp.type_face_journal);
    cp.type_face_journal.armed = false;
}
// Issue #5529 / #4346: an empty children_ snapshot is not a pre-image.
// Passing it to abort_restore_dual_topology wipes the live tree.
bool checkpoint_skips_child_restore(const Evaluator::MutationCheckpoint& cp) {
    return cp.children_snapshot.empty() && (cp.heap_slot_only || cp.children_snap_skipped);
}
void Evaluator::restore_checkpoint_topology_for_persist_reject() noexcept {
    if (!(typed_audit::production_defaults_active() ||
          typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        return;
    if (!workspace_flat_)
        return;
    auto& stk = active_mutation_stack();
    if (stk.empty())
        return;
    auto& cp = stk.back();
    if (cp.topology_restored)
        return;
    // Issue #3159: fence BEFORE topology (same order as the 3 abort sites).
    if (abort_ir_cache_begin_force_fn_)
        abort_ir_cache_begin_force_fn_();
    // Issue #3232: abort authority hold before dual-topology restore.
    typed_audit::AbortAuthorityHold abort_authority;
    const auto mid_abort_ver = typed_audit::begin_mid_abort_authority(cp.audit_mid);
    (void)mid_abort_ver;
    BoundaryRollbackStats stats;
    // Issue #4346: an empty children_ snapshot is not a pre-image.
    // Review 2026-12-10: the skip path deliberately leaves children_ alone, so
    // it must not report a children restore — the flag feeds the macro-rollback
    // counter and a false true inflated it.
    if (checkpoint_skips_child_restore(cp)) {
        stats.field_records_rolled =
            workspace_flat_->rollback_to_size(cp.mutation_log_size, cp.region_key);
        stats.children_column_restored = false;
    } else {
        stats.field_records_rolled = workspace_flat_->abort_restore_dual_topology(
            cp.mutation_log_size, std::move(cp.children_snapshot), std::move(cp.dirty_soa_snapshot),
            std::move(cp.marker_provenance_snapshot), cp.region_key);
        stats.children_column_restored = true;
    }
    if (stats.field_records_rolled > 0)
        bump_mutation_log_rollback_count();
    // Issue #3743: restamp pins / node_gen against the restored tree
    // before this helper returns (observers / wrapper reset). Production
    // gate is the function entry; AbortRestore is a boundary site so the
    // walk is not the Soft steal/densify skip-extra path.
    (void)unified_restamp_after_boundary(UnifiedRestampSite::AbortRestore);
    // Issue #3159: force_dirty AFTER topology.
    if (abort_ir_cache_force_dirty_fn_)
        abort_ir_cache_force_dirty_fn_();
    // Issue #3158: occurrence restore in the same transaction (reuse, not
    // a second Occurrence log). Second call in abort body is a no-op
    // (live <= entry_size).
    if (auto* tc = static_cast<TypeChecker*>(commit_type_checker_handle())) {
        const auto dropped =
            tc->constraint_system().restore_or_clear_occurrence_to_entry(cp.occurrence_entry_size);
        typed_audit::note_occurrence_abort_restore(dropped);
    }
    // Issue #4310: type columns + CS high-water in this same transaction.
    // Occurrence discard/rehydrate above is unchanged.
    restore_abort_type_face(cp);
    cp.topology_restored = true;
    last_boundary_rollback_stats_ = stats;
    typed_audit::end_mid_abort_authority(cp.audit_mid);
}
// ── Issue #2137: render hotpath + frame budget ───────────────────────────
void Evaluator::enter_render_hotpath() const noexcept {
    aura::core::arena_policy::enter_render_hotpath();
    frame_budget::enter();
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->render_hotpath_enter_total.fetch_add(1, std::memory_order_relaxed);
    }
}
void Evaluator::exit_render_hotpath() const noexcept {
    aura::core::arena_policy::exit_render_hotpath();
    frame_budget::exit();
    // Mirror hold + present histogram into CompilerMetrics for Agents.
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        const auto snap = frame_budget::snapshot();
        m->frame_budget_deferred_cascade_total.store(snap.deferred_cascade_total,
                                                     std::memory_order_relaxed);
        m->frame_budget_flush_total.store(snap.flush_total, std::memory_order_relaxed);
        m->present_p99_under_cascade_us.store(snap.present_p99_us, std::memory_order_relaxed);
        m->render_hotpath_hold_ns.store(snap.hold_ns_total, std::memory_order_relaxed);
        m->frame_budget_wired.store(1, std::memory_order_relaxed);
    }
}
// flush_frame_budget_deferred is implemented in service_dirty (needs
// mark_define_dirty). Evaluator stub leaves deferred names for service drain.
void Evaluator::flush_frame_budget_deferred() const noexcept {
    // Names stay queued; CompilerService::flush_frame_budget_deferred_ drains
    // via mark_define_dirty. Metrics sync only.
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        const auto snap = frame_budget::snapshot();
        m->frame_budget_deferred_cascade_total.store(snap.deferred_cascade_total,
                                                     std::memory_order_relaxed);
        m->frame_budget_pending.store(snap.deferred_pending, std::memory_order_relaxed);
    }
}
// ── enter / exit mutation boundary (Wave 4) ──────────────────────────────
// Called from MutationBoundaryGuard ctor/dtor. Bodies moved out of
// evaluator.ixx so the interface unit no longer carries ~370 lines of
// checkpoint / rollback / typed-audit / impact telemetry.
void Evaluator::enter_mutation_boundary() {
    // Issue #4346: consume the heap-slot arm even when this enter is not
    // a heap guard, so a rejected path cannot leak it onto a later AST
    // boundary. maybe_auto_guard clears it itself when try_acquire fails
    // before this function runs.
    const bool heap_slot_enter = heap_slot_quiet_for_next_boundary_;
    heap_slot_quiet_for_next_boundary_ = false;
    // Issue #5321: outermost entry snapshots the pre-mutation diagnostic
    // baseline before anything is rewritten. Heap-slot guards (vector-set!,
    // hash-set!, set-car!) never mutate FlatAST or type diagnostics.
    if (active_mutation_stack().empty() && !heap_slot_enter)
        snapshot_mutation_type_baseline();
    // Issue #3658: outermost enter starts a new type-txn window.
    // Nested lockless helpers must not infer; outer Guard runs once.
    if (active_mutation_stack().empty()) {
        clear_type_dirty_txn_this_boundary();
        // Issue #3918: a later heap guard must not inherit the previous
        // boundary's "AST changed" bit.
        outermost_ast_mutated_.store(false, std::memory_order_relaxed);
    }
    // Issue #233: the workspace_mtx_ lock was previously
    // acquired HERE as a local unique_lock that destructed
    // at function return, releasing the lock immediately.
    // That meant mutate:* primitives ran UNLOCKED — the
    // MutationBoundaryGuard's whole purpose was defeated.
    //
    // The lock is now held by MutationBoundaryGuard as a
    // member (so it survives across enter + body + exit).
    // enter_mutation_boundary() no longer acquires the
    // lock; it just does the version bump + log-size
    // capture. The guard's destructor releases the lock
    // after exit_mutation_boundary() runs.
    //
    // The bump performed by enter_mutation_boundary() is
    // a release-store (publishes any writes the caller
    // will make under the boundary to acquirers on other
    // threads); the version increment is release (publishes any
    // writes the caller will make under the boundary to acquirers
    // on other threads).
    std::size_t log_size = workspace_flat_ ? workspace_flat_->mutation_log_size() : 0;
    // Issue #1355: inside render hot path, use lightweight checkpoint —
    // no full children_ snapshot, field mutations go to side log.
    // Issue #2121: region-mode Guards also force lightweight (no full
    // children_ snapshot under concurrent region writers).
    const bool force_lw = force_lightweight_checkpoint_for_next_boundary_;
    force_lightweight_checkpoint_for_next_boundary_ = false;
    // Issue #5529: set-code arms this so enter does not copy every child
    // PCV (one atomic refcount per node) or the dirty/type columns.
    const bool skip_heavy = skip_heavy_checkpoint_for_next_boundary_;
    skip_heavy_checkpoint_for_next_boundary_ = false;
    // Issue #6227: heap-slot auto-guards do not mutate FlatAST and take
    // HeapSlotShared (shared_lock); they must never enter a lightweight AST
    // checkpoint (which mutates workspace_flat_->lightweight_frames_ without
    // exclusive lock, clears heap_slot_only, and marks outermost_ast_mutated_).
    const bool lightweight = !heap_slot_enter &&
                             (aura::core::arena_policy::in_render_hotpath() || force_lw) &&
                             workspace_flat_ != nullptr;
    // Issue #221: capture the per-node children_ vector. The
    // PCV's COW semantics make this a cheap copy (each PCV
    // is a shared_ptr to immutable storage; the snapshot
    // holds shared_ptrs that keep the pre-mutation PCs alive).
    std::vector<aura::ast::PersistentChildVector<aura::ast::NodeId>> children_snapshot;
    bool fine_rollback = fine_rollback_for_next_boundary_ && !lightweight;
    fine_rollback_for_next_boundary_ = false;
    std::pmr::vector<aura::ast::SymId> sym_id_snapshot;
    aura::ast::FlatAST::ParamColumnsSnapshot param_snapshot;
    bool bump_suppressed_at_entry = false;
    std::uint64_t macro_introduced_count_at_entry = 0;
    std::uint16_t flat_generation_at_entry = 0;
    if (workspace_flat_) {
        if (lightweight) {
            workspace_flat_->begin_render_lightweight_checkpoint();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->mutation_lightweight_total.fetch_add(1, std::memory_order_relaxed);
        } else if (!heap_slot_enter && !skip_heavy) {
            children_snapshot = workspace_flat_->snapshot_children();
            // Issue #3233: checkpoint snapshot is a live PCV observer.
            aura::ast::pcv_checkpoint_live_enter();
            if (fine_rollback) {
                sym_id_snapshot = workspace_flat_->snapshot_sym_id();
                param_snapshot = workspace_flat_->snapshot_param_columns();
            }
        }
        // Issue #4346: heap_slot_enter leaves children_snapshot empty.
        // Copying every child PCV is linear in the define count, and the
        // slot write does not edit children_. Abort sites roll the log
        // only when heap_slot_only and this snapshot is empty — they must
        // not swap an empty vector over the live tree.
        bump_suppressed_at_entry = workspace_flat_->atomic_batch_active();
        flat_generation_at_entry = workspace_flat_->generation();
    }
    MutationCheckpoint cp{defuse_version_.load(std::memory_order_acquire),
                          // Issue #2086: capture owning Evaluator* so a
                          // fiber-steal resume on a different host can
                          // clear_gc_defer_for_evaluator(prev).
                          static_cast<void*>(this), log_size, bump_suppressed_at_entry,
                          macro_introduced_count_at_entry, flat_generation_at_entry,
                          std::move(children_snapshot), fine_rollback, std::move(sym_id_snapshot),
                          std::move(param_snapshot), lightweight};
    cp.region_key = aura::core::fiber_ctx::active().mutation_region_key;
    // Issue #3865: capture the dirty SoA family at checkpoint (non-
    // lightweight) — restored with the topology on abort (no phantom
    // over-dirty cones). Empty on lightweight = keep live columns.
    // Issue #4346: a heap slot write does not edit dirty / type columns.
    // Empty snapshots restore as a no-op. children_ stays live; abort
    // rolls the log only (see heap_slot_only at each restore site).
    if (workspace_flat_ && !lightweight && !heap_slot_enter && !skip_heavy) {
        cp.dirty_soa_snapshot = workspace_flat_->snapshot_dirty_soa();
        // Issue #4076: production abort restores marker_ and provenance_
        // with macro_dirty_. Soft/Off pays no extra column copy.
        if (typed_audit::production_hard_face_active())
            cp.marker_provenance_snapshot = workspace_flat_->snapshot_marker_provenance();
    }
    // Issue #3016: resolve audit mid once at enter (outer inherits from
    // TLS / parent checkpoint). total_mutations_ stays volume-only.
    // Issue #3971: note tenant before resolve so a refuse SE on this
    // enter joins the live Evaluator principal (0 stays 0).
    {
        typed_audit::note_boundary_audit_tenant(capability_tenant_id());
        std::uint64_t audit_mid = 0;
        auto& stk = active_mutation_stack();
        if (!stk.empty() && stk.back().audit_mid != 0)
            audit_mid = stk.back().audit_mid;
        else if (typed_audit::g_tls_boundary_audit_noted)
            audit_mid = typed_audit::current_boundary_audit_mid();
        else
            audit_mid = typed_audit::resolve_audit_mutation_id();
        cp.audit_mid = audit_mid;
        typed_audit::note_boundary_audit_mid(audit_mid);
    }
    // Issue #3102: AC1 — capture the type-cone size at boundary enter so
    // the abort path can truncate the post-apply cone (rewind) and re-add
    // coerced nodes (force-dirty). Quiet (no abort) → unused.
    cp.coercion_cone_size_at_entry = aura::compiler::dirty::last_type_cone_ast().size();
    // Issue #3158: AC1 — capture occurrence_goals_ size at boundary enter
    // so the abort path can truncate the post-boundary goals back to the
    // entry authority under production/Full (avoids residual narrowing
    // goals poisoning the next delta's priority + fingerprint + stamp
    // face after a failed high-freq mutate). Soft / Quiet / no
    // TypeChecker: 0 baseline; abort path bumps observe counter only,
    // no structural write. Cheap: single handle acquire + size read.
    if (auto* tc = static_cast<aura::compiler::TypeChecker*>(commit_type_checker_handle())) {
        cp.occurrence_entry_size = tc->constraint_system().occurrence_goals_size();
    }
    // Issue #4310: production/Full copies type columns and the CS
    // high-water with the occurrence baseline. Soft/Off and lightweight
    // skip the copies (type_face_captured stays false).
    if (!heap_slot_enter && !lightweight && !skip_heavy &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        if (workspace_flat_)
            cp.type_column_snapshot = workspace_flat_->snapshot_type_columns();
        void* tc_h = persistent_typechecker();
        if (!tc_h)
            tc_h = commit_type_checker_handle();
        if (auto* tc = static_cast<aura::compiler::TypeChecker*>(tc_h))
            cp.cs_high_water = tc->constraint_system().snapshot_abort_high_water();
        cp.type_face_captured = true;
    }
    // Issue #4540: lightweight production/Full journals type writes and
    // dirty clears instead of copying columns; the CS high-water is copied
    // when infer first asks for the persistent checker (ensure_typechecker).
    if (lightweight && workspace_flat_ &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        cp.type_face_journal = workspace_flat_->begin_type_face_journal();
        cp.type_face_journal_flat = static_cast<void*>(workspace_flat_);
        cp.type_face_captured = true;
    }
    // Issue #3379: outermost enter — note the current Evaluator for
    // commit_readiness_live_policy to fill solve_status / linear_ok /
    // blame_ok / cs_has_work / truncated_reverify from live TC.
    // Nested enters do not clobber the outermost slot (stack already
    // non-empty). Quiet (no TLS or no live TC) → live_policy keeps
    // today's face-only fill (no extra CS walk).
    if (active_mutation_stack().empty()) {
        aura_typed_audit_note_readiness_evaluator(this);
    }
    // Issue #4346: stamp before the push so the ctor (panic unparse) and
    // the dtor see it. Lightweight checkpoints stay off this path —
    // flush treats lightweight as an AST change.
    cp.heap_slot_only = heap_slot_enter && !lightweight;
    cp.children_snap_skipped = skip_heavy && !lightweight && !heap_slot_enter;
    const bool snap_skipped = cp.children_snap_skipped;
    // Issue #4936: the enter restamp below needs these after cp is moved.
    const auto entry_version = cp.version;
    const auto entry_mutation_log_size = cp.mutation_log_size;
    active_mutation_stack().push_back(std::move(cp));
    // Issue #3102: AC2 — open the per-boundary TLS tracker so apply_coercion_map
    // pushes nodes that the abort path can consume + force-dirty. depth>0
    // is the gate; Soft/Quiet (no boundary) keeps depth=0 → zero cost.
    aura::compiler::coerced_nodes_tracker_enter_boundary();
    const std::size_t depth = active_mutation_stack().size();
    // Issue #3066: nested / atomic_batch pins one join mid for SE + typed.
    if (depth > 1 || bump_suppressed_at_entry)
        (void)typed_audit::pin_composite_batch_join_mid();
    // Issue #2105: mark txn-dirty for nested / atomic_batch so Agents
    // see half-typed views as not commit-consistent until composite_txn_commit.
    if (depth > 1 || bump_suppressed_at_entry)
        note_txn_dirty();
    std::uint64_t prev_max = nested_guard_depth_max_.load(std::memory_order_relaxed);
    while (depth > prev_max &&
           !nested_guard_depth_max_.compare_exchange_weak(
               prev_max, depth, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    if (depth == 1 && workspace_flat_ && !lightweight && !heap_slot_enter && !snap_skipped) {
        for (aura::ast::NodeId id = 0; id < workspace_flat_->size(); ++id) {
            if (workspace_flat_->is_macro_introduced(id))
                ++macro_introduced_count_at_entry;
        }
        active_mutation_stack().back().macro_introduced_count_at_entry =
            macro_introduced_count_at_entry;
    }
    // Issue #4346: a heap slot write did not change the FlatAST. Bumping
    // defuse and restamping every capture frame made the next materialize
    // treat the whole env as behind, and the bump itself is O(frames).
    if (!(heap_slot_enter && !lightweight)) {
        // Issue #4109: the enter bump must not strand still-valid captures
        // for the DURATION of the boundary (nested eval inside the boundary
        // materializes through the same behind arm). The mutation-log window
        // this boundary recorded is still empty at enter, so every behind
        // frame rides up; the EXIT restamp re-runs the window rule and leaves
        // frames binding a name the boundary re-defined behind once the new
        // cell is swapped in.
        // Issue #4730: bump + ride in one shard-barrier critical section.
        // Issue #189: the total-mutations counter (stats-only, relaxed) is
        // bumped by the same helper.
        (void)bump_defuse_and_restamp(entry_version, entry_mutation_log_size);
    }
}
// Exit a mutation boundary. Pops the checkpoint. If success
// is true, the version advance is kept; if false, the
// mutations recorded between enter and exit are rolled back
// via the MutationRecord inverse (Issue #213 Cycle 1).
// The lock is released by the unique_lock going out of scope.
//
// Issue #213 Cycle 2 — version-bump invariant:
//   Both success and failure bump the version a second
//   time (legacy behavior: enter + exit = 2 bumps per
//   boundary). The bump is release-store so any pending
//   readers holding a snapshot from before the boundary
//   see a version mismatch and deopt. This invariant
//   matters for primitives that hold a snapshot across
//   the boundary (e.g. JIT-specialized L2 SHAPE_PAIR
//   paths) — they expect 2 bumps per boundary to know
//   the workspace was definitely mutated.
//
// Issue #213 Cycle 1 — rollback path:
//   1. Call workspace_flat_->rollback_to_size(cp.mutation_log_size)
//      to walk the log in reverse and apply the inverse
//      mutation for each record beyond the checkpoint. The
//      inverse is computed by FlatAST::rollback(mutation_id):
//      - For field-level (int_val_/type_id_): restore the
//        old_value at the field_offset.
//      - For subtree-level: mark RolledBack and bump
//        generation. (The actual re-parse + re-attach is
//        done at a higher level by the rollback primitive
//        in the Aura surface layer; see ast.ixx:1488.)
//   2. Invalidate defuse_index_ so the next query rebuilds
//      it from the rolled-back state.
//   3. Bump defuse_version_ again (release-store) so any
//      pending readers holding a snapshot from before the
//      rollback see a version mismatch and deopt.
//   4. Bump total_mutations_ for observability.
//
// Returns the popped checkpoint (or {0} if the stack is
// empty — a defensive fallback for unbalanced calls).
// Issue #3116: production abort dual-clear — drop TypeChecker residual
// last_coercions_ and TLS active mid/predicate so a force-rollback after
// apply_coercion_map cannot leave half-green type authority. Soft/Off:
// observe counter only (no take, no TLS write). Idempotent.
void Evaluator::dual_clear_coercion_state_on_abort() noexcept {
    const bool prod = typed_audit::production_defaults_active() ||
                      typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
    if (!prod) {
        aura::compiler::g_coercion_abort_dual_clear_observe_total.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    if (auto* tc = static_cast<TypeChecker*>(commit_type_checker_handle()))
        (void)tc->take_coercions();
    aura::compiler::clear_coercion_active_mutation_context();
    aura::compiler::g_coercion_abort_dual_clear_total.fetch_add(1, std::memory_order_relaxed);
}
types::EvalValue Evaluator::topology_restore_abort_result(types::EvalValue on_fail) {
    using typed_audit::AuditStrategy;
    using typed_audit::get_strategy;
    using typed_audit::production_defaults_active;
    if (!production_defaults_active() && get_strategy() != AuditStrategy::Full)
        return on_fail;
    return make_merr(kTopologyRestoreErrorKind, kTopologyRestoreReasonRestored);
}
// Issue #3122: acquire Guard, insert a child, throw — Production surfaces
// structured topology-restore; dtor dual-restores children_ + parent_.
types::EvalValue Evaluator::abort_after_insert_child_for_test(ast::NodeId parent,
                                                              std::uint32_t idx) {
    return run_under_mutation_guard(*this, [this, parent, idx]() -> types::EvalValue {
        if (workspace_flat_) {
            const auto extra = workspace_flat_->add_literal(2);
            workspace_flat_->insert_child(parent, idx, extra);
        }
        throw std::runtime_error("3122-abort");
        return types::make_bool(true);
    });
}
// Issue #4908: set only around maybe_auto_guard_heap_mutate's admit (a
// language-level set-car! / vector-set! / hash-set! on user data). Such a
// heap-slot guard never relocates the AST and its exit skips the densify
// walks (#4346), so the moving-densify agent throttle - which exists to stop
// AST mutation during an incomplete remap - must not refuse it. It did:
// under the Restricted default (production defaults) + force-soa, a
// set-code workspace latched the throttle and the next ordinary set-car!
// failed as "naked mutate", while sandbox=off ran the same program.
static thread_local bool t_heap_auto_guard_admit = false;
extern "C" int aura_hash_mutate_operand_is_unpublished();
extern "C" int aura_vector_mutate_operand_is_unpublished();
Evaluator::HeapMutateGuardHandle Evaluator::maybe_auto_guard_heap_mutate(bool& ok) noexcept {
    ok = true;
    // Issue #5991: exit_mutation_boundary pops its checkpoint before reemit
    // while the outermost Guard still owns workspace_mtx_. any_active_
    // mutation_boundary() also reports the held workspace rank; keep this
    // belt-and-suspenders skip before the non-recursive workspace lock.
    if (any_active_mutation_boundary() ||
        aura::compiler::lock_order::is_held(aura::compiler::lock_order::Level::Workspace))
        return {};
    // Issue #5274: a hash/vector this evaluator has not published into a
    // workspace is a local table (#5190/#5195). It must not take the
    // process-wide hold-budget admit. A peer's long mutate:rebind used to
    // refuse (hash-set! st "event" …) and, on the production path, flip
    // that peer's success flag so the rebind came back "topology restored".
    // The primitive still takes alloc_storage_lock_ / the hash mutex.
    if (aura_hash_mutate_operand_is_unpublished() != 0 ||
        aura_vector_mutate_operand_is_unpublished() != 0)
        return {};
    // Issue #4272: (eval-current) already holds exclusive workspace
    // (WorkspaceUniqueIfNeeded) and stamps eval_current_holds_shared_pin
    // so nested MutationBoundaryGuard::try_acquire fail-closes
    // (AdmissionRejected: nested-mutate-under-eval-current, #2686/#2738).
    // That refuse targets mutate:* AST rebind (would EDEADLK on
    // workspace_mtx_). Language-level heap mutators (vector-set! /
    // hash-set! / set-car!, #3235) only need alloc_storage_lock_ in the
    // prim body — allowing them here restores set-code + eval-current
    // CASE parity with oneshot (Soft was returning status-ok <error>
    // after printing CASE0= and aborting). Soft/Off and production.
    if (eval_current_holds_shared_pin())
        return {};
    // Issue #4346: arm before try_acquire. enter stamps the checkpoint
    // so the ctor can skip current-source unparse. A rejected admit
    // must not leave the flag set for the next real AST guard.
    heap_slot_quiet_for_next_boundary_ = true;
    // Guard is heap-allocated and dropped after the primitive body
    // (HeapMutateGuardHandle). A stack success flag dies at this return
    // → asan-verify stack-use-after-return in ~Guard (hash-set! / vector-set!).
    // nullptr → owned_flag_ on the Guard object (alive until handle drop).
    t_heap_auto_guard_admit = true;
    auto gr = MutationBoundaryGuard::try_acquire(*this, /*pending=*/1, nullptr);
    t_heap_auto_guard_admit = false;
    if (!gr) {
        heap_slot_quiet_for_next_boundary_ = false;
        heap_guard_reject_reason_ = gr.error().message;
        ok = false;
        return {};
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->mutation_boundary_primitives_wrapped.fetch_add(1, std::memory_order_relaxed);
        m->mutate_guard_enforced.fetch_add(1, std::memory_order_relaxed);
    }
    auto* raw = gr->release();
    // Issue #4346: stamp the checkpoint the guard just pushed. exit and
    // the dtor read this to skip walks that scale with define count.
    {
        auto& stk = active_mutation_stack();
        if (!stk.empty() && !stk.back().exit_fence)
            stk.back().heap_slot_only = true;
    }
    return HeapMutateGuardHandle{raw, [](void* p) noexcept {
                                     const std::unique_ptr<MutationBoundaryGuard> owned{
                                         static_cast<MutationBoundaryGuard*>(p)};
                                 }};
}
// Issue #4678: opt-out for the nested-boundary re-lower deferral.
static bool nested_cascade_relower_forced() noexcept {
    static const bool forced = [] {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_NESTED_CASCADE_RELOWER);
        return e && e[0] == '1';
    }();
    return forced;
}
void Evaluator::rebase_open_mutation_checkpoint_after_flat_replace() noexcept {
    // Issue #4937: ast:restore's direct path replaces every FlatAST column
    // (assign_from_image) while this boundary's enter checkpoint still
    // holds the pre-replace children_ vector. A later production exit
    // gate — the CastOp density streak armed by relowering a general
    // call such as member / equal? / not — fail-closes the boundary.
    // abort_restore_dual_topology then splices those stale child ids
    // onto the replaced columns (id >= flat.size(), lowering contract
    // abort). Rebase the open checkpoint onto the flat that is live
    // now so an abort restores a tree that matches the columns.
    if (!workspace_flat_)
        return;
    auto& stk = active_mutation_stack();
    if (stk.empty())
        return;
    auto& cp = stk.back();
    if (cp.lightweight || cp.heap_slot_only || cp.exit_fence || cp.orch_soft_frame)
        return;
    cp.children_snapshot = workspace_flat_->snapshot_children();
    cp.mutation_log_size = workspace_flat_->all_mutations().size();
    cp.flat_generation_at_entry = workspace_flat_->generation();
    if (!cp.dirty_soa_snapshot.dirty_.empty())
        cp.dirty_soa_snapshot = workspace_flat_->snapshot_dirty_soa();
    if (!cp.marker_provenance_snapshot.marker.empty())
        cp.marker_provenance_snapshot = workspace_flat_->snapshot_marker_provenance();
    if (cp.fine_rollback) {
        cp.sym_id_snapshot = workspace_flat_->snapshot_sym_id();
        cp.param_snapshot = workspace_flat_->snapshot_param_columns();
    }
}
// Issue #5243: was the exit_mutation_boundary lambda; the extracted success
// arm calls it too, so it becomes a private method with the same body.
void Evaluator::invalidate_defuse_index_for_nested_() noexcept {
    if (!(typed_audit::production_defaults_active() ||
          typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        return;
    defuse_index_invalidate(defuse_index_);
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->nested_observation_window_closed_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #5243: extract-method of exit_mutation_boundary's failure arm.
// The body moved verbatim (dual-topology abort restore + abort-face
// clears); control flow and ordering are unchanged.
void Evaluator::exit_rollback_failed_dual_topology_(
    MutationCheckpoint& cp, bool nested_boundary,
    std::vector<std::uint32_t>& coerced_nodes_at_exit) {
    clear_expected_occurrence_snapshot_fp();
    // Issue #3122: Agent-visible topology-restore is the Guard wrap
    // (run_under_mutation_guard); this path owns the Hard restore.
    // Issue #2959: dual topology abort under ONE structural exclusive —
    // mutation-log rollback + children_ snapshot + parent_ rebuild +
    // dual canary. Closes densify×steal mid-window tears between
    // partial structural inverse and full restore.
    // Issue #549: bump mutation_log_rollback_count_ when records
    // were actually rolled (stricter subset of failed boundaries).
    // Issue #3117: publish abort-force fence before restore so a
    // concurrent lookup cannot serve pre-abort IR as clean.
    if (abort_ir_cache_begin_force_fn_)
        abort_ir_cache_begin_force_fn_();
    // Issue #3193 / Issue #3232: publish abort authority before topology
    // restore so concurrent densify/steal rehydrate waits for dual_clear
    // + persist clear + proof invalidate (one face). Nested hold is a
    // count — inner end does not drop the outer face. Soft: observe-only.
    typed_audit::AbortAuthorityHold abort_authority;
    // Issue #3281: mid-bound abort authority version. Capture the
    // mid-local version at abort enter (production/Full only) so ALL
    // ordered clears below complete under it; a concurrent
    // densify/steal rehydrate for the SAME mid refuses to freeze a
    // green proof while the slot is outstanding (AC1), and the
    // post-clear check below detects version drift (interleave) and
    // forces full clear + reject proof.
    const auto mid_abort_ver = typed_audit::begin_mid_abort_authority(cp.audit_mid);
    BoundaryRollbackStats stats;
    // Issue #3687: persist-reject already restored dual-topology under
    // the same mutate lock (snapshot moved). Skip a second restore so
    // empty children_snapshot cannot wipe the enter checkpoint.
    if (!cp.topology_restored) {
        // Issue #3897: pass the enter dirty-SoA snapshot so abort
        // does not leave phantom over-dirty cones (#3865 incomplete).
        // Issue #4346: empty children_ snapshot is not a pre-image.
        // Review 2026-12-10: the flag is set per branch below — the skip path
        // does not restore children_ and must not claim it did.
        if (checkpoint_skips_child_restore(cp)) {
            stats.field_records_rolled =
                workspace_flat_->rollback_to_size(cp.mutation_log_size, cp.region_key);
            stats.children_column_restored = false;
        } else {
            stats.field_records_rolled = workspace_flat_->abort_restore_dual_topology(
                cp.mutation_log_size, std::move(cp.children_snapshot),
                std::move(cp.dirty_soa_snapshot), std::move(cp.marker_provenance_snapshot),
                cp.region_key);
            stats.children_column_restored = true;
        }
        if (stats.field_records_rolled > 0) {
            bump_mutation_log_rollback_count();
            if (nested_boundary)
                bump_edsl_nested_atomic_rollback();
        }
        // Issue #3743: inbody force-exit / abort restore restamp before
        // this function returns (Guard dtor triad is later; Agent can
        // observe after force_release_hold_budget_inbody). Soft/Off:
        // outermost dtor still restamps; skip extra atomics here.
        if (typed_audit::production_defaults_active() ||
            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)
            (void)unified_restamp_after_boundary(UnifiedRestampSite::AbortRestore);
    } else if (last_boundary_rollback_stats_.children_column_restored) {
        // Issue #3687: the persist-reject path already restored; its stats say
        // whether children_ were actually part of that restore.
        stats = last_boundary_rollback_stats_;
    }
    // Issue #1281 / #1502: dual restore sealed inside abort_restore_dual_topology.
    // Issue #3095: post-restore macro hygiene invariant enforcement.
    // Closes the residual pairing gap where MacroIntroduced markers /
    // provenance / macro_dirty_ could drift out of sync with the
    // restored children_ / parent_ topology and the flat generation
    // (steal mid-expand + dual-topology abort + densify combined path).
    // Soft / Off → metric-only; production → hard_fail + stable reason.
    (void)check_macro_hygiene_invariant_post_restore("abort-failure");
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->children_topology_rollback_count.fetch_add(1, std::memory_order_relaxed);
        m->parent_topology_rollback_count.fetch_add(1, std::memory_order_relaxed);
        // Issue #2959: dual restore seal counters (Agent canary).
        m->topology_dual_restore_total.fetch_add(1, std::memory_order_relaxed);
        const auto inc = workspace_flat_->topology_dual_restore_inconsistency_total();
        // Mirror process flat inconsistency into per-eval metrics once
        // per abort (delta not available; Agents poll flat absolute).
        if (inc > 0)
            m->topology_dual_restore_inconsistency_total.store(inc, std::memory_order_relaxed);
    }
    // Issue #266: restore sym_id_ / param columns for bulk
    // rename operations when fine rollback was requested.
    if (cp.fine_rollback) {
        workspace_flat_->restore_sym_id(std::move(cp.sym_id_snapshot));
        workspace_flat_->restore_param_columns(std::move(cp.param_snapshot));
        stats.sym_id_column_restored = true;
        stats.param_columns_restored = true;
    }
    // Issue #679: realign atomic-batch suppressed flag if a
    // nested path left it inconsistent with the snapshot.
    if (workspace_flat_->atomic_batch_active() != cp.bump_suppressed_at_entry) {
        if (cp.bump_suppressed_at_entry)
            workspace_flat_->begin_atomic_batch();
        else
            workspace_flat_->rollback_atomic_batch();
        suppressed_misalign_caught_.fetch_add(1, std::memory_order_relaxed);
    }
    if (stats.children_column_restored && cp.macro_introduced_count_at_entry > 0) {
        macro_rollback_hits_.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #3033: dual-topology abort leaves IR cache version stamps
    // pointing at intermediate/pre-abort state — force-dirty + zero-
    // restamp every cached entry so should_relower is forced true and
    // lookup_define_v2 / eval / AOT reemit never serve stale IR.
    // Issue #3551: force-dirty also drops entry.irs via
    // clear_cache_v2_for_define (after restore, before success return).
    if (abort_ir_cache_force_dirty_fn_)
        abort_ir_cache_force_dirty_fn_();
    // Issue #3030: drop stale TypeLinearCommitProof / linear_fast_path
    // face so post-abort Move/Drop cannot elide on a pre-abort stamp.
    typed_audit::clear_type_linear_commit_proof_on_abort();
    // Issue #3102: AC1+AC2+AC3+AC4 — CoercionMap abort rewind.
    // Production/Full: truncate the type cone to entry size, force-dirty
    // coerced nodes, bump DeadCoercion decision invalidate gen, and
    // clear coercion commit_readiness. Soft: bump observe counter only.
    if (typed_audit::production_defaults_active() ||
        typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
        // AC1: truncate the type cone to entry size.
        aura::compiler::dirty::truncate_type_cone_to_size(cp.coercion_cone_size_at_entry);
        // AC2: force-dirty coerced nodes for the next incremental typecheck.
        // #4672: the tracker was drained by the exit call above (the
        // outermost exit CLEARS it), so this take used to be empty and
        // the force-dirty step was a no-op. Consume the capture taken
        // BEFORE that drain, plus a node coerced after it.
        auto coerced = std::move(coerced_nodes_at_exit);
        auto late_coerced = aura::compiler::coerced_nodes_tracker_take();
        if (!late_coerced.empty())
            coerced.insert(coerced.end(), late_coerced.begin(), late_coerced.end());
        if (!coerced.empty()) {
            const auto added = aura::compiler::dirty::force_dead_coercion_elim_into_cone(coerced);
            aura::compiler::g_coercion_map_abort_forced_dirty_total.fetch_add(
                added, std::memory_order_relaxed);
        }
        // AC3: bump DeadCoercion decision invalidate gen (drops stale IR).
        aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
        // AC4: clear coercion commit_readiness on abort (sibling of proof clear).
        typed_audit::clear_coercion_commit_readiness_on_abort();
        // Issue #3158: AC2 — abort restore-or-clear (production/Full).
        // Truncates live occurrence_goals_ back to boundary-entry size
        // so residual narrowing goals added during the failed boundary
        // don't poison the next delta's priority + fingerprint + stamp
        // face. Runs AFTER dual-topology restore + proof + coercion
        // clear, BEFORE any post-abort IR/JIT lookup that could elide
        // on the stamped face. Soft path bumps observe counter only
        // (no structural write) — see else branch.
        if (auto* tc = static_cast<aura::compiler::TypeChecker*>(commit_type_checker_handle())) {
            const auto dropped = tc->constraint_system().restore_or_clear_occurrence_to_entry(
                cp.occurrence_entry_size);
            aura::compiler::typed_audit::note_occurrence_abort_restore(dropped);
        }
        aura::compiler::g_coercion_map_abort_rewind_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        aura::compiler::g_coercion_map_abort_rewind_observe_total.fetch_add(
            1, std::memory_order_relaxed);
        // #4672: the capture is dropped — Soft / Off stays observe-only.
        coerced_nodes_at_exit.clear();
        (void)aura::compiler::coerced_nodes_tracker_take(); // discard
        // Issue #3158: Soft / Off path — observe counter only, no
        // structural write. Per AC3 zero-cost contract: Soft bumps
        // observe_total without entering the restore_or_clear_ path.
        aura::compiler::typed_audit::note_occurrence_abort_observe();
    }
    // Issue #4310: outermost !success puts type columns and the CS
    // high-water back. Persist-reject already set type_face_restored.
    if (typed_audit::production_defaults_active() ||
        typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)
        restore_abort_type_face(cp);
    // Issue #3116: last_coercions_ + TLS active context (half-green residual).
    dual_clear_coercion_state_on_abort();
    // Issue #3193: persist clear on the abort body (before hold ends)
    // so densify/steal cannot rehydrate a pre-abort snapshot against
    // a cleared proof / empty coercion face. Dtor clear is idempotent.
    aura_clear_occurrence_persist_buffer(this);
    last_boundary_rollback_stats_ = stats;
    // Invalidate the def-use index — the workspace state
    // is now different from what the index reflects.
    defuse_index_invalidate(defuse_index_);
    // Issue #3281: mid-bound authority post-clear check. All ordered
    // clears (IR force-dirty → proof clear → coercion rewind →
    // occurrence restore → dual-clear → persist clear) completed under
    // the version captured at abort enter. If a concurrent densify/steal
    // rehydrate bumped the mid authority version mid-abort, the clears
    // may be torn → force full clear + stamp REJECT proof (no green
    // stamp on torn state, AC2) + bump the existing mismatch family.
    if (mid_abort_ver != 0 &&
        typed_audit::mid_abort_authority_version(cp.audit_mid) != mid_abort_ver) {
        typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        typed_audit::clear_type_linear_commit_proof_on_abort();
        typed_audit::clear_coercion_commit_readiness_on_abort();
        aura_clear_occurrence_persist_buffer(this);
        (void)typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
            ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
            /*linear_ok=*/false, typed_audit::kProofLiveGoalCountHintAuto,
            /*goal_fingerprint=*/0,
            /*from_cs=*/false, /*force_reason=*/::aura::scale::kBits16);
        typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeReject);
    }
    typed_audit::end_mid_abort_authority(cp.audit_mid);
}
// Issue #5243: extract-method of exit_mutation_boundary's success
// validation arm. The body moved verbatim; the three internal
// "return cp" sites now return true so the caller performs the same
// early return. Control flow and ordering are unchanged.
bool Evaluator::exit_validate_success_(MutationCheckpoint& cp, bool success, bool nested_boundary,
                                       bool soft_only_below, bool provenance_miss) {
    const auto post_size = workspace_flat_->all_mutations().size();
    std::uint64_t nodes_changed = 0;
    if (post_size > cp.mutation_log_size) {
        nodes_changed = post_size - cp.mutation_log_size;
    }
    const std::uint64_t epoch_after = defuse_version_.load(std::memory_order_acquire);
    // Issue #4564: typed before/after are the Mutation epoch at the
    // stamp. The mutation-impact ring keeps this defuse surrogate.
    const std::uint64_t audit_epoch = ::aura::core::current_mutation_epoch();
    const std::uint64_t epoch_delta = epoch_after - cp.version;
    // Surrogate reasons mask: bit 0 = any node was
    // touched (kGeneralDirty equivalent).
    // Higher bits reserved for follow-up
    // MutationRecord reason bytes.
    const std::uint8_t reasons_mask = nodes_changed > 0 ? 0x01 : 0x00;
    mutation_impact_count_.fetch_add(1, std::memory_order_relaxed);
    if (nodes_changed > 0) {
        mutation_impact_nodes_changed_total_.fetch_add(nodes_changed, std::memory_order_relaxed);
    }
    // OR the new reasons into the running mask
    // (relaxed atomic CAS loop; the mask is for
    // observability only).
    std::uint64_t cur = mutation_impact_reasons_seen_mask_.load(std::memory_order_relaxed);
    while (!mutation_impact_reasons_seen_mask_.compare_exchange_weak(cur, cur | reasons_mask,
                                                                     std::memory_order_relaxed)) {
    }
    // Append to the ring buffer (lockless; the
    // 8-slot ring tolerates torn writes from
    // concurrent boundaries — worst case is one
    // stale entry visible to (query :mutation-impact)
    // for one read, which is acceptable for
    // observability). We index by ring_seq_
    // modulo the ring size.
    const auto seq = mutation_impact_ring_seq_.fetch_add(1, std::memory_order_relaxed);
    auto& slot = mutation_impact_ring_[seq % kMutationImpactRingSize];
    slot.epoch_after = epoch_after;
    slot.epoch_delta = epoch_delta;
    slot.nodes_changed = nodes_changed;
    slot.reasons_mask = reasons_mask;
    // Issue #676: security audit event for successful mutations.
    std::string_view audit_op = "structural";
    ast::NodeId audit_target = ast::NULL_NODE;
    const auto& log = workspace_flat_->all_mutations();
    if (post_size > cp.mutation_log_size && post_size <= log.size()) {
        const auto& rec = log[post_size - 1];
        audit_op = rec.operator_name;
        audit_target = rec.target_node;
    }
    // Issue #3780: outermost pre-persist may have already appended
    // under fail-closed + WAL — skip only that duplicate. Nested /
    // Soft / WAL-off keep this post-success emit (#3056 / #3734 AC3).
    if (g_tls_mutation_audit_wal_precommitted) {
        g_tls_mutation_audit_wal_precommitted = false;
    } else {
        (void)emit_mutation_audit(static_cast<std::uint32_t>(nodes_changed),
                                  static_cast<std::uint32_t>(epoch_delta), audit_op, audit_target);
    }
    // Issue #2038 / #2988: push-automatic DefUse/IR/JIT cascade so the
    // next eval-current / apply_closure sees updated caches without a
    // manual invalidate. #2988 adds binding_gen + JIT invalidate signal
    // (precise default; coarse env fallback). Scoped to mutation-log
    // targets + staged defuse names. No-op when log empty.
    // Issue #3658: type dirty txn + mirror must already have run on
    // the outermost production success path (Guard persist-front).
    // This cascade is IR dirty / BFS enqueue only — Phase-5 densify
    // is not a type txn.
    // Issue #4678: a nested boundary's log range is a suffix of the
    // enclosing non-soft boundary's, whose own cascade (after the
    // outermost type txn) re-lowers the same dirty defines again. Defer
    // the eager re-lower to that outer exit; the dirty marks stay, so
    // any lookup in between still fails closed to a re-lower.
    // AURA_NESTED_CASCADE_RELOWER=1 restores the per-boundary re-lower.
    const bool defer_relower_a =
        nested_boundary && !soft_only_below && !nested_cascade_relower_forced();
    push_post_mutate_incremental_cascade(cp.mutation_log_size, defer_relower_a);
    // Issue #2144: selective predicate-memo invalidate + occurrence
    // reanalyze on outermost success exit only (long-lived engine).
    // Nested guards defer to outer; after cascade so dirty bits stamp.
    // Issue #4346: collect_existing_stale walks every node even when
    // the mutation log did not grow. A heap-slot write did not stale
    // an If, so that scan is not this guard's work.
    const bool heap_occ_quiet = (cp.heap_slot_only || cp.literal_patch_quiet) && !cp.lightweight &&
                                workspace_flat_->mutation_log_size() <= cp.mutation_log_size;
    if (!nested_boundary && !heap_occ_quiet)
        refresh_occurrence_on_guard_exit(cp.mutation_log_size, nodes_changed);
    // Issue #1589 / #1614 / #1894 / #2027 / #2029: TypedMutationAudit
    // trail + real invariant suite on mutation boundary hot path.
    // Contextual sampling (#1894) forces audit for large dirty / linear.
    // #2027: nested/atomic_batch never under-samples.
    // #2029: Full strategy always tries per-category partial recovery
    // (type recheck / linear re-enforce / provenance restamp) before
    // structural rollback — composite and single-boundary alike.
    // #2102: provenance_miss (consumed above) forces Full-path audit.
    // Issue #2215 RenderFastExit: skip Full suite under render hotpath
    // success (frame budget); still record lightweight boundary outcome.
    {
        const std::uint64_t mid = cp.audit_mid;
        const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
        if (render_fast_exit_this_boundary_ && !nested_boundary) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->render_fast_exit_skipped_audit_total.fetch_add(1, std::memory_order_relaxed);
            clear_txn_dirty();
            // Issue #2814: intentional skip of invariant suite (frame budget).
            typed_audit::note_invariant_enforcement_skipped(mid);
            typed_audit::record_boundary_outcome(mid, audit_op, audit_epoch, audit_epoch,
                                                 /*success=*/true,
                                                 static_cast<std::uint32_t>(audit_target),
                                                 static_cast<std::uint32_t>(nodes_changed), fid);
            // Issue #3322: production/Full still drop stale defuse/IR so
            // a mid-boundary query cannot observe pre-proof state before
            // outermost TypeLinearCommitProof. Soft/Off: helper no-ops.
            invalidate_defuse_index_for_nested_();
            // Skip Full/composite invariant walk + partial recovery.
        } else if (rebind_light_skip_heavy_exit(*this) || heap_occ_quiet) {
            // Issue #4357: record the boundary and skip the suite.
            // The body's finish_mutate_hard_gate already ran. A nested
            // guard is composite and would always enter
            // composite_txn_commit even when the strategy is Sampled.
            clear_txn_dirty();
            typed_audit::note_invariant_enforcement_skipped(mid);
            typed_audit::record_boundary_outcome(mid, audit_op, audit_epoch, audit_epoch,
                                                 /*success=*/true,
                                                 static_cast<std::uint32_t>(audit_target),
                                                 static_cast<std::uint32_t>(nodes_changed), fid);
            invalidate_defuse_index_for_nested_();
        } else {
            const bool linear_hint = (audit_op.find("linear") != std::string_view::npos) ||
                                     (audit_op.find("move") != std::string_view::npos) ||
                                     (audit_op.find("inline") != std::string_view::npos);
            // Issue #2223: match sites force Sampled hard-gate / audit
            // (mirror linear_ops_present — ADT self-mod must not under-sample).
            bool match_sites = false;
            // Issue #4346: a heap-slot guard did not edit the tree.
            // has_match_info over every node is O(defines) per write.
            const bool heap_slot_quiet_a =
                (cp.heap_slot_only || cp.literal_patch_quiet) && !cp.lightweight &&
                !(workspace_flat_ && workspace_flat_->mutation_log_size() > cp.mutation_log_size);
            // Issue #5529: match_sites_live_ is the O(1) existence bit the
            // per-node has_match_info walk used to recompute.
            if (workspace_flat_ && !heap_slot_quiet_a)
                match_sites = workspace_flat_->has_match_sites_live();
            const bool batch_active = cp.bump_suppressed_at_entry ||
                                      (workspace_flat_ && workspace_flat_->atomic_batch_active());
            const bool nested_or_batch = nested_boundary || batch_active;
            // Issue #4089/#6250: orch soft frames below this boundary are not
            // a real composite nesting; only atomic batches are always composite.
            const bool composite = nested_or_batch && (batch_active || !soft_only_below);
            const auto strat = typed_audit::get_strategy();
            // Issue #2145: Strict sandbox links Full-class hard gate.
            const bool strict_sandbox = aura::core::sandbox::is_strict();
            const bool hard_gate = typed_audit::requires_invariant_hard_gate(
                nodes_changed, linear_hint, strict_sandbox, match_sites,
                /*mutate_session=*/true);
            // Issue #2514 / #2545 / Issue #2559: unified linear force entry
            // is single rollback authority for synth + sticky post-mutate /
            // escape (three-layer type-half inventory site).
            // Decision table (see force_linear_rollback / typecheck):
            //   SynthHardFail (prod/strict) → force + skip soft recovery
            //   Soft Warning only           → no force; continue audit below
            //   PostMutate / CrossBatch     → sticky may force if set
            //   None                        → post-mutate ownership defense
            // Must run before Sampled skip / partial recovery so soft recovery
            // cannot claim Success after a synth TypeError.
            // force_linear_rollback classifies linear_synth_hard_fail_pending
            // first (deny_if_linear_synth_hard_fail is the thin alias).
            // Issue #4082: capture the synth sticky before force clears it.
            // Nested re-arms it so the outer pre-persist belt still denies.
            const bool synth_sticky = linear_synth_hard_fail_pending();
            if (force_linear_rollback(composite ? "composite-linear-synth-hard-fail"
                                                : "linear-synth-hard-fail")) {
                // Issue #3217: fence then restore then proof clear then stamp.
                if (abort_ir_cache_begin_force_fn_)
                    abort_ir_cache_begin_force_fn_();
                // Issue #4082 / #3232: hold abort authority across the
                // dual-topology restore (same shape as the later arm).
                typed_audit::AbortAuthorityHold abort_authority;
                const auto mid_abort_ver_a = typed_audit::begin_mid_abort_authority(cp.audit_mid);
                (void)mid_abort_ver_a;
                // Issue #4082: dual topology so dirty SoA matches the
                // restored children.
                BoundaryRollbackStats stats;
                // Issue #4346: empty children_ snapshot is not a pre-image.
                if (checkpoint_skips_child_restore(cp))
                    stats.field_records_rolled =
                        workspace_flat_->rollback_to_size(cp.mutation_log_size, cp.region_key);
                else
                    stats.field_records_rolled = workspace_flat_->abort_restore_dual_topology(
                        cp.mutation_log_size, std::move(cp.children_snapshot),
                        std::move(cp.dirty_soa_snapshot), std::move(cp.marker_provenance_snapshot),
                        cp.region_key);
                if (stats.field_records_rolled > 0) {
                    bump_mutation_log_rollback_count();
                    if (nested_boundary)
                        bump_edsl_nested_atomic_rollback();
                }
                stats.children_column_restored = true;
                if (cp.fine_rollback) {
                    workspace_flat_->restore_sym_id(std::move(cp.sym_id_snapshot));
                    workspace_flat_->restore_param_columns(std::move(cp.param_snapshot));
                    stats.sym_id_column_restored = true;
                    stats.param_columns_restored = true;
                }
                if (workspace_flat_->atomic_batch_active() != cp.bump_suppressed_at_entry) {
                    if (cp.bump_suppressed_at_entry)
                        workspace_flat_->begin_atomic_batch();
                    else
                        workspace_flat_->rollback_atomic_batch();
                    suppressed_misalign_caught_.fetch_add(1, std::memory_order_relaxed);
                }
                last_boundary_rollback_stats_ = stats;
                defuse_index_invalidate(defuse_index_);
                // Issue #3821: pair begin fence with force-dirty after
                // topology restore (same order as dual-topology abort
                // arms). Clears abort_force_in_progress_; drops pre-abort
                // irs / stamps abort_map_invalid so lookup cannot thrash
                // on a stuck in_progress latch.
                if (abort_ir_cache_force_dirty_fn_)
                    abort_ir_cache_force_dirty_fn_();
                // Issue #3116: synth-hard-fail rollback is a production abort.
                dual_clear_coercion_state_on_abort();
                // Issue #3217 / #3030: proof clear before deny stamp.
                typed_audit::clear_type_linear_commit_proof_on_abort();
                if (!nested_boundary)
                    clear_txn_dirty();
                typed_audit::record_boundary_deny_after_restore(
                    mid, composite ? "composite-linear-synth-hard-fail" : "linear-synth-hard-fail",
                    audit_epoch, audit_epoch, static_cast<std::uint32_t>(audit_target), 0, fid);
                if (strict_sandbox)
                    typed_audit::capture_audit_event_forced(
                        mid, "strict-linear-synth-denied", typed_audit::MutationKind::Structural,
                        audit_epoch, audit_epoch, typed_audit::AuditOutcome::Error,
                        static_cast<std::uint32_t>(audit_target), 0, fid, 0,
                        static_cast<std::uint32_t>(capability_tenant_id()));
                // Issue #4082: force_linear_rollback already cleared the
                // sticky, so a live stamp would see linear_ok and publish
                // green. Explicit deny is the pre-clear authority.
                // Restore occurrence to the enter size (same #3158 helper
                // as the later invariant arm). Outermost notes the dtor
                // fail flip; nested re-arms synth for the outer belt.
                if (typed_audit::production_defaults_active() ||
                    typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                    if (auto* tc = static_cast<aura::compiler::TypeChecker*>(
                            commit_type_checker_handle())) {
                        const auto dropped =
                            tc->constraint_system().restore_or_clear_occurrence_to_entry(
                                cp.occurrence_entry_size);
                        aura::compiler::typed_audit::note_occurrence_abort_restore(dropped);
                    }
                    restore_abort_type_face(cp);
                } else {
                    aura::compiler::typed_audit::note_occurrence_abort_observe();
                }
                aura_clear_occurrence_persist_buffer(this);
                clear_type_export_authority();
                {
                    void* tc_handle = commit_type_checker_handle();
                    typed_audit::note_stamp_last_look_tc(tc_handle);
                    const auto truth = freeze_proof_goal_truth_from_type_checker(tc_handle);
                    (void)typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                        ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                        /*linear_ok=*/false, truth.live_goal_count, truth.goal_fingerprint,
                        truth.from_cs,
                        /*force_reason=*/3);
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeReject);
                }
                if (!nested_boundary)
                    typed_audit::note_outermost_audit_rollback_needs_fail();
                else if (synth_sticky)
                    note_linear_synth_hard_fail_pending();
                typed_audit::end_mid_abort_authority(cp.audit_mid);
                return true;
            }
            // Composite paths never under-sample (self-evo multi-step safety).
            // Provenance miss forces audit even when Sampled would skip and
            // even when nodes_changed==0 (apply may be the only side effect).
            // Issue #2108: linear_ops_present (linear_hint) and composite
            // always force the escape hard-block path — Sampled must not
            // skip analyze_linear_escape / Moved live-root checks.
            // Issue #2145: Full/Strict hard_gate always audits (even small dirty).
            // Issue #2223: match_sites force Sampled audit.
            const bool do_audit =
                strat != typed_audit::AuditStrategy::Off &&
                (hard_gate || provenance_miss || composite || linear_hint || match_sites ||
                 (nodes_changed > 0 && typed_audit::should_audit_contextual(
                                           mid, nodes_changed, linear_hint, match_sites)));
            if (!do_audit && strat == typed_audit::AuditStrategy::Sampled)
                typed_audit::g_typed_mutation_audit_counters.hard_gate_sampled_skip_total.fetch_add(
                    1, std::memory_order_relaxed);
            if (do_audit) {
                typed_audit::InvariantAuditResult first{};
                bool inv_ok = false;
                bool recovered = false;
                // Issue #2105: composite/nested/atomic_batch uses ordered
                // commit barrier (solve_delta_occurrence → linear revalidate
                // → invariant audit → Full partial recovery or reject).
                // Issue #2260: non-composite hard-gate must prove SOLVED /
                // !truncated_reverify (or full-resync) before native continues.
                if (composite) {
                    typed_audit::CompositeTxnCommitResult ccr{};
                    // Issue #2851: stage mutations-since-boundary-enter so
                    // composite_txn_commit body (which holds the #2610
                    // auto_partial_from_cone bump site) can run the
                    // log-delta force-partial check. Quiet path (no
                    // log delta / Soft default) stores 0 → zero behavior
                    // change. Default 0 also matches the empty-state
                    // reset below.
                    const std::uint64_t log_delta =
                        workspace_flat_ && cp.mutation_log_size > 0
                            ? (workspace_flat_->mutation_log_size() > cp.mutation_log_size
                                   ? workspace_flat_->mutation_log_size() - cp.mutation_log_size
                                   : 0ull)
                            : 0ull;
                    typed_audit::g_composite_commit_log_forces_partial_pending_log_delta.store(
                        log_delta, std::memory_order_relaxed);
                    inv_ok = composite_txn_commit(
                        mid, audit_op, static_cast<std::uint32_t>(audit_target), audit_epoch,
                        audit_epoch, nested_boundary, batch_active, &ccr);
                    // Reset pending log_delta after composite_txn_commit
                    // returns so subsequent non-composite boundaries
                    // don't see stale value. composite_txn_commit body
                    // reads + clears via the new #2851 check below.
                    typed_audit::g_composite_commit_log_forces_partial_pending_log_delta.store(
                        0, std::memory_order_relaxed);
                    first = ccr.audit;
                    recovered = ccr.partial_recovered;
                    if (inv_ok)
                        clear_txn_dirty();
                } else {
                    bool proof_trunc = false;
                    bool proof_force = false;
                    const bool proof_ok = boundary_solve_proof_gate(
                        hard_gate, linear_hint, nodes_changed, &proof_trunc, &proof_force);
                    if (hard_gate && (!proof_ok || proof_force)) {
                        first.type_ok = false;
                        inv_ok = false;
                        // Fall through to force-rollback path below.
                    } else {
                        inv_ok = run_typed_mutation_invariant_audit(
                            mid, audit_op, static_cast<std::uint32_t>(audit_target), audit_epoch,
                            audit_epoch,
                            /*composite_mode=*/false, &first);
                    }
                    (void)proof_trunc;
                }
                // #1894 / #2029 / #2145: non-composite Full/Strict hard-gate →
                // per-category partial recover before structural rollback.
                if (!composite && !inv_ok && hard_gate) {
                    auto& ac = typed_audit::g_typed_mutation_audit_counters;
                    ac.partial_recovery_attempt_total.fetch_add(1, std::memory_order_relaxed);
                    ac.hard_gate_audits_total.fetch_add(1, std::memory_order_relaxed);
                    // Prefer linear re-enforce first (cheap; often fixes Moved live roots).
                    if (!first.linear_ok || first.cross_batch_linear_escape) {
                        ac.partial_recovery_linear_total.fetch_add(1, std::memory_order_relaxed);
                        (void)linear_post_mutate_enforce_all();
                        (void)enforce_linear_boundary_consistency(kLinearGcRootAuditTypedMutate,
                                                                  /*mark_all_linear=*/true);
                        // Issue #2695: unified rebind entry — routes
                        // densify-driven rebind through the same API
                        // as steal / Agent (single entry for Agents).
                        // AC3 zero-cost short-circuit when no roots
                        // were remapped; real per-root span wires in
                        // follow-up. Production force-rollback on
                        // mismatch (returns false) per #2563 contract.
                        // Issue #2708: real per-root walk wires through
                        // this same call site.
                        // Issue #2723: wire non-empty span via
                        // collect_linear_or_dirty_roots_for_rebind()
                        // (single source of truth — densify + steal
                        // share the same helper per AC4). AC3 zero-cost
                        // preserved when no linear roots registered.
                        (void)aura::compiler::ownership_rebind_after_remap(
                            aura::compiler::collect_linear_or_dirty_roots_for_rebind(),
                            aura::compiler::RemapReason::Densify);
                    }
                    // Type-only recheck: re-driven by the full suite below
                    // (visitor rewalks NotChecked / dirty mutations).
                    if (!first.type_ok) {
                        ac.partial_recovery_type_total.fetch_add(1, std::memory_order_relaxed);
                    }
                    // Provenance fail → restamp pins / generations + re-validate chain.
                    if (!first.provenance_ok) {
                        ac.partial_recovery_provenance_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                        // Issue #3309: route through the unified entry
                        // (single budget/torn decision + node-gen /
                        // pinned-stable pairing) instead of adjacent
                        // direct calls — abort-partial-recovery shares
                        // the same restamp family as outermost abort.
                        // clang-format off
                            (void)unified_restamp_after_boundary(
                                UnifiedRestampSite::AbortRestore);
                        // clang-format on
                        (void)post_mutation_reflect_validate();
                    }
                    // Issue #2223: ADT renarrow / revalidate before re-audit.
                    if (!first.adt_ok) {
                        ac.partial_recovery_adt_total.fetch_add(1, std::memory_order_relaxed);
                        partial_recover_adt_exhaustiveness(mid);
                    }
                    typed_audit::InvariantAuditResult after{};
                    inv_ok = run_typed_mutation_invariant_audit(
                        mid, "full-partial-recover", static_cast<std::uint32_t>(audit_target),
                        audit_epoch, audit_epoch,
                        /*composite_mode=*/false, &after);
                    if (inv_ok) {
                        recovered = true;
                        ac.partial_recovery_success_total.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ac.partial_recovery_fail_total.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                // Issue #2145 / #2545 / #2029: hard-gate force rollback
                // for Full / Strict / composite. Linear axes go through
                // the unified force_linear_rollback entry first (single
                // counter ownership; no double-count with
                // linear_invariant_fail). Structural rollback only if
                // partial recover did not succeed.
                if (!inv_ok && (composite || hard_gate)) {
                    if (!recovered) {
                        // add_mutate holds an outermost wrapper Guard; the
                        // primitive's try_acquire is nested → composite.
                        // Nested success must not dual-restore here: that
                        // undoes mutate:rebind after it returned #t.
                        // Outermost owns commit / Full fail-closed restore.
                        // Issue #4089: only real Guard nesting keeps the
                        // nested-success skip. When only orch soft frames
                        // remain below, this boundary is the type-authority
                        // outermost — restore + flip Guard success (via
                        // note_outermost_audit_rollback_needs_fail, consumed
                        // by the dtor) so the existing abort path runs
                        // instead of committing a type-failed tree.
                        if (nested_boundary && success && !soft_only_below)
                            goto skip_nested_success_composite_restore;
                        auto& ac = typed_audit::g_typed_mutation_audit_counters;
                        const bool linear_forced = force_linear_rollback(
                            composite ? "composite-linear-force" : "linear-force-rollback", &first);
                        if (!linear_forced &&
                            (strat == typed_audit::AuditStrategy::Full || hard_gate)) {
                            // Type / provenance / adt (non-linear) force path.
                            ac.full_strategy_force_rollback_total.fetch_add(
                                1, std::memory_order_relaxed);
                            ac.hard_gate_force_rollback_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                                m->typed_mutation_full_force_rollback_total.fetch_add(
                                    1, std::memory_order_relaxed);
                            aura_escape_move_gate_clear();
                            g_linear_escape_gate_clear_on_rollback_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        if (composite) {
                            ac.composite_full_rollback_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                        }
                        // Issue #2309: linear force path already cleared the
                        // escape gate inside force_linear_rollback; non-linear
                        // path cleared above.
                        // Issue #2284: publish boundary hard-reject signal on the
                        // repair surface. The typecheck path already published the
                        // detailed unresolved_affected_nodes data; we only update
                        // the status + publish_total here to avoid clobbering the
                        // repair set with an empty boundary-only snapshot.
                        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                            constexpr std::uint64_t kHardRejectStatus = 99;
                            m->type_repair_last_timeout_status.store(kHardRejectStatus,
                                                                     std::memory_order_relaxed);
                            m->type_repair_publish_total.fetch_add(1, std::memory_order_relaxed);
                        }
                        // Agent-visible deny reason (#2145 / #2076 shape).
                        std::string_view deny_kind = "invariant";
                        if (first.cross_batch_linear_escape)
                            deny_kind = "linear-escape";
                        else if (!first.linear_ok)
                            deny_kind = "linear";
                        else if (!first.type_ok)
                            deny_kind = "type";
                        else if (!first.provenance_ok)
                            deny_kind = "provenance";
                        last_mutate_error_ = typed_audit::format_invariant_deny_reason(
                            deny_kind, capability_tenant_id(),
                            composite ? "composite-invariant-force-rollback"
                                      : "invariant-force-rollback");
                        if (strict_sandbox) {
                            strict_mutate_hold_.store(1, std::memory_order_relaxed);
                            ac.hard_gate_strict_hold_total.fetch_add(1, std::memory_order_relaxed);
                        }
                        // Issue #2959: dual topology structural undo (same as
                        // failure path) under one structural exclusive.
                        // Issue #3117: publish abort-force fence before restore.
                        if (abort_ir_cache_begin_force_fn_)
                            abort_ir_cache_begin_force_fn_();
                        // Issue #3193 / Issue #3232: abort authority hold (one face).
                        typed_audit::AbortAuthorityHold abort_authority;
                        // Issue #3281: mid-bound abort authority for this
                        // abort-restore (production/Full). Released after
                        // the clears below (see end_mid_abort_authority).
                        const auto mid_abort_ver =
                            typed_audit::begin_mid_abort_authority(cp.audit_mid);
                        BoundaryRollbackStats stats;
                        // Issue #3897: pass the enter dirty-SoA snapshot
                        // so invariant force-rollback does not leave
                        // phantom over-dirty cones (#3865 incomplete).
                        // Issue #4346: empty children_ snapshot is not a pre-image.
                        if (checkpoint_skips_child_restore(cp))
                            stats.field_records_rolled = workspace_flat_->rollback_to_size(
                                cp.mutation_log_size, cp.region_key);
                        else
                            stats.field_records_rolled =
                                workspace_flat_->abort_restore_dual_topology(
                                    cp.mutation_log_size, std::move(cp.children_snapshot),
                                    std::move(cp.dirty_soa_snapshot),
                                    std::move(cp.marker_provenance_snapshot), cp.region_key);
                        if (stats.field_records_rolled > 0) {
                            bump_mutation_log_rollback_count();
                            if (nested_boundary)
                                bump_edsl_nested_atomic_rollback();
                        }
                        stats.children_column_restored = true;
                        // Issue #3743: force-rollback restamp before the
                        // early return (Phase-1 probes must not see a
                        // post-mutate pin gen on the restored tree).
                        if (typed_audit::production_defaults_active() ||
                            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)
                            (void)unified_restamp_after_boundary(UnifiedRestampSite::AbortRestore);
                        // Issue #3095: post-restore macro hygiene invariant
                        // enforcement (paired with #2959 dual-topology abort).
                        (void)check_macro_hygiene_invariant_post_restore(
                            "invariant-force-rollback");
                        if (cp.fine_rollback) {
                            workspace_flat_->restore_sym_id(std::move(cp.sym_id_snapshot));
                            workspace_flat_->restore_param_columns(std::move(cp.param_snapshot));
                            stats.sym_id_column_restored = true;
                            stats.param_columns_restored = true;
                        }
                        // Realign atomic-batch flag if nested path left it inconsistent.
                        if (workspace_flat_->atomic_batch_active() != cp.bump_suppressed_at_entry) {
                            if (cp.bump_suppressed_at_entry)
                                workspace_flat_->begin_atomic_batch();
                            else
                                workspace_flat_->rollback_atomic_batch();
                            suppressed_misalign_caught_.fetch_add(1, std::memory_order_relaxed);
                        }
                        // Issue #3033 / #3551: dual-topology abort → force-dirty
                        // IR cache + drop pre-abort irs (clear_cache_v2_for_define).
                        if (abort_ir_cache_force_dirty_fn_)
                            abort_ir_cache_force_dirty_fn_();
                        // Issue #3030: invariant force-rollback clears proof face.
                        typed_audit::clear_type_linear_commit_proof_on_abort();
                        // Issue #3102: AC1+AC2+AC3+AC4 — CoercionMap abort rewind
                        // (production/Full). Soft path bumps the observe counter.
                        if (typed_audit::production_defaults_active() ||
                            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                            aura::compiler::dirty::truncate_type_cone_to_size(
                                cp.coercion_cone_size_at_entry);
                            auto coerced = aura::compiler::coerced_nodes_tracker_take();
                            if (!coerced.empty()) {
                                const auto added =
                                    aura::compiler::dirty::force_dead_coercion_elim_into_cone(
                                        coerced);
                                aura::compiler::g_coercion_map_abort_forced_dirty_total.fetch_add(
                                    added, std::memory_order_relaxed);
                            }
                            aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
                            typed_audit::clear_coercion_commit_readiness_on_abort();
                            // Issue #3158: AC2 — abort restore-or-clear (production/Full).
                            // See first abort site for full rationale. Sibling
                            // of the coercion rewind — runs AFTER dual-topology +
                            // proof + coercion clear, BEFORE post-abort lookup.
                            if (auto* tc = static_cast<aura::compiler::TypeChecker*>(
                                    commit_type_checker_handle())) {
                                const auto dropped =
                                    tc->constraint_system().restore_or_clear_occurrence_to_entry(
                                        cp.occurrence_entry_size);
                                aura::compiler::typed_audit::note_occurrence_abort_restore(dropped);
                            }
                            restore_abort_type_face(cp);
                            aura::compiler::g_coercion_map_abort_rewind_total.fetch_add(
                                1, std::memory_order_relaxed);
                        } else {
                            aura::compiler::g_coercion_map_abort_rewind_observe_total.fetch_add(
                                1, std::memory_order_relaxed);
                            (void)aura::compiler::coerced_nodes_tracker_take();
                            // Issue #3158: Soft / Off path — observe counter only.
                            aura::compiler::typed_audit::note_occurrence_abort_observe();
                        }
                        // Issue #3116: last_coercions_ + TLS active context.
                        dual_clear_coercion_state_on_abort();
                        // Issue #3193: persist clear before hold ends.
                        aura_clear_occurrence_persist_buffer(this);
                        // Issue #3517: persist already granted query:type on the
                        // success-entered path. Drop grant + flip Guard success
                        // after this exit so the dtor `!success` tail runs.
                        clear_type_export_authority();
                        typed_audit::note_outermost_audit_rollback_needs_fail();
                        last_boundary_rollback_stats_ = stats;
                        defuse_index_invalidate(defuse_index_);
                        // Issue #2105: leave txn_dirty set until outermost clean exit,
                        // or clear when no remaining nested guards.
                        if (!nested_boundary)
                            clear_txn_dirty();
                        typed_audit::record_boundary_deny_after_restore(
                            mid,
                            composite ? "composite-invariant-force-rollback"
                                      : "invariant-force-rollback",
                            audit_epoch, audit_epoch, static_cast<std::uint32_t>(audit_target), 0,
                            fid);
                        // Strict trail: Error outcome for Agent dashboards.
                        if (strict_sandbox)
                            typed_audit::capture_audit_event_forced(
                                mid, "strict-invariant-denied",
                                typed_audit::MutationKind::Structural, audit_epoch, audit_epoch,
                                typed_audit::AuditOutcome::Error,
                                static_cast<std::uint32_t>(audit_target), 0, fid, 0);
                        // Issue #3281: mid-bound authority post-clear check —
                        // same shape as the main abort site. If a concurrent
                        // densify/steal bumped the mid authority version during
                        // this abort-restore's clears, force reject (no green
                        // stamp on torn state).
                        if (mid_abort_ver != 0 && typed_audit::mid_abort_authority_version(
                                                      cp.audit_mid) != mid_abort_ver) {
                            typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(
                                1, std::memory_order_relaxed);
                            typed_audit::clear_type_linear_commit_proof_on_abort();
                            typed_audit::clear_coercion_commit_readiness_on_abort();
                            aura_clear_occurrence_persist_buffer(this);
                            (void)
                                typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                                    ::aura::core::current_mutation_epoch(),
                                    /*would_allow_commit=*/false,
                                    /*linear_ok=*/false, typed_audit::kProofLiveGoalCountHintAuto,
                                    /*goal_fingerprint=*/0, /*from_cs=*/false,
                                    /*force_reason=*/::aura::scale::kBits16);
                            typed_audit::publish_type_linear_proof_outcome(
                                typed_audit::kTypeLinearProofOutcomeReject);
                        }
                        typed_audit::end_mid_abort_authority(cp.audit_mid);
                        return true;
                    }
                }
            skip_nested_success_composite_restore:
                // Success path: record outcome when audit passed / recovered.
                // Enforcement already linked via record_invariant_audit_result.
                if (inv_ok || recovered) {
                    if (!nested_boundary)
                        clear_txn_dirty();
                    typed_audit::record_boundary_outcome(
                        mid, audit_op, audit_epoch, audit_epoch, /*success=*/true,
                        static_cast<std::uint32_t>(audit_target),
                        static_cast<std::uint32_t>(nodes_changed), fid);
                }
            } else {
                // Issue #2814: Sampled/quiet path — no invariant suite;
                // mark intentional skip so Success trail is not a gap.
                typed_audit::note_invariant_enforcement_skipped(mid);
                if (!nested_boundary)
                    clear_txn_dirty();
                typed_audit::record_boundary_outcome(
                    mid, audit_op, audit_epoch, audit_epoch, /*success=*/true,
                    static_cast<std::uint32_t>(audit_target),
                    static_cast<std::uint32_t>(nodes_changed), fid);
            }
        } // !render_fast_exit_this_boundary_
    }
    // Issue #488 / #1611 / #2765: post-mutate reflect auto_validate /
    // hygiene_validate on Guard success path (schema-level closed loop).
    // Default ON (guard_reflect_validate_enabled_); Soft → metric-only
    // on fail; Strict → structural force-rollback. RenderFastExit and
    // flag-off → zero validate cost (skip counter only).
    // (Also covered as provenance leg of #1614 invariant audit when sampled.)
    if (render_fast_exit_this_boundary_.load(std::memory_order_relaxed) ||
        !get_guard_reflect_validate_enabled() || rebind_light_skip_heavy_exit(*this) ||
        cp.heap_slot_only || cp.literal_patch_quiet) {
        bump_guard_reflect_validate_skipped(); // #2765 AC4 quiet / opt-out
    } else {
        bump_guard_reflect_validate(); // #2765 Agent counter
        const bool reflect_ok = post_mutation_reflect_validate();
        if (!reflect_ok) {
            bump_guard_reflect_validate_fail(); // #2765
            const bool strict_sandbox = aura::core::sandbox::is_strict();
            if (strict_sandbox && workspace_flat_) {
                // #2765 AC1 Strict: schema/hygiene fail → force structural undo
                // (mirrors invariant hard-gate force-rollback shape).
                bump_guard_reflect_validate_strict_rollback();
                // Issue #2959: dual topology undo under one structural exclusive.
                // Issue #3117: publish abort-force fence before restore.
                if (abort_ir_cache_begin_force_fn_)
                    abort_ir_cache_begin_force_fn_();
                // Issue #3193 / Issue #3232: abort authority hold (one face).
                typed_audit::AbortAuthorityHold abort_authority;
                // Issue #3281: mid-bound abort authority for this
                // abort-restore (production/Full). Released after the
                // clears below (see end_mid_abort_authority).
                const auto mid_abort_ver = typed_audit::begin_mid_abort_authority(cp.audit_mid);
                BoundaryRollbackStats stats;
                // Issue #3897: pass the enter dirty-SoA snapshot so
                // Strict reflect-validate rollback does not leave
                // phantom over-dirty cones (#3865 incomplete).
                // Issue #4346: empty children_ snapshot is not a pre-image.
                if (checkpoint_skips_child_restore(cp))
                    stats.field_records_rolled =
                        workspace_flat_->rollback_to_size(cp.mutation_log_size, cp.region_key);
                else
                    stats.field_records_rolled = workspace_flat_->abort_restore_dual_topology(
                        cp.mutation_log_size, std::move(cp.children_snapshot),
                        std::move(cp.dirty_soa_snapshot), std::move(cp.marker_provenance_snapshot),
                        cp.region_key);
                if (stats.field_records_rolled > 0) {
                    bump_mutation_log_rollback_count();
                    if (nested_boundary)
                        bump_edsl_nested_atomic_rollback();
                }
                stats.children_column_restored = true;
                // Issue #3743: Strict reflect-validate rollback restamp
                // before the early return (same window as force-rollback).
                if (typed_audit::production_defaults_active() ||
                    typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)
                    (void)unified_restamp_after_boundary(UnifiedRestampSite::AbortRestore);
                // Issue #3095: post-restore macro hygiene invariant
                // enforcement (Strict path).
                (void)check_macro_hygiene_invariant_post_restore(
                    "guard-reflect-validate-strict-rollback");
                if (cp.fine_rollback) {
                    workspace_flat_->restore_sym_id(std::move(cp.sym_id_snapshot));
                    workspace_flat_->restore_param_columns(std::move(cp.param_snapshot));
                    stats.sym_id_column_restored = true;
                    stats.param_columns_restored = true;
                }
                // Issue #3033 / #3551: dual-topology abort → force-dirty
                // IR cache + drop pre-abort irs (clear_cache_v2_for_define).
                if (abort_ir_cache_force_dirty_fn_)
                    abort_ir_cache_force_dirty_fn_();
                // Issue #3030: Strict reflect-validate rollback clears proof face.
                typed_audit::clear_type_linear_commit_proof_on_abort();
                // Issue #3102: AC1+AC2+AC3+AC4 — CoercionMap abort rewind
                // (production/Full). Soft path bumps the observe counter.
                if (typed_audit::production_defaults_active() ||
                    typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                    aura::compiler::dirty::truncate_type_cone_to_size(
                        cp.coercion_cone_size_at_entry);
                    auto coerced = aura::compiler::coerced_nodes_tracker_take();
                    if (!coerced.empty()) {
                        const auto added =
                            aura::compiler::dirty::force_dead_coercion_elim_into_cone(coerced);
                        aura::compiler::g_coercion_map_abort_forced_dirty_total.fetch_add(
                            added, std::memory_order_relaxed);
                    }
                    aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
                    typed_audit::clear_coercion_commit_readiness_on_abort();
                    // Issue #3158: AC2 — abort restore-or-clear (production/Full).
                    // See first abort site for full rationale. Third
                    // twin-site sibling of the coercion rewind.
                    if (auto* tc = static_cast<aura::compiler::TypeChecker*>(
                            commit_type_checker_handle())) {
                        const auto dropped =
                            tc->constraint_system().restore_or_clear_occurrence_to_entry(
                                cp.occurrence_entry_size);
                        aura::compiler::typed_audit::note_occurrence_abort_restore(dropped);
                    }
                    restore_abort_type_face(cp);
                    aura::compiler::g_coercion_map_abort_rewind_total.fetch_add(
                        1, std::memory_order_relaxed);
                } else {
                    aura::compiler::g_coercion_map_abort_rewind_observe_total.fetch_add(
                        1, std::memory_order_relaxed);
                    (void)aura::compiler::coerced_nodes_tracker_take();
                    // Issue #3158: Soft / Off path — observe counter only.
                    aura::compiler::typed_audit::note_occurrence_abort_observe();
                }
                // Issue #3116: last_coercions_ + TLS active context.
                dual_clear_coercion_state_on_abort();
                // Issue #3193: persist clear before hold ends.
                aura_clear_occurrence_persist_buffer(this);
                // Issue #3517: success-entered Strict reflect rollback
                // must drop query:type grant (persist already granted).
                clear_type_export_authority();
                typed_audit::note_outermost_audit_rollback_needs_fail();
                last_boundary_rollback_stats_ = stats;
                defuse_index_invalidate(defuse_index_);
                if (!nested_boundary)
                    clear_txn_dirty();
                last_mutate_error_ = "guard-reflect-validate-fail-strict-rollback";
                const std::uint64_t mid = cp.audit_mid;
                const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
                typed_audit::record_boundary_deny_after_restore(
                    mid, "guard-reflect-validate-force-rollback", audit_epoch, audit_epoch, 0, 0,
                    fid);
                // Issue #3281: mid-bound authority post-clear check —
                // same shape as the main abort site. If a concurrent
                // densify/steal bumped the mid authority version during
                // this abort-restore's clears, force reject (no green
                // stamp on torn state).
                if (mid_abort_ver != 0 &&
                    typed_audit::mid_abort_authority_version(cp.audit_mid) != mid_abort_ver) {
                    typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(
                        1, std::memory_order_relaxed);
                    typed_audit::clear_type_linear_commit_proof_on_abort();
                    typed_audit::clear_coercion_commit_readiness_on_abort();
                    aura_clear_occurrence_persist_buffer(this);
                    (void)typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                        ::aura::core::current_mutation_epoch(), /*would_allow_commit=*/false,
                        /*linear_ok=*/false, typed_audit::kProofLiveGoalCountHintAuto,
                        /*goal_fingerprint=*/0,
                        /*from_cs=*/false, /*force_reason=*/::aura::scale::kBits16);
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeReject);
                }
                typed_audit::end_mid_abort_authority(cp.audit_mid);
                return true;
            }
            // Soft / non-Strict: metric-only; mutation stays committed.
        }
    }
    return false;
}
Evaluator::MutationCheckpoint Evaluator::exit_mutation_boundary(bool success) {
    auto& stack = active_mutation_stack();
    if (stack.empty())
        return {0, 0};
    const bool nested_boundary = stack.size() > 1;
    // Issue #4540: move, not copy — the checkpoint is popped right here and
    // its column / CS snapshots can be large.
    auto cp = std::move(stack.back());
    stack.pop_back();
    if (!nested_boundary) {
        // Issue #3918: hash-set! / vector-set! / set-car! / agent-bump!
        // take an outermost guard and do not append a FlatAST record.
        // flush reads this bit. Lightweight field checkpoints still count
        // (their records live on the side log, not mutation_log_).
        outermost_ast_mutated_.store(
            workspace_flat_ &&
                (cp.lightweight || workspace_flat_->mutation_log_size() > cp.mutation_log_size),
            std::memory_order_relaxed);
    }
    // Issue #4089: soft-only-below — only orch soft checkpoint frames
    // remain, so this exit IS the type-authority outermost. A failed audit
    // must take the real restore path below (never the nested-success skip
    // that would leave a type-failed tree committed on the agent fiber).
    // Host outermost (stack empty) and real Guard nesting are unchanged:
    // empty reads true but nested_boundary is already false there; any
    // non-soft frame below reads false and keeps the skip.
    bool soft_only_below = true;
    for (const auto& boundary_ctx : stack) {
        if (!boundary_ctx.orch_soft_frame) {
            soft_only_below = false;
            break;
        }
    }
    // Staged defuse names are consumed by this boundary's cascade and by
    // the outermost occurrence refresh, both before this function returns.
    // Drop them on the outermost return so the next boundary does not
    // replay the previous name set.
    struct ClearStagedDefuseOnOutermost : ::aura::core::NoCopy {
        Evaluator* ev;
        bool outermost;
        bool heap_slot;
        std::uint64_t region_key;
        ~ClearStagedDefuseOnOutermost() {
            // Issue #6334: concurrent HeapSlotShared guards never populate
            // defuse_affected_syms_; clearing the shared set from two heap
            // guards raced. Issue #6335: concurrent RegionExclusive guards
            // also race on the shared set; the next global boundary clears it.
            if (outermost && ev && !heap_slot && region_key == 0)
                ev->defuse_affected_syms_.clear();
        }
    } clear_staged_defuse{{}, this, !nested_boundary, cp.heap_slot_only, cp.region_key};
    // Issue #3322: production/Full force-close the pre-proof observation
    // window (nested exit + outermost render-fast skip). Soft/Off: no-op.
    // Does not stamp TypeLinearCommitProof or persist occurrence.
    // Issue #3233: pair pcv_checkpoint_live_enter from snapshot.
    struct PcvCkptExit : ::aura::core::NoCopy {
        bool on;
        ~PcvCkptExit() {
            if (on)
                aura::ast::pcv_checkpoint_live_exit();
        }
    } pcv_ckpt_exit{{}, !cp.lightweight && !cp.heap_slot_only && !cp.children_snap_skipped};
    // Issue #4432: BoundaryExit and phase-4 reemit run after this clear.
    // Capture the session audit mid first. join(0) would publish the
    // process Mutation epoch.
    std::uint64_t session_audit_mid = cp.audit_mid;
    if (session_audit_mid == 0 && typed_audit::g_tls_boundary_audit_noted)
        session_audit_mid = typed_audit::current_boundary_audit_mid();
    if (stack.empty())
        typed_audit::clear_boundary_audit_mid();
    // Issue #3379: outermost exit — drop the TLS evaluator slot so a
    // subsequent commit_readiness_live_policy() (outside any boundary)
    // falls back to today's face-only fill. Nested exits keep the
    // outer Evaluator's slot intact until the outermost runs.
    if (stack.empty()) {
        aura_typed_audit_clear_readiness_evaluator();
    }
    // Issue #3102: AC5 — the boundary exit decays the TLS depth (nested
    // exits decrement by 1; the outermost exit 1→0 clears the tracker).
    // Issue #4672: that clear made the #3102 AC2 abort take always empty
    // (the outermost abort force-dirtied NOTHING). Capture the tracker
    // BEFORE the drain; the abort rewind consumes the capture. Success:
    // no capture — the vector is discarded exactly as before.
    std::vector<aura::compiler::dirty::NodeId> coerced_nodes_at_exit;
    if (!success)
        coerced_nodes_at_exit = aura::compiler::coerced_nodes_tracker_take();
    aura::compiler::coerced_nodes_tracker_exit_boundary();
    // Issue #2920 SSOT: FlatAST is authoritative after structural mutate.
    // Invalidate set-code text cache when this flat actually mutated so
    // JIT/serialize cannot re-parse pre-mutate source. set-code swaps in a
    // fresh flat (mutation_log empty, size not > entry) and keeps its stamp.
    // Live unparse (get_workspace_source_fn_ / current-source :workspace) is
    // the post-mutate reader. Cross-link #2918 snapshot path.
    if (success && workspace_flat_) {
        if (cp.lightweight || workspace_flat_->mutation_log_size() > cp.mutation_log_size) {
            // Issue #5412: a successful mutate:rebind patched the source text
            // but later boundary work can still bump the flat generation.
            // Stamp it here, at the outermost exit, and keep it.
            if (workspace_source_text_rebind_patch_pending_) {
                workspace_source_text_generation_ = workspace_flat_->generation();
                workspace_source_text_rebind_patch_pending_ = false;
            }
            // Issue #5412: mutate:rebind patches the source text and stamps
            // the post-rebind generation. Keep that patch; any other write
            // leaves the stamp stale and invalidates as before.
            if (workspace_source_text_rebind_patch_pending_ ||
                !(workspace_source_text_valid_ && workspace_flat_ &&
                  workspace_source_text_generation_ == workspace_flat_->generation()))
                invalidate_workspace_source_text();
        }
    }
    if (cp.lightweight && workspace_flat_) {
        // Issue #1355: lightweight path — commit or rollback side log.
        if (success) {
            workspace_flat_->commit_render_lightweight_checkpoint();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->mutation_lightweight_commit_total.fetch_add(1, std::memory_order_relaxed);
            end_lightweight_type_face_journal(cp); // Issue #4540
        } else {
            const auto n = workspace_flat_->rollback_render_lightweight_checkpoint();
            // Also undo any durable log entries (structural ops fall through).
            BoundaryRollbackStats stats;
            stats.field_records_rolled =
                n + workspace_flat_->rollback_to_size(cp.mutation_log_size, cp.region_key);
            if (stats.field_records_rolled > 0)
                bump_mutation_log_rollback_count();
            last_boundary_rollback_stats_ = stats;
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->mutation_lightweight_rollback_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3382: lightweight failure must clear type/linear +
            // coercion + occurrence persist authority — same helpers as
            // the full abort body (#3281 ordered restore). Without this,
            // a failed region mutate after a previous outermost green stamp
            // leaves last_proof_outcome + last_coercions_ + TLS coerced
            // nodes + occurrence persist buffer live while the log has
            // been rolled back — half-green close of #3030/#3102/#3158.
            // No dual-topology walk (that's why lightweight exists: no
            // children_ snapshot, no parent_ rebuild). Production/Full:
            // helpers run. Soft/Off: helpers early-out / observe-only
            // (no extra structural writes, AC5). No new query key.
            typed_audit::clear_type_linear_commit_proof_on_abort();
            typed_audit::clear_coercion_commit_readiness_on_abort();
            dual_clear_coercion_state_on_abort();
            // #4672: the tracker was captured above — this take is empty.
            (void)aura::compiler::coerced_nodes_tracker_take(); // discard
            aura::compiler::dirty::bump_dead_coercion_decision_invalidate();
            aura_clear_occurrence_persist_buffer(this);
            // Issue #4540: type columns, dirty clears and the CS high-water
            // written by the failed infer go back through #4310's helper.
            abort_lightweight_type_face(cp);
            defuse_index_invalidate(defuse_index_);
        }
    } else if (!success && workspace_flat_) {
        exit_rollback_failed_dual_topology_(cp, nested_boundary, coerced_nodes_at_exit);
    }
    // Issue #273: structural mutates bump generation_; refresh all
    // live node_gen_ entries so subsequent eval_flat paths see
    // valid NodeIds (including unrelated workspace defines).
    // Issue #1282: restamp also consumes auto_restamp_pending_
    // after a generation wrap so live node_gen_ recovers.
    // Issue #2934 / #3019: restamp_all_node_generations honors restamp
    // budget (AURA_RESTAMP_BUDGET_NODES / process override). Over budget
    // → soft-degrade to incremental or lazy-align only; Agents read
    // restamp-budget-exceeded-total / restamp-last-budget-exceeded.
    // Hard fail-closed only on genuine invariant violations (never
    // silent torn generation — lazy-align keeps is_valid consistent).
    // Issue #3000: export face is the residual — query:*-stable must
    // not stamp a pre-mutate generation when last restamp exceeded
    // and the node was not eagerly restamped (allow_query_stable_ref_export).
    // Issue #3037: over-budget marks generation torn; production
    // reject_stable_ref_export even after lazy-align hides node_gen lag.
    // Issue #3019: outermost triad (node → stable → pin) runs in the
    // Guard dtor via unified_restamp_after_boundary. Nested still
    // restamps node gen here (outer owns pin/stable).
    // Issue #3166: I5 residual for multi-round Agent — nested exit
    // must close the window between this nested exit and the outermost
    // exit under production/Full. Nested path here does NOT run
    // refresh_occurrence_on_guard_exit / LayoutStamp publish / Phase-5
    // densify / unified_restamp_after_boundary (full triad). On the
    // success path defuse_index_ also stays cached until outermost
    // exits, so the next Agent query:*-stable / eval-current
    // (called BEFORE outermost dtor) can observe pre-cascade IR /
    // stale DefUse / half-dirty cone.
    //
    // Per AC1: production/Full closes the window by invalidating
    // defuse_index_ inline (next query rebuilds against the
    // post-mutate state — mark_dirty_upward already ran via
    // push_post_mutate_incremental_cascade at L915 below). Per AC2:
    // soft / Off observe counter only (existing Soft behavior
    // unchanged). Outermost path unaffected (zero AC3 regression).
    if (workspace_flat_ && !stack.empty()) {
        // Issue #3322: every nested exit under production/Full closes the
        // observation window (success or fail, structural or not). #3166
        // only forced on nested_structural_mutate; fail-without-log-delta
        // left defuse_index_ live until outermost. Soft/Off: helper no-ops.
        invalidate_defuse_index_for_nested_();
        const bool wrap_pending = workspace_flat_->auto_restamp_pending();
        // Issue #5529: a nested exit whose generation did not move has
        // nothing to publish. Direct restamp_all_node_generations() still
        // walks so #2061 AC3 keeps counting every explicit call.
        if (!cp.literal_patch_quiet && !workspace_flat_->node_gens_already_published())
            workspace_flat_->restamp_all_node_generations();
        if (wrap_pending) {
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                m->generation_auto_restamp_on_wrap.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #3166: nested structural mutate detection. AC1 +
        // AC2 production/Full vs Soft/Off split.
        const bool nested_structural_mutate =
            workspace_flat_->mutation_log_size() > cp.mutation_log_size;
        if (nested_structural_mutate) {
            if (typed_audit::production_defaults_active() ||
                typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                // Production / Full: minimal cone invalidate — force
                // defuse_index_ rebuild so next Agent query sees the
                // post-mutate state (no pre-cascade IR leak between
                // nested exit and outermost exit).
                defuse_index_invalidate(defuse_index_);
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->nested_exit_dirty_pending_forced_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            } else {
                // Soft / Off: observe counter only (AC2 — existing Soft
                // behavior unchanged, dashboards see pending count).
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
                    m->nested_exit_dirty_pending_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #3196: nested success must publish an authority-gap face
        // that query:*-stable / stamp export / QueryResult freshness
        // consult. Does NOT run unified_restamp_after_boundary (outermost
        // still owns the triad). Soft / Off: zero extra (AC2).
        // Issue #3259: outermost over-budget hot-cone stays on
        // unified_restamp_after_boundary. Nested never runs the full triad.
        // Issue #3312: production nested success may thin-hot-cone the
        // nested-touched nodes when the log delta fits the hot-cone cap
        // (reuse restamp_hot_cone_after_budget). Gap remains for nodes
        // outside that cone. Agents must not treat nested OK as triad
        // complete — nested_return_not_triad_complete stays 1 until
        // outermost clears the gap.
        // Issue #3451: after note_nested_authority_gap, poison last
        // QueryEpoch (reuse #3041) so held QueryResult / last_query_epoch
        // are stale until outermost. Do not run unified_restamp here.
        if (success && (typed_audit::production_defaults_active() ||
                        typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
            defuse_index_invalidate(defuse_index_);
            workspace_flat_->note_nested_authority_gap();
            // Issue #3451: production nested success poisons last QueryEpoch
            // so last_query_epoch().is_fresh fails (Agents poll after Guard).
            // Issue #3989: held QueryResult / StableNodeRef resolve is
            // leftover-unless-eager (gap + torn faces; eager cone Fresh).
            // Reuse #3041 poison, no new query key. Soft / Off never reach this arm.
            aura::core::force_query_epoch_stale_from_restamp_budget();
            if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                m->nested_authority_gap_total.fetch_add(1, std::memory_order_relaxed);
                m->nested_return_not_triad_complete.store(1, std::memory_order_relaxed);
            }
            // Drop restamp_all eager bits so a full-tree eager restamp
            // cannot leak export outside the nested cone. Always take the
            // log-from restamp_hot_cone_after_budget path (cap 0 still
            // fills eager=0 in ast_impl) — do not rely on a cross-module
            // clear_restamp_eager_bits fill.
            workspace_flat_->clear_restamp_eager_bits();
            g_tls_nested_hot_cone_from = cp.mutation_log_size;
            // Issue #4259: widen thin-cone under production via helper.
            const auto n = restamp_nested_thin_hot_cone(*workspace_flat_, cp.mutation_log_size);
            if (n > 0) {
                if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
                    m->nested_hot_cone_restamp_total.fetch_add(1, std::memory_order_relaxed);
                    m->nested_hot_cone_restamp_nodes_total.fetch_add(static_cast<std::uint64_t>(n),
                                                                     std::memory_order_relaxed);
                }
            }
        }
    }
    // Issue #1283: unified provenance capture at Guard boundary exit.
    // Stamps defuse_version / mutation impact into Agent-visible metrics
    // so closed-loop self-evo can blame dirty nodes on this boundary.
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
        m->provenance_boundary_capture_count.fetch_add(1, std::memory_order_relaxed);
    // Issue #1638 / #2201: mutation_log compact at boundary exit (success
    // path only — failure path already rolls back via
    // rollback_to_size, so the log is already shrunk). Threshold
    // gate avoids the shrink_to_fit cost on small log states
    // (heavy-mutation safety net — 200MB+/day reclaim in long-
    // running Agent scenarios). Cheap when under threshold.
    // #2201: also stamp high-water + pressure for Agent closed-loop.
    if (success && workspace_flat_) {
        static constexpr std::size_t kCompactThreshold = 64uz * 1024; // entries
        const auto log_sz = workspace_flat_->mutation_log_size();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            auto hw = m->mutation_log_high_water.load(std::memory_order_relaxed);
            while (log_sz > hw &&
                   !m->mutation_log_high_water.compare_exchange_weak(
                       hw, static_cast<std::uint64_t>(log_sz), std::memory_order_relaxed)) {
            }
            const auto soft = m->mutation_log_soft_threshold.load(std::memory_order_relaxed);
            const auto soft_n = soft == 0 ? 5'000ull : soft;
            const auto score =
                soft_n == 0
                    ? 0ull
                    : std::min<std::uint64_t>(
                          10'000ull, (static_cast<std::uint64_t>(log_sz) * 10'000ull) / soft_n);
            m->mutation_log_pressure_score_bp.store(score, std::memory_order_relaxed);
            m->mutation_log_pressure_flag.store(log_sz >= soft_n ? 1 : 0,
                                                std::memory_order_relaxed);
        }
        if (log_sz > kCompactThreshold)
            compact_mutation_log();
    }
    // Bump version on both success and failure (legacy
    // invariant: 2 bumps per boundary). The lock is
    // released by the unique_lock going out of scope.
    // Issue #4346: heap slot writes are not AST mutations. Skipping the
    // second bump keeps capture frames current without a shard walk.
    if (!cp.heap_slot_only) {
        // Issue #189: the total-mutations counter (stats-only, relaxed) is
        // bumped even on rollback so dashboards can see "the boundary
        // attempted to mutate, then rolled back".
        // Issue #4109: ride still-valid capture frames up to the new defuse
        // in the same critical section as the bump. The boundary's own
        // mutation-log window decides invalidation: frames binding a name the
        // boundary re-defined (mutate :rebind / set-code replaced the Define —
        // module captures, #2579, are NOT re-defined by unrelated mutates)
        // stay behind; materialize_call_env then returns the empty Env
        // instead of copying pre-mutate bindings into the next call.
        // Issue #4730: bump + restamp under ONE shard barrier (see the
        // helper) so a sibling body never observes a frame one bump behind.
        (void)bump_defuse_and_restamp(cp.version, cp.mutation_log_size);
    }
    // Issue #4377: a store inside this boundary stamped defuse before the
    // exit bump above. Outermost success writes that post-exit defuse onto
    // the stored entries. Failure drops the names (rolled-back IR stays
    // needs-relower). Nested success keeps them for the outer bump.
    if (!success) {
        aura::compiler::clear_ir_cache_boundary_stored_names();
    } else if (stack.empty()) {
        if (auto* hook = aura::compiler::current_ir_cache_boundary_restamp()) {
            if (hook->fn && !aura::compiler::ir_cache_boundary_stored_names().empty())
                hook->fn(hook->ctx);
        }
        aura::compiler::clear_ir_cache_boundary_stored_names();
    }
    // Issue #550 / #518: narrowing_refresh_count_ is
    // bumped from TypeChecker::infer_flat_partial's
    // reanalyze_occurrence_contexts path (actual
    // OccurrenceInfoFlat refresh), not here.
    // Issue #551: bump impact_snapshot_count_ on every
    // successful Guard exit — mirrors the post-mutate
    // impact snapshot the AI loop reads for adaptive
    // strategy. Stats-only (relaxed-ordering); the
    // follow-up wires the actual snapshot collection
    // (dirty_nodes_in_snapshot_, marker delta, epoch
    // change, affected roots via StableNodeRef).
    bump_impact_snapshot_count();
    // Issue #555: bump guard_dirty_epoch_count_ on
    // every successful Guard exit — measures the
    // Guard + type cache integration. Pairs with
    // dirty_propagation_count_ (bumped in
    // mark_dirty_upward) so the AI Agent can compute
    // propagation_ratio = dirty_propagation / guard_dirty_epoch
    // (close to 1.0 = every Guard exit propagates).
    bump_guard_dirty_epoch_count();
    // Issue #672: every successful Guard exit is itself a
    // linear ownership enforcement event — bump the
    // post-mutate enforcement counter so the AI Agent can
    // gauge how often Guard exits propagate through
    // (query:linear-ownership-enforcement-stats). Pairs
    // with bump_guard_dirty_epoch_count() above so the
    // Agent can compute enforcement_ratio =
    // linear_post_mutate_enforcements / guard_dirty_epoch.
    bump_linear_post_mutate_enforcement();
    // Issue #2068 Phase 2 / #2104: selective predicate-memo invalidation is
    // also wired in TypeChecker::infer_flat_partial (dirty var_names + min_gen
    // before reanalyze_occurrence_contexts) for post-mutate typecheck /
    // typecheck-incremental. Issue #2144: outermost Guard success also
    // calls refresh_occurrence_on_guard_exit (below, with cascade) so
    // multi-round mutate:* does not wait for query:type / full infer.
    // Empty dirty → zero cost (AC4 early exit).
    // Issue #555 / #518: selective_recheck_count_ is
    // bumped from reanalyze_occurrence_contexts paths.
    // Issue #2102: always consume provenance-miss flag on boundary exit
    // (even without workspace) so TLS does not stick across tests/fibers.
    // Count force-audit metric here; Full-path invariant suite still needs
    // workspace_flat_ (below).
    // Issue #2558: re-evaluate completeness SLO under production so long
    // Sampled sessions that accumulated miss pressure force Full on this
    // outermost exit (one-shot pending flag). Soft/non-production only
    // observes. Vacuous 10000 bp → no breach.
    if (typed_audit::production_defaults_active()) {
        aura::compiler::evaluate_coercion_provenance_slo(
            aura::compiler::coercion_provenance_completeness_bp(), /*production_active=*/true);
    }
    // Issue #2648: Soft evidence-loss pressure is a pure read here (arming
    // happens on soft incomplete skip via evaluate_coercion_evidence_loss_slo
    // in arm_soft_incomplete_force_full_observe). Do NOT re-arm on every
    // boundary exit — AC2: second exit without new misses must not re-arm.
    const auto evidence_loss_bp = aura::compiler::coercion_evidence_loss_bp();
    const bool evidence_loss_pressure =
        aura::compiler::coercion_evidence_loss_pressure(evidence_loss_bp);
    const bool slo_force = aura::compiler::consume_coercion_prov_slo_force_full();
    // Issue #2912 / #2979: peek layered-evidence-diverge force-Full pending
    // on *outermost* only (nested must not steal). Consume + Full sample
    // run in Phase-5 (#2979) so success and non-intentional-failure both
    // hit one exchange. Peek is a relaxed load → OR into provenance_miss
    // so do_audit still sees the pending. Soft never arms → load is 0.
    const bool layered_diverge_force =
        !nested_boundary && aura::compiler::layered_evidence_diverge_force_full_pending();
    const bool layered_diverge_hard =
        !nested_boundary && aura::compiler::layered_evidence_diverge_hard_reject_pending();
    bool provenance_miss = aura::compiler::consume_provenance_miss_for_boundary() || slo_force ||
                           layered_diverge_force;
    // Capture whether this exit Full-samples under #2648 evidence-loss pressure
    // (before Soft recover may clear). One-shot: pending consumed above.
    const bool evidence_loss_force_candidate = slo_force && evidence_loss_pressure;
    // Issue #2912 AC1: hard-reject pending under production → force_reason
    // "layered-evidence-diverge" for Agents / densify-style health. Default
    // production stays force-Full only (hard path is env opt-in). Soft never
    // sets hard-reject-pending so this is vacuous under Soft.
    if (layered_diverge_hard && (typed_audit::production_defaults_active() ||
                                 typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        // force_reason surface: last_mutate_error_ so Agents can correlate.
        // Do not hard-abort the process — structural reject is downstream
        // policy (mirrors #2719 "Agents decide"). Provenance_miss already
        // true when force_full was also armed; hard path still force-audits.
        last_mutate_error_ = "layered-evidence-diverge";
        provenance_miss = true;
    }
    // Issue #2561: Soft/Sampled cheap blame recovery before force-audit.
    // When miss signal present under Sampled: re-walk fill for mid's dirty
    // cone; on success clear force; on fail arm one-shot Full sample only if
    // AURA_BLAME_SOFT_ESCALATE=1 or production_defaults or #2648 loss pressure.
    // Soft default without evidence-loss stays observe-only (#2561 AC3).
    // Full strategy leaves #2221 hard-reject alone.
    if (provenance_miss && success && workspace_flat_ && !nested_boundary &&
        typed_audit::get_strategy() == typed_audit::AuditStrategy::Sampled) {
        // Prefer last mutation log mid (dirty cone); fall back to counter.
        std::uint64_t soft_mid = total_mutations_.load(std::memory_order_relaxed);
        const auto& mlog = workspace_flat_->all_mutations();
        if (!mlog.empty())
            soft_mid = mlog.back().mutation_id;
        if (aura::compiler::maybe_soft_recover_or_escalate_blame(*workspace_flat_, soft_mid,
                                                                 /*had_miss_signal=*/true)) {
            // Recovered dual fields — do not force audit solely for miss (#2648 AC4).
            provenance_miss = false;
        } else if (!aura::compiler::blame_soft_escalate_pending_for_boundary() &&
                   !aura::compiler::blame_soft_escalate_enabled() &&
                   !typed_audit::production_defaults_active() && !evidence_loss_pressure) {
            // Soft observe-only: recover failed, escalate disabled, and
            // evidence-loss healthy → drop force (AC3 clean Soft). Fail
            // counter already bumped inside maybe_soft_recover_or_escalate_blame.
            // Issue #2648: when loss_bp >= threshold keep force for one Full sample.
            provenance_miss = false;
        }
    }
    const bool soft_escalate = aura::compiler::consume_blame_soft_escalate_for_boundary();
    if (soft_escalate)
        provenance_miss = true; // one-shot Full/contextual sample (not hard reject)
    // Issue #2979: Sampled soft recover must not drop production/Full
    // layered-diverge force-Full. Pin provenance_miss so do_audit still
    // runs; Phase-5 consume then takes the one-shot Full sample.
    if (layered_diverge_force &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        provenance_miss = true;
    }
    if (provenance_miss) {
        aura::compiler::g_coercion_provenance_miss_force_audit_total.fetch_add(
            1, std::memory_order_relaxed);
        typed_audit::g_typed_mutation_audit_counters.contextual_force_audit_total.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #2648: boundary consumed force-Full under evidence-loss pressure.
        if (evidence_loss_force_candidate || (evidence_loss_pressure && slo_force)) {
            aura::compiler::g_coercion_evidence_loss_force_consumed_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    // Issue #456: record mutation-impact summary on
    // success only. Walk the workspace mutation log
    // from `mutation_log_size` (pre-mutation) to
    // current size (post-mutation) and count entries.
    // Skip on rollback (the rolled-back mutations
    // don't actually affect state).
    //
    // P0: the per-record DirtyReason bitmask is NOT
    // stored on MutationRecord (issue #188 stores it
    // on the AST node's dirty_ column, not on the
    // log entry). So we count log entries (= nodes
    // touched) and use the defuse_version_ delta as
    // the "reasons seen" surrogate: any delta >= 2
    // implies a structural change (kStructuralDirty
    // equivalent). Follow-up: extend MutationRecord
    // to carry a dirty_reasons byte so we can OR the
    // actual reasons in here.
    if (success && workspace_flat_) {
        if (exit_validate_success_(cp, success, nested_boundary, soft_only_below, provenance_miss))
            return cp;
    } else if (!success) {
        // Issue #1589: TypedMutationAudit rollback trail.
        // Issue #4403: a deny belt that never emitted its own SE leaves a
        // first-wins gate token. Absent token stays the ungated rollback.
        // Stamp stays after restore (#3217).
        // Issue #4564: before/after are the Mutation epoch. mid stays
        // cp.audit_mid. SE.epoch is restamped inside emit_invariant_deny_se.
        const std::uint64_t audit_epoch = ::aura::core::current_mutation_epoch();
        const std::uint64_t mid = cp.audit_mid;
        const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
        const char* deny_op = typed_audit::take_boundary_deny_op();
        typed_audit::record_boundary_deny_after_restore(mid, deny_op, audit_epoch, audit_epoch, 0,
                                                        0, fid);
    }
    // Issue #2690: unified PendingRecovery drain. Boundary exit routes
    // through the same single-owner drain as `maybe_storm_clear_health_pass`
    // (StormClear). Exchange-not-check semantics: a concurrent storm-clear
    // drain in the same ms observes `kinds == 0` (cheap) and bumps
    // `double_drain_prevented` to surface the race. Closes the residual
    // unhealed window from novel interleavings (#2690).
    // Issue #6051 regression follow-up: a heap-slot-only boundary (hash-set!,
    // vector-set!, set-car! / set-cdr!) never changes workspace AST or JIT
    // regions. Running the hot-update drain/reemit here from every request
    // fiber can recurse into the workspace/closure lock ranks while the
    // guard still owns workspace and abort with EDEADLK (or wedge workers).
    // Real AST mutations still drain on their own boundary exit.
    const bool ast_unchanged_for_hot_update =
        !workspace_flat_ || workspace_flat_->mutation_log_size() <= cp.mutation_log_size;
    if (!nested_boundary && success && !cp.heap_slot_only && !ast_unchanged_for_hot_update) {
        aura_hot_update_drain_pending_recovery(
            static_cast<std::uint8_t>(HotUpdateRegistry::DrainReason::BoundaryExit));
    }
    // Issue #2604: outermost MutationBoundary exit auto-drain deferred
    // reemit + one region-filtered pass. Closes the "visible but
    // unhealed" stale window without making reemit unbounded.
    // Soft path (no deferred + mask=0) → zero extra work (AC4).
    // Issue #2690: kept for backward compat — the unified drain above
    // also drives the deferred branch atomically (exchange-not-check);
    // this block preserves the legacy aura_reemit_aot_for_dirty counter
    // surface for existing test expectations.
    if (!nested_boundary && success && !cp.heap_slot_only) {
        auto& reg = hot_update_registry();
        if (reg.has_deferred_reemit() || reg.last_region_mask_from_dirty() != 0) {
            aura_bump_reemit_auto_drain_on_boundary_exit_total();
            // AC3: storm throttle → skip body, bump throttled. Leave
            // deferred pending per existing policy (no silent drop forever).
            // Issue #6051: a no-AST-change boundary must still record the
            // attempt/throttle counters #4432 observes, but skip the reemit
            // body so request fibers cannot re-enter hot-update locks; the
            // deferred state stays pending for the next real AST boundary.
            if (reg.should_throttle_reemit()) {
                aura_bump_reemit_auto_drain_throttled_total();
            } else if (!ast_unchanged_for_hot_update) {
                auto v = reg.take_deferred_reemit_version();
                if (v == 0)
                    v = aura_get_aot_defuse_version();
                // Issue #2606: current-eval ownership for multi-AotState reemit.
                struct ReemitEvalOwnerGuard {
                    void* prev_reemit;
                    void* prev_reg;
                    explicit ReemitEvalOwnerGuard(void* e) noexcept
                        : prev_reemit(aura_aot_get_reemit_owner_eval())
                        , prev_reg(aura_aot_get_register_owner_eval()) {
                        aura_aot_set_reemit_owner_eval(e);
                        aura_aot_set_register_owner_eval(e);
                    }
                    ~ReemitEvalOwnerGuard() noexcept {
                        aura_aot_set_reemit_owner_eval(prev_reemit);
                        aura_aot_set_register_owner_eval(prev_reg);
                    }
                    ReemitEvalOwnerGuard(const ReemitEvalOwnerGuard&) = delete;
                    ReemitEvalOwnerGuard& operator=(const ReemitEvalOwnerGuard&) = delete;
                    ReemitEvalOwnerGuard(ReemitEvalOwnerGuard&&) = delete;
                    ReemitEvalOwnerGuard& operator=(ReemitEvalOwnerGuard&&) = delete;
                } owner_guard(static_cast<void*>(this));
                // Issue #3059: BoundaryExit drain uses the Registry
                // facade (decide_and_reemit → aura_reemit_aot_for_dirty).
                // Issue #3481 / #3445: last_reemit_success_region_mask is
                // coverage-only — not content promotion. IR cache restamp
                // stays on store_define_v2 / true per-fn, not this drain.
                typed_audit::ReemitCapturedSessionMidGuard captured_mid_guard(session_audit_mid);
                const auto n =
                    reg.decide_and_reemit(v, HotUpdateRegistry::ReemitReason::BoundaryExit);
                if (n > 0)
                    aura_bump_reemit_auto_drain_success_total();
            }
            // Issue #4432: throttle skip stamps the captured session mid.
            if (reg.should_throttle_reemit())
                aura_note_aot_reemit_audit_face(
                    aura::compiler::CompilerMetrics::kAotLastReemitReasonStormSkip,
                    session_audit_mid);
        }
    }
    // Issue #3312: re-seed thin cone before return so cascade / wrap
    // restamp_all later in this function cannot leave a full-tree eager face.
    if (nested_boundary && success && workspace_flat_ &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        restamp_nested_thin_hot_cone(*workspace_flat_, cp.mutation_log_size);
    return cp;
}
// ═══════════════════════════════════════════════════════════════════════════
// Issue #2121 / #2523: Region / optimistic workspace write concurrency
//
// Problem: all structural mutates serialize on unique_lock(workspace_mtx_).
// Multi-Agent orchestration on disjoint top-level Defines was throughput-
// bound by that single writer lock.
//
// Strategy (Phase 1 observability + Phase 2 region RW + #2523 residual):
//
//   Issue #2990 ConcurrentMutationPolicy (workspace EDSL layer):
//     SingleWriter (production default): try_acquire never auto-redirects
//     to region even if TLS region_key is set. Explicit try_acquire_for_region
//     still uses the machinery below (existing orch / #2121 tests).
//     ScopedParallel (opt-in): TLS region_key may redirect; production
//     overlap hard-rejects (AdmissionRejected: region-overlap, #3039)
//     — no silent SingleWriter degrade. Soft still observes + may
//     degrade. Health admit remains #2985 (not reimplemented here).
//
//   GlobalExclusive (default try_acquire / legacy ctor):
//     unique_lock(workspace_mtx_) for the full Guard body.
//     Required for: atomic-batch, topology-changing ops (cross-region
//     insert-child / restore_children), unknown region, policy OFF.
//
//   RegionExclusive (try_acquire_for_region when policy ON):
//     shared_lock(workspace_mtx_)  — concurrent with other region writers;
//                                    blocked by any GlobalExclusive unique.
//     unique_lock(workspace_region_mtx_[shard]) — exclusive within region.
//     Forces lightweight enter checkpoint (no full children_ snapshot).
//     Counts as workspace_mtx_optimistic_hit_total (#2523 soft path hit).
//
//   Soft path residual (#2523):
//     - Disjoint top-level Define Agents MUST use try_acquire_for_region
//       (or orch host soft region key) so two fibers do not both hold
//       global exclusive for the full body.
//     - Host orch agent body uses try_acquire_for_region only for a
//       caller-declared parallel-task region key (#4086). A thread-id
//       hash is not a region. No declared key → GlobalExclusive.
//       Policy OFF / atomic-batch still fall back to GlobalExclusive.
//     - Cross-region / atomic-batch / topology still take GlobalExclusive
//       (no silent data race).
//     - Agents self-throttle via query:workspace-mtx-contention-stats
//       (hold p99, waiters, region-collision rate, optimistic hits).
//
//   Optimistic note: defuse_version_ is already atomic; region enter
//   snapshots it for dirty detection. Full optimistic retry-on-conflict
//   for arbitrary topology remains future work — region path is the
//   primary scale-out for disjoint Define mutates (AC2 / AC6).
//
// Invariants preserved: PCV SafePCVSpan lifetime, StableNodeRef
// gen/wrap/cow restamp on exit, rollback_to_size + topology fidelity,
// TypedMutationAudit + linear enforce still run in outermost dtor
// under the held locks.
// ═══════════════════════════════════════════════════════════════════════════
// Issue #2985: fill live concurrency-health snapshot from existing
// process counters (same sources as query:mutation-concurrency-health).
// Test override (armed) skips live loads so inject/clear is hermetic.
static MutationConcurrencyHealthSnapshot
capture_mutation_concurrency_health_snapshot(Evaluator& ev) noexcept {
    if (mutation_concurrency_health_admit_override_armed())
        return mutation_concurrency_health_admit_override_snapshot();
    MutationConcurrencyHealthSnapshot snap;
    snap.steal_force_deopt_total = aura::serve::Fiber::steal_snapshot_mismatch_force_deopt_total();
    snap.steal_hard_fail_total = aura::serve::Fiber::steal_snapshot_hard_fail_total();
    snap.residual_defer_cleared_on_steal_total =
        aura::gc_hooks::residual_defer_cleared_on_steal_total();
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        snap.residual_hard_fail_total =
            m->mutation_boundary_residual_defer_hard_fail_total.load(std::memory_order_relaxed) +
            m->residual_defer_steal_hard_fail_total.load(std::memory_order_relaxed);
        snap.hold_slo_violation_total =
            m->mutation_hold_slo_violation_total.load(std::memory_order_relaxed);
        snap.hold_over_budget_total =
            m->mutation_hold_over_budget_total.load(std::memory_order_relaxed);
    }
    snap.densify_consistency_fail_total =
        aura::core::densify_consistency::densify_consistency_fail_total();
    snap.last_densify_envframe_ok =
        aura::core::densify_consistency::last_densify_envframe_ok() ? 1 : 0;
    snap.last_densify_closure_remount_ok =
        aura::core::densify_consistency::last_densify_closure_remount_ok() ? 1 : 0;
    using aura::serve::mf_mailbox::g_mf_mailbox_stats;
    snap.mailbox_defer_starvation_total =
        g_mf_mailbox_stats.mailbox_defer_starvation_total.load(std::memory_order_relaxed);
    snap.mailbox_deferred_depth =
        g_mf_mailbox_stats.mailbox_deferred_depth.load(std::memory_order_relaxed);
    snap.mailbox_deferred_mutation_hold_total =
        g_mf_mailbox_stats.mailbox_deferred_mutation_hold_total.load(std::memory_order_relaxed);
    snap.mailbox_hold_exit_starvation_total =
        g_mf_mailbox_stats.mailbox_hold_exit_starvation_total.load(std::memory_order_relaxed);
    snap.mailbox_hold_starvation_hard_total =
        g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed);
    snap.agent_throttle_for_mailbox_starvation =
        g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(std::memory_order_relaxed);
    snap.mailbox_under_boundary_wait_us_max =
        g_mf_mailbox_stats.mailbox_under_boundary_wait_us_max.load(std::memory_order_relaxed);
    return snap;
}
// Issue #2985: after hold-budget / security-schedule. Happy path (full
// health) is snapshot + score only — no extra stores (AC3).
static std::optional<aura::core::AuraError>
maybe_reject_mutation_concurrency_health(Evaluator& ev, bool region_concurrent) noexcept {
    auto snap = capture_mutation_concurrency_health_snapshot(ev);
    // Issue #5786: a heap-slot auto-guard (vector-set! / hash-set! /
    // set-car!, #4908) does not relocate the AST, and its exit already
    // skips the densify walks (#4346). A boot densify whose pin contract
    // failed still bumps the sticky fail total and clears the last
    // envframe / closure axes (#2266 / #2341). Production admit then
    // refuses every later guarded write as concurrency-health:densify-fail,
    // which is what drops a sandbox-on serve tick. Drop only the densify
    // signals for this admit. Steal, residual, hold, and mailbox still
    // score, and an AST mutate (flag clear) keeps the #2985 close-loop.
    if (t_heap_auto_guard_admit) {
        snap.densify_consistency_fail_total = 0;
        snap.last_densify_envframe_ok = 1;
        snap.last_densify_closure_remount_ok = 1;
    }
    const auto h = compute_mutation_concurrency_health(snap);
    const auto act = mutation_concurrency_health_admit_action(h, region_concurrent);
    note_mutation_concurrency_health_admit(act);
    if (act != MutationConcurrencyHealthAdmitAction::Reject)
        return std::nullopt;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics()))
        m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
    return aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                 std::string("AdmissionRejected: concurrency-health:") +
                                     std::string(h.force_reason));
}
// Issue #4067: densify-throttle must not lock the next mutate out of the
// existing recover entry. Production only. One recover attempt; if the
// throttle is still set afterwards, admit refuses. Soft/Off never calls.
static bool densify_throttle_still_blocks_admit(Evaluator& ev) noexcept {
    if (!typed_audit::production_defaults_active())
        return false;
    if (t_heap_auto_guard_admit)
        return false;
    if (!aura::core::moving_densify_health::agent_throttle_for_moving_densify())
        return false;
    (void)ev.recover_moving_sticky_densify_off(true);
    return aura::core::moving_densify_health::agent_throttle_for_moving_densify();
}
// ── try_acquire (#1547 / #1556 / #1590) ──────────────────────────────
// Issue #4540 / #4575 (CLI rebind / batch / plain-off variants of the
// outermost-persist fail-closed family): a set-code re-lower adds
// residual CastOp persist sites, and the commit's own readiness consult
// remirrors them into the cone (aura_force_residual_castop_undermark_
// into_cone, #3347) which arms the auto_partial-from-cone pending latch
// (#2610, force reason 6) — a latch ONLY the next mutate's
// infer_flat_partial path can clear. Feeding reason 6 into this
// ADMISSION signal wedges every production-mode mutate after a set-code:
// admission rejects the very mutate whose post-mutate typecheck would
// have cleared the latch (AdmissionRejected: security-schedule:
// commit-not-ready on the first rebind). Same self-healing wedge shape
// as the #4011 reason-17 exemption in commit_readiness_live_signals.
// Scoped to this admit consumer only — the commit_readiness surface
// (proofs, evolution-snapshot, commit-health queries) keeps reporting
// would_allow=false + reason 6 for Agent visibility. Computed only when
// the gate already carries a commit-readiness hard reject (rare), so the
// happy path pays nothing.
static void exempt_self_healing_cone_latch_admit_(aura::orch::SecurityScheduleInput& in) noexcept {
    if (in.commit_readiness_would_allow || !in.commit_readiness_hard_reject)
        return;
    namespace ta = aura::compiler::typed_audit;
    auto pin = ta::commit_readiness_live_policy();
    // Mirror the #3414 quiet-timeout suppression the live helper applies
    // (security_schedule_gate.h commit_readiness_live_signals).
    if (pin.solve_status == 2 &&
        ta::g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) !=
            ta::kTypeLinearProofOutcomeStamped)
        pin.solve_status = 0;
    const auto raw = ta::commit_readiness(pin);
    // Stable force-reason int (typed_mutation_audit.h CommitReadiness:
    // "6=auto_partial"). Local alias: no header-level name at HEAD.
    constexpr std::int64_t kAutoPartialFromCone = 6;
    if (raw.force_reason_code == kAutoPartialFromCone) {
        in.commit_readiness_would_allow = true;
        in.commit_readiness_hard_reject = false;
    }
}
aura::core::AuraResult<std::unique_ptr<Evaluator::MutationBoundaryGuard>>
Evaluator::MutationBoundaryGuard::try_acquire(Evaluator& ev, std::uint64_t pending_count,
                                              bool* success_flag, bool fine_rollback) noexcept {
    // Issue #2686 / #2738: nested mutate under the (eval-current) pin fails
    // closed before anything is charged or degraded. Review 2026-12-10: this
    // check used to sit after the quota charge (#3739) and the process-dimension
    // consume (#3748), so a refused entry permanently burned a mutation-quota
    // unit — the counter is monotone, nothing refunds it. Placed first, the
    // refusal is also free of the holder-degrade / budget side effects below.
    // Exempt only when *this thread* already holds a Guard (TLS depth slot).
    // Process-wide mutation_boundary_held_ / shared g_main_thread_stack size
    // must not skip the reject (EDEADLK under concurrent CLI fibers).
    if (Evaluator::eval_current_holds_shared_pin() && !ev.any_active_mutation_boundary()) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(aura::core::AuraError(
            aura::core::AuraErrorKind::ResourceQuotaExceeded,
            std::string("AdmissionRejected: nested-mutate-under-eval-current")));
    }
    // Issue #2587: agent_throttle_for_mailbox_starvation gate (single
    // relaxed atomic load — zero cost when flag == 0, AC5). Soft path
    // bumps metric only and falls through to quota check; production /
    // Strict hard-rejects with structured AdmissionRejected:
    // mailbox-hold-starvation error (#2587 AC1 + AC2 + #2551 closed-loop
    // BP control plane). The TransactionGuard host callback wraps this
    // function (#2555), so TransactionGuard ctor is gated transitively.
    // Issue #3775: resolve caller's bp_scope_id from fiber mailbox so
    // starvation throttle is scope-local under production (Soft/Off still
    // process-global inside aura_orch_mailbox_starvation_throttled).
    const auto starve_scope = []() noexcept -> std::string_view {
        using aura::serve::g_current_fiber;
        if (g_current_fiber == nullptr)
            return {};
        if (auto* mb = g_current_fiber->mailbox()) {
            const auto s = mb->bp_scope_id();
            if (!s.empty() && s != "-")
                return s;
        }
        return {};
    }();
    if (aura::serve::mf_mailbox::aura_orch_mailbox_starvation_throttled(starve_scope)) {
        aura::serve::mf_mailbox::note_mutate_rejected_mailbox_starvation();
        if (typed_audit::production_defaults_active()) {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
            }
            return std::unexpected(
                aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                      std::string("AdmissionRejected: mailbox-hold-starvation")));
        }
        // Soft path (Off / Soft sandbox): fall through (metric-only).
    }
    // Issue #4158: edge-free quarantine refuse — placed BEFORE the #2701
    // budget gate so the quarantine face names the specific starvation
    // (AdmissionRejected: edge-free-hold-unsupported) instead of the generic
    // budget reason, and the already-quarantined holder is not re-degraded
    // by the #2720 holder-degrade path. Under production multi-worker latch,
    // a no-edge holder past the #3859 quarantine SLO kept workspace_mtx_
    // past the 2×SLO inbody window while one holder spun; fail closed while
    // the face is live (quarantine fired AND a no-edge hold is still live).
    // Live-scoped: holder exit drops held → no-edge probe → 0 → refuse
    // disarms. Soft / unlatched: latch probe returns 0 → never fires
    // (zero behavioural change). Order becomes: #2587 mailbox-hold
    // -starvation → #4158 edge-free quarantine → #2701 budget →
    // #2630/#2660 security-schedule.
    if (aura::serve::aura_runtime_multi_worker_production_latched() != 0 &&
        hold_budget_no_edge_quarantine_total_v_read() != 0 &&
        aura::serve::aura_mutation_hold_no_edge_still_held() != 0) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: edge-free-hold-unsupported")));
    }
    // Issue #2701: Mutation hold-budget timeout → force degrade / reject
    // new mutate admit. Order: #2587 mailbox-hold-starvation → #4158
    // edge-free quarantine → #2701 budget → #2630/#2660 security-schedule.
    // Budget is a fast atomic
    // read + compare; security-schedule is the last line of defense
    // (multiple live signals). Putting budget BEFORE schedule means
    // over-budget requests never reach the schedule evaluation.
    // Issue #5274: a language-level hash-set! / vector-set! / set-car!
    // (t_heap_auto_guard_admit) only writes a heap slot. Let-binding
    // the fresh table marks it workspace-reachable, so the #5190
    // unpublished exemption does not cover (let ((st (hash))) (hash-set! …)).
    // Refusing that admit killed the process and, via
    // mark_outermost_mutation_failed, rolled back a peer rebind. The slot
    // write still takes the workspace lock below when the budget is not
    // what is being consulted; it must not be rejected for the budget.
    if (!t_heap_auto_guard_admit) {
        const auto check = mutation_hold_budget_check();
        // Issue #5274: a language-level heap-slot write (set-car! /
        // vector-set! / hash-set!) never relocates the AST. An over-budget
        // hold owned by an unrelated AST mutate must not refuse it, and
        // force-degrading that holder would abort a legitimate rebuild.
        // Skip both here; the admit still takes the boundary and waits.
        if (check.over_budget && t_heap_auto_guard_admit) {
            // fall through to quota / lock admission
        } else if (check.over_budget) {
            if (mutation_hold_budget_reject_enabled()) {
                // Issue #2720: P0 holder-degrade path (#2701 residual).
                // Force-degrade the recorded holder fiber — same-fiber
                // cancel via g_current_fiber + mark_outermost_mutation_failed,
                // cross-fiber pending-cancel + urgent inbody poll (#3223)
                // so the victim worker force-releases past 2×SLO.
                // try_acquire already rejected *this* admit; this also
                // unblocks steal/GC by retiring the over-budget holder.
                const auto hold_snap = mutation_hold_live_snapshot();
                if (hold_snap.fiber_id != 0)
                    admit_over_budget_degrade_holder(hold_snap.fiber_id);
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                    m->mutation_guard_try_acquire_reject_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                return std::unexpected(
                    aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                          std::string("AdmissionRejected: mutation-hold-budget")));
            }
            // Soft path (Off / Soft sandbox): fall through
            // (metric-only, already bumped by mutation_hold_budget_check()).
        }
    }
    // Issue #2630: security-schedule-gate (additive over #2587). Closes
    // the half-green / deny-storm window where Agents keep mutating
    // after security posture degraded. Soft / sandbox=off stays
    // observe-only (never denies — AC3 of #2590 preserved).
    // Issue #2660: live signals (commit_readiness, capability deny
    // storm window, mid-fallback SLO, posture wal_off under Restricted)
    // are now wired — previously the inputs were hardcoded to false
    // so the gate never actually denied in production. See
    // src/orch/security_schedule_gate.h::make_security_schedule_input_live.
    // Issue #3211: WAL append-fail SLO would_arm_degraded is filled by
    // the same live helper (wal_append_fail_would_arm_live).
    // Issue #3244: metrics_hash_overflow_would_arm_live is filled by
    // the same helper (observe+posture; no admit deny).
    {
        const auto prod = typed_audit::production_defaults_active();
        // Issue #3938: pass the caller's mailbox bp_scope_id so sibling
        // starve/p99 cannot ScheduleGate a quiet named mutate. Spawn
        // already uses this 4-arg helper (#3932); starve probe is
        // per-scope (#3775). Soft/Off: empty scope, observe-only.
        auto in = aura::orch::make_security_schedule_input_live(ev.effect_sandbox_mode(), prod,
                                                                /*soft_mode=*/!prod, starve_scope);
        exempt_self_healing_cone_latch_admit_(in);
        if (auto reason = aura::orch::admit_security_schedule(in); reason.has_value()) {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
            }
            return std::unexpected(
                aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded, *reason));
        }
        // Soft path: fall through (metric-only — counters always bump).
    }
    // Issue #3956: densify-in-flight refuses new outermost mutate so a
    // RegionExclusive peer cannot share workspace during Phase-5 Moving.
    // Steal already BoundarySafe. Soft: skip.
    if (typed_audit::production_defaults_active() &&
        aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev))) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: densify-in-flight")));
    }
    // Issue #3958: Agent densify throttle sampled at Guard admit (not
    // only auto-arm #3909). Soft: skip.
    // Issue #4067: try the existing recover entry before refusing.
    if (densify_throttle_still_blocks_admit(ev)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: densify-throttle")));
    }
    // Issue #3288: production multi-worker continuous fail-closed —
    // sticky residual-fail (set when any named residual is non-zero under
    // the latch, #3162/#3195) refuses a new outermost Guard admit until
    // residual returns to 0. Soft / single-worker / unlatched: weak latch
    // probe returns 0 → zero behavioural change. Reuses the existing
    // sticky bit — no second residual bus (AC4).
    if (aura::serve::aura_runtime_multi_worker_production_latched() != 0 &&
        aura::serve::steal_safety_production_residual_sticky_fail_v_read() != 0) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: production-residual-sticky")));
    }
    // Issue #2985: mutation-concurrency-health auto-reject (after
    // hold-budget / security-schedule). GlobalExclusive: hard reason
    // or health_bp < budget. Soft: observe only.
    if (auto herr = maybe_reject_mutation_concurrency_health(ev, /*region_concurrent=*/false))
        return std::unexpected(std::move(*herr));
    // Issue #1547 / #1618 / #1628: typed ResourceQuotaExceeded —
    // never PanicCheckpoint / runtime_error on quota reject.
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
        m->mutation_guard_try_acquire_total.fetch_add(1, std::memory_order_relaxed);
    if (auto err = ev.check_mutation_quota(pending_count)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
            m->manager_enforce_total.fetch_add(1, std::memory_order_relaxed);
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
        return std::unexpected(std::move(*err));
    }
    ev.mutation_quota_used_.fetch_add(pending_count, std::memory_order_relaxed);
    // Mirror consume into process Mutations dim for manager dashboards.
    // Issue #3668: key the dim by the Evaluator's capability principal
    // (fallback: resume-bound quota TLS) so the #3049 per-tenant map is
    // live on the boundary path — tenant-7 mutate no longer charges the
    // global bucket. Soft / map-off lands process-global inside
    // check_and_consume (tenant arm gated by quota_per_tenant_enabled());
    // the process ceiling still applies after the tenant budget.
    if (ev.resource_quota_mutations_ != 0) {
        const auto qtid = ev.capability_tenant_id() != 0
                              ? static_cast<std::uint64_t>(ev.capability_tenant_id())
                              : aura::core::resource_quota::current_quota_tenant();
        (void)aura::core::resource_quota::process_resource_quota().check_and_consume(
            aura::core::resource_quota::Dimension::Mutations, pending_count, qtid);
    }
    // (the (eval-current) pin reject now runs first — see the function head.)
    // Issue #2746 / #2990: parallel-intend task body may have stamped a
    // region_key TLS. Redirect to try_acquire_for_region only when
    // ConcurrentMutationPolicy::ScopedParallel is opted in (production
    // default SingleWriter stays GlobalExclusive — AC1 zero regression).
    // Zero key / region machinery OFF / SingleWriter → GlobalExclusive.
    {
        const auto rk = Evaluator::parallel_task_region_key();
        if (rk != 0 && ev.workspace_region_concurrency_enabled() && ev.scoped_parallel_enabled()) {
            ev.bump_scoped_parallel_redirect();
            return try_acquire_for_region(ev, rk, pending_count, success_flag, fine_rollback);
        }
        if (rk != 0 && !ev.scoped_parallel_enabled())
            ev.bump_single_writer_serialize();
    }
    // Construct via private AcquireTag path (quota already checked).
    // GlobalExclusive — no region_key.
    return std::unique_ptr<MutationBoundaryGuard>(
        new MutationBoundaryGuard(ev, success_flag, fine_rollback, AcquireTag{},
                                  /*quota_prechecked=*/true, /*region_key=*/std::nullopt));
}
// ── Issue #4086: process-level region occupancy (not caller TLS) ─────────
// The shard set is the authority for "who holds a cone right now".
// Historical last-admit stays per face (production vs Soft) so a released
// same-thread overlap still hard-rejects (#3039) without Soft observe
// poisoning production. Live slots are the eight region shards; publish
// happens after the shard mutex is held and clears before it drops.
// Seqlock is a spin around those atomics — not a new lock_order rank.
namespace {
    constexpr std::size_t kRegionAdmitShards = 8;
    struct RegionAdmitState {
        std::atomic<std::uint64_t> seq{0};
        std::atomic<std::uint64_t> prod_last_key{0};
        std::atomic<std::uint64_t> prod_last_mask{0};
        std::atomic<std::uint64_t> soft_last_key{0};
        std::atomic<std::uint64_t> soft_last_mask{0};
        std::atomic<std::uint64_t> live_key[kRegionAdmitShards]{};
        std::atomic<std::uint64_t> live_mask[kRegionAdmitShards]{};
        std::atomic<std::uint64_t> live_owner[kRegionAdmitShards]{};
        std::atomic<std::uint32_t> live_occ[kRegionAdmitShards]{};
    };
    // Per-thread owner token so a nested admit does not wait on its own
    // outer shard (that would deadlock). Not a region key.
    std::uint64_t region_admit_self_id() noexcept {
        thread_local std::uint64_t id = 0;
        if (id == 0) {
            static std::atomic<std::uint64_t> next{1};
            id = next.fetch_add(1, std::memory_order_relaxed);
        }
        return id;
    }
    // Shard published by try_acquire before the Guard ctor adopts it.
    // -1 = none. Ctor sets g_region_occ_adopted when it keeps the slot.
    thread_local int g_region_published_shard = -1;
    thread_local bool g_region_occ_adopted = false;
    RegionAdmitState& region_admit_state() noexcept {
        static RegionAdmitState state;
        return state;
    }
    template <class Fn> void region_admit_exclusive(Fn&& fn) noexcept {
        auto& st = region_admit_state();
        for (;;) {
            auto s = st.seq.load(std::memory_order_acquire);
            if ((s & 1ull) != 0)
                continue;
            if (!st.seq.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel,
                                              std::memory_order_acquire))
                continue;
            fn(st);
            st.seq.store(s + 2, std::memory_order_release);
            return;
        }
    }
    struct RegionAdmitSnap {
        std::uint64_t key = 0;
        std::uint64_t mask = 0;
        bool have_prior = false;
    };
    enum class RegionAdmitKind : std::uint8_t { Admitted, Overlap, Busy };
    struct RegionAdmitStep {
        RegionAdmitKind kind = RegionAdmitKind::Admitted;
        RegionAdmitSnap snap{};
    };
    bool region_live_overlaps(RegionAdmitState& st, std::uint64_t region_key,
                              std::uint64_t cone_mask, std::uint64_t& out_key,
                              std::uint64_t& out_mask) noexcept {
        for (std::size_t i = 0; i < kRegionAdmitShards; ++i) {
            if (st.live_occ[i].load(std::memory_order_relaxed) == 0)
                continue;
            const auto k = st.live_key[i].load(std::memory_order_relaxed);
            const auto m = st.live_mask[i].load(std::memory_order_relaxed);
            // Occupied shard with no key and no mask is an unknown cone.
            if ((k == 0 && m == 0) || !regions_disjoint(region_key, k, cone_mask, m)) {
                out_key = k;
                out_mask = m;
                return true;
            }
        }
        return false;
    }
    // One critical section: read last + live, and on a free shard publish
    // the cone before any peer can observe a hole. Same-thread owner of the
    // shard is the outer Guard — do not wait on it. Another thread's shard
    // returns Busy so the caller yields without holding this section.
    RegionAdmitStep region_admit_try(bool production, std::uint64_t region_key,
                                     std::uint64_t cone_mask) noexcept {
        RegionAdmitStep step;
        const auto self = region_admit_self_id();
        const auto shard = static_cast<std::uint32_t>(region_key % kRegionAdmitShards);
        region_admit_exclusive([&](RegionAdmitState& st) noexcept {
            auto& lk = production ? st.prod_last_key : st.soft_last_key;
            auto& lm = production ? st.prod_last_mask : st.soft_last_mask;
            const auto pk = lk.load(std::memory_order_relaxed);
            const auto pm = lm.load(std::memory_order_relaxed);
            step.snap.key = pk;
            step.snap.mask = pm;
            step.snap.have_prior = (pk != 0) || (pm != 0);
            const bool last_overlap =
                step.snap.have_prior && !regions_disjoint(region_key, pk, cone_mask, pm);
            std::uint64_t live_k = 0;
            std::uint64_t live_m = 0;
            const bool live_overlap =
                region_live_overlaps(st, region_key, cone_mask, live_k, live_m);
            if (live_overlap) {
                step.snap.key = live_k;
                step.snap.mask = live_m;
                step.snap.have_prior = true;
            }
            const bool overlap = last_overlap || live_overlap;
            const bool occ = st.live_occ[shard].load(std::memory_order_relaxed) != 0;
            const auto owner = st.live_owner[shard].load(std::memory_order_relaxed);
            const bool owned_by_self = occ && owner == self;
            if (production && overlap) {
                step.kind = RegionAdmitKind::Overlap;
                return;
            }
            if (occ && !owned_by_self && !overlap) {
                // Disjoint cone, same shard: the shard mutex will serialize.
                // Stay out of the slot until the holder clears it.
                step.kind = RegionAdmitKind::Busy;
                return;
            }
            if (occ && !owned_by_self && overlap && !production) {
                // Soft still admits, but must not erase the holder's cone.
                step.kind = RegionAdmitKind::Busy;
                return;
            }
            if (!occ) {
                st.live_key[shard].store(region_key, std::memory_order_relaxed);
                st.live_mask[shard].store(cone_mask, std::memory_order_relaxed);
                st.live_owner[shard].store(self, std::memory_order_relaxed);
                st.live_occ[shard].store(1, std::memory_order_relaxed);
                g_region_published_shard = static_cast<int>(shard);
            }
            // Production notes only on the admit path. Soft always notes.
            if (!production || !overlap) {
                lk.store(region_key, std::memory_order_relaxed);
                lm.store(cone_mask, std::memory_order_relaxed);
            }
            step.kind = RegionAdmitKind::Admitted;
        });
        return step;
    }
    void region_shard_occ_publish(std::uint32_t shard, std::uint64_t key,
                                  std::uint64_t mask) noexcept {
        if (shard >= kRegionAdmitShards)
            return;
        const auto self = region_admit_self_id();
        region_admit_exclusive([&](RegionAdmitState& st) noexcept {
            st.live_key[shard].store(key, std::memory_order_relaxed);
            st.live_mask[shard].store(mask, std::memory_order_relaxed);
            st.live_owner[shard].store(self, std::memory_order_relaxed);
            st.live_occ[shard].store(1, std::memory_order_relaxed);
        });
    }
    void region_shard_occ_clear(std::uint32_t shard) noexcept {
        if (shard >= kRegionAdmitShards)
            return;
        region_admit_exclusive([&](RegionAdmitState& st) noexcept {
            st.live_occ[shard].store(0, std::memory_order_relaxed);
            st.live_owner[shard].store(0, std::memory_order_relaxed);
            st.live_key[shard].store(0, std::memory_order_relaxed);
            st.live_mask[shard].store(0, std::memory_order_relaxed);
        });
    }
    void region_occ_note_adopted() noexcept {
        g_region_occ_adopted = true;
        g_region_published_shard = -1;
    }
    // Guard ctor did not keep the pre-published slot (nested, fallback to
    // GlobalExclusive, or early inert). Drop it so the shard is not stuck.
    void region_occ_drop_unadopted() noexcept {
        if (g_region_published_shard >= 0)
            region_shard_occ_clear(static_cast<std::uint32_t>(g_region_published_shard));
        g_region_published_shard = -1;
        g_region_occ_adopted = false;
    }
} // namespace
extern "C" void aura_test_reset_region_admit_state() noexcept {
    region_admit_exclusive([](RegionAdmitState& st) noexcept {
        st.prod_last_key.store(0, std::memory_order_relaxed);
        st.prod_last_mask.store(0, std::memory_order_relaxed);
        st.soft_last_key.store(0, std::memory_order_relaxed);
        st.soft_last_mask.store(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < kRegionAdmitShards; ++i) {
            st.live_occ[i].store(0, std::memory_order_relaxed);
            st.live_owner[i].store(0, std::memory_order_relaxed);
            st.live_key[i].store(0, std::memory_order_relaxed);
            st.live_mask[i].store(0, std::memory_order_relaxed);
        }
        g_region_published_shard = -1;
        g_region_occ_adopted = false;
    });
}
// ── try_acquire_for_region (#2121) ───────────────────────────────────────
aura::core::AuraResult<std::unique_ptr<Evaluator::MutationBoundaryGuard>>
Evaluator::MutationBoundaryGuard::try_acquire_for_region(Evaluator& ev, std::uint64_t region_key,
                                                         std::uint64_t pending_count,
                                                         bool* success_flag,
                                                         bool fine_rollback) noexcept {
    // Issue #4423: production SingleWriter must not keep a region key.
    // try_acquire already drops a non-zero TLS key to GlobalExclusive
    // (unique_lock) and bumps single_writer_serialize once. It does not
    // call back while ScopedParallel is off. Soft still keeps the key.
    // ScopedParallel continues below, including AdmissionRejected:
    // region-overlap. Do not bump the serialize counter here.
    if (typed_audit::production_defaults_active() && !ev.scoped_parallel_enabled())
        return try_acquire(ev, pending_count, success_flag, fine_rollback);
    // Issue #2686 / #2738: same nested-under-eval-current gate as try_acquire
    // (TLS depth slot only — not process-wide mutation_boundary_held_).
    if (Evaluator::eval_current_holds_shared_pin() && !ev.any_active_mutation_boundary()) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(aura::core::AuraError(
            aura::core::AuraErrorKind::ResourceQuotaExceeded,
            std::string("AdmissionRejected: nested-mutate-under-eval-current")));
    }
    // Issue #2587 / #3775: same throttle gate as try_acquire above.
    const auto starve_scope_region = []() noexcept -> std::string_view {
        using aura::serve::g_current_fiber;
        if (g_current_fiber == nullptr)
            return {};
        if (auto* mb = g_current_fiber->mailbox()) {
            const auto s = mb->bp_scope_id();
            if (!s.empty() && s != "-")
                return s;
        }
        return {};
    }();
    if (aura::serve::mf_mailbox::aura_orch_mailbox_starvation_throttled(starve_scope_region)) {
        aura::serve::mf_mailbox::note_mutate_rejected_mailbox_starvation();
        if (typed_audit::production_defaults_active()) {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
            }
            return std::unexpected(
                aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                      std::string("AdmissionRejected: mailbox-hold-starvation")));
        }
        // Soft path: fall through.
    }
    // Issue #4158: edge-free quarantine refuse — same predicate + ordering
    // rationale as try_acquire above (#2587 mailbox-hold-starvation → #4158
    // edge-free quarantine → #2701 budget): the quarantine face names the
    // specific starvation instead of the generic budget reason. Soft /
    // unlatched: never fires.
    if (aura::serve::aura_runtime_multi_worker_production_latched() != 0 &&
        hold_budget_no_edge_quarantine_total_v_read() != 0 &&
        aura::serve::aura_mutation_hold_no_edge_still_held() != 0) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: edge-free-hold-unsupported")));
    }
    // Issue #2701: Mutation hold-budget timeout → force degrade / reject
    // new mutate admit. Same order as try_acquire: #2587 mailbox-hold
    // -starvation → #4158 edge-free quarantine → #2701 budget →
    // #2630/#2660 security-schedule.
    // Issue #5274: heap-slot admits are not rejected for this budget.
    if (!t_heap_auto_guard_admit) {
        const auto check = mutation_hold_budget_check();
        if (check.over_budget) {
            if (mutation_hold_budget_reject_enabled()) {
                // Issue #2720: P0 holder-degrade path (#2701 residual).
                // Force-degrade the recorded holder fiber — same pattern
                // as try_acquire above. Same-fiber cancel via
                // g_current_fiber + mark_outermost_mutation_failed;
                // cross-fiber pending-cancel + urgent inbody poll (#3223).
                const auto hold_snap = mutation_hold_live_snapshot();
                if (hold_snap.fiber_id != 0)
                    admit_over_budget_degrade_holder(hold_snap.fiber_id);
                if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                    m->mutation_guard_try_acquire_reject_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                return std::unexpected(
                    aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                          std::string("AdmissionRejected: mutation-hold-budget")));
            }
            // Soft path: fall through (metric-only, already bumped).
        }
    }
    // Issue #2630: security-schedule-gate (additive over #2587). Same
    // pattern as try_acquire: production hard-rejects with structured
    // AdmissionRejected: security-schedule:<force_reason>; soft path
    // falls through (metric-only).
    // Issue #2660: live signals wired via make_security_schedule_input_live
    // (commit_readiness + capability deny storm + mid-fallback SLO +
    // posture wal_off under Restricted).
    {
        const auto prod = typed_audit::production_defaults_active();
        // Issue #3938: same per-scope live sample as try_acquire.
        auto in = aura::orch::make_security_schedule_input_live(
            ev.effect_sandbox_mode(), prod, /*soft_mode=*/!prod, starve_scope_region);
        exempt_self_healing_cone_latch_admit_(in);
        if (auto reason = aura::orch::admit_security_schedule(in); reason.has_value()) {
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
                m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
            }
            return std::unexpected(
                aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded, *reason));
        }
    }
    // Issue #3956: same densify-in-flight admit refuse as try_acquire
    // (RegionExclusive other-shard is the residual peer).
    if (typed_audit::production_defaults_active() &&
        aura::core::densify_consistency::densify_in_flight_for(static_cast<const void*>(&ev))) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: densify-in-flight")));
    }
    // Issue #3958: same densify-throttle admit refuse as try_acquire.
    // Issue #4067: same recover-before-refuse as try_acquire.
    if (densify_throttle_still_blocks_admit(ev)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: densify-throttle")));
    }
    // Issue #3288: production multi-worker continuous fail-closed —
    // sticky residual-fail refuses region-scoped outermost Guard admit
    // under the latch until residual returns to 0 (same gate as
    // try_acquire). Soft / single-worker / unlatched: no change.
    if (aura::serve::aura_runtime_multi_worker_production_latched() != 0 &&
        aura::serve::steal_safety_production_residual_sticky_fail_v_read() != 0) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        return std::unexpected(
            aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                  std::string("AdmissionRejected: production-residual-sticky")));
    }
    // Issue #2985: region-concurrent — hard force_reason only
    // (budget-only still admits cone-disjoint mutates).
    if (auto herr = maybe_reject_mutation_concurrency_health(ev, /*region_concurrent=*/true))
        return std::unexpected(std::move(*herr));
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
        m->mutation_guard_try_acquire_total.fetch_add(1, std::memory_order_relaxed);
    if (auto err = ev.check_mutation_quota(pending_count)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_)) {
            m->manager_enforce_total.fetch_add(1, std::memory_order_relaxed);
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
        return std::unexpected(std::move(*err));
    }
    ev.mutation_quota_used_.fetch_add(pending_count, std::memory_order_relaxed);
    if (ev.resource_quota_mutations_ != 0) {
        // Issue #3668: same tenant keying as the primary try_acquire site —
        // capability principal first, resume-bound quota TLS fallback.
        const auto qtid = ev.capability_tenant_id() != 0
                              ? static_cast<std::uint64_t>(ev.capability_tenant_id())
                              : aura::core::resource_quota::current_quota_tenant();
        (void)aura::core::resource_quota::process_resource_quota().check_and_consume(
            aura::core::resource_quota::Dimension::Mutations, pending_count, qtid);
    }
    // Issue #2724 + #2754 + #2757 + #2760 + #2761 + #4086: region/subtree
    // concurrent admit. Disjointness is against the process-level shard
    // occupancy set (live holders) plus that face's last admit — not the
    // calling thread's TLS (#4086). Another worker's empty TLS must not
    // admit an intersecting cone.
    //
    // #2724 first ship: region_key equality (a != b).
    // #2754/#2757: cone/ImpactScope mask-AND for equal/zero keys.
    // #2760: effective_region_cone_mask (TLS proven / key-derived).
    // #2761 residual: when both masks proven, mask-AND is sole authority
    // — unequal keys with overlapping cones REJECT (commercial multi-
    // hypothesis isolation). Missing mask → #2724 key fallback (no tree
    // walk). Soft stays metric-only (#2724 AC3 / #2754 AC3 / #2757 AC3 /
    // #2760 AC2 / #2761 AC3).
    //
    // Gate order preserved: mailbox → hold-budget → security-schedule →
    // region-overlap (mask) → quota (already consumed above).
    // Cone mask: TLS stamped by parallel-intend / host orch via
    // note_parallel_task_cone_mask (#2754 / #2746 / #2760 pattern).
    // Same key still serializes on workspace_region_mtx_[key % 8].
    const std::uint64_t tls_cone = Evaluator::parallel_task_cone_mask();
    const std::uint64_t cone_mask = effective_region_cone_mask(tls_cone, region_key);
    bool scoped_parallel_overlap_fallback = false;
    // Enter concurrent-admit check when we have a key and/or a proven mask.
    // Quiet zero-key + zero-mask path skips entirely (#2724 identical).
    const bool region_or_mask = (region_key != 0) || (cone_mask != 0);
    if (region_or_mask && typed_audit::production_defaults_active()) {
        // Issue #4086: snap is the process shard set + production last admit.
        // Busy = same shard, disjoint cone, another thread holds it.
        RegionAdmitSnap admitted;
        for (;;) {
            const auto step = region_admit_try(/*production=*/true, region_key, cone_mask);
            if (step.kind == RegionAdmitKind::Busy) {
                std::this_thread::yield();
                continue;
            }
            admitted = step.snap;
            break;
        }
        const std::uint64_t g_last_admitted_region_key = admitted.key;
        const std::uint64_t g_last_admitted_cone_mask = admitted.mask;
        const bool have_prior = admitted.have_prior;
        if (have_prior && !regions_disjoint(region_key, g_last_admitted_region_key, cone_mask,
                                            g_last_admitted_cone_mask)) {
            // Overlap — bump counter. #2761 AC1/AC5: attribute mask-strength
            // rejects separately (unequal keys with overlapping cones).
            // Issue #2990 Soft: ScopedParallel may still degrade to
            // SingleWriter. Issue #3039: production + ScopedParallel
            // hard-rejects (no GlobalExclusive fallback). SingleWriter
            // keeps reject (existing #2724/#2761 contract).
            g_mutation_region_overlap_reject_total.fetch_add(1, std::memory_order_relaxed);
            if (regions_mask_overlap(cone_mask, g_last_admitted_cone_mask))
                g_mutation_region_mask_overlap_reject_total.fetch_add(1, std::memory_order_relaxed);
            if (ev.scoped_parallel_enabled()) {
                // Production ScopedParallel: structured hard reject so two
                // Agents sharing a StableNodeRef batch cannot silently
                // share a mutated workspace. No GlobalExclusive fallback.
                g_mutation_region_overlap_hard_reject_total.fetch_add(1, std::memory_order_relaxed);
                g_mutation_region_overlap_last_reason.store(1, std::memory_order_relaxed);
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
                m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
            // Overlap does not keep a pre-published shard. Drop is a no-op
            // when this attempt did not publish (the production path).
            region_occ_drop_unadopted();
            return std::unexpected(
                aura::core::AuraError(aura::core::AuraErrorKind::ResourceQuotaExceeded,
                                      std::string("AdmissionRejected: region-overlap")));
        }
        // #2724 AC1: key-disjoint (no masks) → concurrent admit.
        // #2754 AC1: equal keys + cone-/mask-disjoint → concurrent admit.
        // #2757 AC1: zero keys + proven mask-AND empty → concurrent admit.
        // #2760 AC1: ImpactScope/dirty-bit proven path attributes impact-mask-admit.
        // #2761 AC2: unequal keys + proven-disjoint masks → concurrent admit.
        if (regions_cone_disjoint(region_key, g_last_admitted_region_key, cone_mask,
                                  g_last_admitted_cone_mask)) {
            g_mutation_region_concurrent_cone_admit_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (regions_mask_disjoint(region_key, g_last_admitted_region_key, cone_mask,
                                  g_last_admitted_cone_mask)) {
            g_mutation_region_mask_disjoint_admit_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (cone_mask != 0)
            g_mutation_region_impact_mask_admit_total.fetch_add(1, std::memory_order_relaxed);
        g_mutation_region_concurrent_admit_total.fetch_add(1, std::memory_order_relaxed);
    } else if (region_or_mask) {
        // Soft / sandbox=off — metric-only observation (count the admit,
        // no production lock regression). Overlap check still bumps the
        // counter (observability surface) but does NOT reject.
        // Issue #4086: same process shard set as production; Soft last
        // admit is a separate slot so observe does not hard-reject.
        RegionAdmitSnap admitted;
        for (;;) {
            const auto step = region_admit_try(/*production=*/false, region_key, cone_mask);
            if (step.kind == RegionAdmitKind::Busy) {
                std::this_thread::yield();
                continue;
            }
            admitted = step.snap;
            break;
        }
        const std::uint64_t g_last_admitted_region_key_soft = admitted.key;
        const std::uint64_t g_last_admitted_cone_mask_soft = admitted.mask;
        const bool have_prior_soft = admitted.have_prior;
        if (have_prior_soft && !regions_disjoint(region_key, g_last_admitted_region_key_soft,
                                                 cone_mask, g_last_admitted_cone_mask_soft)) {
            g_mutation_region_overlap_reject_total.fetch_add(1, std::memory_order_relaxed);
            if (regions_mask_overlap(cone_mask, g_last_admitted_cone_mask_soft))
                g_mutation_region_mask_overlap_reject_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2990 / #3039: Soft overlap is observe-only (existing
            // overlap-reject-total). Soft may still degrade to
            // GlobalExclusive; does NOT bump hard-reject.
            if (ev.scoped_parallel_enabled()) {
                ev.bump_scoped_parallel_conflict_fallback();
                scoped_parallel_overlap_fallback = true;
            }
        } else {
            if (regions_cone_disjoint(region_key, g_last_admitted_region_key_soft, cone_mask,
                                      g_last_admitted_cone_mask_soft)) {
                g_mutation_region_concurrent_cone_admit_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            }
            if (regions_mask_disjoint(region_key, g_last_admitted_region_key_soft, cone_mask,
                                      g_last_admitted_cone_mask_soft)) {
                g_mutation_region_mask_disjoint_admit_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (cone_mask != 0)
                g_mutation_region_impact_mask_admit_total.fetch_add(1, std::memory_order_relaxed);
        }
        g_mutation_region_concurrent_admit_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Atomic-batch / topology-sensitive paths must not use region mode.
    // When atomic_batch is active on the flat, fall back to GlobalExclusive.
    std::optional<std::uint64_t> key = region_key;
    if (ev.workspace_flat_ && ev.workspace_flat_->atomic_batch_active()) {
        key = std::nullopt;
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->workspace_region_fallback_global_total.fetch_add(1, std::memory_order_relaxed);
    } else if (!ev.workspace_region_concurrency_enabled()) {
        key = std::nullopt;
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->workspace_region_fallback_global_total.fetch_add(1, std::memory_order_relaxed);
    } else if (scoped_parallel_overlap_fallback) {
        // Issue #2990: overlap under ScopedParallel → SingleWriter.
        key = std::nullopt;
        if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics_))
            m->workspace_region_fallback_global_total.fetch_add(1, std::memory_order_relaxed);
    } else if (ev.scoped_parallel_enabled() && key.has_value()) {
        ev.bump_scoped_parallel_admit();
    }
    // Issue #4086: pre-published cone is only kept when this Guard actually
    // takes the region lock. Nested / GlobalExclusive fallback drops it.
    g_region_occ_adopted = false;
    auto guard = std::unique_ptr<MutationBoundaryGuard>(
        new MutationBoundaryGuard(ev, success_flag, fine_rollback, AcquireTag{},
                                  /*quota_prechecked=*/true, key));
    if (!g_region_occ_adopted)
        region_occ_drop_unadopted();
    g_region_occ_adopted = false;
    return guard;
}
// ── legacy ctor (#1547 / #1556 / #1590) ──────────────────────────────────
Evaluator::MutationBoundaryGuard::MutationBoundaryGuard(Evaluator& ev, bool* success_flag,
                                                        bool fine_rollback) noexcept
    : MutationBoundaryGuard(ev, success_flag, fine_rollback, AcquireTag{},
                            /*quota_prechecked=*/false, /*region_key=*/std::nullopt) {}
// ── shared AcquireTag ctor ───────────────────────────────────────────────
Evaluator::MutationBoundaryGuard::MutationBoundaryGuard(
    Evaluator& ev, bool* success_flag, bool fine_rollback, AcquireTag, bool quota_prechecked,
    std::optional<std::uint64_t> region_key) noexcept
    : fine_rollback_(fine_rollback)
    , ev_(&ev)
    , owned_flag_(true)
    , flag_(success_flag ? success_flag : &owned_flag_)
    ,
    // Issue #233 + #236 follow-up: the unique_lock is
    // now a MEMBER of the guard (was previously a local
    // in enter_mutation_boundary() that destructed at
    // function return, releasing the lock immediately).
    //
    // enter_mutation_boundary() now does only the
    // version bump + log-size capture (no lock
    // acquire); this constructor acquires the
    // exclusive write lock and holds it for the
    // entire guard lifetime.
    //
    // NESTED GUARD HANDLING (test_issue_184 Test 5):
    // shared_mutex is NOT recursive, so a nested guard
    // would deadlock on the inner acquire. The fix:
    // only the OUTERMOST guard acquires the lock.
    // Track nesting depth via a member counter; only
    // acquire when depth 0→1, release when 1→0.
    // The depth is shared (static thread_local) so
    // nested guards in the same thread cooperate.
    //
    // Issue #2121: RegionExclusive uses shared_lock_ + region_lock_
    // instead of lock_ (global unique).
    lock_(ev.workspace_mtx_, std::defer_lock)
    , shared_lock_(ev.workspace_mtx_, std::defer_lock) {
    if (!quota_prechecked) {
        // Issue #1590: soft-fail mutation quota on legacy ctor path.
        if (auto err = ev.check_mutation_quota(1)) {
            (void)err;
            inert_ = true;
            success_flag_store(flag_, false);
            return;
        }
        ev.mutation_quota_used_.fetch_add(1, std::memory_order_relaxed);
        quota_charged_ = true;
    }
    success_flag_store(flag_, true); // optimistic default
    // Issue #1897: capture exception depth so dtor auto-rollback
    // works even if a nested helper throws past a missed catch.
    uncaught_at_enter_ = std::uncaught_exceptions();
    // Issue #2090: snapshot defuse_version_ at enter so the outermost
    // dtor can detect "dirty defines happened this boundary" without
    // having to scan process-wide state. Catches non-cascade paths
    // (fiber-steal restore / partial recovery / compact-only /
    // exception unwind) that skip mark_define_dirty.
    defuse_version_at_enter_ = ev_->defuse_version_.load(std::memory_order_acquire);
    // Issue #236 / #1746 / #3552: thread_local depth counter keyed by
    // (Evaluator::instance_id_, Fiber::id()). The fiber_id key prevents
    // cross-worker hot-swap leaks: when scheduler migrates a Fiber to
    // another worker, the new Fiber's dtor decrements its own slot, not
    // the previous Fiber's. Each fiber has its own LIFO call stack,
    // so nested guards on a single fiber are always outermost-then-inner
    // (destructed innermost-first). Cross-fiber serialization happens
    // at unique_lock.
    // Issue #3552: capture fiber_id for dtor / move consistency.
    fiber_id_ = (aura::serve::g_current_fiber != nullptr) ? aura::serve::g_current_fiber->id() : 0;
    int* slot = Evaluator::mutation_boundary_depth_slot(ev_, fiber_id_);
    int prev = 0;
    // Issue #3384: TLS slot is SSOT only off-fiber (main-thread fallback). On-fiber,
    // SSOT is per-fiber mutation_stack_storage_.size() — TLS write is skipped here
    // because TLS would be the victim worker's after steal (see #3384 AC1).
    const bool on_fiber = (aura::compiler::Evaluator::g_current_fiber_void != nullptr);
    on_fiber_enter_ = on_fiber;
    if (on_fiber) {
        auto& fiber_stack = Evaluator::active_mutation_stack_static();
        prev = static_cast<int>(fiber_stack.size()) + 1;
        (void)slot;
    } else {
        prev = ++(*slot);
    }
    bool outermost = (prev == 1);
    // Issue #4089: orch soft checkpoint frames (agent-body window) are not
    // real Guard nesting. When every frame below this Guard is an orch soft
    // frame, this Guard IS the type-authority outermost: it must run the
    // type belt (occurrence persist / deferred green proof commit / linear
    // fast-path revalidate) and own the abort restore, exactly like a
    // host-side outermost Guard with an empty fiber stack (that host face
    // is unchanged — the flip is gated on on_fiber). Soft/Off stays
    // observe-only inside the belt helpers. Real Guard nesting (any
    // non-soft frame below) keeps the nested determination.
    if (!outermost && on_fiber) {
        bool soft_only_below = true;
        for (const auto& boundary_ctx : Evaluator::active_mutation_stack_static()) {
            if (!boundary_ctx.orch_soft_frame) {
                soft_only_below = false;
                break;
            }
        }
        if (soft_only_below)
            outermost = true;
    }
    // Issue #4085: the soft frame is steal visibility only. The first
    // real write still takes workspace_mtx_, the process held count, and
    // MutationHold (the if (outermost) arm below). A depth-0 peer then
    // waits on the mutex; mailbox push is Backpressure and GC request
    // defers. Soft/Off keeps the same lock — this is not a second gate.
    is_outermost_ = outermost;
    // Issue #5472: Mutate before Workspace. Every GlobalExclusive boundary
    // can reach mutate_mtx_ under workspace_mtx_ (the IR cache populate of a
    // rebind add-path, set-code's pre-cache, cache_define's redefine
    // invalidate), while the post-unlock cascade drain takes mutate_mtx_
    // first and then waits for workspace_mtx_ in drop-jit-native. Two fiber
    // bodies in mutate:rebind deadlocked the process on that inversion. The
    // outermost boundary takes the service mutation lock first and holds it
    // through its exit, so each later need on this thread is an adopt and
    // the drain's order (Mutate, then IR gate, then Workspace) is the only
    // one left. Not for a heap-slot auto-guard (it never needs the mutation
    // lock), a RegionExclusive admit (concurrent by design), or the
    // eval-current pin reject below (it returns before the workspace lock).
    if (outermost && !Evaluator::eval_current_holds_shared_pin() && !t_heap_auto_guard_admit &&
        !(region_key.has_value() && ev_->workspace_region_concurrency_enabled()) &&
        ev_->mutation_lock_enter_fn_)
        mutate_lock_ = ev_->mutation_lock_enter_fn_();
    // Issue #3440: persist-reject TLS must not leak across outermost
    // boundaries. A prior production persist-reject that was not
    // consumed would roll back the next successful rebind (#t + old body).
    if (outermost) {
        typed_audit::g_tls_outermost_persist_reject_needs_restore = false;
        // Issue #4403: a gate token belongs to the boundary that noted it.
        typed_audit::clear_boundary_deny_op();
        // Issue #5310: this commit's pre-decision pipeline may arm density.
        // A pending left by the previous commit's post-decision sweep must
        // not be the reason this body is rejected.
        aura::compiler::castop_density::begin_density_gate_boundary();
        // A prior boundary's synth/post-mutate/escape sticky must not
        // restore this boundary's children after a #t return.
        ev_->clear_linear_synth_hard_fail_pending();
        ev_->clear_post_mutate_linear_fail();
        ev_->clear_cross_batch_escape_fail();
        ev_->clear_cross_closure_escape_fail();
        ev_->clear_adt_non_exhaustive_fail();
    }
    // Issue #3082: mid/nested enter marks occurrence provisional so
    // query:type cannot observe live goals as committed while depth>1.
    // Outermost enter is unchanged (Soft observe / persist-on-success).
    if (!outermost)
        ev_->note_type_export_inflight();
    // Issue #3249: production nested enter snapshots live linear roots so
    // nested abort can drain extras without unpinning the outer set.
    // Soft / outermost: skip (zero extra).
    if (!outermost && typed_audit::production_defaults_active()) {
        aura::core::lifetime::snapshot_linear_roots(nested_linear_keep_);
        nested_linear_keep_armed_ = true;
    }
    // Issue #3438 / #4031: outermost enter also snapshots live linear
    // roots (siblings') onto the fiber so the three drain faces
    // (post-join reclaim / outermost fail / steal hard-fail) scope to
    // this fiber's leftovers (armed except-keep; unarmed owner-scoped
    // per #4031 — never process-wide). Same production gate as the
    // nested arm (Soft skips — zero extra cost). Successful outermost
    // exit clears; fail/steal consume via take+disarm. pin_linear_root
    // may already have lazy-armed the keep (#4031); enter overwrites
    // with the authoritative enter-time sibling snapshot.
    if (outermost && typed_audit::production_defaults_active()) {
        if (auto* cur_fiber = aura::serve::g_current_fiber) {
            std::unordered_set<void*> outermost_linear_keep;
            aura::core::lifetime::snapshot_linear_roots(outermost_linear_keep);
            cur_fiber->set_outermost_linear_keep(std::move(outermost_linear_keep));
        }
    }
    // Issue #2686 / #3723: shared-pin inert BEFORE session-mid publish.
    // Publishing then returning inert left session_mid_at_enter_ live
    // while dtor skipped revoke (publish-then-inert). Session-bound
    // grants bound to that mid survived "exit" and were not swept as
    // orphans (the published mid was listed as live).
    if (outermost && Evaluator::eval_current_holds_shared_pin()) {
        inert_ = true;
        success_flag_store(flag_, false);
        // Review 2026-12-10: this boundary never ran, so it must not consume a
        // mutation-quota unit (the counter is monotone; nothing else refunds it).
        if (quota_charged_) {
            ev_->mutation_quota_used_.fetch_sub(1, std::memory_order_relaxed);
            quota_charged_ = false;
        }
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
            m->mutation_guard_try_acquire_reject_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (!on_fiber) {
            --(*slot);
        }
        is_outermost_ = false;
        return;
    }
    // Issue #2944: capture Mutation epoch mid for session-grant revoke on
    // outermost exit. Nested boundaries do not stamp (session_mid stays 0).
    if (outermost) {
        // Issue #3971: note tenant before resolve so a mid-fallback-refused
        // SE on this enter joins ev->capability_tenant_id() (0 stays 0).
        typed_audit::note_boundary_audit_tenant(ev_->capability_tenant_id());
        // Issue #3016: same resolve as trail stamp (caller → epoch → RQ →
        // Soft gen / production refuse). Do not force mid=1 (that was a
        // process-origin join key).
        session_mid_at_enter_ = typed_audit::resolve_audit_mutation_id();
        // Issue #3964: process Mutation epoch is not Evaluator-unique.
        // Production session mid must not equal a shared epoch another
        // Evaluator can join. Soft/Off keep resolve as-is.
        if (typed_audit::production_defaults_active() && session_mid_at_enter_ != 0 &&
            session_mid_at_enter_ == ::aura::core::current_mutation_epoch()) {
            session_mid_at_enter_ = typed_audit::mint_session_audit_mid(
                session_mid_at_enter_, static_cast<const void*>(ev_));
        }
        typed_audit::note_boundary_audit_mid(session_mid_at_enter_);
        // Issue #3048: publish session mid to fiber-local + hold snapshot
        // so steal-complete / force-cancel can revoke without Guard stack.
        aura::serve::set_current_fiber_session_mid(session_mid_at_enter_);
        aura::compiler::g_mutation_hold_live_session_mid.store(session_mid_at_enter_,
                                                               std::memory_order_release);
        // Issue #3279: production fail-closed orphan sweep at outermost
        // enter (AC3 trigger 2). When live_session_grants > 0 (a residual
        // session-bound grant exists) but the resolved session mid is 0 /
        // mismatched, the grant table has diverged from the tracked live
        // mids — a lost Guard / abort-without-mid-clear / dual-Evaluator
        // race edge left a consumable row. Restricted/Strict revokes
        // orphans (reason "session-orphan-sweep", SE + audit joinable by
        // mid); Soft/Off observe-only (counter, never revoke). Zero extra
        // work when no live session grants.
        {
            using ::aura::core::capability::g_capability_effect_metrics;
            using ::aura::core::capability::g_capability_registry;
            auto& met = g_capability_effect_metrics();
            if (met.capability_live_session_grants.load(std::memory_order_relaxed) > 0) {
                std::vector<std::uint64_t> live_mids;
                if (session_mid_at_enter_ != 0)
                    live_mids.push_back(session_mid_at_enter_);
                const auto hold_mid = aura::compiler::g_mutation_hold_live_session_mid.load(
                    std::memory_order_acquire);
                if (hold_mid != 0)
                    live_mids.push_back(hold_mid);
                const auto fiber_mid = aura::serve::current_fiber_session_mid();
                if (fiber_mid != 0)
                    live_mids.push_back(fiber_mid);
                (void)g_capability_registry().sweep_session_bound_orphans(
                    live_mids, static_cast<std::uint32_t>(aura_fiber_current_id()));
            }
        }
    }
    // Issue #2215: RenderFastExit eligible when outermost Guard is entered
    // under render hotpath (RenderHotEntryGuard / enter_render_hotpath).
    // Success path skips Full audit + full linear/dual-path probes and
    // defers synchronous reemit. Failure always takes the full restore path.
    render_fast_exit_ = outermost && aura::core::arena_policy::in_render_hotpath();
    // Issue #2121: decide RegionExclusive vs GlobalExclusive.
    // Issue #2847: stamp admitted cone/ImpactScope mask for type commit bind.
    // Issue #6227: HeapSlotShared — language-level heap-slot auto-guards
    // (hash-set! / vector-set! / set-car!) never relocate the AST (#4346).
    // Let-binding marks a fresh hash workspace-reachable (#5274), so the
    // unpublished exemption misses (let ((st (hash))) (hash-set! …)) and
    // every such write took GlobalExclusive unique_lock — closed-loop
    // HTTP then spent ~3.5% CPU in pthread_rwlock_unlock futex_wake.
    // shared_lock lets concurrent heap-slot admits proceed; AST
    // GlobalExclusive still waits for shared holders to drain. mutate:/
    // rebind lock semantics are unchanged.
    if (outermost && region_key.has_value() && ev_->workspace_region_concurrency_enabled()) {
        region_mode_ = true;
        region_shard_ = Evaluator::workspace_region_shard(*region_key);
        admitted_region_key_ = *region_key;
        admitted_cone_mask_ =
            effective_region_cone_mask(Evaluator::parallel_task_cone_mask(), *region_key);
    } else if (outermost && t_heap_auto_guard_admit) {
        heap_slot_mode_ = true;
    }
    if (outermost) {
        // Issue #1253: start hold-time clock for long-mutation policy.
        enter_ts_ = std::chrono::steady_clock::now();
        // Issue #2517: process-wide live max outermost hold probe (fiber +
        // start_ns). Best-effort CAS; Agents read via query:mutation-hold-live.
        {
            const auto start_ns = aura::compiler::mutation_hold_steady_ns_of(*enter_ts_);
            // Review 2026-12-10: use the enter-computed depth. On-fiber the
            // TLS slot is not maintained (fiber stack is the SSOT), so reading
            // it reported 0 / a stale negative as an unsigned depth.
            const auto depth = static_cast<std::uint32_t>(prev);
            // Issue #5274: record THIS thread's owner key. aura_fiber_current_id()
            // is 0 on the host and on CLI thread-fibers; folding those onto
            // id 1 made the probe stick or get cleared by the wrong thread.
            const auto owner_key = aura_mutation_hold_owner_key_now();
            aura::compiler::mutation_hold_tls_owner_key() = owner_key;
            aura::compiler::mutation_hold_live_note_enter(owner_key, start_ns, depth);
        }
        // Issue #1523: Workspace level in #1388 order (after Mutate).
        aura::compiler::lock_order::on_acquire(aura::compiler::lock_order::Level::Workspace);
        auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics());
        if (region_mode_) {
            // RegionExclusive: shared workspace + exclusive region shard.
            // Contended shared_lock wait counts toward workspace_mtx_ stats;
            // region collision when shard already has a holder.
            // Issue #2523: collision + optimistic hit + waiter samples.
            const auto holders_before =
                ev_->workspace_region_holders_[region_shard_].load(std::memory_order_relaxed);
            if (holders_before > 0 && m) {
                m->workspace_region_collision_total.fetch_add(1, std::memory_order_relaxed);
                m->workspace_mtx_region_collision_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (shared_lock_.try_lock()) {
                if (m)
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_add(1, std::memory_order_relaxed);
                    auto peak = m->workspace_mtx_waiters_peak.load(std::memory_order_relaxed);
                    const auto now = m->workspace_mtx_waiters_now.load(std::memory_order_relaxed);
                    while (now > peak && !m->workspace_mtx_waiters_peak.compare_exchange_weak(
                                             peak, now, std::memory_order_relaxed)) {
                    }
                }
                const auto wait_t0 = std::chrono::steady_clock::now();
                shared_lock_.lock();
                const auto wait_ns =
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now() - wait_t0)
                                                   .count());
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_sub(1, std::memory_order_relaxed);
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_contended_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_wait_ns_total.fetch_add(wait_ns, std::memory_order_relaxed);
                    auto prev_max = m->workspace_mtx_wait_ns_max.load(std::memory_order_relaxed);
                    while (wait_ns > prev_max &&
                           !m->workspace_mtx_wait_ns_max.compare_exchange_weak(
                               prev_max, wait_ns, std::memory_order_relaxed)) {
                    }
                    m->workspace_closedloop_shared_mutex_contention_total.fetch_add(
                        1, std::memory_order_relaxed);
                    m->workspace_closedloop_shared_mutex_contention_ns_total.fetch_add(
                        wait_ns, std::memory_order_relaxed);
                }
            }
            region_lock_ = std::unique_lock<std::mutex>(ev_->workspace_region_mtx_[region_shard_]);
            ev_->workspace_region_holders_[region_shard_].fetch_add(1, std::memory_order_relaxed);
            // Issue #4086: adopt the pre-published cone (or publish if this
            // ctor is the first writer). Unlock clears the slot.
            region_shard_occ_publish(region_shard_, admitted_region_key_, admitted_cone_mask_);
            region_occ_note_adopted();
            if (m) {
                m->workspace_region_acquire_total.fetch_add(1, std::memory_order_relaxed);
                m->workspace_region_hold_samples.fetch_add(1, std::memory_order_relaxed);
                // Issue #2523: soft path hit (region classification succeeded).
                m->workspace_mtx_optimistic_hit_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Lightweight checkpoint under concurrent region writers.
            ev_->force_lightweight_checkpoint_for_next_boundary_ = true;
        } else if (heap_slot_mode_) {
            // Issue #6227: HeapSlotShared — shared_lock only (no region shard).
            // Hash/vector/pair slot writes serialize on their own heaps;
            // workspace_mtx_ only needs to exclude AST GlobalExclusive.
            if (shared_lock_.try_lock()) {
                if (m)
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_add(1, std::memory_order_relaxed);
                    auto peak = m->workspace_mtx_waiters_peak.load(std::memory_order_relaxed);
                    const auto now = m->workspace_mtx_waiters_now.load(std::memory_order_relaxed);
                    while (now > peak && !m->workspace_mtx_waiters_peak.compare_exchange_weak(
                                             peak, now, std::memory_order_relaxed)) {
                    }
                }
                const auto wait_t0 = std::chrono::steady_clock::now();
                shared_lock_.lock();
                const auto wait_ns =
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now() - wait_t0)
                                                   .count());
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_sub(1, std::memory_order_relaxed);
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_contended_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_wait_ns_total.fetch_add(wait_ns, std::memory_order_relaxed);
                    auto prev_max = m->workspace_mtx_wait_ns_max.load(std::memory_order_relaxed);
                    while (wait_ns > prev_max &&
                           !m->workspace_mtx_wait_ns_max.compare_exchange_weak(
                               prev_max, wait_ns, std::memory_order_relaxed)) {
                    }
                    m->workspace_closedloop_shared_mutex_contention_total.fetch_add(
                        1, std::memory_order_relaxed);
                    m->workspace_closedloop_shared_mutex_contention_ns_total.fetch_add(
                        wait_ns, std::memory_order_relaxed);
                }
            }
            if (m)
                m->workspace_mtx_optimistic_hit_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #6227: do NOT set force_lightweight_checkpoint_for_next_boundary_
            // here. heap_slot_quiet_for_next_boundary_ already skips heavy snapshots
            // and panic unparse; forcing lightweight would mutate workspace_flat_
            // under shared_lock, defeat heap_slot_only, and trigger full AST flush
            // (mark_all_defines_dirty + type_registry growth) on every hash-set!.
        } else {
            // GlobalExclusive: unique_lock(workspace_mtx_).
            // Issue #2040: try_lock first so uncontended path stays cheap.
            if (lock_.try_lock()) {
                if (m)
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_add(1, std::memory_order_relaxed);
                    auto peak = m->workspace_mtx_waiters_peak.load(std::memory_order_relaxed);
                    const auto now = m->workspace_mtx_waiters_now.load(std::memory_order_relaxed);
                    while (now > peak && !m->workspace_mtx_waiters_peak.compare_exchange_weak(
                                             peak, now, std::memory_order_relaxed)) {
                    }
                }
                const auto wait_t0 = std::chrono::steady_clock::now();
                lock_.lock();
                const auto wait_ns =
                    static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   std::chrono::steady_clock::now() - wait_t0)
                                                   .count());
                if (m) {
                    m->workspace_mtx_waiters_now.fetch_sub(1, std::memory_order_relaxed);
                    m->workspace_mtx_acquire_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_contended_total.fetch_add(1, std::memory_order_relaxed);
                    m->workspace_mtx_wait_ns_total.fetch_add(wait_ns, std::memory_order_relaxed);
                    auto prev_max = m->workspace_mtx_wait_ns_max.load(std::memory_order_relaxed);
                    while (wait_ns > prev_max &&
                           !m->workspace_mtx_wait_ns_max.compare_exchange_weak(
                               prev_max, wait_ns, std::memory_order_relaxed)) {
                    }
                    m->workspace_closedloop_shared_mutex_contention_total.fetch_add(
                        1, std::memory_order_relaxed);
                    m->workspace_closedloop_shared_mutex_contention_ns_total.fetch_add(
                        wait_ns, std::memory_order_relaxed);
                }
            }
            if (m)
                m->workspace_global_exclusive_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #5477: publish the structural change before the first
        // workspace write. A tree-walker body entered over the workspace
        // flat checks this epoch at every node visit and fails closed when
        // another executor owns the change.
        if (!t_heap_auto_guard_admit)
            ev_->note_workspace_mutation_begin();
        ev_->outermost_mutation_success_flag_.store(flag_, std::memory_order_release);
        ev_->bind_yield_hook_evaluator();
        // Issue #354: set the atomic flag so
        // Fiber::yield can detect "yield while
        // holding a mutation boundary". The
        // check is O(1) (atomic load) and the
        // flag is cleared by the Guard dtor
        // (the outermost one only).
        ev_->mutation_boundary_held_.store(true, std::memory_order_release);
        // Issue #2849: process-wide held count so cross-thread mailbox
        // push/fanout observes mid-mutation without TLS yield_hook bind.
        // Paired with aura_process_mutation_boundary_held_exit on outermost
        // dtor (held_.store false). Nested guards do not enter/exit the count.
        aura_process_mutation_boundary_held_enter();
        // Issue #2204: arm GcDeferReason::MutationHold on outermost enter
        // (after lock + held_). Nested guards do NOT arm (depth already
        // covers concurrent outer holds via process-wide depth). Soft
        // #1493 hold-µs GC frequency tune remains; this is the hard
        // should_defer_destructive_gc gate for STW.
        aura::gc_hooks::arm_mutation_hold_defer();
        // Issue #2184: publish fiber-local MutationSafetySnapshot mirrors
        // (held=true) so steal path never samples torn depth/held.
        // Use fiber.cpp helper — TLS null-check + member call co-located
        // (ubsan-smoke x86_64: bare g_current_fiber load in this module
        // was reported as "load of null pointer of type 'struct Fiber *'").
        aura::serve::publish_current_fiber_mutation_safety(
            Evaluator::active_mutation_stack_static().size(), /*held=*/true,
            defuse_version_at_enter_);
        // Issue #2956: outermost enter post-publish mirror canary
        // (held/depth/process-held). Nested Guards skip (is_active=0).
        // Soft: metric-only; production hard canary via steal hard mode.
        (void)aura_mutation_boundary_assert_mirrors_consistent(/*is_active=*/1,
                                                               /*expect_held=*/1,
                                                               /*check_process=*/1);
        // Issue #1252: coverage counter — every outermost Guard wrap.
        // Issue #1364: mutation × safepoint telemetry (benign race).
        if (m) {
            m->mutation_boundary_primitives_wrapped.fetch_add(1, std::memory_order_relaxed);
            if (aura::gc_hooks::in_gc_safepoint()) {
                m->mutation_in_safepoint_total.fetch_add(1, std::memory_order_relaxed);
                // Collision = mutation entry observed during active STW flag
                m->safepoint_collision_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Issue #2162: dirty-upward is cumulative — snapshot for boundary delta.
    // Issue #5476: read these only after the workspace lock is held. An
    // outermost Guard owns the unique (or region-shared) lock here, and a
    // nested Guard is under the same thread's outer hold, so another fiber's
    // set-code cannot swap workspace_flat_ mid-read. Pinning shared before
    // the unique acquire made the #4085 waiter block on the pin instead of
    // the boundary lock (and delayed the MutationHold its mail/GC checks
    // observe). The Guard's lock is the pin.
    dirty_upward_at_enter_ =
        ev_->workspace_flat_ ? ev_->workspace_flat_->mark_dirty_upward_call_count() : 0;
    // Issue #3637: macro-dirty marker counter snapshot (same cumulative
    // delta pattern; bumped once per newly-set kMacroExpansion column bit
    // by apply_macro_dirty_bits, #290).
    macro_expansion_dirty_at_enter_ =
        ev_->workspace_flat_ ? ev_->workspace_flat_->macro_expansion_dirty_total() : 0;
    if (fine_rollback_)
        ev_->request_fine_rollback_for_next_boundary();
    if (region_mode_) {
        prior_region_key_ = aura::core::fiber_ctx::active().mutation_region_key;
        aura::core::fiber_ctx::active().mutation_region_key = admitted_region_key_;
        region_key_saved_ = true;
    }
    ev_->enter_mutation_boundary();
    // Issue #2222: arm fiber-local LinearEnforce Strict hold for the
    // Guard lifetime so Soft process mode still early-detects incomplete
    // linear×provenance under Agent mutate (does not flip process-wide
    // Soft; multi-fiber safe). Nested Guards nest the depth.
    (void)aura::core::provenance::mutation_boundary_push_linear_enforce_strict();
    linear_enforce_strict_pushed_ = true;
    // Issue #241: capture panic checkpoint at the OUTERMOST
    // guard only (nested guards share the outer checkpoint).
    // save_panic_checkpoint() snapshots `current-source` so
    // the source can be restored if the mutation rolls back.
    // It returns false if there's no workspace / no source /
    // no (current-source) primitive — in those cases the
    // Guard just skips the checkpoint step.
    if (outermost) {
        const auto& heap_stk = Evaluator::active_mutation_stack_static();
        const bool heap_slot = !heap_stk.empty() && heap_stk.back().heap_slot_only;
        // Issue #4346: save_panic_checkpoint calls current-source :workspace,
        // which unparses every define. The slot write did not change source.
        if (!heap_slot)
            had_panic_checkpoint_ = ev_->save_panic_checkpoint();
        // Issue #813: Guard hot path uses explicit Result-style
        // control (success flag / checkpoint bool) — never throws.
        ev_->bump_guard_aura_result_path();
        if (had_panic_checkpoint_)
            ev_->bump_guard_panic_checkpoint_aura_result();
        // Issue #2727: stamp the durable per-Fiber evaluator_id so
        // the steal_safety transaction hard-AND (predicate (d) —
        // GC-defer arm state for the victim's evaluator) can address
        // the exact victim evaluator without indirection. Replaces
        // the prior mutation_stack_ptr() proxy. Set only on outermost
        // (nested guards inherit the outermost's id). Idempotent for
        // re-entry; zero cost on non-mutation fibers.
        if (aura::serve::g_current_fiber) {
            aura::serve::g_current_fiber->set_evaluator_id(static_cast<void*>(ev_));
            // Issue #3617: core-side TLS mirror — arena stamp sites key
            // per-eval slots on this identity without a serve dependency.
            aura::gc_hooks::set_current_eval_identity(static_cast<void*>(ev_));
        }
    }
    // Issue #3194: publish TLS so same-fiber inbody poll can force-release.
    if (is_outermost_ && !inert_)
        g_tls_outermost_guard = this;
}
// Issue #3118: production hold-budget cancel force-unlock + depth clear
// immediately after abort_restore_dual_topology. Steal/GC/densify see
// depth==0 && !held without waiting for Phase-1-4. Soft never calls this
// (cancel_forced_fail is production/hard-env only). Idempotent.
void Evaluator::MutationBoundaryGuard::force_release_hold_after_cancel_() noexcept {
    if (cancel_force_released_ || !ev_)
        return;
    // Issue #3384: TLS slot is SSOT only off-fiber (main-thread fallback). On-fiber,
    // TLS write is skipped — TLS would be the calling worker's, not the holder's
    // worker, after steal. Held flag (atomic) + MutationSafetySnapshot mirror carry
    // the cross-thread cancel visibility. Holding fiber's own dtor decrements the
    // fiber stack + (if off-fiber on its own worker) its TLS slot.
    if (aura::compiler::Evaluator::g_current_fiber_void == nullptr) {
        // Issue #3552: pass ctor-captured fiber_id so cancel-force-release
        // decrements the same slot the ctor incremented.
        if (int* ds = Evaluator::mutation_boundary_depth_slot(ev_, fiber_id_))
            *ds = 0;
    }
    ev_->mutation_boundary_held_.store(false, std::memory_order_release);
    aura_process_mutation_boundary_held_exit();
    {
        const auto owner_key = aura::compiler::mutation_hold_tls_owner_key();
        aura::compiler::mutation_hold_live_note_exit(owner_key);
        if (owner_key != 0) {
            aura::compiler::mutation_hold_clear_cancel(owner_key);
            // Issue #3620: drop the armed inbody window with the hold for
            // non-fiber owners — their key is stable across holds on that
            // thread, so a window left stamped would force-release the next
            // Guard the instant it enters. Fiber ids are unique per fiber;
            // the inbody poll's holder-mismatch branch retires those.
            if (mutation_hold_owner_is_non_fiber(owner_key))
                aura::compiler::mutation_hold_budget_note_cancel_consumed(owner_key);
        }
        aura::compiler::mutation_hold_tls_owner_key() = 0;
    }
    aura::gc_hooks::release_mutation_hold_defer();
    bool released_physical = false;
    if (region_mode_) {
        if (region_lock_.owns_lock()) {
            region_shard_occ_clear(region_shard_);
            region_lock_.unlock();
            ev_->workspace_region_holders_[region_shard_].fetch_sub(1, std::memory_order_relaxed);
        }
        if (shared_lock_.owns_lock()) {
            shared_lock_.unlock();
            released_physical = true;
        }
    } else if (heap_slot_mode_) {
        if (shared_lock_.owns_lock()) {
            shared_lock_.unlock();
            released_physical = true;
        }
    } else if (lock_.owns_lock()) {
        lock_.unlock();
        released_physical = true;
    }
    // Issue #5472: the peer that takes the freed workspace must not wait
    // for a mutation lock this body no longer uses.
    mutate_lock_.release();
    // Issue #4407: C-ABI lock_workspace_shared/unique under this Guard only
    // bumps workspace_lock_adopt_depth_tls and lock_order. The unlock above
    // freed workspace_mtx_; those layers must drop on this thread or
    // is_held(Workspace) stays true while a peer lock()s the mutex. A
    // foreign fiber never reaches this helper (same-fiber gate).
    if (released_physical) {
        // #4407: drain workspace_lock_adopt_depth_tls layers and reset adopt counts.
        Evaluator::drain_workspace_adopt_layers_tls();
    }
    aura::compiler::lock_order::on_release(aura::compiler::lock_order::Level::Workspace);
    cancel_force_released_ = true;
}
// Issue #3254: same-fiber inbody consume of a runtime-injected cooperative
// edge. Dual-restore (abort path, same as panic/abort) then unlock + depth 0
// so densify×steal cannot observe half-topology after the lock drops.
// Idempotent with dtor via inbody_force_exited_ / cancel_force_released_.
Evaluator::MutationBoundaryGuard*
Evaluator::MutationBoundaryGuard::this_fiber_outermost() noexcept {
    return g_tls_outermost_guard;
}
void Evaluator::MutationBoundaryGuard::force_release_hold_budget_inbody() noexcept {
    mark_failed(); // Issue #3268: exchange-false via atomic_ref
    if (ev_ && !inbody_force_exited_) {
        ev_->exit_mutation_boundary(false);
        inbody_force_exited_ = true;
    }
    force_release_hold_after_cancel_();
}
extern "C" int aura_mutation_hold_poll_host_thread() noexcept {
    using namespace aura::compiler;
    if (!mutation_hold_budget_reject_enabled())
        return 0;
    const auto key = mutation_hold_tls_owner_key();
    if (!mutation_hold_cancel_targets(key))
        return 0;
    auto* g = Evaluator::MutationBoundaryGuard::this_fiber_outermost();
    if (g == nullptr)
        return 0;
    mutation_hold_clear_cancel(key);
    mutation_hold_set_fail_reason("AdmissionRejected: mutation-hold-budget");
    g->force_release_hold_budget_inbody();
    g_mutation_hold_budget_forced_unlock_total.fetch_add(1, std::memory_order_relaxed);
    g_mutation_hold_budget_forced_fail_closed_total.fetch_add(1, std::memory_order_relaxed);
    return 1;
}
extern "C" int aura_mutation_hold_release_before_block() noexcept {
    auto* g = aura::compiler::Evaluator::MutationBoundaryGuard::this_fiber_outermost();
    if (g == nullptr)
        return 0;
    // A network or channel wait must not keep workspace_mtx_ or the
    // hold-budget probe. The in-flight mutation fail-closes; the wait
    // itself proceeds without the lock (the body must not keep writing
    // the workspace after this returns).
    aura::compiler::mutation_hold_set_fail_reason("blocking-io-released-hold");
    g->force_release_hold_budget_inbody();
    return 1;
}
// Issue #3194 / #3222: same-fiber inbody-window force-release. Reuses
// #3118 force_release_hold_after_cancel_ (unlock + depth 0). Cross-fiber
// only re-arms pending-cancel (AC2 — unique_lock is not unlocked from
// another thread). Issue #3826: edge-free holders under multi-worker
// latch are gated by Ready residual sticky + join Reclaimed (peer poll
// in fiber.cpp) — this foreign arm must never unlock. Soft /
// !reject_enabled: no-op. Counters: reuse forced_unlock_total +
// forced_fail_closed_total (AC4). One-shot: do not re-count if the Guard
// already force-released.
extern "C" void aura_evaluator_force_release_outermost_holder(std::uint64_t fiber_id) noexcept {
    using namespace aura::compiler;
    if (!mutation_hold_budget_reject_enabled())
        return;
    auto* cur = aura::serve::g_current_fiber;
    const bool same = cur != nullptr && cur->id() == fiber_id;
    if (!same) {
        // Issue #3826: foreign — re-arm cancel only (never unlock).
        if (fiber_id != 0)
            (void)aura_fiber_request_hold_budget_cancel(fiber_id);
        return;
    }
    if (auto* g = g_tls_outermost_guard) {
        bool newly = false;
        if (auto* ev = Evaluator::get_query_evaluator())
            newly = ev->mutation_boundary_held();
        g->force_release_hold_budget_inbody();
        if (newly) {
            g_mutation_hold_budget_forced_unlock_total.fetch_add(1, std::memory_order_relaxed);
            g_mutation_hold_budget_forced_fail_closed_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (auto* ev = Evaluator::get_query_evaluator())
        ev->mark_outermost_mutation_failed();
}
// Issue #3222: sketch-named alias. Poll in fiber.cpp cannot spell
// "unlock" (#3160 AC12 source-cite); check_gc_safepoint polls the
// inbody window on the holder so this path runs same-fiber.
extern "C" void aura_evaluator_force_unlock_outermost_holder(std::uint64_t fiber_id) noexcept {
    aura_evaluator_force_release_outermost_holder(fiber_id);
}
// ── destructor ───────────────────────────────────────────────────────────
// Issue #5243: extracted outermost pre-persist gates from the Guard
// destructor (linear/drain, post-mutate typecheck, occurrence SDO,
// proof-before-persist). Bodies moved verbatim; success is passed by
// reference because a deny flips it for the existing abort SSOT.
// Issue #3614: linear deny + pending_full_solve drain gate BEFORE the
// outermost persist helper freezes authority.
bool Evaluator::MutationBoundaryGuard::dtor_outermost_pre_persist_gates(
    bool& success, bool linear_ops_present_local, std::uint64_t nodes_changed_local) {
    const bool outermost = is_outermost_;
    bool linear_pre_exit_enforced = false;
    if (outermost && success &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        const auto lin = ev_->enforce_linear_boundary_consistency(
            Evaluator::kLinearGcRootAuditTypedMutate, /*mark_all_linear=*/false);
        linear_pre_exit_enforced = true;
        // Pre-persist drain (#3190 face hoisted ahead of the persist
        // write): non-SOLVED pending_full_solve must deny BEFORE
        // maybe_persist_occurrence_snapshot freezes the snapshot. The
        // in-helper drain stays as belt-and-suspenders for residuals
        // that latch after this gate.
        bool drain_pre_persist_ok = true;
        if (auto* pre_gate_tc =
                static_cast<aura::compiler::TypeChecker*>(ev_->commit_type_checker_handle())) {
            std::vector<aura::compiler::Constraint> pre_gate_unresolved;
            drain_pre_persist_ok =
                pre_gate_tc->constraint_system().drain_pending_full_solve_before_commit(
                    &pre_gate_unresolved) == aura::compiler::SolveResult::SOLVED;
        }
        const bool density_gate =
            aura::compiler::castop_density::consume_density_gate_reject_pending();
        const bool delta_scope_clean =
            aura::compiler::typed_audit::g_delta_scope_proof_clean.load();
        if (!lin.all_safe || ev_->linear_synth_hard_fail_pending() ||
            (!drain_pre_persist_ok && !delta_scope_clean) || density_gate) {
            // Issue #4403: first match. Un-stamp stays before the exit stamp.
            const char* gate_op = "density-streak";
            if (!lin.all_safe || ev_->linear_synth_hard_fail_pending())
                gate_op = "linear-boundary";
            else if (!drain_pre_persist_ok)
                gate_op = "pending-full-solve";
            typed_audit::note_boundary_deny_op(gate_op);
            typed_audit::clear_type_linear_commit_proof_on_abort();
            typed_audit::publish_type_linear_proof_outcome(
                typed_audit::kTypeLinearProofOutcomeReject);
            aura_clear_occurrence_persist_buffer(ev_);
            ev_->clear_type_export_authority();
            ev_->clear_expected_occurrence_snapshot_fp();
            success = false;
            success_flag_store(flag_, false);
        }
    }
    // Issue #3658: Production/Full outermost success structural mutate
    // must complete this-boundary type dirty txn + mirror BEFORE persist
    // and before exit_mutation_boundary IR cascade / invalidate_function
    // drain. Complementary to #3655 (persist SDO vs type∪IR cone).
    // rebind/set-body already ran infer_flat_partial_with_dirty_txn
    // (type_dirty_txn_this_boundary_). replace-subtree / lockless /
    // move-node do not. Phase-5 densify is not a type txn. Vacuous
    // (no dirty/log) skips extra mirror. Soft/Off: no extra typecheck.
    // lockless helpers must not infer; this outermost dtor runs once.
    if (outermost && success &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) &&
        !ev_->type_dirty_txn_this_boundary()) {
        bool mutated = ev_->txn_dirty();
        if (ev_->workspace_flat_) {
            mutated = mutated ||
                      ev_->workspace_flat_->mark_dirty_upward_call_count() > dirty_upward_at_enter_;
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty()) {
                const auto enter_log = stk.back().mutation_log_size;
                mutated = mutated || ev_->workspace_flat_->mutation_log_size() > enter_log;
            }
        }
        if (mutated) {
            if (!ev_->run_post_mutate_typecheck_no_lock() || !ev_->last_type_solve_solved()) {
                typed_audit::note_boundary_deny_op("post-mutate-typecheck");
                typed_audit::clear_type_linear_commit_proof_on_abort();
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeReject);
                aura_clear_occurrence_persist_buffer(ev_);
                ev_->clear_type_export_authority();
                ev_->clear_expected_occurrence_snapshot_fp();
                success = false;
                success_flag_store(flag_, false);
            }
        }
    }
    // Issue #3655: Production/Full persist must have this-boundary SDO
    // (SOLVED infer or composite stage). rebind/set-body already ran
    // run_post_mutate_typecheck + stage_expected. replace-subtree /
    // tweak-literal / lockless eval_flat_apply_* do not — without this
    // gate, expected_fp==0 && live==0 freezes an empty snapshot as
    // Occurrence authority. Vacuous (no dirty/log delta) skips extra
    // SDO. Soft/Off: no extra typecheck. lockless helpers must not
    // infer (deadlock); this outermost dtor runs once under the lock.
    if (outermost && success &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) &&
        !ev_->occurrence_fp_staged()) {
        bool mutated = ev_->txn_dirty();
        if (ev_->workspace_flat_) {
            mutated = mutated ||
                      ev_->workspace_flat_->mark_dirty_upward_call_count() > dirty_upward_at_enter_;
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty()) {
                const auto enter_log = stk.back().mutation_log_size;
                mutated = mutated || ev_->workspace_flat_->mutation_log_size() > enter_log;
            }
        }
        if (mutated) {
            if (!ev_->run_post_mutate_typecheck_no_lock() || !ev_->last_type_solve_solved()) {
                typed_audit::note_boundary_deny_op("occurrence-sdo");
                typed_audit::clear_type_linear_commit_proof_on_abort();
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeReject);
                aura_clear_occurrence_persist_buffer(ev_);
                ev_->clear_type_export_authority();
                ev_->clear_expected_occurrence_snapshot_fp();
                success = false;
                success_flag_store(flag_, false);
            }
        }
    }
    // Issue #3653: Production/Full outermost — this-boundary type +
    // invariant proof BEFORE persist freeze (#3614/#3517 residual —
    // order, not a missing restore). #3614 already hoisted linear +
    // drain; #3517 can flip Guard success after Full deny, but the
    // persist helper had already published a Stamped green face for
    // one beat (steal / query:type / IR). Check-only: composite_txn_commit
    // / boundary_solve_proof_gate / finish_mutate_hard_gate /
    // run_typed_mutation_invariant_audit return false without restore.
    // Vacuous (no dirty/log) does not force finish_mutate_hard_gate's
    // no-CS resync deny — that would abort happy Guards exit currently
    // accepts. Vacuous still runs the invariant suite so ADT / type
    // inject deny before freeze. Deny reuses the #3472 un-stamp set
    // and flips success into the existing abort_restore SSOT. Soft/Off:
    // this block does not run (persist helper stays zero-cost; no extra
    // audit walk). Happy path may re-audit in exit_mutation_boundary.
    if (outermost && success &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        bool mutated = ev_->txn_dirty();
        if (ev_->workspace_flat_) {
            mutated = mutated ||
                      ev_->workspace_flat_->mark_dirty_upward_call_count() > dirty_upward_at_enter_;
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty()) {
                const auto enter_log = stk.back().mutation_log_size;
                mutated = mutated || ev_->workspace_flat_->mutation_log_size() > enter_log;
            }
        }
        bool audit_ok = true;
        bool proof_trunc = false;
        bool proof_force = false;
        const bool batch_active =
            ev_->workspace_flat_ && ev_->workspace_flat_->atomic_batch_active();
        typed_audit::InvariantAuditResult inv{};
        // Issue #4402: epoch pair is the Mutation epoch. mid_audit stays
        // the session audit mid (mutation_id only).
        const auto mut_epoch = ::aura::core::current_mutation_epoch();
        // Issue #3778: join SSOT (cp.audit_mid / session / join_audit_and_se_mid)
        // — never stamp defuse_version_ as the Typed/SE/Occurrence mid.
        std::uint64_t mid_audit = 0;
        {
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty() && stk.back().audit_mid != 0)
                mid_audit = stk.back().audit_mid;
            else if (session_mid_at_enter_ != 0)
                mid_audit = session_mid_at_enter_;
            else
                mid_audit = typed_audit::join_audit_and_se_mid(0);
        }
        // Issue #4685: keep the audit verdict, not just adt_ok. A vacuous
        // outermost (no dirty/log, no atomic batch) still freezes the
        // Occurrence snapshot + may grant query:type; a false provenance
        // (reflect) or type invariant must deny before that persist. The
        // empty workspace stays successful: post_mutation_reflect_validate
        // reports false for !ws/size==0, which is vacuous, not a failure.
        // Linear !all_safe is already denied by the #3614 gate above
        // (enforce_linear_boundary_consistency) — no extra sweep here.
        const bool inv_ok = ev_->run_typed_mutation_invariant_audit(
            mid_audit, "outermost-pre-persist", 0, mut_epoch, mut_epoch,
            /*composite_mode=*/false, &inv);
        const bool live_ws = ev_->workspace_flat_ && ev_->workspace_flat_->size() > 0;
        if (!inv.adt_ok || (!mutated && !batch_active && live_ws && !inv_ok))
            audit_ok = false;
        if (batch_active) {
            typed_audit::CompositeTxnCommitResult ccr{};
            audit_ok = ev_->composite_txn_commit(mid_audit, "outermost-pre-persist", 0, mut_epoch,
                                                 mut_epoch,
                                                 /*nested=*/false, /*batch_active=*/true, &ccr) &&
                       audit_ok;
        } else if (mutated) {
            bool proof_ok = true;
            if (aura::compiler::typed_audit::g_delta_scope_proof_clean.load()) {
                // Issue #5321: delta infer already SOLVED under the scoped
                // diagnostic face; do not re-solve the unscoped mark set.
            } else {
                proof_ok = ev_->boundary_solve_proof_gate(
                    /*hard_gate=*/true, linear_ops_present_local, nodes_changed_local, &proof_trunc,
                    &proof_force);
            }
            audit_ok = audit_ok && proof_ok && !proof_force;
            if (audit_ok) {
                audit_ok = ev_->finish_mutate_hard_gate(
                    nodes_changed_local, linear_ops_present_local, "outermost-pre-persist");
            }
        }
        if (!audit_ok) {
            typed_audit::clear_type_linear_commit_proof_on_abort();
            typed_audit::publish_type_linear_proof_outcome(
                typed_audit::kTypeLinearProofOutcomeReject);
            aura_clear_occurrence_persist_buffer(ev_);
            ev_->clear_type_export_authority();
            ev_->clear_expected_occurrence_snapshot_fp();
            success = false;
            success_flag_store(flag_, false);
        }
    }
    return linear_pre_exit_enforced;
}
// Issue #5243: extracted outermost Occurrence persist arm from the
// Guard destructor. Body moved verbatim; success is passed by
// reference because a persist reject flips it for the abort SSOT.
void Evaluator::MutationBoundaryGuard::persist_occurrence_on_success(bool& success) {
    const bool outermost = is_outermost_;
    if (outermost && success) {
        // Issue #3778: Occurrence persist mid == Typed/SE/grant/WAL join mid.
        // Production/Full mid==0 refuse — never invent defuse_version_ as a
        // phantom join key. Soft/Off: prefer join mid; else defuse observe.
        std::uint64_t mid = 0;
        {
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty() && stk.back().audit_mid != 0)
                mid = stk.back().audit_mid;
            else if (session_mid_at_enter_ != 0)
                mid = session_mid_at_enter_;
            else
                mid = typed_audit::join_audit_and_se_mid(0);
        }
        const bool hard_b = typed_audit::production_defaults_active() ||
                            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
        if (hard_b && mid == 0) {
            // Issue #3778 / #3472: production mid==0 refuse applies when an
            // Occurrence identity is actually required (mutated / staged).
            // Vacuous empty MutationBoundaryGuard must not invent defuse
            // OR abort — skip persist, keep success (happy AC3).
            bool need_occurrence_mid = ev_->txn_dirty() || ev_->occurrence_fp_staged();
            if (ev_->workspace_flat_) {
                auto& stk = ev_->active_mutation_stack();
                const auto enter_log = (!stk.empty()) ? stk.back().mutation_log_size : 0ull;
                need_occurrence_mid =
                    need_occurrence_mid || ev_->workspace_flat_->mutation_log_size() > enter_log ||
                    ev_->workspace_flat_->mark_dirty_upward_call_count() > dirty_upward_at_enter_;
            }
            if (need_occurrence_mid) {
                typed_audit::clear_type_linear_commit_proof_on_abort();
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeReject);
                aura_clear_occurrence_persist_buffer(ev_);
                ev_->clear_type_export_authority();
                ev_->clear_expected_occurrence_snapshot_fp();
                success = false;
                success_flag_store(flag_, false);
            }
            // else vacuous: no persist, success stays true
        } else {
            // Issue #3780: production fail-closed + force_wal — structural
            // mutation WAL must land BEFORE Occurrence persist. #3734
            // post-commit overflow alone is not crash-durable (cap 256,
            // process-local). On miss: overflow still stamps
            // mutation_wal_append_miss, then flip success into the
            // existing !success abort_restore SSOT (no Occurrence commit).
            // Soft / WAL-off: skip (fail-open; late emit in exit path).
            // #3639 require_effect body deny is unchanged.
            if (::aura::core::wal_slo::wal_append_fail_closed_active() &&
                ::aura::core::audit_wal::g_mutation_audit_wal().is_enabled()) {
                std::uint32_t nodes_changed_wal = 0;
                std::uint32_t epoch_delta_wal = 0;
                std::string_view audit_op_wal = "structural";
                ast::NodeId audit_target_wal = ast::NULL_NODE;
                if (ev_->workspace_flat_) {
                    auto& stk = ev_->active_mutation_stack();
                    const auto enter_log = (!stk.empty()) ? stk.back().mutation_log_size : 0ull;
                    const auto post_size = ev_->workspace_flat_->all_mutations().size();
                    if (post_size > enter_log)
                        nodes_changed_wal = static_cast<std::uint32_t>(post_size - enter_log);
                    const auto& log = ev_->workspace_flat_->all_mutations();
                    if (post_size > enter_log && post_size <= log.size()) {
                        const auto& rec = log[post_size - 1];
                        audit_op_wal = rec.operator_name;
                        audit_target_wal = rec.target_node;
                    }
                }
                if (!ev_->emit_mutation_audit(nodes_changed_wal, epoch_delta_wal, audit_op_wal,
                                              audit_target_wal)) {
                    typed_audit::clear_type_linear_commit_proof_on_abort();
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeReject);
                    aura_clear_occurrence_persist_buffer(ev_);
                    ev_->clear_type_export_authority();
                    ev_->clear_expected_occurrence_snapshot_fp();
                    success = false;
                    success_flag_store(flag_, false);
                    g_tls_mutation_audit_wal_precommitted = false;
                } else {
                    g_tls_mutation_audit_wal_precommitted = true;
                }
            }
            if (success) {
                if (!hard_b && mid == 0)
                    mid = ev_->defuse_version_.load(std::memory_order_relaxed);
                aura_outermost_success_persist_occurrence(ev_, mid);
                // Issue #3512: staging is one-shot for this outermost persist.
                ev_->clear_expected_occurrence_snapshot_fp();
                // Issue #3984: inject after persist helper so #3472 belt can
                // fire without the #3614 pre-gate seeing the latch (test).
                if (typed_audit::g_inject_linear_synth_after_persist_for_test.exchange(
                        0, std::memory_order_acq_rel) != 0)
                    ev_->note_linear_synth_hard_fail_pending();
                if (typed_audit::consume_outermost_persist_reject_needs_restore()) {
                    typed_audit::note_boundary_deny_op("persist-reject");
                    typed_audit::drop_deferred_outermost_green_proof();
                    success = false;
                    success_flag_store(flag_, false);
                }
            }
            // else: #3780 miss already un-stamped; skip Occurrence persist
        }
    }
}
Evaluator::MutationBoundaryGuard::~MutationBoundaryGuard() {
    // One pre-cascade audit per boundary exit (cascade marks + BFS drain).
    struct BoundaryPrepBatch : ::aura::core::NoCopy {
        const std::function<void(bool)>* fn = nullptr;
        ~BoundaryPrepBatch() {
            if (fn && *fn)
                (*fn)(false);
        }
    } boundary_prep_batch;
    if (ev_ && !inert_ && ev_->boundary_prep_batch_fn_) {
        boundary_prep_batch.fn = &ev_->boundary_prep_batch_fn_;
        ev_->boundary_prep_batch_fn_(true);
    }
    // Issue #5275: gate provenance is per boundary. A new outermost boundary
    // must not let the mutate:* wrapper read the gate name of an earlier,
    // already-finished boundary when THIS one refuses for its own reason.
    if (is_outermost_)
        typed_audit::clear_last_boundary_deny_op();
    if (g_tls_outermost_guard == this)
        g_tls_outermost_guard = nullptr;
    if (!ev_ || inert_) {
        // Issue #2222: if somehow pushed without full enter, still pop.
        if (linear_enforce_strict_pushed_) {
            aura::core::provenance::mutation_boundary_pop_linear_enforce_strict();
            linear_enforce_strict_pushed_ = false;
        }
        // Issue #3723 belt: if a mid was published before inert (race /
        // old publish-then-inert order), still revoke + clear so grants
        // cannot survive the inert dtor.
        if (inert_ && ev_ && session_mid_at_enter_ != 0) {
            using ::aura::core::capability::g_capability_registry;
            auto& reg = g_capability_registry();
            auto& met = ::aura::core::capability::g_capability_effect_metrics();
            const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
            const bool production =
                mode == ::aura::core::capability::EffectSandboxMode::Restricted ||
                mode == ::aura::core::capability::EffectSandboxMode::Strict;
            if (production ||
                met.capability_live_session_grants.load(std::memory_order_relaxed) != 0) {
                std::scoped_lock<std::mutex> lock(reg.mtx);
                // Issue #3799 / Issue #3241: prefer enter-captured fiber_id_ so
                // TLS-cleared dtor under Restricted+MT never mid-only sweeps
                // peer outermost grants. Fall back to live current id;
                // registry fail-closes if still 0 under hard_fiber.
                std::uint32_t fid = static_cast<std::uint32_t>(fiber_id_);
                if (fid == 0)
                    fid = static_cast<std::uint32_t>(aura_fiber_current_id());
                (void)reg.revoke_session_grants_for_mid_locked(session_mid_at_enter_,
                                                               "session-mid-exit", fid);
            }
            aura::serve::clear_current_fiber_session_mid();
            if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
                session_mid_at_enter_) {
                aura::compiler::g_mutation_hold_live_session_mid.store(0,
                                                                       std::memory_order_release);
            }
            // Issue #4278: write-side string caps do not bump
            // capability_live_session_grants, so the production/live
            // short-circuit above must not skip them. Registry lock is
            // not held.
            ev_->retire_session_string_caps(session_mid_at_enter_);
            session_mid_at_enter_ = 0;
        }
        if (region_key_saved_) {
            aura::core::fiber_ctx::active().mutation_region_key = prior_region_key_;
            region_key_saved_ = false;
        }
        return; // Issue #1590: quota soft-reject never entered a boundary
                // Issue #3743: never-entered inert does not restamp (no gen bump).
    }
    // Issue #4302: remember this evaluator's action mid, including 0,
    // before exit clears the fiber session mid and the boundary TLS note.
    // Nested guards are not outermost. Moved-from guards have ev_ == nullptr.
    if (is_outermost_ && ev_)
        ev_->note_last_completed_audit_mid(session_mid_at_enter_);
    // Issue #1897 / #1818 class: auto-flip success_flag when an
    // exception is unwinding through the Guard and the caller did
    // not mark_failed / set flag=false. Without this, dtor would
    // commit_panic_checkpoint on a partially-mutated workspace.
    if (std::uncaught_exceptions() > uncaught_at_enter_ && success_flag_exchange_false(flag_)) {
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
            m->mutation_guard_uncaught_auto_rollback_total.fetch_add(1, std::memory_order_relaxed);
            m->mutation_guard_exception_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #2726 / Issue #2932 / Issue #2999: outermost hold-budget
    // cancel poll. Issue #2932 arms cancel + force-safepoint so a
    // still-in-body loop can hit check_gc_safepoint and
    // mark_outermost_mutation_failed. Phase-5 still runs the
    // forced-failure residual closed-loop (#2846) because success=false.
    // #2999 is the *exit* half: once this dtor runs with cancel armed,
    // it cannot commit success — even if check_gc_safepoint never ran
    // in this body. Remaining in-body window (body that never exits)
    // still relies on #2932 force-safepoint to enter dtor. Issue #3071
    // bounds that window: scheduler idle poll re-arms force-safepoint
    // (no preemptive unlock while the body is still running).
    //
    // AC3 — only outermost Guards observe/clear the flag. Nested
    // guards fall through; is_outermost_ is ctor-captured (#2120).
    // AC2 — Soft / sandbox=off: peek + soft-observe only; no consume,
    // no forced fail. Production / hard-env: consume + fail-closed.
    // Issue #3035: P0 force-unlock + dual-topology restore on hold-budget
    // cancel for a non-yield body. #2932/#2999 consume the cancel flag at
    // safepoint/dtor edges, but a body that never polls the flag can keep
    // workspace_mtx_ + per-fiber depth slot held indefinitely (steal/GC
    // residual starve; densify×steal can observe half-topology). #3035
    // closes the remaining window: consuming a pending cancel under
    // production / hard-env forces the boundary fail-closed (success=false
    // EVEN when the Guard carries no success flag — flag_==nullptr used to
    // fall through to success=true and skip abort_restore_dual_topology).
    // exit_mutation_boundary(false) then runs abort_restore_dual_topology +
    // dual canary (same path as panic/abort) and the Phase-5 pipeline
    // force-releases workspace_mtx_ + clears the fiber depth slot + closes
    // residual defer. Soft / sandbox=off: peek + soft_observe only (no
    // consume, no force — existing #2701 AC2). Zero cost on happy path
    // (cancel flag unset: one peek inside consume_hold_budget_cancel CAS).
    bool cancel_forced_fail = false;
    if (is_outermost_) {
        if (auto* f = aura::serve::g_current_fiber) {
            if (mutation_hold_budget_reject_enabled()) {
                if (f->consume_hold_budget_cancel()) {
                    g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_consumed_total
                        .fetch_add(1, std::memory_order_relaxed);
                    g_mutation_hold_budget_forced_fail_closed_dtor_consume_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // #3035: consumed cancel → forced unlock + dual restore.
                    // consume only fires under reject_enabled (production or
                    // hard env), so this is the production force path.
                    cancel_forced_fail = true;
                    g_mutation_hold_budget_forced_unlock_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                    // Issue #3118: consume is production/hard-env only.
                    // After exit_mutation_boundary(false) restores
                    // topology, force-release lock + depth immediately.
                    // Issue #3268: single exchange so a shared flag cannot
                    // stay true for another fiber after we fail-close.
                    if (success_flag_exchange_false(flag_)) {
                        g_mutation_hold_budget_forced_fail_closed_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            } else if (f->peek_hold_budget_cancel()) {
                g_mutation_hold_budget_soft_observe_total.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (mutation_hold_budget_reject_enabled()) {
            // Issue #5274: host and CLI thread-fibers have no g_current_fiber,
            // so the scheduler cancel flag was never consumed and the hold
            // stayed until the body happened to return. The owner-key token
            // is the same signal. Keep the specific reason for the wrapper
            // (#5275 must not read this as a bare topology restore).
            const auto key = aura::compiler::mutation_hold_tls_owner_key();
            if (aura::compiler::mutation_hold_cancel_targets(key)) {
                aura::compiler::mutation_hold_clear_cancel(key);
                aura::compiler::mutation_hold_set_fail_reason(
                    "AdmissionRejected: mutation-hold-budget");
                cancel_forced_fail = true;
                g_mutation_hold_budget_forced_fail_closed_dtor_consume_total.fetch_add(
                    1, std::memory_order_relaxed);
                g_mutation_hold_budget_forced_unlock_total.fetch_add(1, std::memory_order_relaxed);
                if (success_flag_exchange_false(flag_)) {
                    g_mutation_hold_budget_forced_fail_closed_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
    }
    // Issue #3637: MacroIntroduced marker-delta backstop — one net at the
    // outermost boundary covering prim paths, lockless helpers (#3213),
    // and future prims the four enumerated pre-gate mechanisms might miss.
    // Field source hoisted from the eval_flat apply site: the #1611
    // MutationReflectHealth validator decides (existing error string — AC3;
    // no new query keys, no mid-metrics counter inserts). The delta is a
    // single cumulative-counter read per edge (AC2 quiet path: no O(n)
    // scan, zero extra atomics when no macro subtree was dirtied).
    bool macro_hygiene_forced_fail = false;
    if (is_outermost_ && !cancel_forced_fail && ev_ && ev_->workspace_flat_ &&
        success_flag_load(flag_)) {
        const auto macro_exit = ev_->workspace_flat_->macro_expansion_dirty_total();
        const auto macro_delta = macro_exit - macro_expansion_dirty_at_enter_;
        if (macro_delta != 0) {
            aura::reflect::MutationReflectHealth reflect_health;
            reflect_health.enforce_macro_hygiene_reject = true;
            // Issue #4035: OR per-call MSE-validated allow latch so production
            // :allow-macro? #t is not force-rolled by a global-flag-only net.
            reflect_health.allow_macro_evolution =
                ev_->get_allow_macro_mutate() || ev_->boundary_macro_allow_latched();
            reflect_health.dirty_macro_nodes = macro_delta;
            std::string backstop_err;
            const bool net_reject =
                !aura::reflect::validate_mutation_reflect_health(reflect_health, &backstop_err);
            if (net_reject) {
                // Counter = "net fired" (violation observed), not merely
                // delta>0 — a recorded allow keeps the net quiet (AC4).
                if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                    m->mutation_boundary_macro_hygiene_backstop_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
                // Issue #3637: hard = production defaults only. AuditStrategy::Full
                // is a test/audit regime — unit tests that restamp macro columns
                // under Full get the observe counter, not forced rollbacks.
                const bool hard = typed_audit::production_defaults_active();
                if (hard) {
                    // Production: do not commit unauthorized macro-introduced
                    // schema evolution — fail the boundary (same reject shape
                    // as the region-type-commit gate). The #3542 recorded allow
                    // (capability-fenced) is the only in-window pass (AC4:
                    // the net never widens authorization).
                    macro_hygiene_forced_fail = true;
                    // #3268: single exchange so the caller observes the forced
                    // fail (same caller-flag protocol as the #3035 cancel path).
                    success_flag_exchange_false(flag_);
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                        m->hygiene_violation_prevented_on_boundary_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
            // Soft / Off: observe only — success unchanged (AC2).
        }
    }
    // Issue #4035: end of MutationBoundary window — clear the per-call
    // allow latch (RAII). Nested guards skip; only outermost owns the net.
    if (is_outermost_ && ev_)
        ev_->clear_boundary_macro_allow_latch();
    bool success =
        (cancel_forced_fail || macro_hygiene_forced_fail) ? false : success_flag_load(flag_);
    // Issue #3423: nested Guard fail must flip the outermost success
    // flag. add_mutate now holds the outermost Guard; a body that
    // sets its nested ok=false still has to abort-restore via the
    // wrapper dtor (sole restore path). Soft / Off: no extra store
    // (#3082 AC5 — nested fail stays in-flight, outer may still commit).
    if (!is_outermost_ && !success && ev_ &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full))
        ev_->mark_outermost_mutation_failed();
    // Issue #2944: outermost MutationBoundary exit revokes mutation-session
    // grants bound to session_mid_at_enter_ (success or fail). Nested
    // guards skip (session_mid_at_enter_==0). Zero cost when no live
    // session grants (capability_live_session_grants==0 early-out, AC3).
    if (is_outermost_ && session_mid_at_enter_ != 0) {
        using ::aura::core::capability::g_capability_registry;
        // Issue #3209: revoke + clear mid under one lock so steal cannot
        // sample a published mid after grants are already gone (or skip
        // revoke because mid already 0). Steal/abort that already ran is
        // a commutative no-op (AC3 / #3048). Soft live==0 still takes
        // the public wrapper's short-circuit.
        auto& reg = g_capability_registry();
        auto& met = ::aura::core::capability::g_capability_effect_metrics();
        const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
        const bool production = mode == ::aura::core::capability::EffectSandboxMode::Restricted ||
                                mode == ::aura::core::capability::EffectSandboxMode::Strict;
        if (production || met.capability_live_session_grants.load(std::memory_order_relaxed) != 0) {
            std::scoped_lock<std::mutex> lock(reg.mtx);
            // Issue #3799 / Issue #3241: (mid, fiber) so a peer outermost sharing
            // epoch mid is not collateral. Prefer enter-captured fiber_id_
            // (TLS may already be clear at dtor). fiber=0 under Soft /
            // soft-share Restricted stays legacy mid-only; Restricted+MT
            // fail-closes in the registry (no silent peer sweep).
            std::uint32_t fid = static_cast<std::uint32_t>(fiber_id_);
            if (fid == 0)
                fid = static_cast<std::uint32_t>(aura_fiber_current_id());
            (void)reg.revoke_session_grants_for_mid_locked(session_mid_at_enter_,
                                                           "session-mid-exit", fid);
            aura::serve::clear_current_fiber_session_mid();
            if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
                session_mid_at_enter_) {
                aura::compiler::g_mutation_hold_live_session_mid.store(0,
                                                                       std::memory_order_release);
            }
        } else {
            aura::serve::clear_current_fiber_session_mid();
            if (aura::compiler::g_mutation_hold_live_session_mid.load(std::memory_order_acquire) ==
                session_mid_at_enter_) {
                aura::compiler::g_mutation_hold_live_session_mid.store(0,
                                                                       std::memory_order_release);
            }
        }
        // Issue #4278: retire write-side SECURITY_EXEMPT strings bound to
        // this session mid after the registry lock drops. Soft/Off never
        // records, so an empty table is a no-op. Abort that already
        // retired the same mid is idempotent.
        if (ev_)
            ev_->retire_session_string_caps(session_mid_at_enter_);
    }
    // Issue #2847: region type/occurrence commit bind. When this Guard
    // admitted a non-zero cone/ImpactScope mask, any OccurrenceGoal
    // predicate node outside that mask is type-cross-talk. Soft: observe
    // only. production / Full: reject commit (success=false). mask==0 /
    // GlobalExclusive: zero extra cost (region_type_commit_ok short-circuit).
    if (is_outermost_ && success && admitted_cone_mask_ != 0) {
        std::uint64_t touched = 0;
        bool over_cap = false;
        if (void* h = ev_->commit_type_checker_handle()) {
            auto* tc = static_cast<TypeChecker*>(h);
            const auto& goals = tc->constraint_system().occurrence_goals_for_test();
            // Bound walk (soft-cone discipline — same cap as #2842 fingerprint).
            constexpr std::size_t kMaxGoals = 256;
            // Issue #4105: production/Full must not treat the 256 prefix as
            // the whole cone. A later goal outside the mask would commit.
            // Soft keeps the capped observe walk.
            const bool hard_face = typed_audit::production_defaults_active() ||
                                   typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
            if (hard_face && goals.size() > kMaxGoals) {
                over_cap = true;
            } else {
                const std::size_t n = goals.size() < kMaxGoals ? goals.size() : kMaxGoals;
                for (std::size_t i = 0; i < n; ++i) {
                    const auto pred = goals[i].predicate_cond_node;
                    if (pred != 0)
                        touched |= typed_audit::node_id_to_region_mask_bit(pred);
                }
            }
        }
        if (over_cap || !typed_audit::region_type_commit_ok(admitted_cone_mask_, touched)) {
            const bool hard = typed_audit::production_defaults_active() ||
                              typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
            typed_audit::note_region_type_cross_talk(hard);
            if (hard) {
                // Production reject: do not commit half-green type surface.
                success = false;
                success_flag_store(flag_, false);
            }
            // Soft: observe only — success unchanged.
        }
    }
    // Issue #2120: use ctor-captured is_outermost_ so depth_slot can
    // stay elevated until unlock (steal/GC must not see depth==0 mid
    // exit pipeline). Nested guards still use the same member flag.
    // exit_mutation_boundary runs under the lock for the outermost
    // guard; lockless for nested guards (outer holds the lock).
    const bool outermost = is_outermost_;
    // Issue #3552: pass ctor-captured fiber_id so dtor decrements the same
    // slot the ctor incremented (Fiber::id() may differ at dtor time if
    // guard was moved or fiber was stolen).
    int* slot = Evaluator::mutation_boundary_depth_slot(ev_, fiber_id_);
    // Issue #1253 / #1373 / #1375 / #1747 / #1931 / #1953: outermost
    // hold-duration telemetry. Issue #1747/#1931/#1953: compute
    // BatchMutationMetrics locally, then publish with ≤6 atomic writes
    // on the common path (was 15+ scattered fetch_add/CAS on every dtor
    // — cache-line bounce under high-frequency mutate + hot-update).
    // Nested guards skip (no enter_ts_). Issue #1764: enter_ts_ is
    // std::optional — has_value() replaces the fragile
    // time_since_epoch().count()!=0 sentinel.
    if (outermost && enter_ts_.has_value()) {
        const auto dur = std::chrono::steady_clock::now() - *enter_ts_;
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(dur).count();
        const auto uus = static_cast<std::uint64_t>(us > 0 ? us : 0);
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
            // ── local batch (no atomics yet) ──
            struct BatchMutationMetrics {
                std::uint64_t hold_us = 0;
                std::uint64_t holds = 0;
                std::uint64_t holds_over_1ms = 0;
                std::uint64_t too_long = 0;
                std::uint64_t starvation_prevented = 0;
                std::uint64_t extreme = 0;
                std::uint64_t contention_us = 0;
                std::size_t hist_bucket = 0;
                std::uint64_t long_fiber_id = 0;
                bool update_max = false;
                bool force_fail = false;
            } b{};
            b.hold_us = uus;
            b.holds = 1;
            if (uus > ::aura::scale::kThousand)
                b.holds_over_1ms = 1;
            // Issue #1375: 9-bucket hold-time histogram.
            b.hist_bucket = 8; // >1s
            if (uus < ::aura::scale::kHundred)
                b.hist_bucket = 0;
            else if (uus < ::aura::scale::kFiveHundred)
                b.hist_bucket = 1;
            else if (uus < ::aura::scale::kThousand)
                b.hist_bucket = 2;
            else if (uus < ::aura::scale::kFiveThousand)
                b.hist_bucket = 3;
            else if (uus < ::aura::scale::kTenThousand)
                b.hist_bucket = 4;
            else if (uus < 50000)
                b.hist_bucket = 5;
            else if (uus < 100000)
                b.hist_bucket = 6;
            else if (uus < ::aura::scale::kOneMillion)
                b.hist_bucket = 7;
            // Issue #1493: adaptive safepoint (may touch GC hooks; not a metric atomic).
            ev_->adapt_gc_frequency_from_hold_us(uus);
            // Issue #1443 / #2199: threshold load (1 relaxed load; not a write).
            // Soft path: metrics + scheduler hook only when hold > threshold.
            // Strict path (long_mutation_strict_mode / AURA_MUTATION_HOLD_STRICT):
            // hold > hard_timeout (hard_timeout_us if set, else max_extreme)
            // → force *flag_=false BEFORE exit_mutation_boundary (rollback).
            // Nested guards never enter this block (outermost-only + enter_ts_).
            const auto max_us = static_cast<std::int64_t>(
                m->long_mutation_threshold_us.load(std::memory_order_relaxed));
            if (us > max_us) {
                b.too_long = 1;
                b.starvation_prevented = 1;
                b.contention_us = uus;
                b.long_fiber_id = aura_fiber_current_id();
                b.update_max = true;
                // AC4: scheduler hook still fires on too_long (steal priority).
                ::aura_invoke_long_mutation_scheduler_hook(b.long_fiber_id, uus);
                const auto extreme_us = static_cast<std::int64_t>(
                    m->max_extreme_mutation_us.load(std::memory_order_relaxed));
                // Issue #2199: hard_timeout_us overrides extreme when non-zero.
                const auto hard_cfg = m->hard_timeout_us.load(std::memory_order_relaxed);
                const auto hard_us = static_cast<std::int64_t>(
                    hard_cfg != 0 ? hard_cfg : static_cast<std::uint64_t>(extreme_us));
                // Issue #2199: AURA_MUTATION_HOLD_STRICT=1 aligns with
                // long_mutation_strict_mode (process-wide production knob).
                // mutation_hold_budget_us() is file-scope (#2313) — see above.
                static const bool env_hold_strict = []() noexcept {
                    const char* e =
                        ::aura::config::raw(::aura::config::Key::AURA_MUTATION_HOLD_STRICT);
                    return e != nullptr && e[0] != '\0' && e[0] != '0' && e[0] != 'f' &&
                           e[0] != 'F' && e[0] != 'n' && e[0] != 'N';
                }();
                const bool strict = env_hold_strict || m->long_mutation_strict_mode.load(
                                                           std::memory_order_relaxed) != 0;
                if (us > extreme_us)
                    b.extreme = 1;
                // Strict force-fail: outermost only (this block), after
                // threshold exceed, when hold exceeds hard timeout.
                // AC5: only flips success flag — does not unlock early
                // (exit_mutation_boundary / depth / unlock still ordered).
                if (strict && us > hard_us) {
                    b.extreme = 1;
                    b.force_fail = true;
                }
            } else {
                // Only publish max if uus might raise it (1 load; CAS later if needed).
                const auto prev_max =
                    m->mutation_hold_duration_us_max.load(std::memory_order_relaxed);
                b.update_max = (uus > prev_max);
            }
            // ── publish common path: ≤6 atomic writes (#1747 / #1931 / #1953) ──
            // 1–4: dual hold counters (legacy #1253 + agent #1373)
            // 5: histogram bucket
            // 6: max (CAS loop when raised; Issue #1765 — no load+store)
            m->mutation_hold_duration_us_total.fetch_add(b.hold_us, std::memory_order_relaxed);
            m->mutation_hold_samples.fetch_add(b.holds, std::memory_order_relaxed);
            m->mutation_boundary_hold_time_total_us.fetch_add(b.hold_us, std::memory_order_relaxed);
            m->mutation_boundary_holds_total.fetch_add(b.holds, std::memory_order_relaxed);
            m->mutation_boundary_hold_histogram[b.hist_bucket].fetch_add(1,
                                                                         std::memory_order_relaxed);
            // Issue #2405: feed recent outermost hold sample ring for
            // query:mutation-hold-estimate p50/p99 (Agent batch planning).
            // One atomic seq + store; no lock. Query sorts a snapshot.
            {
                const auto seq =
                    m->mutation_hold_sample_seq.fetch_add(1, std::memory_order_relaxed);
                const auto slot =
                    static_cast<std::size_t>(seq % CompilerMetrics::kMutationHoldSampleRing);
                m->mutation_hold_sample_ring[slot].store(b.hold_us, std::memory_order_relaxed);
                m->mutation_hold_sample_count.fetch_add(1, std::memory_order_relaxed);
            }
            if (b.update_max) {
                // Issue #1765: CAS loop so a concurrent higher sample
                // cannot be overwritten by a lower load+store race.
                auto prev_max = m->mutation_hold_duration_us_max.load(std::memory_order_relaxed);
                while (b.hold_us > prev_max &&
                       !m->mutation_hold_duration_us_max.compare_exchange_weak(
                           prev_max, b.hold_us, std::memory_order_relaxed)) {
                }
            }
            // Optional / rare path atomics (not on every dtor).
            if (b.holds_over_1ms)
                m->mutation_boundary_holds_over_1ms_total.fetch_add(b.holds_over_1ms,
                                                                    std::memory_order_relaxed);
            if (b.too_long) {
                m->mutation_too_long_total.fetch_add(b.too_long, std::memory_order_relaxed);
                m->starvation_prevented_count.fetch_add(b.starvation_prevented,
                                                        std::memory_order_relaxed);
                m->last_long_mutation_fiber_id.store(b.long_fiber_id, std::memory_order_relaxed);
                m->last_long_mutation_duration_us.store(b.hold_us, std::memory_order_relaxed);
                m->mutation_boundary_contention_us_hist.fetch_add(b.contention_us,
                                                                  std::memory_order_relaxed);
                if (b.extreme)
                    m->long_mutation_extreme_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #2199 AC1: force-fail BEFORE exit_mutation_boundary.
                // Must also re-sync `success` (captured earlier from *flag_)
                // so rollback + linear post-failure enforce actually run.
                if (b.force_fail) {
                    success_flag_store(flag_, false);
                    success = false;
                    m->long_mutation_forced_abort_total.fetch_add(1, std::memory_order_relaxed);
                }
            }
            // Issue #2313 AC1: hold-budget over-budget signal. Distinct
            // from mutation_too_long_total which is the LATE-warning
            // threshold via long_mutation_threshold_us (default 500ms).
            // mutation_hold_budget_us() is the EARLY-warning threshold
            // (default 100ms via AURA_MUTATION_HOLD_BUDGET_US). Bumped
            // when hold exceeds budget. SIGNAL-ONLY — does NOT force-
            // fail or yield (would violate #2200 / unlock workspace_mtx_
            // mid-mutate). Agents read mutation_hold_over_budget_total
            // + over-budget rate via query:mutation-boundary-hold-stats
            // and choose RenderFastExit-style degrade or shorter batches
            // (closed-loop AC2; #2253 -40 steal penalty still fires on
            // last_hold_us for #2253 integration). Per AC3: zero cost
            // under budget (one env-cached load + compare on the dtor
            // safe point — no extra atomics when uus <= budget).
            if (uus > mutation_hold_budget_us()) {
                m->mutation_hold_over_budget_total.fetch_add(1, std::memory_order_relaxed);
            }
            // Issue #2349: production hold SLO circuit-breaker (default fail path).
            // ── Decision table (Soft / Production / Disabled) ──
            // | Mode       | Env select                                      | hold > SLO |
            // | Soft       | AURA_SANDBOX=off OR AURA_MUTATION_HOLD_SLO_SOFT=1 | metric only |
            // | Production | default                                         | force-fail  |
            // | Disabled   | AURA_MUTATION_HOLD_SLO_US=0                     | no-op       |
            // Happy path (hold ≤ SLO or SLO=0): one compare, zero force work (AC3).
            // Reuses this outermost dtor hold sample — no second timer (goal 3).
            // Distinct from #2199 STRICT hard-timeout (opt-in) and #2313 budget
            // (signal-only). Cooperative only — does not unlock early (AC5).
            {
                const auto slo = mutation_hold_slo_us();
                if (slo > 0 && uus > slo) {
                    m->mutation_hold_slo_violation_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #5275: an explicit app commit (mutate:rebind) is
                    // observed, not failed. A large rebind is a slow commit,
                    // not an agent spinning a Guard; the #2701 hold budget
                    // still degrades/refuses new admits.
                    if (!mutation_hold_slo_soft_mode() && !hold_slo_observe_) {
                        // Production default: fail mutation so agents cannot ship
                        // while spinning a long Guard (GC/steal tail bound).
                        // Issue #5275: name the gate. This refusal flips success
                        // without a #4403 token, so the boundary used to exit as
                        // the anonymous "rollback" and the mutate:* wrapper
                        // reported only "persist-reject" — the caller could not
                        // tell a slow boundary from a type/linear deny.
                        typed_audit::note_boundary_deny_op("hold-slo");
                        success_flag_store(flag_, false);
                        success = false;
                    }
                    // Soft: counter only; success may remain true (AC2).
                }
            }
            // Export-ready: one load + conditional store (avoid write every dtor).
            if (m->runtime_obs_export_ready.load(std::memory_order_relaxed) == 0)
                m->runtime_obs_export_ready.store(1, std::memory_order_relaxed);
        }
    }
    // post-boundary linear closed-loop (hold-time batch published above; #1764)
    // Issue #1461: Agent Decision Metrics liveness — outermost
    // failed Guard must bump the fiber-boundary rollback counter
    // so (agent:decision-metrics) / stats facade see a real signal
    // (not a dead zero). Nested guards do not bump (outer owns the
    // transaction outcome).
    if (outermost && !success)
        ev_->bump_mutation_boundary_rollback();
    // Issue #2859: schema_validate_on_commit gate (opt-in).
    // On outermost commit success, if validate_schema_on_commit() is
    // set AND effect_sandbox_mode != 0 (production/Strict), walk
    // mutated subtrees tagged with schema_cache (clone_macro_body +
    // set_schema_cache), verify cached schema id is consistent. On
    // mismatch: force-rollback + emit typed audit event. Soft /
    // non-production default = zero overhead (gate short-circuits
    // before any reflect walk). Source-cited in the two new
    // CompilerMetrics counters (schema_validate_on_commit_ok_total +
    // schema_validate_on_commit_fail_total) + the
    // validate_schema_on_commit_ flag on Evaluator.
    if (outermost && success && ev_->validate_schema_on_commit() &&
        ev_->effect_sandbox_mode() != 0) {
        auto* ws = ev_->workspace_flat_;
        if (ws) {
            bool schema_ok = true;
            std::string schema_err;
            // Lightweight cache-hit path: verify cached schema id is
            // in valid range. Full reflect fallback (auto_validate on
            // the cached POD view) is reserved for cache miss + dirty
            // schema — future work. The cap matches the
            // macro_schema_cache_dirty_stamped_total path (16M cap).
            constexpr std::uint32_t kSchemaIdMax = 1u << 24;
            const auto cur_size = ws->size();
            for (aura::ast::NodeId id = 0; id < cur_size; ++id) {
                if (!ws->is_live_node(id))
                    continue;
                auto cached_tid = ws->schema_cache(id);
                if (cached_tid == 0)
                    continue;
                if (cached_tid >= kSchemaIdMax) {
                    schema_ok = false;
                    schema_err = "schema_cache OOB node=" + std::to_string(id) +
                                 " tid=" + std::to_string(cached_tid);
                    break;
                }
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
                if (schema_ok) {
                    m->schema_validate_on_commit_ok_total.fetch_add(1, std::memory_order_relaxed);
                } else {
                    m->schema_validate_on_commit_fail_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #2859 AC1: force rollback + typed audit
                    // event on shape mismatch. Mirrors the SLO
                    // circuit-breaker rollback pattern at the same
                    // site (force-flag + success=false + audit event).
                    success_flag_store(flag_, false);
                    success = false;
                    aura::compiler::typed_audit::capture_audit_event_forced(
                        /*mutation_id=*/0, schema_err,
                        aura::compiler::typed_audit::MutationKind::Structural,
                        /*before_epoch=*/0, /*after_epoch=*/0,
                        aura::compiler::typed_audit::AuditOutcome::Error);
                }
            }
        }
    }
    // ═══════════════════════════════════════════════════════════════════
    // Issue #2120: outermost exit unified order (documented AC5).
    //
    // Success path:
    //   1. exit_mutation_boundary (workspace commit + defuse bump)
    //   2. linear + dual-path + LifetimePin probes (under lock, depth held)
    //   3. GC defer release (after panic-checkpoint commit when applicable)
    //   4. hot-update throttle → reemit → epoch notify (#2090 / #2114)
    //   5. flush + held clear + depth_slot pop + unlock (LAST)
    //
    // Full-rollback (failed + panic_auto_rollback_): probes + restore
    // checkpoint + GC defer release; skip reemit coalesce.
    // Partial recovery (failed + !panic_auto_rollback_): probes + reemit
    // notify (keep panic checkpoint / defer for retry).
    //
    // Nested guards: only exit_mutation_boundary + depth_slot-- (outer owns pipeline).
    // ═══════════════════════════════════════════════════════════════════
    // Issue #2215: RenderFastExit — success + outermost entered under
    // render hotpath. Skip Full TypedMutationAudit / full linear+dual-path;
    // always keep pin restamp + unlock. Failure never uses fast exit.
    //
    // Issue #2311: RenderFastExit must NOT skip linear / match-site
    // hard-gate. If the outermost Guard encloses linear ops OR ADT match
    // sites OR requires_invariant_hard_gate fires, force full audit
    // path even under render hotpath. Closes the under-sample /
    // soft-continue hole that #2145/#2222/#2223 closed for Agent
    // mutate but #2215 reopened for render hotpath when the same Guard
    // encloses linear ops or match sites.
    const bool render_fast_candidate = outermost && success && render_fast_exit_;
    bool linear_ops_present_local = false;
    bool match_sites_present_local = false;
    std::uint64_t nodes_changed_local = 0;
    // Issue #4346: heap slot writes (vector-set! / set-car! / hash-set!)
    // leave the FlatAST and env bindings unchanged. Scanning every node
    // and every binding made each write linear in the define count.
    bool heap_slot_quiet = false;
    if (ev_) {
        const auto& stk = ev_->active_mutation_stack();
        if (!stk.empty()) {
            const auto& top = stk.back();
            if ((!top.lightweight || heap_slot_mode_) && !top.exit_fence &&
                (top.heap_slot_only || top.literal_patch_quiet)) {
                auto* ws = ev_->workspace_flat();
                heap_slot_quiet = !ws || ws->mutation_log_size() <= top.mutation_log_size;
            }
        }
    }
    if (heap_slot_quiet && !render_fast_candidate) {
        // Quiet: nodes_changed / match / linear stay zero. Soft hard-gate
        // stays off. Production still hard-gates via mutate_session below.
    } else if (auto* ws = ev_->workspace_flat()) {
        const auto cur_dirty_calls = ws->mark_dirty_upward_call_count();
        nodes_changed_local = (cur_dirty_calls > dirty_upward_at_enter_)
                                  ? (cur_dirty_calls - dirty_upward_at_enter_)
                                  : 0;
        // Issue #4598: the live linear-op / match-site existence scan is
        // O(1). The counters are exact live-node counts maintained at the
        // FlatAST write sites (add_node births, free/recycle deaths,
        // set_tag_live_adjusted, set_match_info) and recomputed wholesale
        // after column swaps — the same live-scan semantics the per-node
        // walk below used to pay O(n) per boundary exit for.
        match_sites_present_local = ws->has_match_sites_live();
        linear_ops_present_local = ws->has_linear_ops_live();
    }
    const bool strict_sandbox_local = aura::core::sandbox::is_strict();
    const bool hard_gate_local = typed_audit::requires_invariant_hard_gate(
        nodes_changed_local, linear_ops_present_local, strict_sandbox_local,
        match_sites_present_local, /*mutate_session=*/true);
    const bool linear_or_match_suppress =
        linear_ops_present_local || match_sites_present_local || hard_gate_local;
    const bool render_fast = render_fast_candidate && !linear_or_match_suppress;
    if (render_fast_candidate && linear_or_match_suppress) {
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
            m->render_fast_exit_suppressed_linear_or_match_total.fetch_add(
                1, std::memory_order_relaxed);
            if (linear_ops_present_local)
                m->render_fast_exit_suppressed_linear_total.fetch_add(1, std::memory_order_relaxed);
            if (match_sites_present_local)
                m->render_fast_exit_suppressed_match_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #3625 (#2311/#3322 residual): under Production defaults / Full
    // strategy, RenderFastExit is metrics-only — never an audit skip. Agent
    // self-modify of ordinary typed code (set-body / ReplaceType /
    // annotation rewrite) is exactly the non-linear non-match case, so the
    // #2145/#2311 Full invariant suite + #3517 force-rollback / grant-drop
    // must run. #2311's linear/match/hard-gate suppress stays the Soft-path
    // gate (its counters above still fire first). render_fast_exit_total
    // keeps bumping as an observe-only hotpath signal, but the boundary
    // flag stays false so exit_mutation_boundary audits. Persist/linear
    // order remains #3614 (untouched).
    const bool render_fast_audit_hard =
        typed_audit::production_defaults_active() ||
        typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
    const bool render_fast_effective = render_fast && !render_fast_audit_hard;
    ev_->render_fast_exit_this_boundary_ = render_fast_effective;
    if (render_fast) {
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
            m->render_fast_exit_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2608 / #2641 / #2896 / #2910 / #2938: OccurrenceGoal persist
    // on outermost success. Issue #3440: persist-reject must restore the
    // already-mutated AST. Run the helper BEFORE exit_mutation_boundary
    // so flipping success hits the existing !success abort_restore SSOT
    // (dual topology + coercion rewind + #3158 occurrence restore).
    // Soft/Off: note is a no-op (flag stays false). Quiet SOLVED: one
    // TLS load. Happy persist + grant path unchanged (no extra restore).
    // Issue #3614: linear deny + pending_full_solve drain gate BEFORE the
    // outermost persist helper freezes authority (#3472 residual — order,
    // not a missing restore). The previous order ran the Phase-1 walk
    // after the persist helper, so a linear-unsafe outermost could write
    // the Occurrence persist buffer + stamp a green TypeLinearCommitProof
    // + grant query:type for one beat before the deny un-stamped them
    // (concurrent steal / rehydrate / query:type observed frozen green
    // authority). Order: drain + linear first, persist + green stamp
    // last. Deny reuses the #3472 un-stamp set (clear proof / persist /
    // grant) and flips success into the existing !success abort_restore
    // SSOT — no second restore, no new query key. Soft/Off: gate is
    // production/Full-only (persist helper stays zero-cost; no extra
    // walk beyond the current Soft observe). #3512: staging is one-shot —
    // the deny arm also clears expected_fp so a stale staged fingerprint
    // cannot poison the next outermost persist.
    bool linear_pre_exit_enforced =
        dtor_outermost_pre_persist_gates(success, linear_ops_present_local, nodes_changed_local);
    persist_occurrence_on_success(success);
    // Issue #3472 / #3818: belt-and-suspenders post-persist linear deny.
    // The pre-persist #3614 gate above is the primary deny path now; retain
    // this walk for the case the persist helper's own drain / recover
    // latch flips linear safety after a green pre-check. Same un-stamp
    // set (proof / persist buffer / query:type grant) and the same
    // success flip into the existing abort_restore SSOT — do not
    // invent a second restore. Soft/Off: observe-only, no hard flip.
    // Issue #3818: after a green persist beat, also run the shared
    // note_3440 / #3545 reject-undo (CoercionMap journal + #3687 AST).
    // abort_restore then no-ops dual-topology if already restored.
    if (outermost && success &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        const auto lin = ev_->enforce_linear_boundary_consistency(
            Evaluator::kLinearGcRootAuditTypedMutate, /*mark_all_linear=*/false);
        linear_pre_exit_enforced = true;
        const bool post_persist_linear = !lin.all_safe || ev_->linear_synth_hard_fail_pending();
        const bool post_persist_density =
            !post_persist_linear &&
            aura::compiler::castop_density::consume_density_gate_reject_pending();
        if (post_persist_linear || post_persist_density) {
            typed_audit::note_boundary_deny_op(post_persist_linear ? "post-persist-linear"
                                                                   : "post-persist-density");
            typed_audit::clear_type_linear_commit_proof_on_abort();
            typed_audit::publish_type_linear_proof_outcome(
                typed_audit::kTypeLinearProofOutcomeReject);
            aura_clear_occurrence_persist_buffer(ev_);
            ev_->clear_type_export_authority();
            // Issue #3818: #3545 CoercionMap journal undo + #3687 AST
            // (same aura_persist_reject_undo as in-helper persist-reject).
            // Soft/Off never enters this arm (no undo cost).
            std::uint64_t mid_undo = 0;
            {
                auto& stk = ev_->active_mutation_stack();
                if (!stk.empty() && stk.back().audit_mid != 0)
                    mid_undo = stk.back().audit_mid;
                else if (session_mid_at_enter_ != 0)
                    mid_undo = session_mid_at_enter_;
                else
                    mid_undo = typed_audit::join_audit_and_se_mid(0);
            }
            aura_persist_reject_undo(ev_, mid_undo);
            typed_audit::drop_deferred_outermost_green_proof();
            success = false;
            success_flag_store(flag_, false);
        }
    }
    // Issue #3984: observer-visible green only after every post-persist
    // deny arm in this Guard has passed. Soft/Off never deferred.
    // Issue #4030: grant_type_export_authority only when deferred green
    // actually commits (live would_allow was true at stamp). Soft/Off
    // already granted in the persist helper; commit returns false.
    if (outermost && success) {
        if (typed_audit::commit_deferred_outermost_green_proof())
            ev_->grant_type_export_authority();
    } else {
        typed_audit::drop_deferred_outermost_green_proof();
    }
    // Issue #4044: pre-persist emit already published effect_denied=false
    // and latched the post-success skip. A post-persist deny (linear /
    // density) must amend that same mid before exit, then drop the latch
    // so the next success still emits. Structural undo already ran;
    // record_boundary_deny_after_restore stays inside exit (!success).
    // Soft/Off never sets the latch.
    if (outermost && !success && g_tls_mutation_audit_wal_precommitted) {
        std::uint64_t amend_mid = 0;
        {
            auto& stk = ev_->active_mutation_stack();
            if (!stk.empty() && stk.back().audit_mid != 0)
                amend_mid = stk.back().audit_mid;
            else if (session_mid_at_enter_ != 0)
                amend_mid = session_mid_at_enter_;
            else
                amend_mid = typed_audit::join_audit_and_se_mid(0);
        }
        if (amend_mid != 0) {
            const auto seq_now = ev_->mutation_audit_seq_.load(std::memory_order_relaxed);
            const auto n = std::min<std::uint64_t>(seq_now, Evaluator::kMutationAuditRingSize);
            for (std::uint64_t i = 0; i < n; ++i) {
                auto& slot = ev_->mutation_audit_ring_[(seq_now - 1 - i) %
                                                       Evaluator::kMutationAuditRingSize];
                if (slot.provenance_mutation_id != amend_mid)
                    continue;
                slot.effect_denied = true;
                // Issue #4063: fill epoch_delta from the defuse delta at
                // amend time. epoch stays slot.epoch (Mutation), not Bridge.
                {
                    const auto defuse_now = ev_->defuse_version_.load(std::memory_order_relaxed);
                    if (defuse_now >= defuse_version_at_enter_) {
                        const auto d = defuse_now - defuse_version_at_enter_;
                        slot.epoch_delta =
                            d > 0xffffffffu ? 0xffffffffu : static_cast<std::uint32_t>(d);
                    }
                }
                if (::aura::core::audit_wal::g_mutation_audit_wal().is_enabled()) {
                    // Issue #4063: fail this append once when the test arms
                    // the latch. The pre-persist allow row must not consume it.
                    if (typed_audit::g_inject_post_persist_amend_append_fail_for_test.exchange(
                            0, std::memory_order_acq_rel) != 0) {
                        ::aura::core::wal_slo::g_wal_append_fail_slo_counters.inject_fail_remaining
                            .store(1, std::memory_order_relaxed);
                    }
                    const auto rec = ::aura::core::audit_wal::make_record(
                        slot.seq, slot.timestamp_ms, slot.fiber_id, slot.nodes_changed,
                        slot.epoch_delta, slot.target_node, slot.op, slot.effect_bits,
                        slot.tenant_id, slot.provenance_mutation_id, slot.epoch,
                        /*effect_denied=*/true, "post-persist-deny");
                    auto& wal = ::aura::core::audit_wal::g_mutation_audit_wal();
                    bool appended = wal.append(rec);
                    if (!appended && ::aura::core::wal_slo::wal_append_fail_closed_active()) {
                        // Same miss face as emit_mutation_audit (#3856/#3907).
                        // Ring stays effect_denied. One retry so a single
                        // injected miss does not leave the newest row denied=0.
                        const auto se_mid = typed_audit::join_audit_and_se_mid(amend_mid);
                        (void)::aura::core::security_event_wal::emit_security_event_durable(
                            ::aura::core::security_event::SecurityEventKind::EffectDeny,
                            static_cast<std::uint32_t>(slot.tenant_id), se_mid, slot.epoch,
                            slot.effect_bits, slot.op, "mutation_wal_append_miss",
                            /*denied=*/true, slot.fiber_id);
                        ::aura::core::security_event_wal::WalOverflowRecord ovr{};
                        ovr.mid = amend_mid;
                        ovr.tenant_id = static_cast<std::uint32_t>(slot.tenant_id);
                        ovr.fiber_id = static_cast<std::uint64_t>(slot.fiber_id);
                        ovr.epoch = slot.epoch;
                        ovr.op = slot.op[0] ? std::string(slot.op) : std::string("structural");
                        ovr.reason = "mutation_wal_append_miss";
                        (void)::aura::core::security_event_wal::wal_overflow_ring_push(ovr);
                        appended = wal.append(rec);
                    }
                    (void)appended;
                }
                break;
            }
        }
        g_tls_mutation_audit_wal_precommitted = false;
    }
    Evaluator::MutationCheckpoint exited_cp{};
    bool did_exit_boundary = false;
    if (!inbody_force_exited_) {
        exited_cp = ev_->exit_mutation_boundary(success);
        did_exit_boundary = true;
    } else {
        // Issue #4403: in-body exit already stamped. Drop a token noted
        // after that exit so it cannot name a later boundary.
        typed_audit::clear_boundary_deny_op();
    }
    // Issue #5275: the #4403 token is per-boundary, first-wins. A boundary
    // that commits must not leave its token behind: the next unrelated
    // mutate that refuses would then be labelled with this boundary's gate
    // (and the mutate:* wrapper would name the wrong reason).
    if (success)
        typed_audit::clear_boundary_deny_op();
    // Issue #3517: Full/hard-gate force-rollback inside exit already
    // restored AST; consume the TLS note so local success matches
    // persist-reject (dtor `!success` tail drops grant / proof).
    if (typed_audit::consume_outermost_audit_rollback_needs_fail()) {
        success = false;
        success_flag_store(flag_, false);
    }
    ev_->render_fast_exit_this_boundary_.store(false, std::memory_order_relaxed);
    // Issue #3118: production hold-budget cancel — lock + depth must
    // drop immediately after abort_restore_dual_topology so densify /
    // steal cannot wait through Phase-1-4 while seeing held+depth.
    // Soft never sets cancel_forced_fail (observe-only). Happy path
    // (flag unset) does not enter here.
    if (cancel_forced_fail && outermost)
        force_release_hold_after_cancel_();
    // Issue #2964 / #3006: unified linear fast-path gate on outermost
    // success. Depth is 0 after pop (before exit fence). When
    // !linear_fast_path_ok under production/Full → force dirty-root
    // linear revalidate (enforce_linear_boundary_consistency — no Quiet
    // skip, no render_fast skip). Soft → observe only.
    // #3006: re-eval again after Phase 1 so escape/densify/depth flips
    // after the initial check still force the dirty-root walk.
    bool linear_fast_path_force_revalidated = false;
    auto linear_fast_path_maybe_force_dirty_revalidate = [&](bool late) {
        if (!(outermost && success))
            return;
        using aura::compiler::typed_audit::g_linear_fast_path_dirty_revalidate_total;
        using aura::compiler::typed_audit::g_linear_fast_path_force_revalidate_observe_total;
        using aura::compiler::typed_audit::g_linear_fast_path_force_revalidate_total;
        using aura::compiler::typed_audit::g_linear_fast_path_late_reeval_total;
        using aura::compiler::typed_audit::linear_fast_path_boundary_exit_action;
        using aura::compiler::typed_audit::LinearFastPathExitAction;
        const auto act = linear_fast_path_boundary_exit_action();
        if (act == LinearFastPathExitAction::ForceRevalidate) {
            if (linear_fast_path_force_revalidated)
                return;
            g_linear_fast_path_force_revalidate_total.fetch_add(1, std::memory_order_relaxed);
            g_linear_fast_path_dirty_revalidate_total.fetch_add(1, std::memory_order_relaxed);
            if (late)
                g_linear_fast_path_late_reeval_total.fetch_add(1, std::memory_order_relaxed);
            aura::compiler::linear_occurrence_mutate::record_revalidate_hit();
            (void)ev_->enforce_linear_boundary_consistency(Evaluator::kLinearGcRootAuditTypedMutate,
                                                           /*mark_all_linear=*/false);
            linear_fast_path_force_revalidated = true;
        } else if (act == LinearFastPathExitAction::SoftObserve && !late) {
            g_linear_fast_path_force_revalidate_observe_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
        // Quiet: no extra revalidate / counter (matches #2899 quiet path).
    };
    linear_fast_path_maybe_force_dirty_revalidate(/*late=*/false);
    // Issue #2120: keep per-fiber mutation stack depth visible during
    // exit pipeline so steal/GC do not observe "depth==0 mid-probes".
    // exit_mutation_boundary already popped the real checkpoint; push a
    // lightweight fence that is removed just before unlock.
    bool exit_fence_pushed = false;
    if (outermost) {
        Evaluator::MutationCheckpoint fence{};
        fence.version = ev_->defuse_version_.load(std::memory_order_relaxed);
        fence.evaluator_id = static_cast<void*>(ev_);
        fence.exit_fence = true;
        Evaluator::active_mutation_stack_static().push_back(std::move(fence));
        exit_fence_pushed = true;
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
            m->outermost_exit_phase1_probes_total.fetch_add(1, std::memory_order_relaxed);
    }
    // ── Phase 1: linear + dual-path + LifetimePin probes ──
    // Issue #1486 / #1545 / #1568 / #1634 / #2120 / #2131
    // Issue #2131: outermost exit walks GcCoord PrePin → PostAudit
    // (boundary path; audit runs inside enforce helpers).
    // Issue #2215 RenderFastExit: skip Full linear + dual-path EnvFrame walk
    // (frame budget); still restamp pins for live render buffers.
    std::optional<gc_coord::Scope> boundary_gc_coord;
    if (outermost)
        boundary_gc_coord.emplace(gc_coord::Path::Boundary);
    else if (!success && nested_linear_keep_armed_) {
        // Issue #3249: nested abort — drain extras vs enter snapshot.
        // Outer still-live pins stay in the registry (no silent leftover
        // of nested-only roots). Soft never arms the snapshot.
        (void)aura::core::lifetime::unpin_linear_roots_except(nested_linear_keep_);
    }
    if (outermost) {
        if (render_fast) {
            // Issue #3006: Production/Full + !linear_fast_path_ok cannot
            // skip the dirty-root walk (elision may have been taken under
            // a momentarily true predicate). Soft render-fast still skips.
            linear_fast_path_maybe_force_dirty_revalidate(/*late=*/true);
            if (!linear_fast_path_force_revalidated) {
                // Fast: skip enforce_linear_boundary_consistency + dual-path scan.
                if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                    m->render_fast_exit_skipped_audit_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (boundary_gc_coord)
                boundary_gc_coord->enter_cascade();
        } else if (!success) {
            // Issue #1951: 4-step closed-loop pattern consolidated helper.
            (void)ev_->enforce_linear_post_failure(Evaluator::kLinearGcRootAuditTypedMutate);
            if (boundary_gc_coord)
                boundary_gc_coord->enter_cascade();
            // dual-path still on failure path below for non-fast
            {
                std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
                for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                    rlock[ef_i] = std::shared_lock<std::shared_mutex>(
                        ev_->env_frame_shard_mu(ef_i)); // Issue #3900
                const auto n = ev_->env_frames_size();
                for (EnvId id = 0; id < n; ++id) {
                    if (!ev_->is_valid_env_id(id))
                        continue;
                    const auto& fr = ev_->env_frame(id);
                    if (fr.version_ == INVALID_VERSION)
                        continue;
                    (void)ev_->ensure_envframe_dual_path_consistency(fr);
                }
            }
        } else {
            // Issue #3472: Production/Full already paid this walk (and
            // checked the return) before exit_mutation_boundary. Skip
            // the duplicate; still bump the happy-path observability
            // counter (not a deny signal).
            // Issue #4357: the rebind body already ran ownership validation.
            // The full closure + env-frame walk is the rest of the millisecond
            // on a one-line Soft rebind. Full / production / hard still walk.
            if (!linear_pre_exit_enforced && !rebind_light_skip_heavy_exit(*ev_) &&
                !heap_slot_quiet) {
                (void)ev_->enforce_linear_boundary_consistency(
                    Evaluator::kLinearGcRootAuditTypedMutate, /*mark_all_linear=*/false);
            }
            // Issue #2067: post-mutate force-rollback observability bump.
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                m->linear_post_mutate_force_rollback_total.fetch_add(1, std::memory_order_relaxed);
            }
            if (boundary_gc_coord)
                boundary_gc_coord->enter_cascade();
            // Issue #2120 / #2116: dual-path consistency probe at boundary exit
            // (no half-consistent EnvFrame left live after probes).
            // Issue #4357: same light-path skip as the enforce above. The
            // walk locks every env-frame shard, including the Soft prelude.
            // Issue #4346: heap-slot quiet skips the same walk. Each frame's
            // ensure_dual_path_consistent compares every binding.
            if (!rebind_light_skip_heavy_exit(*ev_) && !heap_slot_quiet) {
                std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> rlock;
                for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
                    rlock[ef_i] = std::shared_lock<std::shared_mutex>(
                        ev_->env_frame_shard_mu(ef_i)); // Issue #3900
                const auto n = ev_->env_frames_size();
                for (EnvId id = 0; id < n; ++id) {
                    if (!ev_->is_valid_env_id(id))
                        continue;
                    const auto& fr = ev_->env_frame(id);
                    if (fr.version_ == INVALID_VERSION)
                        continue;
                    (void)ev_->ensure_envframe_dual_path_consistency(fr);
                }
            }
        }
        // Issue #1500 / #2085 / #3019: unified restamp under lock
        // (node gen → StableNodeRef → LifetimePin) BEFORE reemit so
        // hot-update sees consistent pins (#2120 order). Always on
        // outermost (including RenderFastExit — live render buffers).
        // Abort restore uses the same entry (AbortRestore).
        // Issue #3259: production over-budget restamp eager-restamps
        // the hot cone here (outermost only) before Agent export.
        // Issue #3743: persist-reject / inbody force-exit / force-rollback
        // already restamped at the restore site; this outermost triad is
        // the belt (nested abort never reaches here).
        // Issue #4346: a heap-slot write did not change node generations.
        // restamp_all_node_generations walks the whole workspace per write.
        if (!heap_slot_quiet) {
            const auto ur = ev_->unified_restamp_after_boundary(
                success ? Evaluator::UnifiedRestampSite::BoundarySuccess
                        : Evaluator::UnifiedRestampSite::AbortRestore);
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
                if (ur.pins > 0)
                    m->lifetime_pin_restamps_total.fetch_add(static_cast<std::uint64_t>(ur.pins),
                                                             std::memory_order_relaxed);
            }
        }
        // Issue #3196: outermost triad published — drop nested authority-gap.
        // Issue #3312: record the nested-return → outermost window length.
        if (auto* ws = ev_->workspace_flat()) {
            if (ws->nested_authority_gap()) {
                const auto open = ws->nested_authority_gap_open_ns();
                if (open != 0) {
                    const auto now_ns = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
                    const auto window = now_ns >= open ? now_ns - open : 0;
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
                        m->nested_authority_gap_last_window_ns.store(window,
                                                                     std::memory_order_relaxed);
                        m->nested_authority_gap_windows_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                        m->nested_return_not_triad_complete.store(0, std::memory_order_relaxed);
                    }
                }
            }
            ws->clear_nested_authority_gap();
        }
        // Issue #2003: EnvFrame lifetime scan at boundary exit.
        // Issue #4346: that scan locks every closure shard and walks
        // every live closure. A heap slot write did not move a capture.
        if (!heap_slot_quiet) {
            aura::core::envframe_lifetime::EnvFrameLifetimeGuard envframe_guard{
                aura::core::envframe_lifetime::make_envframe_lifetime_host_with(
                    const_cast<void*>(static_cast<const void*>(ev_)),
                    &::aura::compiler::Evaluator::envframe_lifetime_trampoline),
                aura::core::envframe_lifetime::EnvFrameLifetimeSite::BoundaryExit};
            (void)envframe_guard.site();
        }
        // Issue #2131: PostAudit after pin/probe phase (audit ran in enforce).
        if (boundary_gc_coord)
            boundary_gc_coord->after_cascade();
        // Issue #3006: late re-eval after Phase 1 probes (escape / densify
        // / depth can flip after the post-pop check). Production !ok
        // still forces dirty-root revalidate; Soft stays observe-only.
        linear_fast_path_maybe_force_dirty_revalidate(/*late=*/true);
    }
    // Issue #3438: outermost exit — the Guard's linear-keep scope ends.
    // Fail paths already drained scoped inside enforce (take + disarm);
    // a successful exit disarms now so a later reclaim never drains with
    // a stale keep. Abandoned mid-Guard (steal): dtor never runs — the
    // keep stays armed for the steal hard-fail scoped drain.
    if (outermost) {
        if (auto* cur_fiber = aura::serve::g_current_fiber)
            cur_fiber->clear_outermost_linear_keep();
    }
    // ── Phase 2–3: panic checkpoint + GC defer (before reemit) ──
    // Issue #241 / #2120: commit/restore under lock so dual-epoch observers
    // never see a pending panic window after probes.
    //
    // commit_panic_checkpoint / restore_panic_checkpoint (ok path) already
    // call release_gc_defer_for_pending_panic once — do NOT double-release
    // (process-wide depth would underflow other evaluators' arms).
    // Partial recovery (failed + !auto_rollback) keeps checkpoint + defer.
    // Success AC1: drain any residual panic-defer still attributed to this
    // evaluator after commit (steal-orphan / multi-arm edge cases).
    bool panic_handled = false;
    if (outermost && had_panic_checkpoint_) {
        if (success) {
            ev_->commit_panic_checkpoint(); // includes release_gc_defer once
            panic_handled = true;
        } else if (ev_->panic_auto_rollback_) {
            (void)ev_->restore_panic_checkpoint(); // releases on successful restore
            panic_handled = true;
        } else if (typed_audit::production_defaults_active()) {
            // Issue #4914: a failed outermost exit has already run the
            // abort-restore SSOT (#3423), so the workspace topology is back
            // at the pre-mutate state and the checkpoint guards nothing.
            // Leaving it live with the GC defer armed failed the densify
            // panic_residual axis, and densify-throttle then refused every
            // later admit — one rejected rebind wedged the workspace for
            // good (`aura soft`). Accept the restored state instead. Not
            // restore_panic_checkpoint(): that truncates the value arenas
            // under results the program already holds (the reject value).
            ev_->commit_panic_checkpoint(); // includes release_gc_defer once
            panic_handled = true;
        }
        // else (Soft/Off) partial recovery: leave checkpoint + defer armed
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
            m->outermost_exit_phase3_gc_defer_total.fetch_add(1, std::memory_order_relaxed);
    }
    // AC1: outermost success → no residual panic-defer for this evaluator.
    // Use clear_gc_defer_for_evaluator (not release_gc_defer_for_pending_panic):
    // commit/restore already cleared the Evaluator arm flag, so the flag-gated
    // release would no-op while table depth from steal-orphan / external arm
    // could remain — a while(release) loop would spin forever.
    if (outermost && success) {
        // Issue #6260: a heap-slot-only guard (had_panic_checkpoint_ == false)
        // must not strip gc_defer while an outer live PanicCheckpoint still
        // depends on it; otherwise Phase 5 fails panic_residual_ok.
        if (!ev_->has_panic_checkpoint() &&
            aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(ev_)))
            (void)aura::gc_hooks::clear_gc_defer_for_evaluator(static_cast<void*>(ev_));
        if (!had_panic_checkpoint_) {
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                m->outermost_exit_phase3_gc_defer_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // ── Phase 4: hot-update throttle → reemit → epoch notify (#2090 / #2114 / #2162) ──
    // Issue #2090 / #2162: outermost dtor drives the single-owner helper so
    // fiber-steal restore / partial recovery / exception unwind / compact-only
    // share the same ordered sequence (no silent stale closures).
    // Issue #2215 RenderFastExit: defer synchronous reemit under render hotpath
    // success — HotUpdateRegistry Defer policy already fail-closed for steal;
    // do not block present on full reemit. Non-render / failure still recover.
    if (outermost) {
        if (render_fast) {
            const std::uint64_t cur_defuse = ev_->defuse_version_.load(std::memory_order_acquire);
            const std::uint64_t dirty_calls =
                ev_->workspace_flat_ ? ev_->workspace_flat_->mark_dirty_upward_call_count() : 0;
            const bool dirty =
                (cur_defuse != defuse_version_at_enter_) || (dirty_calls > dirty_upward_at_enter_);
            if (dirty) {
                if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                    m->render_fast_exit_deferred_reemit_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                // Issue #4507: the defer still stamps the reemit audit face
                // with the session mid captured before the TLS clear — same
                // fallback as the non-render sibling below. The func-table
                // epoch below is a listener signal only; it never becomes
                // the face mid (query last-reemit-mid stays a session mid).
                aura_note_aot_reemit_audit_face(
                    aura::compiler::CompilerMetrics::kAotLastReemitReasonRenderFastDeferred,
                    exited_cp.audit_mid != 0 ? exited_cp.audit_mid : session_mid_at_enter_);
                // Epoch notify only (no sync reemit) so dual-epoch observers
                // see a bump; actual reemit coalesces on next non-render boundary.
                aura_hot_update_notify_epoch_bump(aura_aot_func_table_epoch());
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                m->outermost_exit_phase4_reemit_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            // Issue #4357: a one-line Soft rebind does not reemit. The
            // recovery walk is the phase-4 cost on that path.
            if (!rebind_light_skip_heavy_exit(*ev_) && !heap_slot_quiet) {
                // Issue #4432: phase 4 runs after the note is cleared.
                const std::uint64_t session_audit_mid =
                    exited_cp.audit_mid != 0 ? exited_cp.audit_mid : session_mid_at_enter_;
                ev_->run_hot_update_recovery_if_needed(success, defuse_version_at_enter_,
                                                       dirty_upward_at_enter_, session_audit_mid);
            }
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                m->outermost_exit_phase4_reemit_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // ── Phase 5: flush + depth/unlock LAST (#2120) ──
    if (outermost) {
        // Issue #3918: re-stamp from this guard's checkpoint immediately
        // before flush. Phases above can enter another boundary and clear
        // the bit exit_mutation_boundary already stored.
        if (did_exit_boundary) {
            ev_->outermost_ast_mutated_.store(
                ev_->workspace_flat_ &&
                    (exited_cp.lightweight ||
                     ev_->workspace_flat_->mutation_log_size() > exited_cp.mutation_log_size),
                std::memory_order_relaxed);
        }
        ev_->flush_mutation_boundary();
        if (ev_->compiler_metrics())
            aura_macro_hygiene_snapshot_metrics(ev_->compiler_metrics());
        // Pop exit fence before depth_slot-- so steal sees consistent zero.
        if (exit_fence_pushed) {
            auto& st = Evaluator::active_mutation_stack_static();
            if (!st.empty())
                st.pop_back();
            exit_fence_pushed = false;
        }
        // depth_slot last (paired with ctor ++; was early-decrement pre-#2120).
        // Issue #3118: cancel path already zeroed the slot + process-held.
        // Review 2026-12-10: only the host enter bumps the TLS slot (on-fiber
        // the fiber's mutation stack is the SSOT), so only that case may
        // decrement it — an unconditional -- left the slot negative.
        if (!cancel_force_released_) {
            if (!on_fiber_enter_ && slot)
                (*slot)--;
            ev_->mutation_boundary_held_.store(false, std::memory_order_release);
            // Issue #2849: process-wide held count exit (paired with enter at
            // outermost held_.store true). Cross-thread mailbox gate reopens
            // only after this count hits zero (and TLS depth is 0).
            aura_process_mutation_boundary_held_exit();
        }
        // Issue #2517: clear process-wide live max probe if this fiber owns it.
        // Simplified exit: only clear when we are the recorded max holder
        // (next enter rebuilds; best-effort under multi-eval contention).
        {
            // Issue #5274: exit with the key captured at enter, not a fresh
            // aura_fiber_current_id() (0 on this backend, or a fiber that
            // appeared mid-hold).
            const auto owner_key = aura::compiler::mutation_hold_tls_owner_key();
            aura::compiler::mutation_hold_live_note_exit(owner_key);
            if (owner_key != 0) {
                aura::compiler::mutation_hold_clear_cancel(owner_key);
                // Issue #3620: same-thread non-fiber owner keys recur —
                // retire the armed inbody window with this hold (see the
                // cancel-force release path above).
                if (mutation_hold_owner_is_non_fiber(owner_key))
                    aura::compiler::mutation_hold_budget_note_cancel_consumed(owner_key);
            }
            aura::compiler::mutation_hold_tls_owner_key() = 0;
        }
        // Issue #2204: release MutationHold when logical hold ends (paired
        // with held_ clear, after exit probes / reemit / flush). Abort
        // (strict force-fail) still reaches here via dtor — bit always
        // released. Nested guards never armed so never release here.
        //
        // Review 2026-12-10: the #3118 cancel path already released the defer
        // in force_release_hold_after_cancel_(); releasing again here let this
        // guard's leftover release decrement ANOTHER live outermost boundary's
        // depth to 0 and clear the process-wide MutationHold bit while that
        // boundary was still open — destructive GC allowed mid-mutation. Same
        // gate as the depth/held release above: one arm, one release.
        if (!cancel_force_released_)
            aura::gc_hooks::release_mutation_hold_defer();
        // Issue #2211 / #2269 / #2296: residual GcDeferReason policy after
        // residual drain (phase3 panic clear + phase5 MutationHold release).
        //
        // ── Decision table (Soft / Clear / Hard × single vs multi-eval) ──
        // | Policy | Env select                         | Residual≠0 action              |
        // Multi-eval note                          | | Soft   | AURA_SANDBOX=off | metric only
        // (legacy #2211)     | no clear; test/sandbox                   | | Clear  | production
        // default (unset policy)  | force_clear_all_for_eval + hold | panic table + bit reconcile
        // (#2296)      | | Hard   | AURA_RESIDUAL_DEFER_POLICY=hard or  | hard-fail metric + abort
        // | same as single; fail closed              | |        | AURA_HARD_RESIDUAL_DEFER=1 | | |
        // Happy path (residual==0): single relaxed snapshot load, zero clear work (AC3).
        // Fail/partial-recovery paths intentionally leave checkpoint+defer armed.
        if (success) {
            // AC3: zero-cost success path — single relaxed load of
            // defer_reasons_snapshot(); if zero, skip the entire
            // residual block (no extra clears / bumps / abort probes).
            const auto residual = aura::gc_hooks::defer_reasons_snapshot();
            if (residual != 0) {
                // Issue #6260: a live outer PanicCheckpoint owns this
                // evaluator's gc_defer; it is active defer, not residual.
                const bool live_outer_panic_cp =
                    ev_->has_panic_checkpoint() &&
                    aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(ev_));
                // Issue #6183: a live peer MutationBoundaryGuard's process-wide
                // MutationHold bit (or another evaluator's in-flight defer) is
                // active defer, not residual left by THIS exit. residual_defer_leftover()
                // masks a live peer MutationHold (#5992); gate the residual policy
                // block on it so concurrent guards do not bump residual metrics,
                // force-clear/heal a peer's state, or trip Hard-policy abort.
                if (live_outer_panic_cp || !aura::gc_hooks::residual_defer_leftover()) {
                    // Live outer PanicCheckpoint or peer MutationHold is active
                    // defer, not residual.
                } else {
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                        m->mutation_boundary_residual_defer_total.fetch_add(
                            1, std::memory_order_relaxed);
                    // Issue #2269: production-default policy.
                    // AURA_RESIDUAL_DEFER_POLICY=hard | clear | unset
                    // (unset defaults to 'clear' under production security
                    // defaults, 'soft' under AURA_SANDBOX=off).
                    // Legacy AURA_HARD_RESIDUAL_DEFER=1 still maps to hard
                    // for backward compat (kept so pre-#2269 deploys keep
                    // their hard-fail behavior).
                    const char* sandbox_e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
                    const bool dev_off =
                        sandbox_e && *sandbox_e && std::string_view(sandbox_e) == "off";
                    const bool test_soft = aura::serve::is_residual_defer_soft_for_test();
                    const bool prod_lock = aura::serve::production_residual_policy_locked();
                    // Issue #2853 AC4: bump gauge when production lock is
                    // actively gating the policy (sandbox != off + production
                    // defaults active + not test override). Surfaces to
                    // query:mutation-boundary-hold-stats schema-2853.
                    if (prod_lock && !test_soft) {
                        aura::serve::g_production_residual_policy_lock_active_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (auto* gm = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                            gm->production_residual_policy_lock_active_total.fetch_add(
                                1, std::memory_order_relaxed);
                    }
                    // Default under production security defaults: clear
                    // (B path — availability-friendly). Sandbox / unit
                    // tests: soft (legacy behavior).
                    //
                    // Issue #2853 AC1: production lock (sandbox != off +
                    // production_defaults_active + not test override) →
                    // AURA_RESIDUAL_DEFER_POLICY=soft env is IGNORED. Only
                    // Clear (default) or Hard (explicit env) applies.
                    enum class ResidualPolicy { Soft, Clear, Hard };
                    ResidualPolicy policy = ResidualPolicy::Clear; // production default
                    if (dev_off || test_soft) {
                        // Soft path: sandbox=off or explicit test override
                        // (BOTH bypass the production lock — AC2).
                        policy = ResidualPolicy::Soft;
                    } else if (prod_lock) {
                        // Production lock: only Clear (default) or Hard
                        // (explicit AURA_RESIDUAL_DEFER_POLICY=hard or
                        // legacy AURA_HARD_RESIDUAL_DEFER=1). Soft env is
                        // IGNORED.
                        const char* policy_e =
                            ::aura::config::raw(::aura::config::Key::AURA_RESIDUAL_DEFER_POLICY);
                        const bool policy_hard_env =
                            policy_e && *policy_e && std::string_view(policy_e) == "hard";
                        const char* legacy_e =
                            ::aura::config::raw(::aura::config::Key::AURA_HARD_RESIDUAL_DEFER);
                        const bool legacy_hard = legacy_e && *legacy_e && legacy_e[0] != '0';
                        if (policy_hard_env || legacy_hard) {
                            policy = ResidualPolicy::Hard;
                        }
                        // else: stay Clear (production default — AC1).
                    } else {
                        // Non-production (no prod_defaults_active or sandbox=off
                        // — both bypass prod_lock): legacy env-based path
                        // honors hard / soft / clear env vars (no production
                        // lock enforcement).
                        const char* policy_e =
                            ::aura::config::raw(::aura::config::Key::AURA_RESIDUAL_DEFER_POLICY);
                        const bool policy_hard_env =
                            policy_e && *policy_e && std::string_view(policy_e) == "hard";
                        const char* legacy_e =
                            ::aura::config::raw(::aura::config::Key::AURA_HARD_RESIDUAL_DEFER);
                        const bool legacy_hard = legacy_e && *legacy_e && legacy_e[0] != '0';
                        if (policy_hard_env || legacy_hard) {
                            policy = ResidualPolicy::Hard;
                        } else if (policy_e && *policy_e && std::string_view(policy_e) == "soft") {
                            policy = ResidualPolicy::Soft;
                        }
                        // else: stay Clear (default).
                    }
                    if (policy == ResidualPolicy::Hard) {
                        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                            m->mutation_boundary_residual_defer_hard_fail_total.fetch_add(
                                1, std::memory_order_relaxed);
                        // Hard mode: fail closed so sticky defer never ships silent.
                        // Internal invariant, not a user-facing error. Debug enforce
                        // uses the cold contract; production NDEBUG leaves it off.
                        // The abort below is the release fail-closed path.
                        AURA_COLD_CONTRACT(residual == 0);
                        // NDEBUG strips the cold contract — still abort when hard policy requested.
                        // Issue #6183: live peer MutationHold is not residual here.
                        if (aura::gc_hooks::residual_defer_leftover())
                            std::abort();
                    } else if (policy == ResidualPolicy::Clear) {
                        // Issue #2600 + #2846: force residual clear + hold
                        // release + residual-after-exit closed loop. Shared
                        // exit helper matches soft fiber boundary path
                        // (orch_soft_boundary_exit). Idempotent under multi-
                        // fiber (CAS-based). Production denseness never
                        // leaves residual armed across outermost exit.
                        // #2296 lineage: close_residual_defer_after_exit →
                        // force_clear_residual_defer_for_evaluator →
                        // force_clear_all_gc_defer_for_evaluator +
                        // reconcile_gc_defer_bits_after_clear. Issue #2314: residual GcDeferReason
                        // interlock — Guard Phase 5 inline symbols
                        // (force_clear_all_gc_defer_for_evaluator, release_mutation_hold_defer,
                        // reconcile_gc_defer_bits_after_clear) preserved for #2296 contract rows
                        // check.
                        const auto after = aura::gc_hooks::close_residual_defer_after_exit(
                            static_cast<void*>(ev_), /*production_force=*/true);
                        aura::compiler::mutation_boundary_shared_exit(static_cast<void*>(ev_));
                        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                            const auto n = (after.clear.panic_depth_cleared > 0)
                                               ? after.clear.panic_depth_cleared
                                               : 1u;
                            m->mutation_boundary_residual_defer_forced_clear_total.fetch_add(
                                n, std::memory_order_relaxed);
                            if (after.residual_seen)
                                m->residual_defer_after_exit_total.fetch_add(
                                    1, std::memory_order_relaxed);
                        }
                    } else {
                        // Soft (sandbox / unit tests): no clear, no abort —
                        // residual metric bump above (legacy #2211) covers
                        // observe visibility. Issue #2931: Soft exits do NOT
                        // bump residual_defer_after_exit (helper or metrics
                        // twin) — the #2846 detection counter is
                        // production-only so every detection is matched by a
                        // clear invocation in the soak gate.
                        (void)aura::gc_hooks::close_residual_defer_after_exit(
                            static_cast<void*>(ev_), /*production_force=*/false);
                    }
                }
            }
        } else {
            // Issue #2846: outermost *failure* exit also closes residual
            // defer (success *and* failure). Partial recovery (failed +
            // checkpoint left armed) intentionally keeps defer — skip.
            // Other failures: production Clear force-clears; Soft observes.
            const bool partial_recovery =
                (had_panic_checkpoint_ && !panic_handled) ||
                (ev_->has_panic_checkpoint() &&
                 aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(ev_)));
            if (!partial_recovery) {
                const char* sandbox_e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
                const bool dev_off =
                    sandbox_e && *sandbox_e && std::string_view(sandbox_e) == "off";
                const bool test_soft = aura::serve::is_residual_defer_soft_for_test();
                const bool production_force = !(dev_off || test_soft);
                // Issue #6183: ignore active peer MutationHold; only this
                // exit's own leftover residual enters the policy block.
                if (aura::gc_hooks::residual_defer_leftover()) {
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                        m->mutation_boundary_residual_defer_total.fetch_add(
                            1, std::memory_order_relaxed);
                    const auto after = aura::gc_hooks::close_residual_defer_after_exit(
                        static_cast<void*>(ev_), production_force);
                    if (production_force)
                        aura::compiler::mutation_boundary_shared_exit(static_cast<void*>(ev_));
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                        if (production_force) {
                            const auto n = (after.clear.panic_depth_cleared > 0)
                                               ? after.clear.panic_depth_cleared
                                               : 1u;
                            m->mutation_boundary_residual_defer_forced_clear_total.fetch_add(
                                n, std::memory_order_relaxed);
                        }
                        // #2931: production-only detection (Soft observe
                        // covered by the legacy #2211 metric above).
                        if (production_force && after.residual_seen)
                            m->residual_defer_after_exit_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                    }
                }
            }
        }
        // Issue #2184: clear fiber-local held mirror after outermost exit.
        // fiber.cpp helper keeps TLS null-check + member call co-located —
        // required for ubsan-smoke (test_ir set-code Guard dtor on host
        // thread where g_current_fiber is null).
        aura::serve::publish_current_fiber_mutation_safety(
            Evaluator::active_mutation_stack_static().size(), /*held=*/false,
            defuse_version_at_enter_);
        // Issue #2956: outermost exit post-publish mirror canary (after
        // residual close + held=false publish). Nested skip via outermost.
        (void)aura_mutation_boundary_assert_mirrors_consistent(/*is_active=*/1,
                                                               /*expect_held=*/0,
                                                               /*check_process=*/1);
        // Issue #3894: delay workspace unlock + cascade drain until after
        // Moving compact (lock-held densify). invalidate_function still
        // takes mutate_mtx_ only after workspace release. Idempotent so
        // Soft / Moving-disabled still release at this site.
        bool workspace_released = false;
        auto release_workspace_then_drain_after_densify_ = [&]() {
            if (workspace_released)
                return;
            workspace_released = true;
            // Clear bool* before unlock so Guard ctor cannot race the store.
            ev_->outermost_mutation_success_flag_.store(nullptr, std::memory_order_release);
            // Issue #2121 / #6227: unlock matching acquire mode.
            if (region_mode_) {
                if (region_lock_.owns_lock()) {
                    region_shard_occ_clear(region_shard_);
                    region_lock_.unlock();
                    ev_->workspace_region_holders_[region_shard_].fetch_sub(
                        1, std::memory_order_relaxed);
                }
                if (shared_lock_.owns_lock())
                    shared_lock_.unlock();
            } else if (heap_slot_mode_) {
                if (shared_lock_.owns_lock())
                    shared_lock_.unlock();
            } else if (lock_.owns_lock()) {
                lock_.unlock();
            }
            // Issue #4407 / #4575: C-ABI lock_workspace_* under this Guard
            // only bumps adopt depth. The cancel unlock drops those layers.
            // The success drain calls invalidate_function, which acquires
            // Mutate. A leftover Workspace depth inverts (Mutate < Workspace).
            Evaluator::drain_workspace_adopt_layers_tls();
            aura::compiler::lock_order::on_release(aura::compiler::lock_order::Level::Workspace);
            // Issue #2812: post-Guard BFS invalidate_function drain.
            if (success)
                ev_->drain_cascade_bfs_invalidate();
            else
                ev_->clear_cascade_bfs_invalidate();
        };
        if (!aura::ast::moving_compact_enabled()) {
            // Issue #3955: sticky densify-off blinds Moving so Phase-5
            // would skip lock-held compact and unlock here; #3128 recover
            // then densifies with workspace already free. Keep the lock
            // through recover (GlobalExclusive unique / Region shared) and
            // release after the recover site. Soft / no sticky: unlock now.
            if (!(typed_audit::production_defaults_active() &&
                  aura::ast::moving_incomplete_remap_sticky_densify_off()))
                release_workspace_then_drain_after_densify_();
        } else if (rebind_light_skip_heavy_exit(*ev_) || heap_slot_quiet) {
            // Issue #4357: Moving is on, but a one-line Soft rebind does not
            // need an arena compact to publish the new body. Drain now so
            // the light invalidate still runs before the wrapper specialises.
            // The compact block below is skipped (same release lambda).
            release_workspace_then_drain_after_densify_();
        }
        // Issue #2347: clear TLS Guard-window reject count so multi-round
        // mutates do not accumulate a stale threshold across outermost
        // boundaries (Soft dashboard + Strict force-rollback both reset).
        aura::serve::mf_mailbox::clear_recv_boundary_reject_window();
        // Issue #2378 / #2511 / #2551 / #2849: outermost exit is the sole
        // place that reopens the mailbox deliverability window after the
        // #2849 mid-mutation push/fanout gate (note_mailbox_deferred_under_
        // boundary). Forces deferred drain under budget (hold-exit SLA).
        // Success + exception paths both hit this Phase-5 block (Guard dtor).
        // AC5: free when deferred_depth==0 (single relaxed load). Soft:
        // retain open depth + starvation bump; Strict/production:
        // force-resolve remaining + audit; residual after budget → hard
        // counter + Agent throttle flag (#2551). Wraps
        // note_mailbox_outermost_exit_drain (#2378 opportunity stamp).
        {
            // Issue #3775: drain / arm starvation on the holder's mailbox
            // bp_scope_id so cross-tenant mutate admits stay isolated.
            std::string_view drain_scope{};
            if (aura::serve::g_current_fiber != nullptr) {
                if (auto* mb = aura::serve::g_current_fiber->mailbox()) {
                    const auto s = mb->bp_scope_id();
                    if (!s.empty() && s != "-")
                        drain_scope = s;
                }
            }
            (void)aura::serve::mf_mailbox::drain_deferred_under_budget(/*budget_us=*/0,
                                                                       drain_scope);
        }
        ev_->unbind_yield_hook_evaluator();
        // Issue #2170: publish LayoutStamp at outermost exit (Phase 5).
        // Captures the post-mutation stamp (env_generation_ + defuse_version_
        // already bumped by exit_mutation_boundary; arena_gen + flat_gen
        // reflect the latest compact state). Companion publisher lives
        // at live_compact success path (compact_env_frames is a follow-up
        // — #2170 Phase 2 — wired through the same publish_layout_stamp()
        // helper so the last-stamp fields stay consistent regardless of
        // which path bumps the underlying generations).
        // Issue #4346: publish walks every env frame to restamp
        // env_gen_stamp_. A heap-slot write did not bump env_generation_
        // or defuse_version_, so the stamp is unchanged.
        if (!heap_slot_quiet)
            ev_->publish_layout_stamp();
        // Issue #2250: write current LayoutStamp into the current
        // Fiber (fence captured BEFORE unlock so a concurrent reemit
        // by another fiber of the same Evaluator is detectable at
        // Fiber::resume / refresh_stale_frames_after_steal). 6-field
        // POD copied by value (LayoutStamp is trivially copyable
        // per #2170 contract).
        // Issue #2436: LayoutStamp is published *after* Moving densify +
        // ShapeProfiler/IR dirty close (step 9 of post_compact_lifecycle.hh)
        // so shape_version + ir_soa_generation fences see post-compact truth.
        // Soft / no-compact still publishes once below (same POD cost).
        //
        // Issue #2256 + #2257: trigger Moving compaction after
        // outermost Guard exit (post-publish). Honors the pin-or-
        // remap hard contract: compact_all_moving_pinned() (issue #2266)
        // returns AdaptiveCompactResult with bytes_reclaimed_total +
        // pin_contract_held (verify_pins_under_moving_compact() is now
        // fail-closed and runs inside live_compact(Moving) per arena).
        // The compact path also bumps shape_version via
        // ShapeProfiler::on_arena_compact (per #2255/#2256); deopt-
        // storm enter (per #2257) bumps the same file-scope atomic
        // independently. Source-cite StormLevel facade integration
        // lives at #2094 lineage (StormLevel::None default; storm
        // enter → adaptive partial-relower threshold widens).
        // moving_compact_enabled lives in aura::ast (arena.ixx);
        // pin verify in aura::core::lifetime (lifetime_pin.ixx).
        bool pin_contract_held = true; // #2266 — default true (no Moving = contract held)
        // Issue #2353: true only when Moving densify actually relocated live objects
        // (Soft / empty densify → false → AC3 zero-cost revalidate early return).
        bool had_moving_densify = false;
        // Issue #2619: last densify window aggregates for Agent health surface.
        std::size_t densify_objects_moved = 0;
        std::size_t densify_untracked_kept = 0;
        bool densify_incomplete_remap = false;
        // Issue #3783: AdaptiveCompactResult blocked aggregate for unified success.
        bool densify_moving_blocked = false;
        std::size_t densify_root_remap_fails = 0;
        // Issue #2775: aggregate external roots registered via prep API that
        // were consumed by the last Moving densify window. Sourced from
        // AdaptiveCompactResult::external_roots_prep_registered_total and
        // forwarded to publish_last_moving_densify_window so Agent dashboards
        // observe caller compliance with "register all external roots before
        // Moving" contract. Pure observability — does not gate any
        // success / fail predicate (per AC4 additive-only).
        std::size_t densify_external_roots_prep_registered_cleared = 0;
        // Stash RootRemap axes for #2682 unified success predicate (lives
        // outside the moving_compact_enabled() block — compact_r is scoped
        // to that if-body).
        std::uint64_t densify_root_remap_stable_ref_fail = 0;
        std::uint64_t densify_root_remap_closure_capture_fail = 0;
        // Issue #2499 / #2559: densify-call RootRemap axis (last-call fail totals
        // == 0). Three-layer memory inventory: pin ∧ root_remap ∧ scan_fail.
        // Soft / no Moving → vacuous true. Used for DensifyConsistencyReport so
        // force_reason reports "root_remap" when only RootRemap fails (not "pin").
        bool densify_root_remap_call_ok = true;
        // Pin axis for the report (pin-verify only when RootRemap fails alone).
        bool densify_pin_axis_ok = true;
        // Issue #3782: densify-entry LCP block (hoisted so Phase-5 window
        // publish can mark the attempt fail-closed with objects_moved==0
        // without setting had_moving_densify — that flag still means
        // relocated live objects for invalidate/pairing).
        bool densify_entry_lcp_blocked = false;
        // Issue #4304: the guard is not movable. Armed only inside
        // moving_compact_enabled(); reset after the Phase-5 publish.
        // Null on Soft / Moving off — no in-flight store.
        std::unique_ptr<aura::core::densify_consistency::DensifyInFlightGuard>
            phase5_densify_inflight;
        // Issue #2497 / #2559: baseline ownership-scan fail counter BEFORE the
        // Moving densify window opens. Any fail delta across compact + pairing
        // + injected tests must suppress Phase 5 success the same way
        // pin_contract_held does (no path where scan fail is metrics-only —
        // mirrors #2266 fail-closed). Cross-layer inventory gate: #2559.
        std::uint64_t scan_fail_baseline = 0;
        // Issue #2595: untracked external roots counter baseline (#2495
        // source). Any growth during the densify window → untracked_ok=false
        // and the unified densify gate (overall_ok) fails. Same fail-closed
        // shape as the envframe scan baseline above. Closes the
        // half-green window where pin ok + root_remap ok + envframe ok but
        // any arena left untracked_kept_count > 0 after Moving relocate.
        std::uint64_t untracked_baseline = 0;
        // Issue #2595 / #3850: panic_residual_ok keys off the live Evaluator
        // PanicCheckpoint (has_panic_checkpoint), not process panic depth —
        // steal can clear defer while CP remains. Depth baseline kept for
        // observability only (no longer drives the success axis).
        std::uint32_t panic_depth_baseline = 0;
        if (aura::ast::moving_compact_enabled()) {
            if (rebind_light_skip_heavy_exit(*ev_) || heap_slot_quiet)
                goto rebind_light_skip_densify;
            // Issue #5871: the forced boundary window is only worth its
            // known-root registration when an arena actually crosses the
            // adaptive Moving threshold. Low-fragmentation mutation loops
            // used to re-walk every closure/EnvFrame slot on every tick.
            // A restore just replaced the image, so keep the window off
            // that boundary too. A live pin/guard/canary/panic keeps the
            // normal window: it must publish its soft-gate refuse instead
            // of disappearing. The skipped branch still runs the normal
            // in-flight/fold/release tail below (zero registration/relocate).
            const bool soft_gate = aura::core::lifetime::live_pin_count() != 0 ||
                                   aura::core::envframe_lifetime::active_guard_depth() != 0 ||
                                   aura::ast::moving_temp_canary_live_probe() ||
                                   aura::gc_hooks::should_defer_destructive_gc() ||
                                   aura::gc_hooks::evaluator_has_panic_checkpoint_probe();
            bool skip_densify = false;
            const bool pair_skip = ev_->consume_restore_pair_skip_next();
            if (ev_->restore_densify_skip_active()) {
                // The restore owns the boundary: its image copy leaves a
                // temporary canary/pin, but the rollback has just replaced
                // the workspace and a Moving window here only re-walks the
                // old image. Stamp so the paired KEEP does not immediately
                // pay the deferred window.
                skip_densify = true;
                ev_->note_restore_pair_skip_next();
                aura::ast::stamp_last_moving_compact_now();
            } else if (pair_skip) {
                // The paired KEEP boundary after a restore belongs to the
                // same trial; do not immediately re-walk the restored image.
                skip_densify = true;
            } else if (!soft_gate) {
                // Issue #6094 (P0): interactive single-define rebind_light_path
                // must not block synchronously on a full Moving densify window
                // even under default/production presets; maintenance densify
                // runs on non-light boundaries or explicit compact.
                if (ev_->rebind_light_path())
                    skip_densify = true;
                else if (ev_->arena_group_)
                    skip_densify = !ev_->arena_group_->moving_compact_due();
                else if (ev_->arena_)
                    skip_densify = !ev_->arena_->moving_compact_due();
            }
            // Issue #3238: densify while a mutation is still live (this
            // fiber depth or process-held count) must drop linear_fast_path
            // and dirty-root revalidate before compact relocates. Soft
            // observe. Quiet (depth==0, held==0): helper is two loads.
            // Issue #3361: helper runs the revalidate itself given ev_.
            if (typed_audit::note_densify_entry_under_live_mutation(ev_)) {
                // revalidate already done inside the helper (Issue #3361).
            }
            // Issue #2497: snapshot densify-ownership-scan fail baseline before
            // compact runs (covers compact callbacks + pairing + injected fails
            // across the entire Moving densify window).
            scan_fail_baseline = aura::core::envframe_lifetime::
                envframe_lifetime_densify_ownership_scan_fail_total();
            // Issue #2595: capture untracked + panic baselines for the
            // densify success gate. Both are read AFTER compact_all_moving_pinned
            // completes (paired with the envframe scan-fail baseline pattern
            // above) so any test injection or production callback that bumps
            // either counter during the densify window surfaces as
            // !untracked_ok / !panic_residual_ok.
            untracked_baseline =
                aura::ast::g_moving_untracked_external_roots_total.load(std::memory_order_relaxed);
            panic_depth_baseline =
                aura::gc_hooks::g_gc_defer_pending_panic_depth.load(std::memory_order_relaxed);
            // Issue #2889 / #2935: auto-register known intermediate buffers +
            // compiler external roots into the Moving densify window BEFORE
            // compact runs. Shared helper
            // Evaluator::register_known_moving_densify_root_slots() walks the
            // full inventory (workspace / mutate-target / current flat+pool,
            // WorkspaceTree layer slots, RootRemap stable + closure capture,
            // FFI opaque_heap_ aliases (#3057)). Soft / no Moving never
            // reaches here → zero extra work (AC5). Truly foreign
            // pointers stay unregistered → hard fail-closed preserved
            // (AC2). Additive counters only (AC4).
            // Issue #3185 AC1: consult last LifetimeConsistencyProof before
            // Moving densify entry. Production/Full only (Soft/Off zero-cost
            // per AC4 — stamped_total stays 0 in quiet path → present=false →
            // no consult). If last proof was stamped reject (e.g., concurrent
            // fiber's steal-complete arm), block relocation via the same
            // surface as pin_contract / moving_incomplete_remap (silent
            // fail-closed per AC4 — no new Soft/Off cost).
            //
            // Issue #3782: consult is eval-keyed (#3617 slots, #3634 shape).
            // On stamped reject, SKIP compact_all_moving_pinned (no relocate)
            // then fail the densify face — prior shape was post-move
            // success-gate poison (objects could move under reject LCP).
            if (typed_audit::production_defaults_active() ||
                typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
                auto poll =
                    aura::core::lifetime_consistency_proof::consult_last_lcp_for_densify_entry(
                        static_cast<const void*>(ev_));
                if (poll.present && !poll.would_allow_commit) {
                    densify_entry_lcp_blocked = true;
                    aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total()
                        .fetch_add(1, std::memory_order_relaxed);
                }
            }
            aura::ast::AdaptiveCompactResult compact_r{};
            // Issue #4576: arm before the pool_ slot publish.
            // Issue #3894: compact under workspace_mtx_ + densify-in-flight.
            // Issue #4304: armed before the LCP skip. Held through publish.
            phase5_densify_inflight =
                std::make_unique<aura::core::densify_consistency::DensifyInFlightGuard>(
                    static_cast<const void*>(ev_));
            if (!skip_densify) {
                (void)ev_->register_known_moving_densify_root_slots();
                if (!densify_entry_lcp_blocked) {
                    // Issue #5871: advance the cooldown for a real window.
                    aura::ast::stamp_last_moving_compact_now();
                    compact_r = ev_->arena_group_ ? ev_->arena_group_->compact_all_moving_pinned()
                                                  : aura::ast::AdaptiveCompactResult{};
                    if (compact_r.bytes_reclaimed_total > 0) {
                        if (auto* mm = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                            mm->arena_compact_deopt_triggered_total.fetch_add(
                                static_cast<std::uint64_t>(compact_r.bytes_reclaimed_total),
                                std::memory_order_relaxed);
                    }
                } else {
                    // Issue #3782: LCP block skips relocate.
                    compact_r.pin_contract_held = false;
                }
            }
            ev_->fold_remap_(compact_r, densify_entry_lcp_blocked);
            release_workspace_then_drain_after_densify_();
            pin_contract_held = compact_r.pin_contract_held && !densify_entry_lcp_blocked;
            had_moving_densify = compact_r.moved_live_objects;
            // Issue #3171: Moving densify success did not go through
            // unified_restamp(Densify), so invalidate_gen stayed matched
            // to the pre-densify green bind while layout already moved.
            // Advance gen immediately after relocate (before Phase-5
            // bookkeeping / TypeLinearCommitProof restamp) so
            // linear_fast_path_ok is false until a fresh stamp. Soft:
            // helper no-op (zero extra). Escape-gate path counter stays
            // on the Phase-5 note_escape_gate_clear_on_densify site.
            if (had_moving_densify) {
                // Issue #4252: pass ev_ so the owner's Occurrence persist
                // buffer is cleared with the face (TLS may be a peer / null).
                if (typed_audit::invalidate_fast_path_before_steal_densify_restamp(ev_)) {
                    const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
                    (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
                    aura_aot_record_deopt_on_steal();
                    // Issue #3482: Evaluator persist clear with the face drop.
                    // Do not restamp green here (#2938).
                    aura_clear_occurrence_persist_buffer(ev_);
                }
            }
            // Issue #2619: capture window aggregates for Agent densify-health.
            densify_objects_moved = compact_r.objects_moved_total;
            densify_untracked_kept = compact_r.untracked_kept_total;
            densify_incomplete_remap = compact_r.moving_incomplete_remap_any;
            // Issue #3783: real blocked flag for unified success (was hardcoded false).
            densify_moving_blocked = compact_r.moving_blocked_precondition_any;
            // Issue #4288: the #3857/#4066 canary soft-gate lives INSIDE each
            // arena's live_compact(Moving). A window whose ArenaGroup has no
            // registered arena (fresh evaluator / module arenas not yet
            // bound) runs no live_compact, so the process-wide inventory was
            // never consulted and the window published vacuous-green
            // (would_allow/pin true, production-hard throttle cleared) while
            // a temporary canary was live. Fold the inventory into the
            // window's blocked aggregate: same fail-closed contract,
            // arena-count independent. The arena path already refuses to
            // relocate under a live canary, so this ADDS no relocate skip;
            // it closes the zero-arena bookkeeping hole.
            if (!densify_moving_blocked && moving_temp_canary_live_()) {
                densify_moving_blocked = true;
                aura::core::densify_consistency::g_moving_blocked_temp_canary_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            // Issue #2775: prep-API aggregate from AdaptiveCompactResult →
            // local for the publish call below. See moving_densify_health.hh
            // for the additive snapshot.external_roots_prep_registered_last
            // field that surfaces this to Agent dashboards.
            densify_external_roots_prep_registered_cleared =
                compact_r.external_roots_prep_registered_total;
            // Issue #2749: split incomplete-remap observability.
            // Objects that participated in pin registry / linear roots /
            // RootRemap (auto-registered intermediates via GeneralObjectPin
            // wire paths #2709) remapped successfully → auto_registered.
            // Truly unknown external roots remain untracked_kept → still
            // force incomplete_remap / pin_contract fail-closed.
            if (compact_r.objects_moved_total > densify_untracked_kept) {
                aura::core::densify_consistency::g_moving_auto_registered_remapped_total.fetch_add(
                    static_cast<std::uint64_t>(compact_r.objects_moved_total -
                                               densify_untracked_kept),
                    std::memory_order_relaxed);
            }
            if (densify_untracked_kept > 0) {
                aura::core::densify_consistency::g_moving_still_untracked_incomplete_total
                    .fetch_add(static_cast<std::uint64_t>(densify_untracked_kept),
                               std::memory_order_relaxed);
            }
            densify_root_remap_stable_ref_fail =
                static_cast<std::uint64_t>(compact_r.root_remap_stable_ref_fail_total);
            densify_root_remap_closure_capture_fail =
                static_cast<std::uint64_t>(compact_r.root_remap_closure_capture_fail_total);
            densify_root_remap_fails = compact_r.root_remap_stable_ref_fail_total +
                                       compact_r.root_remap_closure_capture_fail_total;
            // Issue #2499: densify-call RootRemap fail axis (last-call totals
            // aggregated by compact_all_moving_pinned). live_compact already
            // folds non-zero fails into pin_contract_held at the densify source;
            // keep a defensive AND so AdaptiveCompactResult + Phase 5 always
            // share one Moving success gate (#2266 pin shape + #2497 scan).
            // Closes "pin ok + root_remap fail cumulative" mixed-signal gap
            // from 2026-07-31 production review 建议 5.
            // Keep compact_r.* == 0 form for #2559 AC3 source-cite linter.
            const bool root_remap_call_ok = compact_r.root_remap_stable_ref_fail_total == 0 &&
                                            compact_r.root_remap_closure_capture_fail_total == 0;
            pin_contract_held = pin_contract_held && root_remap_call_ok;
            // Stash axis for DensifyConsistencyReport below (force_reason).
            // When only RootRemap fails, pin_contract_held is false (unified)
            // but pin_ok for the report stays true so force_reason == root_remap
            // (not pin) — matches AC1 + densify_consistency priority table.
            densify_root_remap_call_ok = root_remap_call_ok;
            densify_pin_axis_ok = root_remap_call_ok ? pin_contract_held : true;
            if (!pin_contract_held) {
                // Issue #2266 AC2: contract failed — bump fail counter + do not
                // publish success metrics as if contract held. Optional env
                // AURA_MOVING_PIN_CONTRACT=hard forces hard-fail (default
                // hard under production security defaults per #2256 / #2266).
                if (auto* mm = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                    mm->moving_compact_pin_contract_fail_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                const char* contract_env =
                    ::aura::config::raw(::aura::config::Key::AURA_MOVING_PIN_CONTRACT);
                const bool hard_fail =
                    (contract_env != nullptr && std::string(contract_env) == "hard");
                if (hard_fail) {
                    std::fprintf(stderr, "[#2266] Moving pin contract failed under "
                                         "AURA_MOVING_PIN_CONTRACT=hard — aborting\n");
                    std::abort();
                }
                // Soft mode: log + continue (do not publish success metrics below).
                std::fprintf(stderr, "[#2266] Moving pin contract failed (soft mode) — "
                                     "suppressing success metrics\n");
            }
        }
    rebind_light_skip_densify:;
        // Issue #2266 AC2: do NOT publish success metrics if pin contract failed.
        // (Gated on pin_contract_held — false suppresses outermost_exit_phase5_unlock
        // + outermost_exit_order_complete so Agents see the contract miss, not a
        // false success.)
        //
        // Issue #2341: compute DensifyConsistencyReport once at densify
        // success (after RootRemap + pin verify + closure remount).
        // Gate the same success metrics on overall_ok() — mirrors the
        // pin_contract_held gating above. Bumps unified fail counter
        // on !overall_ok() (per-axis fail counters remain additive).
        //
        // Issue #2353: after pin verify, ordered Linear+Type revalidate
        // composes into densify_consistency.linear_ok / type_ok. Soft /
        // empty densify / no linear → early true (AC3 zero cost). Fail
        // suppresses Phase 5 success via overall_ok() (AC2 fail-closed).
        aura::core::densify_consistency::DensifyConsistencyReport densify_consistency;
        // Issue #2499: pin_ok is pin-verify axis only when RootRemap alone fails
        // (densify_pin_axis_ok); unified pin_contract_held still gates success.
        densify_consistency.pin_ok = densify_pin_axis_ok;
        // Issue #2595: untracked_ok = no moving_incomplete_remap delta during
        // the densify window. Soft / no Moving → vacuous true. The untracked
        // axis catches #2495 half-green (pin_ok true + any arena leaving
        // untracked_kept_count > 0 after relocate_tracked_objects_for_moving_).
        // Read the delta AFTER compact_all_moving_pinned + pairing (any
        // injection during either window bumps g_moving_untracked_external_roots_total).
        const auto untracked_after =
            aura::ast::g_moving_untracked_external_roots_total.load(std::memory_order_relaxed);
        const bool untracked_ok = !had_moving_densify || (untracked_after <= untracked_baseline);
        densify_consistency.untracked_ok = untracked_ok;
        // Issue #2595 / #3850: panic_residual_ok = !ev->has_panic_checkpoint()
        // OR gc_deferred_for_evaluator. Process panic depth alone is wrong —
        // steal can clear orphan defer while the Evaluator CP is still live
        // (Moving gate uses evaluator_has_panic_checkpoint_probe; this axis
        // must agree). Soft leftover: CP kept + defer cleared → !ok (observe).
        (void)panic_depth_baseline; // observability snapshot only (#3850)
        const bool panic_cp_live_now = ev_->has_panic_checkpoint();
        const bool panic_deferred_now =
            aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(ev_));
        const bool panic_residual_ok = !panic_cp_live_now || panic_deferred_now;
        densify_consistency.panic_residual_ok = panic_residual_ok;
        // Issue #2353: linear_ok + type_ok from post-densify revalidate
        // (pin-subsumed linear pin verify remains in pin_ok; this is the
        // ownership + type axis complementary to #2341 object-axis).
        const bool linear_type_ok =
            pin_contract_held ? ev_->run_post_densify_linear_type_revalidate(had_moving_densify)
                              : false;
        densify_consistency.linear_ok = linear_type_ok;
        densify_consistency.type_ok = linear_type_ok;
        // Issue #2609: hard-AND linear force sticky + residual GcDefer into
        // densify success (same pure gate as steal-complete). Soft / no
        // production: metric-only observe when axes fail but keep Soft
        // vacuous axes unless overall densify already fails closed.
        // Production or Hard densify contract: force linear_ok / panic axis
        // so Phase 5 cannot publish half-green success.
        {
            // Issue #6183: the panic_residual axis is THIS Evaluator/Guard's
            // own live PanicCheckpoint + panic defer state, never the
            // process-wide defer bitmask. Concurrent MutationBoundaryGuards
            // hold process-wide MutationHold; reading defer_reasons_snapshot()
            // here counted a peer Guard's live hold as panic residual and
            // failed every concurrent densify with "panic_residual".
            // panic_residual_ok is already computed from ev_->has_panic_checkpoint()
            // and gc_deferred_for_evaluator(ev_) (#3850 formula above), so a
            // real orphaned checkpoint (live CP + no evaluator defer) still
            // yields ResidualGcDefer and fails closed.
            const bool residual_zero = panic_residual_ok;
            // Type fence applied later on Moving success; for densify gate
            // evaluate residual + linear first (type fence is step after).
            const auto axis = ev_->evaluate_linear_type_provenance_hard_and(
                residual_zero, /*type_fence_applied=*/true);
            const char* densify_contract_env =
                ::aura::config::raw(::aura::config::Key::AURA_DENSIFY_CONTRACT);
            const bool hard_densify = typed_audit::production_defaults_active() ||
                                      (densify_contract_env != nullptr &&
                                       std::string_view(densify_contract_env) == "hard");
            if (axis != Evaluator::LinearTypeProvenanceAxis::Ok) {
                if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                    if (hard_densify) {
                        m->steal_densify_linear_type_hard_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        m->steal_densify_linear_type_last_fail_axis.store(
                            static_cast<std::uint8_t>(axis), std::memory_order_relaxed);
                        if (axis == Evaluator::LinearTypeProvenanceAxis::LinearForcePending) {
                            m->steal_densify_linear_type_fail_linear_total.fetch_add(
                                1, std::memory_order_relaxed);
                            densify_consistency.linear_ok = false;
                        } else if (axis == Evaluator::LinearTypeProvenanceAxis::ResidualGcDefer) {
                            m->steal_densify_linear_type_fail_residual_total.fetch_add(
                                1, std::memory_order_relaxed);
                            densify_consistency.panic_residual_ok = false;
                        }
                    } else {
                        m->steal_densify_linear_type_soft_observe_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
        }
        // Issue #2365 / #2368: densify-success closed-loop. Soft / no Moving
        // densify → root_remap / closure / envframe vacuous true (zero cost).
        // Moving + unified contract held → force_densify_remap_pairing() encodes
        // permanent order (do not open-code steps 3–5 here — pairing is never
        // optional):
        //   1 RootRemap probe (inside densify) → last_root_remap_any_fail
        //   2 pin verify (pin_contract_held above)
        //   3 EnvFrame live-ref transfer
        //   4 closure remount scan
        //   5 dual-epoch restamp (always last before report)
        //   6 report axes from pairing result + linear_type_ok
        // Issue #2361: real envframe_ok remains ownership scan + dual-epoch.
        if (had_moving_densify && pin_contract_held) {
            // Issue #2368: single forced pairing entry (order encoded in body).
            const auto pairing = ev_->force_densify_remap_pairing();
            // Issue #2497: re-check scan fail counter after pairing. Any delta
            // since the Moving densify baseline (compact + pairing + injected
            // fails) suppresses envframe_ok — same fail-closed shape as
            // pin_contract_held gating at #2266 / #2341 AC2.
            const auto scan_fail_after = aura::core::envframe_lifetime::
                envframe_lifetime_densify_ownership_scan_fail_total();
            const bool scan_fail_delta = (scan_fail_after > scan_fail_baseline);
            // Issue #2499: AND densify-call RootRemap fail totals into axis.
            densify_consistency.root_remap_ok = pairing.root_remap_ok && densify_root_remap_call_ok;
            densify_consistency.closure_remount_ok = pairing.closure_remount_ok;
            // Issue #2497: scan_fail_delta ANDs into envframe_ok. Pairing already
            // checks within-pairing delta — this gate widens the window so a
            // pre-pairing inject (test helper) or compact-callback fail also
            // suppresses.
            // Issue #2599: production-only gating — under production
            // (production_defaults_active()), scan_fail_delta forces
            // envframe_ok=false (commit barrier rejects outermost commit;
            // force_rollback_suggestion: EnvFrameDensifyOwnership). Under
            // Soft / sandbox=off, scan_fail_delta bumps
            // densify_ownership_scan_fail_total counter but keeps
            // envframe_ok=true (AC2 metric-only, no forced rollback solely
            // from EnvFrame axis). Phase 5 success still gated via
            // overall_ok() at #2266 site.
            {
                const bool prod_for_densify = typed_audit::production_defaults_active();
                const bool envframe_block = prod_for_densify && scan_fail_delta;
                densify_consistency.envframe_ok =
                    pairing.envframe_ok && linear_type_ok && !envframe_block;
            }
            aura::core::densify_consistency::note_last_densify_dual_epoch_ok(pairing.dual_epoch_ok);
            aura::core::densify_consistency::note_last_densify_remap_pairing_forced(pairing.forced);
        } else if (had_moving_densify) {
            // Issue #3372: Moving densify ran but unified pin contract
            // failed. The densify-call RootRemap axis is real (the call
            // ran); the EnvFrame / closure-remount / dual-epoch axes are
            // NOT — pairing did not run, so Steal LCP would otherwise AND
            // a vacuous-green EnvFrame on a window that never ran the
            // ownership scan. Fail-closed last-call so Steal hard-AND
            // cannot be true solely from a vacuous EnvFrame axis. The
            // Soft / empty branch below keeps vacuous-true (zero-cost).
            densify_consistency.root_remap_ok = densify_root_remap_call_ok;
            densify_consistency.closure_remount_ok = false;
            densify_consistency.envframe_ok = false;
            aura::core::densify_consistency::note_last_densify_dual_epoch_ok(false);
            aura::core::densify_consistency::note_last_densify_remap_pairing_forced(false);
            // Issue #3612: pin-contract fail forces the remount axes false
            // without running the pairing — same remount-last-zero outcome
            // as the JIT residual walks (#3548). A still-green
            // TypeLinearCommitProof must not survive a failed Moving
            // densify window. Share the existing strip (Quiet outcome +
            // invalidate_gen advance; helper self-gates Soft / Off to
            // observe-only, and Soft takes the vacuous-true branch below
            // so it never reaches this path — AC3).
            if (typed_audit::production_defaults_active() ||
                typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)
                typed_audit::strip_green_face_on_remount_last_zero();
        } else {
            // Soft / empty densify: vacuous axes (do not read stale
            // last_root_remap or cumulative closure fails).
            densify_consistency.root_remap_ok = true;
            densify_consistency.closure_remount_ok = true;
            densify_consistency.envframe_ok = true;
            aura::core::densify_consistency::note_last_densify_dual_epoch_ok(true);
            // Soft never forced pairing (agents distinguish Soft vacuous
            // from Moving forced-ok).
            aura::core::densify_consistency::note_last_densify_remap_pairing_forced(false);
        }
        // Publish last densify axes for query:lifetime-contract-snapshot.
        // Issue #2376: last-call envframe + closure are the production
        // contract (not cumulative / not force-true under Moving). Soft
        // vacuous true is published only on the Soft branch above.
        // Call-seq bumps every Phase 5 report so Agents detect stale samples.
        using aura::core::densify_consistency::kDensifyEnvframeFailLinearType;
        using aura::core::densify_consistency::kDensifyFailNone;
        aura::core::densify_consistency::note_last_densify_root_remap_ok(
            densify_consistency.root_remap_ok);
        // Envframe fail code: Soft → 0; Moving pairing set ownership/dual;
        // linear_type composition can force envframe_ok false with code 3.
        std::uint8_t env_fc = kDensifyFailNone;
        if (!densify_consistency.envframe_ok) {
            if (had_moving_densify && pin_contract_held && !linear_type_ok &&
                aura::core::densify_consistency::last_densify_envframe_fail_code() ==
                    kDensifyFailNone) {
                env_fc = kDensifyEnvframeFailLinearType;
            } else {
                env_fc = aura::core::densify_consistency::last_densify_envframe_fail_code();
            }
        }
        aura::core::densify_consistency::note_last_densify_envframe_ok(
            densify_consistency.envframe_ok, env_fc);
        const std::uint8_t cl_fc =
            densify_consistency.closure_remount_ok
                ? kDensifyFailNone
                : aura::core::densify_consistency::last_densify_closure_fail_code();
        aura::core::densify_consistency::note_last_densify_closure_remount_ok(
            densify_consistency.closure_remount_ok, cl_fc);
        aura::core::densify_consistency::bump_last_densify_call_seq();
        // Issue #3617: mirror this evaluator's fresh densify result into its
        // keyed slot (values just noted process-wide on this thread).
        aura::core::densify_consistency::note_last_densify_result_for(
            static_cast<void*>(ev_), aura::core::densify_consistency::last_densify_envframe_ok(),
            aura::core::densify_consistency::last_densify_dual_epoch_ok());
        // Issue #2619: publish Agent-visible Moving densify health window.
        // Soft/no densify → vacuous healthy (would-allow-mutate=true). Production
        // hard (#2596) + incomplete remap → agent_throttle (orch refuse mutate).
        //
        // Issue #3128: production auto-recover before throttle. Under
        // production_defaults_active() + sticky armed, call
        // this->recover_moving_sticky_densify_off(retry_densify=true) —
        // re-register known roots, clear sticky (or stay armed on failure),
        // optional one-shot densify. On success the retry densify's
        // internal publish handles the window + throttle update, so we
        // skip the manual publish below (idempotent with the retry's
        // already-published state). On failure sticky re-arms and the
        // retry's publish sets the throttle (fail-closed — AC2). Soft/Off:
        // zero extra work (auto-recover not attempted; manual publish
        // unchanged from before). Agents that already call recover
        // explicitly are unaffected (sticky is already clear when they
        // re-enter Phase-5 → auto-recover gate skips — AC4).
        if (!heap_slot_quiet && !heap_slot_mode_) {
            const bool incomplete =
                densify_incomplete_remap || !untracked_ok || densify_untracked_kept > 0;
            bool auto_recover_attempted = false;
            bool recovery_deferred = false;
            bool recovery_not_due = false;
            if (typed_audit::production_defaults_active() &&
                aura::ast::moving_incomplete_remap_sticky_densify_off()) {
                // Issue #5918: only pay the walk + retry densify when an
                // arena is due; otherwise leave the trap and publish blocked.
                // recover_moving_sticky_densify_off only relocates through
                // an arena group; a lone arena_ has nothing to retry.
                const bool recovery_due =
                    ev_->arena_group_ && ev_->arena_group_->moving_compact_due_under_recovery();
                // Issue #5918: a live pin / guard / temp canary / panic gate
                // makes the retry densify refuse after it has already walked
                // the inventory. Leave the trap armed without the walk; the
                // next unblocked due boundary heals it.
                const bool recovery_soft_gated =
                    aura::core::lifetime::live_pin_count() != 0 ||
                    aura::core::envframe_lifetime::active_guard_depth() != 0 ||
                    aura::ast::moving_temp_canary_live_probe() ||
                    aura::gc_hooks::should_defer_destructive_gc() ||
                    aura::gc_hooks::evaluator_has_panic_checkpoint_probe();
                if (recovery_due && !recovery_soft_gated) {
                    auto r = ev_->recover_moving_sticky_densify_off(/*retry_densify=*/true);
                    // Issue #4067: skip this publish only when the retry
                    // densify already published (success clears throttle;
                    // incomplete advances the window seq). A recover that
                    // did not densify still publishes the Phase-5 window.
                    auto_recover_attempted = r.densify_retried;
                    (void)r;
                } else {
                    recovery_deferred = true;
                    recovery_not_due = !recovery_due;
                }
            }
            if (!auto_recover_attempted) {
                // Issue #3782: LCP skip publishes had=true, pin=false.
                const bool blocked = densify_moving_blocked;
                const bool publish_had = had_moving_densify || densify_entry_lcp_blocked || blocked;
                const bool pin_for_publish =
                    pin_contract_held && densify_consistency.pin_ok && !blocked;
                // Issue #5918: deferred recovery publishes the blocked face.
                const bool publish_had_final = publish_had || recovery_deferred;
                const bool pin_for_publish_final = pin_for_publish && !recovery_deferred;
                aura::core::moving_densify_health::publish_last_moving_densify_window(
                    publish_had_final, pin_for_publish_final, incomplete,
                    static_cast<std::uint64_t>(densify_objects_moved),
                    static_cast<std::uint64_t>(densify_untracked_kept),
                    static_cast<std::uint64_t>(densify_root_remap_fails),
                    static_cast<std::uint64_t>(densify_external_roots_prep_registered_cleared),
                    // Issue #4928 / #5151: a blocked window that moved nothing
                    // is not a stale heap. Pre-relocate gates set the incomplete
                    // bit and force pin false before any object moves; requiring
                    // a clear incomplete bit republished an apply-red window and
                    // armed the throttle. LCP-blocked stays fail-closed.
                    densify_moving_blocked && !densify_entry_lcp_blocked && !had_moving_densify &&
                        densify_objects_moved == 0 && densify_root_remap_fails == 0);
                // Issue #5922: not-due means no arena needs Moving. The
                // blocked publish above still arms the agent throttle, which
                // would then refuse every later mutate until fragmentation
                // crosses the due threshold. Moving stays off (sticky trap
                // armed); mutations do not need its admission hedge.
                if (recovery_not_due)
                    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
            }
        }
        // Issue #4304: in-flight drops only after this publish. When the
        // retry already published, recover's guard cleared the bit and
        // this reset is empty. Soft never armed the pointer.
        phase5_densify_inflight.reset();
        // Issue #3955: sticky recover densify ran lock-held; release now
        // (idempotent with #3894 happy-path unlock after compact).
        release_workspace_then_drain_after_densify_();
        // Issue #4288: soft-gate blocked is folded into the publish above.
        // Issue #2975: production hard gate on every outermost Phase-5 exit
        // (success *and* non-intentional-failure). Shared residual leftover
        // predicate with steal-complete (#2546 / #2890). Soft observe-only
        // (never force-clear or fail). Composes with #2932 hold-budget
        // fail-closed (independent counters; both can fire on one exit).
        // Intentional partial recovery keeps residual armed — skip.
        {
            const bool partial_recovery =
                (!success && had_panic_checkpoint_ && !panic_handled) ||
                (ev_->has_panic_checkpoint() &&
                 aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(ev_)));
            if (!partial_recovery) {
                const char* sandbox_e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
                const bool dev_off =
                    sandbox_e && *sandbox_e && std::string_view(sandbox_e) == "off";
                const bool test_soft = aura::serve::is_residual_defer_soft_for_test();
                const bool residual_force = !(dev_off || test_soft);
                const bool fail_closed =
                    typed_audit::production_defaults_active() && residual_force;
                const bool pin_ok = pin_contract_held && densify_consistency.pin_ok;
                const bool incomplete =
                    densify_incomplete_remap || !untracked_ok || densify_untracked_kept > 0;
                const auto gate = aura::gc_hooks::gate_outermost_exit_residual_and_pin(
                    static_cast<void*>(ev_), residual_force, pin_ok, incomplete, fail_closed);
                if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                    if (residual_force && gate.residual.residual_seen) {
                        m->residual_defer_after_exit_total.fetch_add(1, std::memory_order_relaxed);
                        // Matched clear invocation (#2931): the gate's
                        // production close must land in forced_clear too,
                        // even when the policy block above saw residual==0
                        // (concurrent re-arm between the two snapshots).
                        const auto n = (gate.residual.clear.panic_depth_cleared > 0)
                                           ? gate.residual.clear.panic_depth_cleared
                                           : 1u;
                        m->mutation_boundary_residual_defer_forced_clear_total.fetch_add(
                            n, std::memory_order_relaxed);
                    }
                    if (gate.hard_fail)
                        m->residual_after_exit_hard_fail_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                    if (!pin_ok)
                        m->pin_contract_fail_on_exit_total.fetch_add(1, std::memory_order_relaxed);
                }
                if (gate.hard_fail) {
                    // Fail-closed for agents: flip the caller flag even if
                    // ev_->outermost_mutation_success_flag_ was already
                    // cleared earlier in Phase 5. #2932 may already have
                    // flipped it — both reasons compose.
                    success_flag_store(flag_, false);
                    ev_->mark_outermost_mutation_failed();
                }
            }
        }
        // Issue #2979: outermost Phase-5 consume of layered-evidence
        // force-Full pending. Success *and* non-intentional-failure
        // (skip intentional partial recovery — residual stays armed).
        // Quiet (pending==0): one exchange, no extra audit. If consumed
        // → one-shot Full invariant sample before allow-commit / trail.
        // HARD env consume stamps force_reason; default is sample.
        // not hard-reject of the current commit
        {
            const bool partial_recovery_a = !success && had_panic_checkpoint_ && !panic_handled;
            if (!partial_recovery_a) {
                const bool layered_diverge_force =
                    aura::compiler::consume_layered_evidence_diverge_force_full();
                const bool layered_diverge_hard =
                    aura::compiler::consume_layered_evidence_diverge_hard_reject();
                if (layered_diverge_force) {
                    aura::compiler::note_layered_evidence_diverge_force_full_sample();
                    ev_->ensure_mutation_invariants();
                }
                if (layered_diverge_hard &&
                    (typed_audit::production_defaults_active() ||
                     typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
                    ev_->last_mutate_error_ = "layered-evidence-diverge";
                }
            }
        }
        // Issue #2682: single unified Moving success predicate — folds all
        // 5 conditions (moving_blocked_precondition / pin_contract_held /
        // root_remap fails / untracked_kept_count > 0 when objects_moved > 0)
        // into one boolean. Replaces the scattered local-variable checks
        // that previously lived inline. Bumps process-wide
        // g_moving_unified_success_total / g_moving_unified_fail_total for
        // Agent dashboards. AC3 Soft / observe-only: predicate runs in all
        // modes (no behavior change for Soft — counters bump either way).
        // Issue #3783: pass AdaptiveCompactResult blocked aggregate — hardcoded
        // false left vacuous-green unified success on blocked Moving windows
        // (pin still true / objects_moved==0). Soft/Off observe-only counters.
        const bool moving_unified_success =
            aura::core::moving_densify_health::compute_moving_unified_success(
                /*moving_blocked_precondition=*/densify_moving_blocked, pin_contract_held,
                /*root_remap_stable_ref_fail_total=*/densify_root_remap_stable_ref_fail,
                /*root_remap_closure_capture_fail_total=*/densify_root_remap_closure_capture_fail,
                /*objects_moved=*/static_cast<std::uint64_t>(densify_objects_moved),
                /*untracked_kept_count=*/static_cast<std::uint64_t>(densify_untracked_kept));
        if (moving_unified_success) {
            aura::ast::g_moving_unified_success_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2905 / #3123 AC3: Phase-5 aggregated green clears
            // sticky only after a healthy Moving window: unified success
            // AND zero untracked AND !incomplete AND pin held. Soft / no
            // densify windows leave sticky alone. Incomplete windows must
            // not clear (unified_success can ignore untracked when
            // objects_moved==0 — require untracked==0 explicitly).
            if (had_moving_densify && densify_untracked_kept == 0 && !densify_incomplete_remap &&
                pin_contract_held) {
                aura::ast::clear_moving_incomplete_remap_sticky_densify_off_reason(
                    aura::ast::kStickyClearPhase5Green);
            }
        } else if (had_moving_densify) {
            // Only bump fail when densify actually ran (vacuous healthy on
            // Soft / no-densify windows stays out of the fail counter).
            aura::ast::g_moving_unified_fail_total.fetch_add(1, std::memory_order_relaxed);
        }
        if (!densify_consistency.overall_ok()) {
            // Issue #2341 AC2: unified fail — mirror pin_contract_held
            // gating above. Bump fail counter; optional hard abort
            // when AURA_DENSIFY_CONTRACT=hard (aligns RootRemap hard
            // contract pattern at root_remap_pass.ixx:380).
            aura::core::densify_consistency::bump_densify_consistency_fail_total();
            // Issue #2595: unified gate fail counter (additive schema key
            // densify_unified_gate_fail_total). Bumps in lockstep with the
            // existing g_densify_consistency_fail_total so production
            // dashboards can distinguish the new half-green axes (untracked,
            // panic_residual) from the legacy #2341 axes (pin / linear /
            // type / root_remap / closure / envframe).
            aura::core::densify_consistency::bump_densify_unified_gate_fail_total();
            const char* contract_env =
                ::aura::config::raw(::aura::config::Key::AURA_DENSIFY_CONTRACT);
            const bool hard_fail = (contract_env != nullptr && std::string(contract_env) == "hard");
            if (hard_fail) {
                std::fprintf(stderr,
                             "[#2341] Densify consistency contract failed: %s "
                             "(AURA_DENSIFY_CONTRACT=hard) — aborting\n",
                             densify_consistency.force_reason());
                std::abort();
            }
            std::fprintf(stderr,
                         "[#2341] Densify consistency contract failed (soft mode): %s "
                         "— suppressing success metrics\n",
                         densify_consistency.force_reason());
        }
        if (pin_contract_held && densify_consistency.overall_ok()) {
            // Issue #2673: hard-path lock — densify → linear-root consistency
            // scan (refine #2642). Under prod/Full, mismatch forces
            // force_linear_rollback(LinearDensifyRootMismatch) instead of
            // advancing Phase 5 success metrics. Under Soft, observe counter
            // bumps (no force). linear_ops_present short-circuits zero cost
            // when no linear-typed binding / held linear root exists (AC3).
            // AC4: existing densify_consistency.overall_ok() AND preserved
            // (scan is additional, not replacement). AC5: #2664 external-root
            // hard-fail lives on a separate authority path.
            //
            // Issue #2673: chaos + linter self-coverage lives in the
            // chaos_soak_and_linter test
            // (tests/compiler/test_densify_ownership_scan_fail_gate.cpp). 64 fibers × mutate linear
            // × densify — every prod-path scan forces force_linear_rollback (no silent continue).
            //
            // Issue #2854: same-transaction order — rebind + scan + stamp must
            // be one atomic story. Read the rebind report (file-scope atomic
            // populated by ownership_rebind_after_remap at #2708 call site
            // line 845 above), then decide outcome:
            //   - rebind_fail (production mismatch — #2708 returns false under
            //     production_lock; the had_mismatch Soft flag is set on the
            //     report but Soft does not fail the function call) → Reject
            //   - scan_mismatch + prod_lock → Reject (force_linear_rollback +
            //     stamp REJECT proof)
            //   - scan_mismatch + Soft → Stamped (observe only — no force,
            //     proof can remain success per Soft contract; #2854 AC3)
            //   - all good → Stamped (success proof with post-remap
            //     linear_root_count via the new
            //     build_type_linear_commit_proof_from_live_with_outcome
            //     overload).
            // Quiet (no rebind attempted, had_rebind=false) → no counter
            // bump; save_hygiene_checkpoint's stamp reads current state and
            // stays additive (AC4 zero-cost short-circuit preserved).
            const bool densify_scan_mismatch =
                ev_->scan_linear_roots_after_densify(linear_ops_present_local);
            const auto rebind_report_a = aura::compiler::last_ownership_rebind_report_v_read();
            const bool rebind_fail = rebind_report_a.had_rebind && !rebind_report_a.rebind_ok;
            const bool prod_lock_a = typed_audit::production_defaults_active();
            const char* sandbox_a = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
            const bool dev_off_a = sandbox_a && *sandbox_a && std::string_view(sandbox_a) == "off";
            const bool prod_lock_eff = prod_lock_a && !dev_off_a;
            const bool reject_path = rebind_fail || (densify_scan_mismatch && prod_lock_eff);
            // Issue #3346 AC2: refuse densify Phase-5 green stamp if
            // mid_abort_authority is outstanding for this mid (abort-restore
            // still in the rehydrate → rebind → stamp window). Soft: helper
            // returns false (slot never armed). Not folded into
            // reject_path — outstanding is not a densify scan mismatch
            // (no force_linear_rollback).
            const bool densify_abort_outstanding =
                typed_audit::mid_abort_authority_outstanding(typed_audit::join_audit_and_se_mid(0));
            if (densify_abort_outstanding)
                typed_audit::g_mid_abort_authority_mismatch_total.fetch_add(
                    1, std::memory_order_relaxed);
            // Issue #2910 / #2842: fence (prune + rehydrate) BEFORE freezing
            // goal truth for TypeLinearCommitProof so green densify stamps
            // see restored OccurrenceGoals when a prior outermost success
            // persisted a snapshot. Same-epoch second fence below is free.
            // Soft / no Moving: skip (zero cost).
            if (had_moving_densify) {
                if (void* m = ev_->compiler_metrics())
                    aura::compiler::note_escape_gate_clear_on_densify(m);
                // Issue #3171: invalidate_gen already advanced at compact
                // relocate (same TU, had_moving_densify). This site remains
                // the #2507 escape-clear + #2552 type-fence pair.
                ev_->note_type_freshness_after_steal_or_densify();
                // Issue #3985: IR cache source_to_ir_map / content latch is
                // pre-densify. Production/Full refuse clean-hit + partial peel
                // until store_define_v2. Soft/Off: no extra map walk. Abort
                // densify still uses force_ir_cache_dirty_after_abort.
                if ((typed_audit::production_defaults_active() ||
                     typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) &&
                    ev_->densify_ir_cache_map_invalid_fn_)
                    ev_->densify_ir_cache_map_invalid_fn_();
            }
            // Issue #2842 / #2910: freeze CS truth after rehydrate (prefer
            // non-empty live_goal_count + fingerprint on green path).
            // Issue #3346 AC2: note commit TC for last-look (stack-TC
            // fingerprint consults must not leak into this TLS).
            void* tc_handle = ev_->commit_type_checker_handle();
            typed_audit::note_stamp_last_look_tc(tc_handle);
            const auto densify_goal_truth = freeze_proof_goal_truth_from_type_checker(tc_handle);
            // Issue #2981: same-txn bind — rehydrate miss + empty CS goals
            // under production/Full must stamp would_allow_commit=false
            // (force_reason 11) so trail Success cannot hold a green proof.
            // Prefer CS truth (#2842). Soft: helper false.
            const bool empty_fence = typed_audit::occurrence_empty_after_fence_blocks_proof(
                densify_goal_truth.live_goal_count);
            // Issue #3778: densify join mid joins the same SSOT as
            // Occurrence / Typed / SE (session_mid / join helper).
            // Soft/Off still load defuse into densify_stamp_mid
            // (#2717). Issue #4564 does not pass that mid as the proof epoch.
            const bool densify_hard =
                typed_audit::production_defaults_active() ||
                typed_audit::get_strategy() == typed_audit::AuditStrategy::Full;
            const std::uint64_t densify_join_mid =
                session_mid_at_enter_ != 0
                    ? session_mid_at_enter_
                    : typed_audit::join_audit_and_se_mid(
                          typed_audit::g_last_stamped_audit_mid.load(std::memory_order_relaxed));
            const std::uint64_t densify_stamp_mid =
                densify_hard ? densify_join_mid
                             : ev_->defuse_version_.load(std::memory_order_acquire);
            // Issue #4564: proof epoch slot is the Mutation epoch.
            // densify_stamp_mid stays the #3778 session join mid;
            // the builder stamps audit_mid from the TLS boundary note.
            (void)densify_stamp_mid;
            const auto densify_epoch = ::aura::core::current_mutation_epoch();
            if (reject_path || empty_fence || densify_abort_outstanding) {
                // Mismatch detected → force_linear_rollback bumps
                // linear_densify_scan_mismatch_total and sets
                // deny_kind=linear-densify-root-mismatch. Do NOT advance
                // Phase 5 success metrics below. Stamp REJECT proof
                // (would_allow_commit=false, linear_ok=false) so no
                // success proof can outlive this failed rebind on the
                // same exit (#2854 AC2).
                if (reject_path)
                    ev_->force_linear_rollback("densify-phase5-linear-scan");
                (void)typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                    densify_epoch,
                    /*would_allow_commit=*/false, /*linear_ok=*/false,
                    densify_goal_truth.live_goal_count, densify_goal_truth.goal_fingerprint,
                    densify_goal_truth.from_cs,
                    empty_fence                 ? 11u
                    : densify_abort_outstanding ? 16u
                                                : static_cast<std::uint32_t>(-1));
                if (empty_fence)
                    typed_audit::g_type_linear_proof_reject_empty_after_fence_total.fetch_add(
                        1, std::memory_order_relaxed);
                if (reject_path) {
                    typed_audit::g_type_linear_proof_reject_after_rebind_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (auto* gm = static_cast<CompilerMetrics*>(ev_->compiler_metrics_))
                        gm->type_linear_proof_reject_after_rebind_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                }
                typed_audit::publish_type_linear_proof_outcome(
                    typed_audit::kTypeLinearProofOutcomeReject);
                // Issue #3032: rehydrate-miss / reject → drop fast-path +
                // force hot deopt so in-flight Move/Drop re-checks.
                if (typed_audit::invalidate_fast_path_on_rehydrate_miss()) {
                    const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
                    (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
                    aura_aot_record_deopt_on_steal();
                }
            } else if (!densify_scan_mismatch) {
                // Success path (rebind ok + scan pass — AC1): stamp
                // success proof with post-remap linear_root_count via
                // the new overload. Bump cumulative stamp counter +
                // same-transaction-order success counter. Advance Phase-5
                // success metrics.
                // Issue #3032: bind EnvFrame/occurrence fingerprint before
                // a new green stamp after successful rehydrate.
                if (densify_goal_truth.live_goal_count > 0 && densify_goal_truth.from_cs)
                    typed_audit::note_rehydrate_success_bind(densify_goal_truth.live_goal_count,
                                                             densify_goal_truth.goal_fingerprint);
                const auto densify_proof =
                    typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                        densify_epoch,
                        /*would_allow_commit=*/true, /*linear_ok=*/true,
                        densify_goal_truth.live_goal_count, densify_goal_truth.goal_fingerprint,
                        densify_goal_truth.from_cs);
                // Issue #3346 AC1: last-look inside the builder can still
                // reject (fingerprint / goals / linear_root / outstanding).
                if (!densify_proof.would_allow_commit) {
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeReject);
                    if (typed_audit::invalidate_fast_path_on_rehydrate_miss()) {
                        const auto gen = typed_audit::rehydrate_miss_invalidate_gen_v_read();
                        (void)aura_jit_walk_active_closures(gen == 0 ? 1 : gen);
                        aura_aot_record_deopt_on_steal();
                    }
                } else {
                    typed_audit::g_type_linear_proof_stamped_after_rebind_total.fetch_add(
                        1, std::memory_order_relaxed);
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeStamped);
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                        m->outermost_exit_phase5_unlock_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                        m->outermost_exit_order_complete_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                        m->type_linear_proof_stamped_after_rebind_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            } else {
                // Soft scan mismatch (no production lock) → observe only
                // (no force_linear_rollback per #2673 contract). Stamp
                // success proof with the explicit outcome (would_allow_commit=true,
                // linear_ok=true) — #2854 AC3 Soft inject → observe path
                // (no production lock regression; Soft mismatch is
                // documented in the g_ownership_rebind_last_had_mismatch
                // atomic from #2708, not in the proof). Bump success
                // counter so dashboards see the ordered stamp.
                const auto densify_soft_proof =
                    typed_audit::build_type_linear_commit_proof_from_live_with_outcome(
                        densify_epoch,
                        /*would_allow_commit=*/true, /*linear_ok=*/true,
                        densify_goal_truth.live_goal_count, densify_goal_truth.goal_fingerprint,
                        densify_goal_truth.from_cs);
                if (!densify_soft_proof.would_allow_commit) {
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeReject);
                } else {
                    typed_audit::g_type_linear_proof_stamped_after_rebind_total.fetch_add(
                        1, std::memory_order_relaxed);
                    typed_audit::publish_type_linear_proof_outcome(
                        typed_audit::kTypeLinearProofOutcomeStamped);
                    if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                        m->type_linear_proof_stamped_after_rebind_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
            }
            // Issue #2888: stamp unified LifetimeConsistencyProof once on
            // the outermost densify success path. Composes envframe (#2711)
            // + type-linear (#2854) + pin (#2265) + layout (#2170) +
            // residual (#2846) into one Agent-visible proof; publishes the
            // compact process-wide last-proof atomic set for high-frequency
            // Agent poll. Quiet path (no densify) never reaches here → AC3
            // zero extra atomics on the quiet path. Read-only aggregation
            // (make_lifetime_consistency_proof never bumps counters).
            {
                using aura::core::envframe_lifetime::snapshot_envframe_lifetime_proof;
                using aura::core::lifetime_consistency_proof::make_lifetime_consistency_proof;
                using aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof;
                const auto efl = snapshot_envframe_lifetime_proof();
                const auto layout = ev_->current_layout_stamp();
                const auto proof = make_lifetime_consistency_proof(
                    efl.hold_gen, efl.compact_gen, efl.scans_run, efl.densify_scan_total,
                    efl.densify_scan_fail, efl.hold_gen_mismatch_total,
                    typed_audit::last_type_linear_proof_outcome_v_read(),
                    typed_audit::last_proof_linear_root_count_v_read(),
                    typed_audit::type_linear_proof_stamped_after_rebind_total_v_read(),
                    typed_audit::type_linear_proof_reject_after_rebind_fail_total_v_read(),
                    aura::core::lifetime::lifetime_pin_contract_fail_total(),
                    aura::core::lifetime::lifetime_pin_remap_miss_total(), layout.arena_gen,
                    layout.flat_gen, layout.env_gen,
                    aura::gc_hooks::residual_defer_after_exit_total(), efl.mutation_epoch);
                stamp_lifetime_consistency_proof(proof);
                // Issue #3617: key the same proof on this evaluator's identity.
                aura::core::lifetime_consistency_proof::stamp_lifetime_consistency_proof_for(
                    static_cast<void*>(ev_), proof);
            }
            // Issue #2507 / #2552 / #2910: escape-clear + type fence already
            // ran above (before TypeLinearCommitProof freeze) under Moving
            // densify success. Second fence would be same-epoch zero cost;
            // omit to keep Phase-5 exit lean. Soft densify / no Moving: never
            // entered the pre-stamp fence (zero cost preserved).
            // Issue #2360: the post-densify ownership-exit scan at the
            // Moving densify success site (Phase 5) is wired by #2361
            // (envframe_ok computation above) — single call site, no
            // duplicate scan here.
        }
        // Issue #2436: single ordered lifecycle close (steps 7–10).
        // Densify core (1–6) already finished above. Compact hook may have
        // already run IR dirty sync (step 7) + ShapeProfiler (step 8);
        // pass already_done so the orchestrator does not re-run them.
        // Soft densify → soft_skip; pin fail → pin_fail; Moving success → run.
        // LayoutStamp re-publish AFTER compact + shape/IR so fiber resume
        // fences observe post-compact shape_version + ir_soa_generation
        // (lifecycle step 9). publish + set_resume stay adjacent
        // (#2250 Phase 5 ordering proximity) inside the orchestrator hooks.
        // Issue #2892: single ordered post-compact close entry — all
        // densify success paths route through run_post_compact_close
        // (pin restamp → EnvFrame scan → rebind/stamp → residual audit
        // → LayoutStamp publish); no out-of-band order drift.
        {
            using namespace aura::core::post_compact_lifecycle;
            PostCompactCloseInput close_in{};
            close_in.had_moving_densify = had_moving_densify;
            close_in.pin_contract_held = pin_contract_held;
            close_in.densify_gate_ok = pin_contract_held && densify_consistency.overall_ok();
            // service.ixx compact notify already force_soa_instruction_dirty_sync
            // + note_lifecycle_ir_sync when compact hooks fire.
            close_in.ir_sync_already_done = true;
            close_in.shape_already_done = true;
            PostCompactCloseHooks close_hooks{};
            close_hooks.ctx = static_cast<void*>(ev_);
            // Issue #4346: the orchestrator always invokes this hook.
            // Heap-slot quiet already skipped the Phase-5 publish above;
            // leaving the hook set walks every env frame a second time.
            if (!heap_slot_quiet) {
                close_hooks.publish_layout_stamp = [](void* c) noexcept {
                    static_cast<Evaluator*>(c)->publish_layout_stamp();
                };
            }
            close_hooks.set_fiber_resume_stamp = [](void* c) noexcept -> bool {
                auto* ev = static_cast<Evaluator*>(c);
                auto* cur_fiber = aura::serve::g_current_fiber;
                if (!cur_fiber)
                    return false;
                const auto stamp = ev->current_layout_stamp();
                cur_fiber->set_resume_layout_stamp(stamp.arena_id, stamp.arena_gen, stamp.flat_gen,
                                                   stamp.mutation_epoch, stamp.env_gen,
                                                   stamp.defuse_version, stamp.shape_version,
                                                   stamp.ir_soa_generation);
                return true;
            };
            close_hooks.read_shape_version = [](void* /*c*/) noexcept -> std::uint64_t {
                return aura::compiler::shape::current_global_shape_version();
            };
            close_hooks.read_ir_soa_generation = [](void* /*c*/) noexcept -> std::uint64_t {
                return aura::compiler::current_ir_soa_generation_fence();
            };
            // Issue #2436 AC4: orchestrated stamp publish after densify close.
            (void)run_post_compact_close(close_in, close_hooks);
        }
        // Issue #2364: PanicCheckpoint residual × densify closed loop.
        // After densify (success or fail leaving evaluator live), residual
        // Panic defer must not outlive a cleared checkpoint; a still-live
        // checkpoint re-arms defer. Soft / no densify / no panic → free.
        // densify_attempted: Moving was enabled this exit (compact call ran).
        {
            const bool densify_attempted = aura::ast::moving_compact_enabled();
            // Checkpoint may still be live on partial recovery (failed +
            // !auto_rollback) or if densify raced a concurrent save.
            const bool has_cp = ev_->has_panic_checkpoint();
            const auto audit = aura::gc_hooks::audit_panic_defer_after_densify(
                static_cast<void*>(ev_), has_cp, densify_attempted);
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics_)) {
                if (!audit.free_path)
                    m->panic_defer_after_densify_total.fetch_add(1, std::memory_order_relaxed);
                if (audit.cleared)
                    m->panic_defer_after_densify_cleared_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                if (audit.rearmed)
                    m->panic_defer_after_densify_rearmed_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                if (audit.hard_fail)
                    m->panic_defer_after_densify_hard_fail_total.fetch_add(
                        1, std::memory_order_relaxed);
            }
            (void)audit;
        }
    } else {
        // Nested: depth_slot-- (outermost deferred this to phase 5).
        // Review 2026-12-10: host-only, same pairing as the ctor ++.
        if (!on_fiber_enter_ && slot)
            (*slot)--;
    }
    // Issue #241 residual: partial-recovery panic path still needs handling
    // if we did not commit/restore above (failed + !auto_rollback).
    if (outermost && had_panic_checkpoint_ && !panic_handled) {
        // Leave checkpoint alive for retry (pre-#241 / #2120 partial recovery).
        // Issue #2364: densify already audited above when outermost; if
        // densify was skipped (nested), re-arm is still owned by the live
        // checkpoint + existing GC defer arm from save_panic_checkpoint.
        (void)0;
    }
    // Issue #417 / #1766: verify stack/depth-slot consistency
    // after boundary exit (cross-TU drift detection).
    // ensure_mutation_invariants / ensure_hygiene_violation_detection
    // / probe_arena_auto_policy_on_boundary_exit are all noexcept
    // (Issue #1766) — they cannot throw past remaining dtor work
    // without std::terminate. try/catch is intentionally not used.
    ev_->ensure_mutation_invariants();
    // Issue #422: hygiene violation detection hook on
    // Guard exit (mutate paths record attempts at block).
    ev_->ensure_hygiene_violation_detection();
    // Issue #2674: layered evidence-coherence invariant on MutationBoundary
    // outermost exit. Compares g_dead_coercion_ast_elided_with_evidence_total
    // vs ir_narrow + meta_stamps; observe-only diverge counter under Soft/
    // Sampled (no hard-reject). Zero cost when no evidence path (pure atomic
    // loads + conditional atomic add when invariant holds). Coarse boundary
    // placement amortizes across multiple AST/IR elisions per mutate.
    //
    // IR narrow counter lives in opt_registry (optimization_passes module);
    // coercion_map.ixx can't import it (cyclic graph), so caller snapshots
    // it here and passes the value. Snapshot is fine because the invariant
    // only cares about monotonic divergence (ir_narrow + meta_stamps are
    // monotonically non-decreasing per process lifetime).
    const auto ir_narrow_evidence_hits_snapshot =
        ::aura::compiler::opt_registry::dead_coercion_ir_narrow_evidence_hits.load(
            std::memory_order_relaxed);
    const auto layered_diverge_delta =
        aura::compiler::check_layered_evidence_coherence(ir_narrow_evidence_hits_snapshot);
    // Issue #2719 / #2912 / #2979: Full/production hard gate on layered
    // evidence diverge (#2674 residual). Default production arm: set
    // force-full-pending so the *next* outermost Phase-5 exit consumes
    // it (#2979) and forces a Full invariant sample. Opt-in HARD env:
    // also arm hard-reject-pending (Phase-5 consume stamps force_reason
    // "layered-evidence-diverge"). Soft/Sampled: observe-only — #2674
    // (no force-armed bump, no flag). Zero cost when diverge_delta == 0.
    // Destructor-safe: atomics only (#1766).
    if (layered_diverge_delta > 0 &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        ::aura::compiler::g_layered_evidence_diverge_force_armed_total.fetch_add(
            layered_diverge_delta, std::memory_order_relaxed);
        ::aura::compiler::g_layered_evidence_diverge_force_full_pending.store(
            1, std::memory_order_relaxed);
        if (::aura::compiler::layered_diverge_hard_enabled()) {
            ::aura::compiler::g_layered_evidence_diverge_hard_reject_total.fetch_add(
                layered_diverge_delta, std::memory_order_relaxed);
            ::aura::compiler::g_layered_evidence_diverge_hard_reject_pending.store(
                1, std::memory_order_relaxed);
        }
    }
    // Issue #464: bump the ArenaGroup
    // auto_compact_guard_call_count_ counter on
    // every guard dtor (the closed-loop signal for
    // long AI sessions). The actual
    // auto_compact_with_safety() call is wired in
    // #464 follow-up commits (Cycle 2) when the
    // fiber-safety check + safe-point integration
    // are in place. For now: counter only.
    // Issue #464: bump the ArenaGroup
    // auto_compact_guard_call_count_ counter on
    // every outermost guard exit (the closed-loop
    // signal for long AI sessions). The actual
    // auto_compact_with_safety() call is wired in
    // #464 follow-up commits (Cycle 2) when the
    // fiber-safety check + safe-point integration
    // are in place. For now: counter only.
    //
    // We bump on every outermost exit (regardless
    // of success) so the agent can monitor
    // mutation attempts (success + failure). The
    // success/failure distinction is a #464
    // follow-up. The counter is the precondition
    // that the AI Agent can monitor.
    if (outermost && ev_->arena_group_) {
        // Issue #4346: a heap-slot write did not allocate AST. The probe
        // compacts every loaded module arena (std/hash.aura and the rest)
        // and that walk is linear in program size on each vector-set!.
        if (!heap_slot_quiet)
            ev_->probe_arena_auto_policy_on_boundary_exit(success);
    }
    // Issue #490 / #1503: proactive Evaluator tag_arity_index
    // maintenance on successful outermost Guard exit:
    //   - EagerAfterMutate: always rebuild/sync
    //   - Lazy + warm index: auto incremental sync so the next
    //     query:pattern after self-mutate stays O(dirty), not a
    //     surprise O(N) full rebuild on large ASTs
    if (outermost && success && ev_->workspace_flat_) {
        const bool eager = ev_->pattern_index_policy_ == PatternIndexPolicy::EagerAfterMutate;
        const bool warm_lazy = ev_->pattern_index_policy_ == PatternIndexPolicy::Lazy &&
                               ev_->tag_arity_index_is_warm();
        if (eager || warm_lazy) {
            if (warm_lazy)
                ev_->bump_pattern_index_auto_warm_syncs();
            ev_->build_tag_arity_index(
                static_cast<std::uint8_t>(eager ? PatternIndexRebuildTrigger::EagerMutate
                                                : PatternIndexRebuildTrigger::LazyQuery));
        }
    }
    // Issue #1252: post-mutate linear ownership revalidate on
    // successful outermost Guard exit (#672 path made mandatory).
    // Issue #3440: persist helper moved before exit_mutation_boundary
    // so persist-reject can flip success into the existing abort_restore
    // SSOT. This block is post-restore: persist-reject never reaches it
    // (success already false). Happy persist already ran (no second write).
    if (outermost && success) {
        ev_->bump_linear_post_mutate_enforcement();
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
            m->mutation_boundary_linear_revalidations.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (outermost && !success) {
        if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
            m->mutation_boundary_steal_recoveries.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #3004: Full audit / TIMEOUT / reject — discard provisional
        // OccurrenceGoal live table; no query:type authority.
        if (auto* tc = static_cast<TypeChecker*>(ev_->commit_type_checker_handle())) {
            const auto dropped = tc->discard_provisional_occurrence_snapshot();
            if (dropped > 0)
                aura::compiler::typed_audit::note_occurrence_provisional_discard(dropped);
        }
        // Issue #3170: clear occurrence persist buffer on outermost abort
        // (uniform enforcement — no half-written state survives).
        aura_clear_occurrence_persist_buffer(ev_);
        ev_->clear_type_export_authority();
        // Issue #3472: Phase-5 densify may re-stamp a green face after
        // abort_restore. Re-clear so last_proof_outcome stays Reject
        // until the next outermost green stamp (AC1). Idempotent when
        // abort_restore already cleared (had_face false).
        typed_audit::clear_type_linear_commit_proof_on_abort();
        typed_audit::publish_type_linear_proof_outcome(typed_audit::kTypeLinearProofOutcomeReject);
    } else if (!outermost) {
        // Issue #3082: nested/mid success or fail never persist and never
        // grant. Occurrence stays provisional; query:type is in-flight
        // until the outermost Guard freezes the snapshot (#2938 helper).
        // Do not discard live goals here — that would wipe outermost-still-
        // open work; outermost && !success remains the sole discard (#3004).
        // Issue #3170: clear any half-written persist buffer (AC2 uniform
        // enforcement — abort/nested must not leave half-written state).
        // Quiet path (no buffer entries / Soft) -> 0.
        aura_clear_occurrence_persist_buffer(ev_);
        ev_->note_type_export_inflight();
    }
    // Issue #1255: on Guard exit, if hygiene drift was seen,
    // force DefUseIndex sync before releasing the boundary.
    if (outermost && ev_->workspace_flat_) {
        const auto dirty = ev_->workspace_flat_->mark_dirty_upward_call_count();
        if (dirty > 0) {
            if (auto* m = static_cast<CompilerMetrics*>(ev_->compiler_metrics())) {
                m->pattern_hygiene_defuse_sync_on_guard.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // Issue #2222: drop fiber-local LinearEnforce Strict hold after
    // linear revalidate / exit probes so mid-boundary IR still saw
    // require_complete. Process Soft (if any) is restored effectively.
    if (linear_enforce_strict_pushed_) {
        aura::core::provenance::mutation_boundary_pop_linear_enforce_strict();
        linear_enforce_strict_pushed_ = false;
    }
    // Issue #2640: production Restricted periodic epoch-invariant soft walk.
    // Hook is internally rate-limited via steady_ms_now + period_ms, so even
    // called on every outermost success-exit the amortized cost is bounded
    // (mode != Soft / sandbox=off / disabled take a fast no-op skip path).
    if (outermost && success)
        aura_periodic_epoch_invariant_walk_if_due();
    // Issue #2928: outermost success BoundaryExit residual remount tick
    // (after deferred drain above). Amortizes residual MustDeopt when
    // reemit-success sync walk was missed. Soft / budget=0 → zero walk.
    // Issue #3886: skip if the quiet pipeline already ticked this exit.
    if (outermost && success) {
        // Issue #3910: bump exit gen BEFORE coalesce so a peer/pipeline
        // quiet tick cannot steal this BoundaryExit's slot (#3886
        // same-exit coalesce still holds — this exit owns the new gen).
        // Issue #4024: exit gen is per-Evaluator (TLS readiness key); peer
        // BoundaryExit cannot coalesce-steal another eval's quiet tick.
        aura_residual_remount_note_boundary_exit();
        const auto b = aura_residual_remount_budget_default();
        if (b > 0)
            (void)aura_residual_remount_tick_coalesce(b);
        // Issue #2950: pure-anon background remount drain (safe site).
        // Empty queue → single relaxed load. Never steal-complete (#2715).
        if (aura_pure_anon_bg_pending() > 0) {
            const auto max_n = aura_sync_remount_pure_anon_budget_base();
            if (max_n > 0)
                aura_pure_anon_bg_remount_drain(
                    max_n); // Issue #3323: RenderFastExit MUST still drain when pending
        }
        // Issue #3323: drain is not gated on !render_fast.
        // Soft / budget=0: max_n==0, no drain.
    } else if (outermost && !success) {
        aura_residual_remount_note_boundary_exit();
        // Issue #3342: success-BoundaryExit is the primary drain (above).
        // Failure-dominated / boundary-sparse HF mutate never reaches it,
        // so MustDeopt + epoch-poisoned pure-anon starve. Bounded
        // production amortize: pending ≥ pressure thresh or overflow
        // advanced since last heal → residual tick + drain. Soft /
        // budget=0 is one production_defaults load inside the helper.
        // steal-complete still does not drain (#2715).
        aura_pure_anon_maybe_heal_starved();
    }
    // Issue #3248 / #3026: residual-force stale watchdog on any
    // outermost exit (success or fail). Failure-dominated mutate must
    // still age toward #3096 auto-heal. Remount / drain stay
    // success-only above except #3342 starved heal. Soft / Off is one
    // production_defaults load. Playbook stays observe-only.
    if (outermost) // Issue #3248
        aura_hot_update_observe_residual_force_stale();
    // Issue #2727: clear the durable per-Fiber evaluator_id so stale
    // steals cannot observe a previous evaluator. Only outermost
    // guards own the id (nested guards inherit it); clear happens at
    // the very end of the dtor so any in-flight steal sees the id
    // throughout the Guard lifetime. Atomic store nullptr (release).
    if (is_outermost_ && aura::serve::g_current_fiber) {
        aura::serve::g_current_fiber->clear_evaluator_id();
        // Issue #3617: drop the core-side TLS mirror with the fiber field.
        aura::gc_hooks::set_current_eval_identity(nullptr);
    }
    // Issue #3312: last writer of restamp_eager_ on nested production
    // success. exit_mutation_boundary cascade / wrap restamp_all can
    // refill the full-tree eager face after the early thin cone.
    if (!outermost && success && ev_ && ev_->workspace_flat_ &&
        g_tls_nested_hot_cone_from != ~std::size_t{0} &&
        (typed_audit::production_defaults_active() ||
         typed_audit::get_strategy() == typed_audit::AuditStrategy::Full)) {
        restamp_nested_thin_hot_cone(*ev_->workspace_flat_, g_tls_nested_hot_cone_from);
        g_tls_nested_hot_cone_from = ~std::size_t{0};
    }
    if (region_key_saved_) {
        aura::core::fiber_ctx::active().mutation_region_key = prior_region_key_;
        region_key_saved_ = false;
    }
    // unique_lock destructor runs automatically here.
}
// ── enable_fine_rollback (instance) ──────────────────────────────────────
void Evaluator::MutationBoundaryGuard::enable_fine_rollback() noexcept {
    if (!ev_ || !ev_->workspace_flat_)
        return;
    auto& stack = ev_->active_mutation_stack();
    if (stack.empty())
        return;
    auto& cp = stack.back();
    if (cp.fine_rollback)
        return;
    cp.fine_rollback = true;
    cp.sym_id_snapshot = ev_->workspace_flat_->snapshot_sym_id();
    cp.param_snapshot = ev_->workspace_flat_->snapshot_param_columns();
    fine_rollback_ = true;
}
// ── move (#1767) ─────────────────────────────────────────────────────────
Evaluator::MutationBoundaryGuard::MutationBoundaryGuard(MutationBoundaryGuard&& o) noexcept
    : had_panic_checkpoint_(o.had_panic_checkpoint_)
    , fine_rollback_(o.fine_rollback_)
    , atomic_batch_active_(o.atomic_batch_active_)
    , suppress_bump_(o.suppress_bump_)
    , hold_slo_observe_(o.hold_slo_observe_) // #5275 before is_outermost (decl order)
    , is_outermost_(o.is_outermost_)
    , fiber_id_(o.fiber_id_) // Issue #3552: before session_mid (declaration order)
    , session_mid_at_enter_(o.session_mid_at_enter_) // #2944
    , region_mode_(o.region_mode_)
    , heap_slot_mode_(o.heap_slot_mode_)
    , region_shard_(o.region_shard_)
    , admitted_region_key_(o.admitted_region_key_)
    , admitted_cone_mask_(o.admitted_cone_mask_)
    , prior_region_key_(o.prior_region_key_)
    , region_key_saved_(o.region_key_saved_)
    , inert_(o.inert_)
    , enter_ts_(std::move(o.enter_ts_))
    , uncaught_at_enter_(o.uncaught_at_enter_)
    // Issue #2090: propagate defuse snapshot across move; the new owner
    // keeps the same dirty-detection horizon as the source guard.
    , defuse_version_at_enter_(o.defuse_version_at_enter_)
    , dirty_upward_at_enter_(o.dirty_upward_at_enter_)
    , render_fast_exit_(o.render_fast_exit_)
    , linear_enforce_strict_pushed_(o.linear_enforce_strict_pushed_)
    , cancel_force_released_(o.cancel_force_released_)
    , inbody_force_exited_(o.inbody_force_exited_)
    , nested_linear_keep_(std::move(o.nested_linear_keep_))
    , nested_linear_keep_armed_(o.nested_linear_keep_armed_)
    , ev_(o.ev_)
    , owned_flag_(o.owned_flag_)
    , flag_(o.flag_ == &o.owned_flag_ ? &owned_flag_ : o.flag_)
    , mutate_lock_(std::move(o.mutate_lock_)) // Issue #5472: before the locks, destroyed after
    , lock_(std::move(o.lock_))
    , shared_lock_(std::move(o.shared_lock_))
    // Issue #3268: unique_lock is move-only. Copy would not compile
    // and a copyable wrapper would double-unlock on both dtors.
    // Moved-from owns nothing; source dtor is a no-op.
    , region_lock_(std::move(o.region_lock_)) {
    o.had_panic_checkpoint_ = false;
    o.fine_rollback_ = false;
    o.atomic_batch_active_ = false;
    o.suppress_bump_ = false;
    o.is_outermost_ = false;
    o.session_mid_at_enter_ = 0; // #2944 ownership transferred
    o.region_mode_ = false;
    o.heap_slot_mode_ = false;
    o.region_shard_ = 0;
    o.admitted_region_key_ = 0;
    o.admitted_cone_mask_ = 0;
    o.prior_region_key_ = 0;
    o.region_key_saved_ = false;
    o.inert_ = false;
    o.enter_ts_.reset();
    o.defuse_version_at_enter_ = 0;
    o.dirty_upward_at_enter_ = 0;
    o.render_fast_exit_ = false;
    o.linear_enforce_strict_pushed_ = false; // ownership transferred; do not double-pop
    o.cancel_force_released_ = false;
    o.inbody_force_exited_ = false;
    o.nested_linear_keep_.clear();
    o.nested_linear_keep_armed_ = false;
    o.uncaught_at_enter_ = 0;
    o.ev_ = nullptr;
    o.flag_ = nullptr;
    // region_lock_ already moved-from (owns_lock()==false); source dtor no-op.
    // Issue #3268: TLS rebind after member moves + source reset. Safe
    // because this ctor is noexcept; a throwing member move would leave
    // g_tls_outermost_guard pointing at the source. Keep noexcept.
    if (is_outermost_ && !inert_)
        g_tls_outermost_guard = this;
}
Evaluator::MutationBoundaryGuard&
Evaluator::MutationBoundaryGuard::operator=(MutationBoundaryGuard&& o) noexcept {
    if (this != &o) {
        // Issue #1767: full release of *this via move-to-local
        // so ~MutationBoundaryGuard runs (depth, lock, metrics,
        // checkpoint). exit_mutation_boundary alone would miss
        // the depth-slot decrement.
        if (ev_) {
            MutationBoundaryGuard doomed{std::move(*this)};
            (void)doomed;
        }
        had_panic_checkpoint_ = o.had_panic_checkpoint_;
        fine_rollback_ = o.fine_rollback_;
        atomic_batch_active_ = o.atomic_batch_active_;
        suppress_bump_ = o.suppress_bump_;
        is_outermost_ = o.is_outermost_;
        session_mid_at_enter_ = o.session_mid_at_enter_; // #2944
        region_mode_ = o.region_mode_;
        heap_slot_mode_ = o.heap_slot_mode_;
        region_shard_ = o.region_shard_;
        admitted_region_key_ = o.admitted_region_key_;
        admitted_cone_mask_ = o.admitted_cone_mask_;
        prior_region_key_ = o.prior_region_key_;
        region_key_saved_ = o.region_key_saved_;
        inert_ = o.inert_;
        enter_ts_ = std::move(o.enter_ts_);
        uncaught_at_enter_ = o.uncaught_at_enter_;
        defuse_version_at_enter_ = o.defuse_version_at_enter_;
        dirty_upward_at_enter_ = o.dirty_upward_at_enter_;
        render_fast_exit_ = o.render_fast_exit_;
        linear_enforce_strict_pushed_ = o.linear_enforce_strict_pushed_;
        cancel_force_released_ = o.cancel_force_released_;
        inbody_force_exited_ = o.inbody_force_exited_;
        nested_linear_keep_ = std::move(o.nested_linear_keep_);
        nested_linear_keep_armed_ = o.nested_linear_keep_armed_;
        ev_ = o.ev_;
        owned_flag_ = o.owned_flag_;
        flag_ = (o.flag_ == &o.owned_flag_) ? &owned_flag_ : o.flag_;
        mutate_lock_ = std::move(o.mutate_lock_); // Issue #5472
        lock_ = std::move(o.lock_);
        shared_lock_ = std::move(o.shared_lock_);
        region_lock_ = std::move(o.region_lock_);
        o.session_mid_at_enter_ = 0;
        o.had_panic_checkpoint_ = false;
        o.fine_rollback_ = false;
        o.atomic_batch_active_ = false;
        o.suppress_bump_ = false;
        o.is_outermost_ = false;
        o.region_mode_ = false;
        o.heap_slot_mode_ = false;
        o.region_shard_ = 0;
        o.admitted_region_key_ = 0;
        o.admitted_cone_mask_ = 0;
        o.prior_region_key_ = 0;
        o.region_key_saved_ = false;
        o.inert_ = false;
        o.enter_ts_.reset();
        o.defuse_version_at_enter_ = 0;
        o.dirty_upward_at_enter_ = 0;
        o.render_fast_exit_ = false;
        o.linear_enforce_strict_pushed_ = false;
        o.cancel_force_released_ = false;
        o.inbody_force_exited_ = false;
        o.nested_linear_keep_.clear();
        o.nested_linear_keep_armed_ = false;
        o.uncaught_at_enter_ = 0;
        o.ev_ = nullptr;
        o.flag_ = nullptr;
    }
    return *this;
}
// ── Issue #2099: HygieneCheckpoint save / restore ─────────────────────
//
// Agent-visible primitives for what-if / self-evo rollback semantics.
// Captures the FlatAST metadata columns (marker_ / provenance_ /
// dirty_ / macro_dirty_ from #1893 snapshot_metadata_columns) plus a
// freshness token (defuse_version_, macro_introduced_count_, flat
// generation, fiber thread id). Restoring rolls back to pre-save
// state without tearing down the parent MutationBoundary's
// structural topology (children_ / parent_ / children_snapshot
// stay valid; only the hygiene-relevant metadata columns are
// reinstalled).
//
// AC contract:
// Issue #2162 / #2090: single-owner hot-update recovery sequence.
// throttle → reemit → epoch notify (always on dirty) → batch_deopt unmatched.
// Idempotent: same defuse_version after a successful run is a no-op (AC3).
void Evaluator::run_hot_update_recovery_if_needed(bool success,
                                                  std::uint64_t defuse_version_at_enter,
                                                  std::uint64_t dirty_upward_at_enter,
                                                  std::uint64_t session_audit_mid) noexcept {
    const std::uint64_t cur_defuse = defuse_version_.load(std::memory_order_acquire);
    const std::uint64_t dirty_calls =
        workspace_flat_ ? workspace_flat_->mark_dirty_upward_call_count() : 0;
    const bool dirty_defines = (cur_defuse != defuse_version_at_enter);
    // Boundary-scoped dirty marks (not lifetime): FlatAST counter is cumulative.
    const bool dirty_marks = (dirty_calls > dirty_upward_at_enter);
    const bool deferred_reemit = aura_hot_update_has_deferred_reemit() != 0;
    const bool dirty_or_env_restamp = dirty_defines || dirty_marks;
    const bool full_rollback_skip = (!success && panic_auto_rollback_);
    if ((!dirty_or_env_restamp && !deferred_reemit) || full_rollback_skip)
        return;
    // AC3: single-owner — cascade path may have already recovered for this defuse.
    if (hot_update_recovery_done_defuse_ == cur_defuse && !deferred_reemit)
        return;
    if (!aura_hot_update_reemit_provider_wired()) {
        aura_hot_update_notify_epoch_bump(aura_aot_func_table_epoch());
        hot_update_recovery_done_defuse_ = cur_defuse;
        return;
    }
    if (aura_hot_update_should_throttle_reemit()) {
        aura_hot_update_on_reemit_throttled();
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->boundary_reemit_throttled_total.fetch_add(1, std::memory_order_relaxed);
        // Epoch notify always on dirty (even when throttled) — AC1 step 3.
        // The notify key is the func-table epoch. It is not the reemit face.
        aura_hot_update_notify_epoch_bump(aura_aot_func_table_epoch());
        // Issue #4432: stamp the captured session mid with reemit-storm-skip.
        aura_note_aot_reemit_audit_face(
            aura::compiler::CompilerMetrics::kAotLastReemitReasonStormSkip, session_audit_mid);
        hot_update_recovery_done_defuse_ = cur_defuse;
        return;
    }
    // Issue #2606: stamp reemit/register owner for multi-AotState filter.
    struct ReemitEvalOwnerGuard {
        void* prev_reemit;
        void* prev_reg;
        explicit ReemitEvalOwnerGuard(void* e) noexcept
            : prev_reemit(aura_aot_get_reemit_owner_eval())
            , prev_reg(aura_aot_get_register_owner_eval()) {
            aura_aot_set_reemit_owner_eval(e);
            aura_aot_set_register_owner_eval(e);
        }
        ~ReemitEvalOwnerGuard() noexcept {
            aura_aot_set_reemit_owner_eval(prev_reemit);
            aura_aot_set_register_owner_eval(prev_reg);
        }
        ReemitEvalOwnerGuard(const ReemitEvalOwnerGuard&) = delete;
        ReemitEvalOwnerGuard& operator=(const ReemitEvalOwnerGuard&) = delete;
        ReemitEvalOwnerGuard(ReemitEvalOwnerGuard&&) = delete;
        ReemitEvalOwnerGuard& operator=(ReemitEvalOwnerGuard&&) = delete;
    } owner_guard(static_cast<void*>(this));
    // Issue #3059: recovery reemit uses the Registry facade
    // (decide_and_reemit → aura_reemit_aot_for_dirty).
    // Issue #4432: pass the session mid captured before the note clear.
    std::size_t n_reemit = 0;
    {
        typed_audit::ReemitCapturedSessionMidGuard captured_mid_guard(session_audit_mid);
        n_reemit = hot_update_registry().decide_and_reemit(
            cur_defuse, HotUpdateRegistry::ReemitReason::ResidualPipeline);
    }
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->boundary_reemit_success_total.fetch_add(static_cast<std::uint64_t>(n_reemit),
                                                   std::memory_order_relaxed);
    }
    // Issue #2210: sample JIT/Interpreter equivalence after reemit success.
    // Zero-cost when oracle disabled (enabled() is a single atomic load).
    // Healthy path compares identical fingerprints; inject forces mismatch.
    if (aura_jit_equivalence_enabled()) {
        const std::uint64_t bits = (static_cast<std::uint64_t>(n_reemit) << 3) | 1ull;
        const int ok = aura_check_primcall_equivalence(bits, bits);
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
            m->jit_equivalence_runs_total.store(aura_jit_equivalence_runs_v_read(),
                                                std::memory_order_relaxed);
            m->jit_equivalence_ok_total.store(aura_jit_equivalence_ok_v_read(),
                                              std::memory_order_relaxed);
            m->jit_equivalence_mismatch_total.store(aura_jit_equivalence_mismatch_v_read(),
                                                    std::memory_order_relaxed);
            m->jit_equivalence_deopt_force_total.store(aura_jit_equivalence_deopt_force_v_read(),
                                                       std::memory_order_relaxed);
            if (!ok)
                m->jit_equivalence_deopt_force_total.fetch_add(0, std::memory_order_relaxed);
        }
        (void)ok;
    }
    const auto epoch = aura_aot_func_table_epoch();
    aura_hot_update_notify_epoch_bump(epoch);
    // Issue #2162: unmatched closures stay on dual-epoch deopt after
    // remap (#2013); record the recovery step for Agents (AC2 metrics).
    // Named batch_deopt_for requires a define name; epoch notify above is
    // the global unmatched safety net.
    if (n_reemit > 0) {
        if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_))
            m->boundary_batch_deopt_unmatched_total.fetch_add(1, std::memory_order_relaxed);
    }
    (void)epoch;
    hot_update_recovery_done_defuse_ = cur_defuse;
}
//   AC1: depth-limit / hygiene-violation expand can call restore
//        → pre-expand state recovered; partial MacroIntroduced
//          nodes are un-marked.
//   AC2: nested under MutationBoundaryGuard → outer boundary's
//        structural checkpoint (children_snapshot etc.) untouched;
//        restore only mutates the metadata columns.
//   AC3: happy-path expand never calls save → zero overhead
//        (the optional<> slots stay default-constructed; the
//         std::vector is reserved but not allocated until first save).
//   AC4: cross-fiber restore is refused (saved_fiber_thread_id
//        mismatch bumps cross_fiber_reject_total + restore_fail_total);
//        concurrent stress contract holds.
//   AC5: (query:hygiene-checkpoint-stats) reports the 4 counters
//        + pending slot count for Agent dashboards.
Evaluator::HygieneCheckpoint Evaluator::save_hygiene_checkpoint() noexcept {
    HygieneCheckpoint cp;
    if (!workspace_flat_) {
        // No workspace: return invalid; primitive layer treats
        // invalid as a no-op (still bumps save counter so the
        // Agent sees "save attempted, no workspace").
        bump_hygiene_checkpoint_save_total();
        return cp;
    }
    cp.meta = workspace_flat_->snapshot_metadata_columns();
    cp.saved_defuse_version = defuse_version_.load(std::memory_order_acquire);
    cp.saved_macro_introduced_count = 0;
    for (aura::ast::NodeId id = 0; id < workspace_flat_->size(); ++id) {
        if (workspace_flat_->is_macro_introduced(id))
            ++cp.saved_macro_introduced_count;
    }
    cp.saved_flat_generation = workspace_flat_->generation();
    cp.saved_fiber_thread_id =
        static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    cp.valid = true;
    bump_hygiene_checkpoint_save_total();
    // Issue #2717: stamp TypeLinearCommitProof on hygiene save (Agent-
    // visible dual-epoch proof). Use saved_defuse_version (HygieneCheckpoint
    // has no .version field — that is MutationCheckpoint).
    // #2758/#2842: freeze live_goal_count + goal_fingerprint from commit
    // TypeChecker CS when present (quiet zeros).
    //
    // Issue #2854 same-transaction order: if Phase-5 densify already
    // stamped the proof (Reject or Stamped outcome sentinel), SKIP the
    // default stamp here — the live version would re-read would_allow_commit
    // + linear_ok from current state and overwrite the explicit outcome,
    // letting a success proof outlive a failed rebind (AC2 violation).
    // Quiet path (no Phase-5) still gets the default live stamp so
    // simple mutations (no densify/steal) still surface a proof.
    {
        const auto prior_outcome = typed_audit::last_type_linear_proof_outcome_v_read();
        if (prior_outcome == typed_audit::kTypeLinearProofOutcomeQuiet) {
            // Issue #4081: hygiene save is not the remount-last-zero
            // retire. While the latch is set, skip the live stamp so a
            // SOLVED commit TC cannot republish green. Soft/Off never
            // sets the latch; production_hard_face_active is the mode load.
            if (!(typed_audit::production_hard_face_active() &&
                  typed_audit::remount_last_zero_strip_face_v_read() != 0)) {
                void* tc_handle = commit_type_checker_handle();
                typed_audit::note_stamp_last_look_tc(tc_handle);
                const auto truth = freeze_proof_goal_truth_from_type_checker(tc_handle);
                // Issue #4564: quiet-path proof epoch is the Mutation epoch,
                // not the hygiene defuse snapshot.
                (void)typed_audit::build_type_linear_commit_proof_from_live(
                    ::aura::core::current_mutation_epoch(), truth.live_goal_count,
                    truth.goal_fingerprint, truth.from_cs);
            }
        }
        // Non-Quiet (Reject / Stamped) → Phase-5 already stamped with
        // the explicit outcome (would_allow_commit + linear_ok derived
        // from rebind + scan). Do NOT re-stamp — that would reset to
        // live state and violate #2854 AC2 (no success proof may
        // outlive a failed rebind on the same exit).
    }
    return cp;
}
bool Evaluator::restore_hygiene_checkpoint(const HygieneCheckpoint& cp) noexcept {
    if (!cp.valid) {
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    if (!workspace_flat_) {
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    // AC4: refuse cross-fiber restore. Saved thread id was hashed
    // std::thread::id at save time; recompute now and compare.
    const std::uint64_t cur_thread_id =
        static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    if (cur_thread_id != cp.saved_fiber_thread_id) {
        bump_hygiene_checkpoint_cross_fiber_reject_total();
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    // Generation drift = workspace was compacted / recycled since
    // save; restoring metadata columns onto a different generation
    // would corrupt parent_/children_ topology invariants (PCV
    // share_ptrs in any pre-existing MutationCheckpoint point at
    // the OLD generation). Refuse rather than partially restoring.
    if (workspace_flat_->generation() != cp.saved_flat_generation) {
        bump_hygiene_checkpoint_restore_fail_total();
        // Issue #3252: refuse still must not restore metadata onto a
        // recycled generation (topology safety). Production additionally
        // homology-repairs live MacroIntroduced columns via restamp +
        // invariant check so steal×densify cannot leave orphan markers
        // that bypass query/mutate/JIT gates. Soft / Off: metric-only
        // refuse (zero extra).
        if (typed_audit::production_defaults_active() || aura::core::sandbox::is_strict()) {
            last_mutate_error_ = "hygiene-checkpoint-gen-drift";
            (void)workspace_flat_->restamp_macro_introduced_generations();
            (void)check_macro_hygiene_invariant_post_restore("hygiene-checkpoint-gen-drift");
        }
        return false;
    }
    // AC1/AC2: restore only the metadata columns. Structural
    // topology (children_ / parent_ / atomic_batch_meta_snap_) is
    // left alone — the parent MutationBoundary still owns it.
    workspace_flat_->restore_metadata_columns(aura::ast::FlatAST::MetadataColumnsSnapshot{
        std::pmr::vector<aura::ast::SyntaxMarker>(cp.meta.marker.begin(), cp.meta.marker.end()),
        std::pmr::vector<std::uint32_t>(cp.meta.provenance.begin(), cp.meta.provenance.end()),
        std::pmr::vector<std::uint8_t>(cp.meta.dirty.begin(), cp.meta.dirty.end()),
        std::pmr::vector<std::uint8_t>(cp.meta.macro_dirty.begin(), cp.meta.macro_dirty.end())});
    // Issue #3095: post-restore macro hygiene invariant enforcement
    // (paired HygieneCheckpoint restore — metadata column restore must
    // leave marker / provenance / macro_dirty_ consistent with the
    // restored children_ / parent_ topology). Soft / Off → metric-only;
    // production → hard_fail + stable reason (Agents can correlate via
    // query:hygiene-checkpoint-stats post-abort-invariant-violations-total).
    (void)check_macro_hygiene_invariant_post_restore("restore-metadata");
    // Bump defuse_version_ once so any reader holding a snapshot
    // across the restore sees a version mismatch and re-reads.
    // Issue #4109: the restore re-definitions nothing (metadata columns
    // only) — ride still-valid captures up so a pure-counter advance does
    // not strand them behind the empty-Env contract.
    // Issue #4730: bump + ride in one shard-barrier critical section, so no
    // concurrent materialize can observe the mid-window "one bump behind".
    (void)bump_defuse_and_ride_frames();
    bump_hygiene_checkpoint_restore_success_total();
    return true;
}
std::uint64_t Evaluator::save_hygiene_checkpoint_handle() noexcept {
    auto cp = save_hygiene_checkpoint();
    if (!cp.valid)
        return 0; // 0 = "no workspace" — caller treats as no-op
    // Reserve slot 0 as a sentinel "invalid"; real ids start at 1.
    if (hygiene_checkpoints_.empty())
        hygiene_checkpoints_.resize(::aura::scale::kBits16, std::nullopt);
    // Issue #4936: "no free slot" is its own state. Slot 0 is a valid slot
    // (handle 1); using 0 as the not-found sentinel evicted a live
    // checkpoint whenever slot 0 was the free one.
    const auto free_it = std::ranges::find_if(
        hygiene_checkpoints_, [](const auto& c) noexcept { return !c.has_value(); });
    std::size_t slot = static_cast<std::size_t>(free_it - hygiene_checkpoints_.begin());
    if (free_it == hygiene_checkpoints_.end()) {
        // All slots used; reclaim the lowest-id valid one (oldest
        // checkpoint is least likely to be restored by an Agent
        // mid-session — typical pattern is save → restore within
        // a single expand-attempt block).
        std::size_t victim = 0;
        std::uint64_t best_age = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t i = 0; i < hygiene_checkpoints_.size(); ++i) {
            if (const auto& c = hygiene_checkpoints_[i]) {
                // Approximate age by saved_defuse_version (older = smaller).
                const auto v = c->saved_defuse_version;
                if (v < best_age) {
                    best_age = v;
                    victim = i;
                }
            }
        }
        hygiene_checkpoints_[victim].reset();
        slot = victim;
    }
    hygiene_checkpoints_[slot] = std::move(cp);
    const std::uint64_t id = static_cast<std::uint64_t>(slot) + 1;
    next_hygiene_checkpoint_id_.store(id + 1, std::memory_order_relaxed);
    return id;
}
bool Evaluator::restore_hygiene_checkpoint_handle(std::uint64_t handle) noexcept {
    if (handle == 0) {
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    const std::size_t slot = static_cast<std::size_t>(handle) - 1;
    if (slot >= hygiene_checkpoints_.size()) {
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    auto& held = hygiene_checkpoints_[slot];
    if (!held) {
        bump_hygiene_checkpoint_restore_fail_total();
        return false;
    }
    HygieneCheckpoint cp = std::move(*held);
    held.reset();
    return restore_hygiene_checkpoint(cp);
}
// Issue #3858: non-consuming peek for the restore MSE gate. Restoring
// reinstalls the full checkpointed marker column, so a node currently
// MacroIntroduced whose saved marker differs would be demoted back to
// the saved (User) value — vacating the #3344/#3542 structural
// default-deny without MacroSelfEvo. Returns the first demoted node id
// (deny blame) or NULL_NODE when the restore cannot demote: bad handle,
// cross-generation (restore refuses anyway), no live MacroIntroduced,
// or saved markers identical. Never consumes the slot — a denied handle
// stays restorable by a capable tenant. Soft / Off callers gate on
// effect_sandbox_mode() before calling.
aura::ast::NodeId
Evaluator::restore_would_demote_macro_introduced(std::uint64_t handle) const noexcept {
    if (handle == 0 || !workspace_flat_)
        return aura::ast::NULL_NODE;
    const std::size_t slot = static_cast<std::size_t>(handle) - 1;
    if (slot >= hygiene_checkpoints_.size())
        return aura::ast::NULL_NODE;
    const auto& held = hygiene_checkpoints_[slot];
    if (!held)
        return aura::ast::NULL_NODE;
    const auto& cp = *held;
    if (!cp.valid || workspace_flat_->generation() != cp.saved_flat_generation)
        return aura::ast::NULL_NODE;
    const auto& saved = cp.meta.marker;
    const auto count = workspace_flat_->size();
    for (std::uint32_t id = 0; id < count && id < saved.size(); ++id) {
        if (workspace_flat_->is_macro_introduced(id) &&
            saved[id] != aura::ast::SyntaxMarker::MacroIntroduced)
            return static_cast<aura::ast::NodeId>(id);
    }
    return aura::ast::NULL_NODE;
}
std::size_t Evaluator::hygiene_checkpoint_pending_count() const noexcept {
    std::size_t n = 0;
    for (const auto& slot : hygiene_checkpoints_) {
        if (slot.has_value())
            ++n;
    }
    return n;
}
void Evaluator::clear_hygiene_checkpoints() noexcept {
    for (auto& slot : hygiene_checkpoints_)
        slot.reset();
    next_hygiene_checkpoint_id_.store(1, std::memory_order_relaxed);
}
void Evaluator::bump_hygiene_checkpoint_save_total() const noexcept {
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->hygiene_checkpoint_save_total.fetch_add(1, std::memory_order_relaxed);
    }
}
void Evaluator::bump_hygiene_checkpoint_restore_success_total() const noexcept {
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->hygiene_checkpoint_restore_success_total.fetch_add(1, std::memory_order_relaxed);
    }
}
void Evaluator::bump_hygiene_checkpoint_restore_fail_total() const noexcept {
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->hygiene_checkpoint_restore_fail_total.fetch_add(1, std::memory_order_relaxed);
    }
}
void Evaluator::bump_hygiene_checkpoint_cross_fiber_reject_total() const noexcept {
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->hygiene_checkpoint_cross_fiber_reject_total.fetch_add(1, std::memory_order_relaxed);
    }
}
std::uint64_t Evaluator::get_hygiene_checkpoint_save_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->hygiene_checkpoint_save_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_hygiene_checkpoint_restore_success_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->hygiene_checkpoint_restore_success_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_hygiene_checkpoint_restore_fail_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->hygiene_checkpoint_restore_fail_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_hygiene_checkpoint_cross_fiber_reject_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->hygiene_checkpoint_cross_fiber_reject_total.load(std::memory_order_relaxed) : 0;
}
// Issue #3095: post-restore macro hygiene invariant enforcement
// (refine #2959 / #3033 / #2099). See evaluator.ixx declaration for
// the full contract — summary: validate post-restore, bump violations
// always, hard_fail + stable reason under production (Restricted /
// Strict), metric-only under Soft / Off. The helper is invoked
// immediately after every successful abort_restore_dual_topology
// (3 sites in this TU), after restore_metadata_columns
// (restore_hygiene_checkpoint success), and after production
// gen-drift refuse restamp (#3252), so the marker / provenance /
// macro_dirty_ columns stay consistent with the restored children_ /
// parent_ topology and the flat generation.
std::size_t Evaluator::check_macro_hygiene_invariant_post_restore(const char* reason_tag) noexcept {
    if (!workspace_flat_)
        return 0;
    const auto violations = workspace_flat_->validate_macro_hygiene_invariants();
    if (violations == 0)
        return 0;
    bump_macro_hygiene_invariant_post_abort_violation();
    const bool production =
        typed_audit::production_defaults_active() || aura::core::sandbox::is_strict();
    if (production) {
        bump_macro_hygiene_invariant_post_abort_hard_fail();
        // Stable reason for Agent correlation. last_mutate_error_ is
        // queryable via the (query:hygiene-checkpoint-stats) primitive +
        // Agent replay. Append reason_tag so the surface can distinguish
        // "abort" vs "restore-metadata" vs future sites without a new
        // query key namespace.
        if (reason_tag) {
            last_mutate_error_ =
                std::string("post-restore-macro-hygiene-invariant-violation:") + reason_tag;
        } else {
            last_mutate_error_ = "post-restore-macro-hygiene-invariant-violation";
        }
    } else {
        bump_macro_hygiene_invariant_post_abort_soft_observed();
    }
    return violations;
}
std::uint64_t Evaluator::get_macro_hygiene_invariant_post_abort_violations_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->macro_hygiene_invariant_post_abort_violations_total.load(
                   std::memory_order_relaxed)
             : 0;
}
std::uint64_t Evaluator::get_macro_hygiene_invariant_post_abort_hard_fail_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->macro_hygiene_invariant_post_abort_hard_fail_total.load(std::memory_order_relaxed)
             : 0;
}
std::uint64_t
Evaluator::get_macro_hygiene_invariant_post_abort_soft_observed_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->macro_hygiene_invariant_post_abort_soft_observed_total.load(
                   std::memory_order_relaxed)
             : 0;
}
// ── Issue #2170: LayoutStamp / unified generation truth-source API ────
//
// Single source of truth for all cross-subsystem epoch fields. Each
// field keeps its existing storage; current_layout_stamp() composes
// a snapshot, publish_layout_stamp() bumps the publisher counter +
// writes the last-stamp fields, and the result is read back via
// (query:stable-ref-stats-hash) layout-stamp-* keys.
//
// Memory ordering: env_generation_ + defuse_version_ use acquire
// (matches their existing load semantics in ensure_mutation_invariants
// + exit_mutation_boundary). ArenaGroup::primary_arena_id_and_gen
// uses a shared_lock internally (the existing per-arena atomics are
// acq_rel on bump). The captured mutation_epoch is acquire from the
// process-global atomic — matches current_mutation_epoch().
aura::core::LayoutStamp Evaluator::current_layout_stamp() const noexcept {
    std::uint64_t arena_id = 0;
    std::uint64_t arena_gen = 0;
    if (arena_group_)
        arena_group_->primary_arena_id_and_gen(arena_id, arena_gen);
    const auto flat_gen =
        workspace_flat_ ? static_cast<std::uint16_t>(workspace_flat_->generation()) : 0;
    // env_generation_ is a plain uint64_t (not atomic) — bumps happen
    // under workspace_mtx_ so plain reads are race-free (Issue #759
    // SOAK contract).
    const auto env_gen = env_generation_;
    const auto dver = defuse_version_.load(std::memory_order_acquire);
    // Direct ctor (not LayoutStamp::capture) — capture() was moved out
    // of layout_stamp.hh to avoid workspace_epoch.hh include chain
    // redefinition in other TUs (see layout_stamp.hh preamble note).
    // mutation_epoch is filled here via the directly-included
    // workspace_epoch.hh acquire-load.
    // Issue #2255: ShapeProfiler monotonic generation as a first-
    // class field of LayoutStamp (7th field). Read the file-scope
    // bump counter so all ShapeProfiler instances share a single
    // monotonic source of truth for the resume fence.
    const auto sver = aura::compiler::shape::current_global_shape_version();
    // Issue #2432: IR SoA generation fence (8th field) — closes silent-
    // stale specialized IR under compact×mutate×fiber resume.
    const auto ir_gen = aura::compiler::current_ir_soa_generation_fence();
    return aura::core::LayoutStamp(arena_id, arena_gen, flat_gen,
                                   aura::core::current_mutation_epoch(), env_gen, dver, sver,
                                   ir_gen);
}
aura::core::LayoutStamp Evaluator::publish_layout_stamp() noexcept {
    const auto stamp = current_layout_stamp();
    if (auto* m = static_cast<CompilerMetrics*>(compiler_metrics_)) {
        m->layout_stamp_publish_total.fetch_add(1, std::memory_order_relaxed);
        m->layout_stamp_last_arena_gen.store(stamp.arena_gen, std::memory_order_relaxed);
        m->layout_stamp_last_flat_gen.store(static_cast<std::uint64_t>(stamp.flat_gen),
                                            std::memory_order_relaxed);
    }
    // Issue #2251: refresh env_gen_stamp_ on existing env_frames_ so
    // post-publish lookups / walks see fresh frames. Frames allocated
    // AFTER this call get the new stamp via alloc_env_frame (2a wire-up).
    // Note: env_generation_ bumps happen under workspace_mtx_ (per
    // #759 SOAK contract) so the env_frames_ mutation is race-free.
    for (auto& fr : env_frames_) {
        if (fr.env_gen_stamp_ != 0)
            fr.env_gen_stamp_ = stamp.env_gen;
    }
    return stamp;
}
void Evaluator::bump_layout_stamp_publish_total() const noexcept {
    if (compiler_metrics_) {
        auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
        m->layout_stamp_publish_total.fetch_add(1, std::memory_order_relaxed);
    }
}
std::uint64_t Evaluator::get_layout_stamp_last_arena_gen() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_last_arena_gen.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_layout_stamp_last_flat_gen() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_last_flat_gen.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_layout_stamp_publish_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_publish_total.load(std::memory_order_relaxed) : 0;
}
// Issue #2250: LayoutStamp fence on Fiber resume/steal. Bumped by
// evaluator_fiber_mutation.cpp when fiber-stored stamp vs
// current_layout_stamp() mismatches any of the 6 fields. Read by
// query:stable-ref-stats primitive.
std::uint64_t Evaluator::get_layout_stamp_resume_mismatch_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_resume_mismatch_total.load(std::memory_order_relaxed) : 0;
}
// Issue #2351: steal-complete LayoutStamp dual-check counters.
std::uint64_t Evaluator::get_layout_stamp_steal_mismatch_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_steal_mismatch_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_layout_stamp_steal_missing_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->layout_stamp_steal_missing_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_steal_complete_restamp_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->steal_complete_restamp_total.load(std::memory_order_relaxed) : 0;
}
std::uint64_t Evaluator::get_steal_complete_layout_hard_fail_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->steal_complete_layout_hard_fail_total.load(std::memory_order_relaxed) : 0;
}
// Issue #2255: ShapeProfiler monotonic generation (7th LayoutStamp
// field) hard-fence counter. Bumped by
// evaluator_fiber_mutation.cpp when fiber->resume_shape_version() !=
// current layout stamp's shape_version field.
std::uint64_t Evaluator::get_shape_version_fence_reject_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->shape_version_fence_reject_total.load(std::memory_order_relaxed) : 0;
}
// Issue #2432: IR SoA generation fence (8th LayoutStamp field).
std::uint64_t Evaluator::get_ir_generation_fence_hit_total() const noexcept {
    auto* m = static_cast<CompilerMetrics*>(compiler_metrics_);
    return m ? m->ir_generation_fence_hit_total.load(std::memory_order_relaxed) : 0;
}
// ── Issue #2555: TransactionGuardHost factories ──────────────────────────
// Type-erased try_acquire/release so core TransactionGuard never imports
// Evaluator. Handle is a heap-allocated MutationBoundaryGuard; release
// deletes it (dtor commits or restores panic via *success_flag).
namespace {
    // Region key for transaction_guard_host_for_region — set by factory
    // immediately before TransactionGuard ctor invokes try_acquire.
    thread_local std::uint64_t g_tg_region_key = 0;
    void* transaction_guard_try_acquire(void* ctx, std::uint64_t pending,
                                        bool* success_flag) noexcept {
        auto* ev = static_cast<Evaluator*>(ctx);
        if (!ev)
            return nullptr;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(*ev, pending, success_flag);
        if (!g)
            return nullptr;
        // unique_ptr → raw; TransactionGuard::release deletes.
        return (*g).release();
    }
    void* transaction_guard_try_acquire_region(void* ctx, std::uint64_t pending,
                                               bool* success_flag) noexcept {
        auto* ev = static_cast<Evaluator*>(ctx);
        if (!ev)
            return nullptr;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire_for_region(*ev, g_tg_region_key,
                                                                          pending, success_flag);
        if (!g)
            return nullptr;
        return (*g).release();
    }
    void transaction_guard_release(void* /*ctx*/, void* handle) noexcept {
        const std::unique_ptr<Evaluator::MutationBoundaryGuard> owned{
            static_cast<Evaluator::MutationBoundaryGuard*>(handle)};
    }
} // namespace
aura::core::TransactionGuardHost Evaluator::transaction_guard_host(Evaluator& ev) noexcept {
    return aura::core::TransactionGuardHost{
        &ev,
        &ev, // expected_evaluator_id
        &transaction_guard_try_acquire,
        &transaction_guard_release,
        /*save=*/nullptr,
        /*restore=*/nullptr,
        /*clear=*/nullptr,
        /*host_owns_panic_checkpoint=*/true, // MBG outermost saves panic
    };
}
aura::core::TransactionGuardHost
Evaluator::transaction_guard_host_for_region(Evaluator& ev, std::uint64_t region_key) noexcept {
    g_tg_region_key = region_key;
    return aura::core::TransactionGuardHost{
        &ev,
        &ev,
        &transaction_guard_try_acquire_region,
        &transaction_guard_release,
        /*save=*/nullptr,
        /*restore=*/nullptr,
        /*clear=*/nullptr,
        /*host_owns_panic_checkpoint=*/true,
    };
}
// Issue #2935 / #2889 / #3055 / #3057 / #3210: exhaustive known intermediate +
// compiler root inventory for Moving densify. Shared by densify-entry
// walk and Agent sticky recovery. #3057 walks FFI opaque_heap_ slots
// (densify-tracked aliases). #3210 drains TemporaryMovingLivePtrCanary
// inventory (stack/temp EnvFrame/Closure/JIT/FFI live ptrs that cannot
// be lasting void** slots). RootRemapPass + slot + pin stay the only
// remap mechanisms (no second registry).
std::size_t Evaluator::densify_external_root_slot_count() const noexcept {
    return arena_ ? arena_->external_root_slots_for_densify_count() : 0;
}
std::size_t Evaluator::register_known_moving_densify_root_slots() noexcept {
    // Serialize vs set_flat_pool / set_current_* (densify reads *slot).
    std::scoped_lock<std::mutex> mutate_targets_lock(mutate_target_mu_);
    // Issue #4928: arena_ (not a group member) needs the slots too.
    if (!arena_group_ && !arena_)
        return 0;
    using aura::compiler::root_remap_registered_slots_snapshot;
    std::vector<void**> known_slots;
    known_slots.reserve(env_frames_.size() + 256u);
    // Production intermediate buffers (#2889 inventory).
    if (workspace_flat_)
        known_slots.push_back(aura::core::moving_pointer_slot(workspace_flat_));
    if (workspace_pool_)
        known_slots.push_back(aura::core::moving_pointer_slot(workspace_pool_));
    if (mutate_target_flat_)
        known_slots.push_back(aura::core::moving_pointer_slot(mutate_target_flat_));
    if (mutate_target_pool_)
        known_slots.push_back(aura::core::moving_pointer_slot(mutate_target_pool_));
    // Issue #4717: current_flat/current_pool are relaxed ATOMICS now, so
    // they cannot be handed to the remap as void** slots. They are a
    // "current source" hint re-stamped at the top of every eval_flat_body
    // loop iteration, so a moved AST self-heals there; they are not GC
    // values and were never the authority for a live object's address.
    // Issue #2935 residual: WorkspaceTree layer slots may hold the same
    // arena-allocated FlatAST/StringPool (or parent pointers) as the
    // Evaluator members — densify must rewrite every external void** that
    // aliases a moved object. COW heap clones are safe no-ops (not in
    // last_object_remap_). Tombstoned layers keep null slots skipped.
    if (workspace_tree_) {
        auto* wt = static_cast<WorkspaceTree*>(workspace_tree_);
        for (auto& node : wt->nodes_) {
            if (node.flat)
                known_slots.push_back(aura::core::moving_pointer_slot(node.flat));
            if (node.pool)
                known_slots.push_back(aura::core::moving_pointer_slot(node.pool));
            if (node.parent_flat_)
                known_slots.push_back(aura::core::moving_pointer_slot(node.parent_flat_));
            if (node.parent_pool_)
                known_slots.push_back(aura::core::moving_pointer_slot(node.parent_pool_));
        }
    }
    // Compiler roots: RootRemap host-registered stable refs + closure captures.
    for (void** slot : root_remap_registered_slots_snapshot()) {
        if (slot != nullptr && *slot != nullptr)
            known_slots.push_back(slot);
    }
    // Issue #4386: feature-on copies values into stable slots and drops
    // element addresses before the container lock is released.
    const int densify_fill = densify_unstable_fill_begin();
    if (densify_fill == 3)
        return 0;
    struct DensifyHold : ::aura::core::NoCopy {
        Evaluator* ev = nullptr;
        ~DensifyHold() {
            if (ev)
                ev->densify_reregister_inflight_.fetch_sub(1, std::memory_order_acq_rel);
        }
    } densify_hold;
    if (densify_fill == 2 &&
        densify_value_slot_owner_.load(std::memory_order_acquire) != std::this_thread::get_id() &&
        densify_unstable_slots_armed_.load(std::memory_order_acquire)) {
        densify_reregister_inflight_.fetch_add(1, std::memory_order_acq_rel);
        densify_hold.ev = this;
        if (!densify_unstable_slots_armed_.load(std::memory_order_acquire)) {
            densify_hold.ev = nullptr;
            densify_reregister_inflight_.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    // Issue #3057: FFI opaque_heap_ aliases. libc-heap / external-native
    // EXEMPT entries are harmless (would_move=false). Arena-tracked
    // aliases get slot rewrite — #3022 note_ffi_opaque_create_exempt
    // is observe-only and is not cover. Vector is stable for the
    // densify window (no push during compact).
    {
        const std::size_t densify_base = known_slots.size();
        std::unique_lock<std::recursive_mutex> densify_alloc(alloc_storage_lock_, std::defer_lock);
        if (densify_fill != 0)
            densify_alloc.lock();
        for (void*& op : opaque_heap_) {
            if (op) {
                known_slots.push_back(&op);
                if (densify_fill == 1)
                    densify_unstable_note_opaque(op);
            }
        }
        known_slots.resize(densify_base);
    }
    // Issue #3443: JIT/module cached Env* (create<T> raw addresses) live
    // in modules_ across Phase-5 Moving. EXEMPT is not cover. Lasting
    // void** slots — same SSOT shape as opaque_heap_. Vector is stable
    // for the densify window (no push during compact). Do not dual-note
    // canary on these slots (#3368).
    {
        const std::size_t densify_base = known_slots.size();
        std::shared_lock<std::shared_mutex> densify_mod(module_mtx_, std::defer_lock);
        if (densify_fill != 0)
            densify_mod.lock();
        for (auto*& m : modules_) {
            if (m) {
                known_slots.push_back(aura::core::moving_pointer_slot(m));
                if (densify_fill == 1)
                    densify_unstable_note_module(m);
            }
        }
        known_slots.resize(densify_base);
    }
    if (require_inject_env_)
        known_slots.push_back(aura::core::moving_pointer_slot(require_inject_env_));
    // Issue #3647 (#3055 residual): known Closure body slots. closures_
    // entries are node-stable (unordered_map), so &cl.flat / &cl.pool are
    // lasting void** — Moving densify rewrites them via the slot SSOT below
    // instead of leaving eval_flat / JIT reading densify-old addresses
    // between densify and apply (previously only the post-move canary
    // fail-closed the window). Collect under shared shard locks (same
    // scan lock as refresh_stale_frames_after_steal) and release BEFORE
    // registration — no arena lock is ever taken under the shard locks
    // (on_arena_compact_hook may walk closures from inside arena compact).
    // No canary dual-note on these slots (#3368): the slot is the cover.
    std::size_t closure_slots = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> rlock;
        for (std::size_t rlock_i = 0; rlock_i < kClosuresShardCount; ++rlock_i)
            rlock[rlock_i] = std::shared_lock<std::shared_mutex>(closures_shards_[rlock_i].mu);
        const std::size_t densify_base = known_slots.size();
        for (auto& cl_sh : closures_shards_)
            for (auto& [cid, cl] : cl_sh.map) {
                (void)cid;
                if (cl.flat) {
                    known_slots.push_back(reinterpret_cast<void**>(&cl.flat));
                    ++closure_slots;
                }
                if (cl.pool) {
                    known_slots.push_back(reinterpret_cast<void**>(&cl.pool));
                    ++closure_slots;
                }
                if (densify_fill == 1)
                    densify_unstable_note_closure(cl.flat, cl.pool);
            }
        known_slots.resize(densify_base);
    }
    if (closure_slots > 0) {
        aura::core::densify_consistency::g_moving_closure_slots_registered_total.fetch_add(
            closure_slots, std::memory_order_relaxed);
    }
    // Issue #4144: live EnvFrame binding-cell densify-tracked aliases. The
    // binding EvalValues themselves hold closure/cell IDs that resolve
    // through the closures_ map slots above (#3647), but a live frame's own
    // pool_ member is a raw densify-tracked StringPool* that no prior cover
    // remapped: the #3210 temp canary is observe-only (its inventory can
    // miss the frame) and the #3479 elevation runs at steal time only
    // (refreshed > 0 + production), so between densify and the next steal a
    // moved pool left a densify-old alias reachable from EnvFrame walks /
    // cell lookup (lookup_by_intern / bindings_with_names resolve through
    // pool_). env_frames_ is a deque — element references are stable across
    // appends (frames die in place via INVALID_VERSION; no mid-window reset
    // under the densify-in-flight guard), so &fr.pool_ is a lasting void**
    // slot for the window: the slot is the cover (slot XOR canary, #3368 —
    // no dual-note). Shared shard locks, same scan shape as
    // refresh_stale_frames_after_steal (#3900); released BEFORE registration
    // — no arena lock is ever taken under the shard locks.
    std::size_t envframe_pool_slots = 0;
    {
        std::array<std::shared_lock<std::shared_mutex>, kEnvFramesShardCount> ef_lock;
        for (std::size_t ef_i = 0; ef_i < kEnvFramesShardCount; ++ef_i)
            ef_lock[ef_i] = std::shared_lock<std::shared_mutex>(env_frame_shards_[ef_i].mu);
        for (auto& fr : env_frames_) {
            if (fr.version_ == INVALID_VERSION)
                continue;
            if (fr.pool_) {
                known_slots.push_back(
                    const_cast<void**>(reinterpret_cast<const void**>(&fr.pool_)));
                ++envframe_pool_slots;
            }
        }
    }
    if (envframe_pool_slots > 0) {
        aura::core::densify_consistency::g_moving_envframe_pool_slots_registered_total.fetch_add(
            envframe_pool_slots, std::memory_order_relaxed);
    }
    densify_unstable_append_value_slots(known_slots, densify_fill);
    std::size_t valid_slot_count = 0;
    for (void** slot : known_slots) {
        if (slot)
            known_slots[valid_slot_count++] = slot;
    }
    known_slots.resize(valid_slot_count);
    if (!known_slots.empty()) {
        const std::span<void** const> slot(known_slots.data(), known_slots.size());
        if (arena_group_)
            arena_group_->register_external_root_slot_for_densify_all(slot);
        if (arena_)
            arena_->register_external_root_slot_for_densify(slot);
        if (temp_arena_ && temp_arena_ != arena_)
            temp_arena_->register_external_root_slot_for_densify(slot);
        // Issue #3368: do NOT note_post_moving_live_ptr_canary_all(`*slot`) as a
        // post-Moving canary here (do NOT dual-note).
        // Lineage: this reverses the Issue #3092 dual-note wiring —
        // #3092 cite kept for the densify-canary lineage trail.
        // The slot itself is the cover (note_ffi_opaque_alias_densify_cover
        // contract: slot XOR canary exclusive). After a successful rewrite,
        // `*slot` is the new address; a co-located canary would still hold
        // the OLD address, which is a `last_object_remap_` key — and the
        // `count_post_moving_stale_known_ptrs_` walk would then mark it stale
        // and set `pin_contract_held=false` / `moving_incomplete_remap` /
        // sticky densify-off, even when the rewrite succeeded. That was a
        // fail-closed over-conservatism, not a second registry gap. The
        // #3210 TemporaryMovingLivePtrCanary (note_temporary_moving_live_canaries_all
        // below) still covers the non-slot live pointers (stack Closure copies,
        // map rehash, etc.) where no lasting void** exists.
        aura::core::densify_consistency::g_moving_known_roots_auto_registered_total.fetch_add(
            static_cast<std::uint64_t>(known_slots.size()), std::memory_order_relaxed);
    }
    // Issue #3210: drain temporary EnvFrame/Closure/JIT/FFI live ptrs
    // that cannot be lasting void** slots (unordered_map rehash /
    // vector realloc / stack copies). Prefer slot elevation where a
    // stable void** exists; otherwise observe-only canary. Empty
    // inventory: one atomic (Soft / no temps). Runs even when
    // known_slots is empty so a densify window that only has temps
    // still fail-closes. Not a second pin registry.
    if (arena_group_)
        arena_group_->note_temporary_moving_live_canaries_all();
    return known_slots.size();
}
// Issue #2935: Agent recovery after sticky densify-off.
// (a) re-register known roots (b) clear sticky when armed
// (c) optional one-shot Moving densify via compact_all_moving_pinned.
Evaluator::MovingStickyDensifyRecoveryResult
Evaluator::recover_moving_sticky_densify_off(bool retry_densify) noexcept {
    MovingStickyDensifyRecoveryResult out{};
    out.sticky_was_on = aura::ast::moving_incomplete_remap_sticky_densify_off();
    // (a) always re-register known roots so a subsequent densify (here or at
    // the next outermost boundary) has the full inventory in-window.
    out.roots_registered = register_known_moving_densify_root_slots();
    // (b) Issue #4143: sticky is NOT cleared at entry. The old pre-clear
    // opened a UAF / miss-remap race window: between the clear and the
    // unified-green publish (or on the #3884 LCP-deny re-arm path),
    // moving_compact_enabled() read true while pin / LCP cover could still
    // be incomplete, so a concurrent Phase-5 / auto-arm Moving or a peer
    // try_acquire (which also enters this recover via the densify throttle)
    // could admit relocate under incomplete cover. The trap now stays armed
    // through the whole recovery — every other admit path sees
    // moving_compact_enabled()==0 until a green window publishes (tail).
    // (c) optional one-shot Moving densify. Issue #4143: gate on the feature
    // flag (pref/env), NOT the sticky-gated moving_compact_enabled() — the
    // armed sticky must not block the authorized recovery entrant (mirrors
    // live_compact(Moving) #3123 AC3). Skip when Moving still disabled
    // (pref/env off) or no arena_group — Soft / AURA_ARENA_MOVING_COMPACT=0
    // stay zero densify work.
    if (retry_densify && arena_group_ && aura::ast::moving_compact_feature_enabled()) {
        // Issue #3238: recovery densify under a live Guard must drop
        // linear_fast_path and dirty-root revalidate before relocate.
        // Issue #3361: helper runs the revalidate itself given `this`.
        if (typed_audit::note_densify_entry_under_live_mutation(this)) {
            // revalidate already done inside the helper (Issue #3361).
        }
        // Issue #3185 AC1: same surface as Phase-5 densify entry. Consult
        // last LifetimeConsistencyProof before declaring the recovery
        // densify a success. Production/Full only (Soft/Off zero-cost per
        // AC4 — stamped_total stays 0 in quiet path → present=false →
        // no consult). If last proof was stamped reject (e.g., concurrent
        // fiber's steal-complete arm), force pin_contract_held=false so
        // the success gate (same surface as moving_incomplete_remap)
        // catches the block. Mirror Phase-5 entry pattern (no second
        // proof registry per AC4).
        //
        // Issue #3782: eval-keyed consult + skip compact on reject (same
        // order as Phase-5 — no relocate-then-poison).
        bool densify_entry_lcp_blocked = false;
        if (typed_audit::production_defaults_active() ||
            typed_audit::get_strategy() == typed_audit::AuditStrategy::Full) {
            auto poll = aura::core::lifetime_consistency_proof::consult_last_lcp_for_densify_entry(
                static_cast<const void*>(this));
            if (poll.present && !poll.would_allow_commit) {
                densify_entry_lcp_blocked = true;
                aura::core::lifetime_consistency_proof::g_densify_entry_lcp_blocked_total()
                    .fetch_add(1, std::memory_order_relaxed);
            }
        }
        out.densify_retried = true;
        if (densify_entry_lcp_blocked) {
            // Issue #4143: sticky was never cleared at entry, so the LCP
            // reject needs no re-arm — the Issue #3884 clear→re-arm cycle
            // is gone and the trap stays armed continuously, so no
            // Moving-admit window ever opens. The Issue #3974
            // abort×sticky×retry_densify×LCP-deny contract still holds:
            // success is not a hot-path guarantee, the published window
            // stays would_allow_mutate=false with objects_moved=0, and
            // Guard abort restores linear_roots. Healthy densify still
            // clears (#2905/#3128).
            out.sticky_cleared = false;
            // Skip compact_all_moving_pinned; publish blocked window with
            // objects_moved==0 (mirrors #3200 soft-gate blocked publish).
            out.pin_contract_held = false;
            out.incomplete_remap = false;
            end_densify_arm_();
            aura::core::moving_densify_health::publish_last_moving_densify_window(
                /*had_moving_densify=*/true, /*pin_contract_held=*/false,
                /*moving_incomplete_remap=*/false, /*objects_moved=*/0, /*untracked_kept=*/0,
                /*root_remap_fail_total=*/0);
        } else {
            aura::core::densify_consistency::DensifyInFlightGuard densify_inflight(this);
            auto compact_r = arena_group_->compact_all_moving_pinned();
            fold_remap_(compact_r, false);
            out.pin_contract_held = compact_r.pin_contract_held && !densify_entry_lcp_blocked;
            out.incomplete_remap = compact_r.moving_incomplete_remap_any;
            // Issue #4751: the #3857/#4066 temporary-canary soft gate lives
            // INSIDE each arena's live_compact(Moving) — the #4288 Phase-5
            // zero-arena hole, reopened on this retry path. With no
            // registered arena (fresh Evaluator / module arenas not yet
            // bound) the fan-out runs no live_compact, so the process-wide
            // #3210 inventory was never consulted: the retry published
            // pin=true / objects_moved=0 and cleared the sticky trap while a
            // live temporary canary existed. Fold the inventory into the same
            // blocked aggregate the publish + unified-success predicate
            // consume. The arena path already refuses to relocate under a
            // live canary, so this ADDS no relocate skip — it only closes the
            // zero-arena bookkeeping hole (mirror of the #4288 fold).
            bool blocked = compact_r.moving_blocked_precondition_any;
            if (!blocked && moving_temp_canary_live_()) {
                blocked = true;
                aura::core::densify_consistency::g_moving_blocked_temp_canary_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            // Issue #4751: a blocked window (arena fan-out OR process-wide
            // canary fold) never holds the pin contract, so the published
            // window + unified-success predicate cannot go vacuous-green.
            if (blocked)
                out.pin_contract_held = false;
            // Issue #4067: the retry window must be published.
            const auto root_fail =
                static_cast<std::uint64_t>(compact_r.root_remap_stable_ref_fail_total +
                                           compact_r.root_remap_closure_capture_fail_total);
            // Issue #4287: soft-gate keeps default pin true with
            // objects_moved==0. Fold blocked so would_allow is not
            // vacuous-green. Sticky clear stays unified-success.
            // Issue #4751: `blocked` already carries the process-wide canary
            // fold above, so the retry window closes on a live canary even
            // with zero registered arenas.
            const bool pin_for_publish = compact_r.pin_contract_held && !blocked;
            aura::core::moving_densify_health::publish_last_moving_densify_window(
                /*had_moving_densify=*/true, pin_for_publish, compact_r.moving_incomplete_remap_any,
                static_cast<std::uint64_t>(compact_r.objects_moved_total),
                static_cast<std::uint64_t>(compact_r.untracked_kept_total), root_fail,
                static_cast<std::uint64_t>(compact_r.external_roots_prep_registered_total),
                // Issue #4928 / #5151: zero-move block is a clean refuse even
                // when the pre-relocate gate set incomplete / pin false.
                blocked && !densify_entry_lcp_blocked && compact_r.objects_moved_total == 0 &&
                    !compact_r.moved_live_objects && root_fail == 0);
            // Issue #4143: clear the recovery sticky only AFTER the retry
            // published a unified-green window (pin held ∧ ¬incomplete ∧
            // untracked==0 ∧ root_fail==0 — same surface as
            // compute_moving_unified_success / live_compact #3123 healthy).
            // Until this publish, Moving admit stayed sticky-gated closed,
            // so no concurrent relocate ran under incomplete cover.
            if (out.sticky_was_on &&
                aura::core::moving_densify_health::compute_moving_unified_success(
                    blocked, compact_r.pin_contract_held,
                    static_cast<std::uint64_t>(compact_r.root_remap_stable_ref_fail_total),
                    static_cast<std::uint64_t>(compact_r.root_remap_closure_capture_fail_total),
                    static_cast<std::uint64_t>(compact_r.objects_moved_total),
                    static_cast<std::uint64_t>(compact_r.untracked_kept_total))) {
                aura::ast::clear_moving_incomplete_remap_sticky_densify_off_reason(
                    aura::ast::kStickyClearRecovery);
            }
        }
        aura::core::densify_consistency::g_moving_densify_retry_after_recovery_total.fetch_add(
            1, std::memory_order_relaxed);
    } else {
        end_densify_arm_();
    }
    // Issue #4143: sticky_cleared resolves POST-publish (the old entry-time
    // clear made it true before any retry outcome existed). True only when
    // the green publish actually lifted the trap; deny / incomplete /
    // blocked / no-retry recoveries keep it false with sticky armed —
    // Moving admit stays closed until a healthy window publishes.
    if (out.sticky_was_on) {
        out.sticky_cleared = !aura::ast::moving_incomplete_remap_sticky_densify_off();
        if (out.sticky_cleared) {
            aura::core::densify_consistency::g_moving_sticky_cleared_via_recovery_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    // Success: sticky trap lifted (or never armed) AND when densify retried,
    // pin_contract_held + no incomplete remap (AC3).
    const bool sticky_ok = !out.sticky_was_on || out.sticky_cleared;
    const bool densify_ok =
        !out.densify_retried || (out.pin_contract_held && !out.incomplete_remap);
    out.success = sticky_ok && densify_ok;
    return out;
}
// Issue #4386: helpers live past the #4143/#4144 fixed windows.
void* Evaluator::densify_rewrite_lookup_locked_(void* p) const noexcept {
    if (!p || densify_moved_rewrite_.empty())
        return p;
    auto it = densify_moved_rewrite_.find(p);
    if (it == densify_moved_rewrite_.end() || it->second == nullptr)
        return p;
    return it->second;
}
int Evaluator::densify_unstable_fill_begin() noexcept {
    if (!arena_group_ || aura::ast::moving_compact_feature_enabled() == 0)
        return 0;
    const auto self = std::this_thread::get_id();
    if (densify_value_slot_owner_.load(std::memory_order_acquire) == self &&
        (densify_value_slot_filling_ || densify_commit_active_))
        return 3;
    if (densify_unstable_slots_armed_.load(std::memory_order_acquire))
        return 2;
    if (!densify_value_slot_mu_.try_lock())
        return 2;
    if (densify_unstable_slots_armed_.load(std::memory_order_relaxed)) {
        densify_value_slot_mu_.unlock();
        return 2;
    }
    densify_value_slot_owner_.store(self, std::memory_order_release);
    densify_value_slot_filling_ = true;
    {
        std::scoped_lock<std::recursive_mutex> alloc_lock(alloc_storage_lock_);
        std::scoped_lock<std::mutex> rewrite_lock(densify_rewrite_mu_);
        densify_moved_rewrite_.clear();
    }
    densify_opaque_value_slots_.clear();
    densify_modules_value_slots_.clear();
    densify_closure_value_slots_.clear();
    return 1;
}
void Evaluator::densify_unstable_note_opaque(void* p) noexcept {
    if (p)
        densify_opaque_value_slots_.push_back(p);
}
void Evaluator::densify_unstable_note_module(void* p) noexcept {
    if (p)
        densify_modules_value_slots_.push_back(p);
}
void Evaluator::densify_unstable_note_closure(void* flat, void* pool) noexcept {
    if (flat)
        densify_closure_value_slots_.push_back(flat);
    if (pool)
        densify_closure_value_slots_.push_back(pool);
}
void Evaluator::densify_unstable_append_value_slots(std::vector<void**>& known, int fill) noexcept {
    if (fill != 1 && fill != 2)
        return;
    if (fill == 2 && !densify_unstable_slots_armed_.load(std::memory_order_acquire))
        return;
    if (fill == 1) {
        densify_value_slot_filling_ = false;
        densify_unstable_slots_armed_.store(true, std::memory_order_release);
    }
    auto push_vec = [&](std::vector<void*>& slots) {
        for (void*& s : slots)
            known.push_back(&s);
    };
    push_vec(densify_opaque_value_slots_);
    push_vec(densify_modules_value_slots_);
    push_vec(densify_closure_value_slots_);
}
void Evaluator::densify_forget_value_slots_() noexcept {
    if (!arena_group_)
        return;
    // Issue #4915: forget the whole batch in one pass per arena. The
    // per-slot forget erased from each arena's slot list once per value
    // slot (O(closures x slots)), which made force-soa rebind grow with
    // every closure allocated since the last densify.
    try {
        std::unordered_set<void**> batch;
        batch.reserve(densify_opaque_value_slots_.size() + densify_modules_value_slots_.size() +
                      densify_closure_value_slots_.size());
        auto add_vec = [&](std::vector<void*>& slots) {
            for (void*& s : slots)
                batch.insert(&s);
        };
        add_vec(densify_opaque_value_slots_);
        add_vec(densify_modules_value_slots_);
        add_vec(densify_closure_value_slots_);
        arena_group_->forget_external_root_slots_all(batch);
        return;
    } catch (...) {
        // [SILENCE-PRIM-#4915] allocation failure: fall back to per-slot forget.
    }
    auto forget_vec = [&](std::vector<void*>& slots) {
        for (void*& s : slots)
            arena_group_->forget_external_root_slot_all(&s);
    };
    forget_vec(densify_opaque_value_slots_);
    forget_vec(densify_modules_value_slots_);
    forget_vec(densify_closure_value_slots_);
}
void Evaluator::fold_remap_(aura::ast::AdaptiveCompactResult& r, bool lcp_blocked) noexcept {
    if (!commit_unstable_densify_root_remap(!lcp_blocked &&
                                            (r.objects_moved_total > 0 || r.moved_live_objects))) {
        r.pin_contract_held = false;
        r.moving_incomplete_remap_any = true;
    }
}
void Evaluator::end_densify_arm_() noexcept {
    (void)commit_unstable_densify_root_remap(false);
}
bool Evaluator::densify_apply_container_remap_(const std::unordered_set<void*>& old_set,
                                               std::unordered_map<void*, void*> remap,
                                               bool check_value_slots) noexcept {
    try {
        // Issue #4396: the pre-unlock pass already applied one hop. A
        // destination can also be a moved-old key (freelist reuse). Chasing
        // that bit pattern again retargets the survivor. The published pass
        // skips those. The first pass still chases them — the container
        // still holds the pre-move address.
        const bool skip_if_live_dest = check_value_slots && densify_live_containers_prerewritten_;
        std::unordered_set<void*> dests;
        dests.reserve(remap.size());
        for (void* neu : remap | std::views::values) { // #4936: set build, order-free
            if (neu)
                dests.insert(neu);
        }
        auto rewrite_one = [&](void*& p) {
            if (!p)
                return;
            if (skip_if_live_dest && dests.find(p) != dests.end())
                return;
            auto it = remap.find(p);
            if (it != remap.end() && it->second)
                p = it->second;
        };
        // Stale = a moved-old key that is not a live destination.
        auto stale = [&](void* p) {
            return p && old_set.find(p) != old_set.end() && dests.find(p) == dests.end();
        };
        bool missed = false;
        // One snapshot. Closures before Module (#2354). alloc / cover /
        // rewrite are outside that audit. rewrite is last so a peer that
        // already holds a container lock can finish its lookup. The #3210
        // canary mutex is already held by live_compact; this function does
        // not take it (c-struct takes alloc and not the canary).
        std::array<std::unique_lock<std::shared_mutex>, kClosuresShardCount> shards;
        for (std::size_t i = 0; i < kClosuresShardCount; ++i)
            shards[i] = std::unique_lock<std::shared_mutex>(closures_shards_[i].mu);
        std::unique_lock<std::shared_mutex> mod_lock(module_mtx_);
        std::scoped_lock<std::recursive_mutex> alloc_lock(alloc_storage_lock_);
        std::scoped_lock<std::mutex> cover_lock(module_create_cover_mu_);
        std::scoped_lock<std::mutex> rewrite_lock(densify_rewrite_mu_);
        for (void*& op : opaque_heap_)
            rewrite_one(op);
        ffi_runtime_.bump_opaque_meta_epoch();
        if (!check_value_slots && densify_live_containers_prerewritten_) {
            // #4936: map fill. Pointer-key order does not change the entries.
            for (const auto& [k, v] : remap | std::views::all) {
                if (k && v)
                    densify_moved_rewrite_.insert_or_assign(k, v);
            }
        } else {
            densify_moved_rewrite_ = remap;
        }
        for (void* op : opaque_heap_)
            missed = missed || stale(op);
        if (check_value_slots) {
            for (void* s : densify_opaque_value_slots_)
                missed = missed || stale(s);
        }
        for (Env*& m : modules_) {
            void* p = m;
            rewrite_one(p);
            m = static_cast<Env*>(p);
        }
        for (Env* m : modules_)
            missed = missed || stale(m);
        if (check_value_slots) {
            for (void* s : densify_modules_value_slots_)
                missed = missed || stale(s);
        }
        for (void*& s : module_create_covers_)
            rewrite_one(s);
        for (void* s : module_create_covers_)
            missed = missed || stale(s);
        for (auto& cl_sh : closures_shards_) {
            for (auto& [cid, cl] : cl_sh.map) {
                (void)cid;
                void* flat = cl.flat;
                void* pool = cl.pool;
                rewrite_one(flat);
                rewrite_one(pool);
                cl.flat = static_cast<decltype(cl.flat)>(flat);
                cl.pool = static_cast<decltype(cl.pool)>(pool);
                missed = missed || stale(cl.flat) || stale(cl.pool);
            }
        }
        if (check_value_slots) {
            for (void* s : densify_closure_value_slots_)
                missed = missed || stale(s);
        }
        densify_live_containers_prerewritten_ = !check_value_slots;
        return !missed;
    } catch (...) {
        // [SILENCE-PRIM-#4386] remap throw fail-closes this window.
        // A partial pre-unlock rewrite must still suppress the second hop.
        if (check_value_slots)
            densify_live_containers_prerewritten_ = false;
        else
            densify_live_containers_prerewritten_ = true;
        return false;
    }
}
bool Evaluator::rewrite_live_containers_for_arena_(aura::ast::ASTArena* arena) noexcept {
    // Issue #4396: this arena's inflight scratch only. Does not disarm the
    // #4386 value-slot arm and does not stale-check those copies — the slot
    // walk after unlock rewrites them, and the later commit checks them.
    if (!arena || aura::ast::moving_compact_feature_enabled() == 0)
        return true;
    try {
        std::vector<void*> olds;
        arena->copy_inflight_moved_old(olds);
        if (olds.empty())
            return true;
        std::unordered_set<void*> old_set;
        std::unordered_map<void*, void*> remap;
        old_set.reserve(olds.size());
        remap.reserve(olds.size());
        for (void* old : olds) {
            if (!old || !old_set.insert(old).second)
                continue;
            void* neu = arena->resolve_object_remap(old);
            if (!neu || !arena->tracks_live_object(neu))
                continue;
            remap.emplace(old, neu);
        }
        if (old_set.empty())
            return true;
        return densify_apply_container_remap_(old_set, std::move(remap),
                                              /*check_value_slots=*/false);
    } catch (...) {
        // [SILENCE-PRIM-#4396] remap throw fail-closes this window.
        densify_live_containers_prerewritten_ = true;
        return false;
    }
}
bool Evaluator::densify_rewrite_containers_from_published_() noexcept {
    try {
        if (!arena_group_) {
            densify_live_containers_prerewritten_ = false;
            return false;
        }
        std::vector<void*> olds;
        arena_group_->collect_last_window_moved_old(olds);
        std::unordered_set<void*> old_set;
        std::unordered_map<void*, void*> remap;
        old_set.reserve(olds.size());
        remap.reserve(olds.size());
        for (void* old : olds) {
            if (old)
                old_set.insert(old);
        }
        arena_group_->fill_published_moved_rewrite(remap);
        if (old_set.empty()) {
            densify_live_containers_prerewritten_ = false;
            return false;
        }
        // One hop only. A destination may itself be some other object's
        // moved-old address (freelist reuse). Chasing twice would retarget
        // the survivor. Value slots were already rewritten by live_compact.
        return densify_apply_container_remap_(old_set, std::move(remap),
                                              /*check_value_slots=*/true);
    } catch (...) {
        // [SILENCE-PRIM-#4386] remap throw fail-closes this window.
        densify_live_containers_prerewritten_ = false;
        return false;
    }
}
bool Evaluator::commit_unstable_densify_root_remap(bool relocated) noexcept {
    if (!densify_unstable_slots_armed_.load(std::memory_order_acquire))
        return true;
    const auto self = std::this_thread::get_id();
    if (densify_value_slot_owner_.load(std::memory_order_acquire) != self)
        return true;
    if (densify_commit_active_)
        return true;
    densify_commit_active_ = true;
    struct Release : ::aura::core::NoCopy {
        Evaluator* ev;
        bool ok = true;
        ~Release() {
            ev->densify_unstable_slots_armed_.store(false, std::memory_order_release);
            while (ev->densify_reregister_inflight_.load(std::memory_order_acquire) != 0)
                std::this_thread::yield();
            ev->densify_forget_value_slots_();
            ev->densify_opaque_value_slots_.clear();
            ev->densify_modules_value_slots_.clear();
            ev->densify_closure_value_slots_.clear();
            ev->densify_value_slot_filling_ = false;
            ev->densify_commit_active_ = false;
            ev->densify_value_slot_owner_.store(std::thread::id{}, std::memory_order_release);
            ev->densify_value_slot_mu_.unlock();
        }
    } release{{}, this};
    try {
        if (relocated && arena_group_ && aura::ast::moving_compact_feature_enabled() != 0) {
            if (!densify_rewrite_containers_from_published_())
                release.ok = false;
        }
    } catch (...) {
        // [SILENCE-PRIM-#4386] commit throw fail-closes; the arm still unlocks.
        release.ok = false;
    }
    if (!release.ok &&
        aura::ast::g_moving_untracked_hard_abort_pref.load(std::memory_order_relaxed) > 0)
        aura::ast::arm_moving_incomplete_remap_sticky();
    return release.ok;
}
void Evaluator::push_opaque_heap_for_test(void* p) {
    const bool gate = aura::ast::moving_compact_feature_enabled() != 0;
    std::unique_lock<std::recursive_mutex> alloc(alloc_storage_lock_, std::defer_lock);
    std::unique_lock<std::mutex> rewrite(densify_rewrite_mu_, std::defer_lock);
    if (gate) {
        alloc.lock();
        rewrite.lock();
        p = densify_rewrite_lookup_locked_(p);
    }
    opaque_heap_.push_back(p);
    // Issue #4597: a raw append is generation 0, not a recycled slot.
    ffi_runtime_.note_appended_opaque(opaque_heap_);
    // note_ffi_opaque_alias_densify_cover: value-slot cover, not this element.
}
void Evaluator::push_module_env_for_test(void* p) {
    const bool gate = aura::ast::moving_compact_feature_enabled() != 0;
    std::unique_lock<std::shared_mutex> mod(module_mtx_);
    std::unique_lock<std::mutex> rewrite(densify_rewrite_mu_, std::defer_lock);
    if (gate) {
        rewrite.lock();
        p = densify_rewrite_lookup_locked_(p);
    }
    if (p != nullptr)
        static_cast<Env*>(p)->mark_workspace_root(); // Issue #5532
    modules_.push_back(static_cast<Env*>(p));
}
std::vector<void*> Evaluator::copy_opaque_heap_for_test() const {
    std::scoped_lock<std::recursive_mutex> alloc(alloc_storage_lock_);
    return opaque_heap_;
}
std::vector<void*> Evaluator::copy_module_ptrs_for_test() const {
    std::shared_lock<std::shared_mutex> mod(module_mtx_);
    std::vector<void*> out;
    out.reserve(modules_.size());
    for (Env* m : modules_)
        out.push_back(m);
    return out;
}
std::vector<void*> Evaluator::copy_closure_body_ptrs_for_test() const {
    std::array<std::shared_lock<std::shared_mutex>, kClosuresShardCount> rlock;
    for (std::size_t i = 0; i < kClosuresShardCount; ++i)
        rlock[i] = std::shared_lock<std::shared_mutex>(closures_shards_[i].mu);
    std::vector<void*> out;
    for (const auto& cl_sh : closures_shards_) {
        for (const auto& [cid, cl] : cl_sh.map) {
            (void)cid;
            if (cl.flat)
                out.push_back(cl.flat);
            if (cl.pool)
                out.push_back(cl.pool);
        }
    }
    return out;
}
} // namespace aura::compiler
// Issue #4046: native dispatch reads the Guard identity from this TU.
// Header TLS is per-TU under module linkage (#3640); the setter above
// and this getter share the module copy.
extern "C" void* aura_current_eval_identity(void) noexcept {
    return aura::gc_hooks::current_eval_identity();
}
extern "C" void aura_test_set_current_eval_identity(void* id) noexcept {
    aura::gc_hooks::set_current_eval_identity(id);
}
