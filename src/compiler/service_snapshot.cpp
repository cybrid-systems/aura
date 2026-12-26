// service_snapshot.cpp — CompilerService::snapshot moved out of the module
// interface (#5242). Move-only: the body is unchanged.
module;
#include "core/scale_constants.hh"
#include "observability_snapshot.h"    // CompilerSnapshot
#include "shape.h"                     // shape::make_fn_key
#include "compiler/type_feedback.h"    // Issue #6026: carry feedback profile into TierJob
#include "compiler/adaptive_jit.hh"    // Issue #6027: compiled-unit key/deps
#include "compiler/jit_assumptions.hh" // Issue #6027: DefineVersion dependency snapshot
#include "compiler/tier_policy.hh"     // Issue #6029: tier promotion policy
#include "compiler/tier_bandit.hh"     // Issue #6106: online cost model / UCB Bandit router
#include "compiler/jit_disk_cache.hh"
#include "compiler/pure_init_snapshot.hh" // Issue #6036: persistent cache records/seeds
#include "aura_jit.h"                     // Issue #6170: FlatDevirtSpec / branch weights
#include "core/escape_analysis.hh"        // Issue #6174: interprocedural escape map
#include <cstdio>                         // Issue #6030: tier2 spec trace
#include <ctime>                          // Issue #6029: short-script elapsed CPU
module aura.compiler.service;
import std;
namespace aura::compiler {
CompilerSnapshot CompilerService::snapshot() const {
    IrCacheGate ir_gate(ir_cache_gate_); // #4717 shared IR/closure cache
    CompilerSnapshot s;
    s.deopt_count = metrics_.deopt_count.load(std::memory_order_relaxed);
    s.specialization_hits = metrics_.specialization_hits.load(std::memory_order_relaxed);
    s.specialization_misses = metrics_.specialization_misses.load(std::memory_order_relaxed);
    s.shape_changes_observed = metrics_.shape_changes_observed.load(std::memory_order_relaxed);
    s.jit_compilations = metrics_.jit_compilations.load(std::memory_order_relaxed);
    s.jit_compile_misses = metrics_.jit_compile_misses.load(std::memory_order_relaxed);
    s.jit_cache_evictions = metrics_.jit_cache_evictions.load(std::memory_order_relaxed);
    s.aot_emits = metrics_.aot_emits.load(std::memory_order_relaxed);
    s.aot_fallbacks = metrics_.aot_fallbacks.load(std::memory_order_relaxed);
    s.arena_bytes_used = metrics_.arena_bytes_used.load(std::memory_order_relaxed);
    s.arena_bytes_peak = metrics_.arena_bytes_peak.load(std::memory_order_relaxed);
    // Issue #250: atomic-batch observability.
    s.atomic_batch_count = evaluator_.atomic_batch_count();
    s.atomic_batch_ops_total = evaluator_.atomic_batch_ops_total();
    s.atomic_batch_rollbacks = evaluator_.atomic_batch_rollbacks();
    s.atomic_batch_bumps_saved_total = evaluator_.atomic_batch_bumps_saved_total();
    // Issue #252: closure dual-path observability. Read
    // from the shared CompilerMetrics struct (also bumped
    // by the IR's IROpcode::Call/Apply). The Evaluator's
    // apply_closure writes to the same struct via the
    // compiler_metrics_ pointer set in the constructor.
    s.closure_calls_total = metrics_.closure_calls_total.load(std::memory_order_relaxed);
    s.closure_ffi_calls = metrics_.closure_ffi_calls.load(std::memory_order_relaxed);
    s.closure_tw_calls = metrics_.closure_tw_calls.load(std::memory_order_relaxed);
    s.closure_tier_native_calls =
        metrics_.closure_tier_native_calls.load(std::memory_order_relaxed);
    s.closure_ir_calls = metrics_.closure_ir_calls.load(std::memory_order_relaxed);
    s.closure_bridge_calls = metrics_.closure_bridge_calls.load(std::memory_order_relaxed);
    s.closure_stale_returns = metrics_.closure_stale_returns.load(std::memory_order_relaxed);
    // Issue #253: linear-move elision count (lifetime total).
    s.linear_elide_count = metrics_.linear_elide_count.load(std::memory_order_relaxed);
    // Issue #433: dead coercion elimination
    // (lifetime total of CastOps eliminated by the
    // DeadCoercionEliminationPass).
    s.dead_coercion_eliminated_total =
        metrics_.dead_coercion_eliminated_total.load(std::memory_order_relaxed);
    // Issue #508: elapsed_us + kept_for_debug exposure.
    s.dead_coercion_elapsed_us_total =
        metrics_.dead_coercion_elapsed_us_total.load(std::memory_order_relaxed);
    s.dead_coercion_kept_for_debug_total =
        metrics_.dead_coercion_kept_for_debug_total.load(std::memory_order_relaxed);
    // Issue #629: zero-overhead coercion path observability.
    s.coercion_castop_emitted_total =
        metrics_.coercion_castop_emitted_total.load(std::memory_order_relaxed);
    s.coercion_type_prop_hits_total =
        metrics_.coercion_type_prop_hits_total.load(std::memory_order_relaxed);
    s.coercion_narrow_evidence_hits_total =
        metrics_.coercion_narrow_evidence_hits_total.load(std::memory_order_relaxed);
    s.coercion_zerooverhead_win_total =
        metrics_.coercion_zerooverhead_win_total.load(std::memory_order_relaxed);
    s.coercion_post_narrow_elim_opportunities_total =
        metrics_.coercion_post_narrow_elim_opportunities_total.load(std::memory_order_relaxed);
    s.coercion_narrow_blame_chain_hits_total =
        metrics_.coercion_narrow_blame_chain_hits_total.load(std::memory_order_relaxed);
    s.coercion_cast_elim_from_narrow_total =
        metrics_.coercion_cast_elim_from_narrow_total.load(std::memory_order_relaxed);
    // Issue #487: dirty propagation + IR re-lower
    // observability. Mirror the 2 lifetime
    // counters and compute the derived trigger
    // rate (basis points: should_relower /
    // affected_subtree * 10000).
    s.should_relower_total = metrics_.should_relower_total.load(std::memory_order_relaxed);
    s.affected_subtree_total = metrics_.affected_subtree_total.load(std::memory_order_relaxed);
    if (s.affected_subtree_total > 0) {
        s.dirty_trigger_rate_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.should_relower_total, s.affected_subtree_total));
    } else {
        s.dirty_trigger_rate_bp = 0;
    }
    // Issue #1474 / #1495: per-block re-lower observability.
    // Mirror incremental_relower_blocks_total + full_relower_count
    // and derive dirty_block_ratio_bp from the existing
    // ir_soa_block_dirty_hits_total /
    // ir_soa_relower_blocks_saved_total pair.
    s.incremental_relower_blocks_total =
        metrics_.incremental_relower_blocks_total.load(std::memory_order_relaxed);
    s.full_relower_count = metrics_.relower_full_called_count.load(std::memory_order_relaxed);
    {
        const std::uint64_t hits =
            metrics_.ir_soa_block_dirty_hits_total.load(std::memory_order_relaxed);
        const std::uint64_t saved =
            metrics_.ir_soa_relower_blocks_saved_total.load(std::memory_order_relaxed);
        const std::uint64_t sum = hits + saved;
        s.dirty_block_ratio_bp =
            static_cast<std::uint64_t>(::aura::core::consts::basis_points(hits, sum));
    }
    // Issue #387: Type Dependency Graph observability.
    // Mirrors the 3 atomics; derives type_dep_graph_hit_rate_bp.
    s.type_dep_graph_lookups = metrics_.type_dep_graph_lookups.load(std::memory_order_relaxed);
    s.type_dep_graph_hits = metrics_.type_dep_graph_hits.load(std::memory_order_relaxed);
    s.type_dep_graph_size = metrics_.type_dep_graph_size.load(std::memory_order_relaxed);
    if (s.type_dep_graph_lookups > 0) {
        s.type_dep_graph_hit_rate_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.type_dep_graph_hits, s.type_dep_graph_lookups));
    } else {
        s.type_dep_graph_hit_rate_bp = 0;
    }
    // Issue #254: IR SoA dual-emit counters (lifetime total).
    s.ir_soa_instructions_emitted =
        metrics_.ir_soa_instructions_emitted.load(std::memory_order_relaxed);
    s.ir_soa_functions_emitted = metrics_.ir_soa_functions_emitted.load(std::memory_order_relaxed);
    // Issue #255: reference stability observability. Read
    // the live counters from the workspace FlatAST (they
    // live on FlatAST, not on CompilerMetrics — the bump
    // sites are in ast.ixx where they have direct access
    // to the generation_ + node_gen_ state). If no
    // workspace is set (e.g. pre-init), all counts stay 0.
    if (auto* ws_flat = evaluator_.workspace_flat()) {
        s.bump_generation_count = ws_flat->bump_generation_count();
        s.is_valid_check_count = ws_flat->is_valid_check_count();
        s.stable_ref_invalidations = ws_flat->stable_ref_invalidations();
        s.atomic_batch_commits = ws_flat->atomic_batch_commits_v();
        // Issue #343: long-term stability observability.
        // current_generation is the live value of
        // FlatAST::generation_ (uint16_t, 1..65535);
        // generation_wrap_count is the lifetime total
        // of wrap-arounds; node_gen_stale_access_count
        // is the lifetime total of stale NodeId
        // accesses. These are all read from the
        // workspace FlatAST (they live there, not on
        // CompilerMetrics).
        s.current_generation = ws_flat->current_generation();
        s.generation_wrap_count = ws_flat->generation_wrap_count();
        s.node_gen_stale_access_count = ws_flat->node_gen_stale_access_count();
        // Issue #368: current wrap_epoch_ so AI agents can
        // checkpoint / compact before the next wrap.
        s.current_wrap_epoch = ws_flat->wrap_epoch();
        // Issue #369/370: structural rollback + safe-view
        // counters.
        s.structural_rollback_success = ws_flat->structural_rollback_success();
        s.structural_rollback_besteffort = ws_flat->structural_rollback_besteffort();
        s.children_safe_view_count = ws_flat->children_safe_view_count();
        s.parent_safe_view_count = ws_flat->parent_safe_view_count();
        // Issue #1281/#1282: children topology restore + wrap restamp.
        s.children_topology_restore_count = ws_flat->children_topology_restore_count();
        // Issue #1502: parent_ topology rebuild after failed boundary.
        s.parent_topology_restore_count = ws_flat->parent_topology_restore_count();
        s.auto_restamp_on_wrap_count = ws_flat->auto_restamp_on_wrap_count();
        // Issue #256: AST operation observability counters
        // (children/parent_of/mark_dirty_upward call counts
        // + total nodes marked dirty).
        s.children_call_count = ws_flat->children_call_count();
        s.parent_of_call_count = ws_flat->parent_of_call_count();
        s.mark_dirty_upward_call_count = ws_flat->mark_dirty_upward_call_count();
        s.mark_dirty_total_nodes = ws_flat->mark_dirty_total_nodes();
    }
    // Issue #258 / #1797: multi-mutation incremental typecheck
    // observability. Read the 4 type-cache counters as one
    // snapshot so derived ratios are not mixed across epochs.
    {
        const auto tc_snap = metrics_.snapshot_type_cache_stats();
        s.typecheck_cache_hits_total = tc_snap.hits;
        s.typecheck_cache_misses_total = tc_snap.misses;
        s.typecheck_stale_cache_total = tc_snap.stale;
        s.typecheck_gen_saved_total = tc_snap.gen_saved;
    }
    s.delta_solve_time_us = metrics_.delta_solve_time_us.load(std::memory_order_relaxed);
    const std::uint64_t total = s.typecheck_cache_hits_total + s.typecheck_cache_misses_total +
                                s.typecheck_stale_cache_total;
    if (total > 0) {
        s.multi_mutation_recompute_ratio_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.typecheck_cache_misses_total, total));
    } else {
        s.multi_mutation_recompute_ratio_bp = 0;
    }
    // Issue #412: gen_saved_ratio_bp from the same snapshot.
    const std::uint64_t gen_total = s.typecheck_stale_cache_total + s.typecheck_gen_saved_total;
    if (gen_total > 0) {
        s.typecheck_gen_saved_ratio_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.typecheck_gen_saved_total, gen_total));
    } else {
        s.typecheck_gen_saved_ratio_bp = 0;
    }
    // Issue #412 follow-up #1: mirror the 2
    // per-binding gen counters and compute the
    // derived hit ratio (basis points:
    // per_binding_gen_hits / (per_binding_gen_hits +
    // stale_cache) * 10000). 0 when no per-binding
    // hits have happened yet.
    s.per_binding_gen_hits_total =
        metrics_.per_binding_gen_hits_total.load(std::memory_order_relaxed);
    // The per_binding_gen_bumps_total counter comes
    // from the workspace FlatAST (it's bumped on
    // every mark_dirty_upward on a binding node).
    // Read from the workspace if available. The
    // accumulator is a separate field (NOT
    // per_binding_gen_bumps_total in CompilerMetrics)
    // because snapshot() is const and we can't
    // fetch_add on a const atomic. The accumulator
    // is mutable so the lifetime total persists
    // across snapshots.
    std::uint64_t binding_gen_bumps_from_flat = 0;
    if (auto* ws = evaluator_.workspace_flat()) {
        binding_gen_bumps_from_flat = ws->binding_gen_bumps_total();
    }
    if (binding_gen_bumps_from_flat > last_per_binding_gen_bumps_) {
        per_binding_gen_bumps_acc_ += binding_gen_bumps_from_flat - last_per_binding_gen_bumps_;
        last_per_binding_gen_bumps_ = binding_gen_bumps_from_flat;
    }
    s.per_binding_gen_bumps_total = per_binding_gen_bumps_acc_;
    const std::uint64_t pb_total = s.per_binding_gen_hits_total + s.typecheck_stale_cache_total;
    if (pb_total > 0) {
        s.per_binding_gen_hit_ratio_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.per_binding_gen_hits_total, pb_total));
    } else {
        s.per_binding_gen_hit_ratio_bp = 0;
    }
    // Issue #1872: 0–100 hit-rate mirror of hit_ratio_bp for
    // dashboards (same formula as incremental_locality_hit_rate).
    metrics_.per_binding_gen_hit_rate.store(s.per_binding_gen_hit_ratio_bp / 100u,
                                            std::memory_order_relaxed);
    // Issue #413: invalidation trace records count.
    // Read from the workspace FlatAST (the trace
    // vector is per-FlatAST, lifetime = FlatAST
    // lifetime). Accumulate via the same pattern as
    // per_binding_gen_bumps_total.
    std::uint64_t trace_records_from_flat = 0;
    if (auto* ws = evaluator_.workspace_flat()) {
        trace_records_from_flat = ws->invalidation_trace_records_total();
    }
    if (trace_records_from_flat > last_invalidation_trace_records_) {
        invalidation_trace_records_acc_ +=
            trace_records_from_flat - last_invalidation_trace_records_;
        last_invalidation_trace_records_ = trace_records_from_flat;
    }
    s.invalidation_trace_records_total = invalidation_trace_records_acc_;
    // Issue #386: mirror the 3 narrowing
    // observability counters and compute the
    // derived applied ratio (basis points:
    // applied / (applied + skipped) * 10000).
    // 0 when no narrowing has happened yet.
    s.narrowing_applied_total = metrics_.narrowing_applied_total.load(std::memory_order_relaxed);
    s.narrowing_skipped_total = metrics_.narrowing_skipped_total.load(std::memory_order_relaxed);
    s.narrowing_reanalyzed_total =
        metrics_.narrowing_reanalyzed_total.load(std::memory_order_relaxed);
    // Issue #338: mirror the 2 and/or precision
    // counters.
    s.and_or_meet_uses_total = metrics_.and_or_meet_uses_total.load(std::memory_order_relaxed);
    s.and_or_join_uses_total = metrics_.and_or_join_uses_total.load(std::memory_order_relaxed);
    // Issue #2148: mirror precise meet hits (TypeRegistry bumps
    // the same atomic via set_meet_precision_counter).
    s.meet_precision_hit_total = metrics_.meet_precision_hit_total.load(std::memory_order_relaxed);
    // Issue #434: per-node occurrence dirty recovery.
    s.narrowing_dirty_recovery_total =
        metrics_.narrowing_dirty_recovery_total.load(std::memory_order_relaxed);
    // Issue #390: schema cache observability.
    s.schema_cache_lookups_total =
        metrics_.schema_cache_lookups_total.load(std::memory_order_relaxed);
    s.schema_cache_hits_total = metrics_.schema_cache_hits_total.load(std::memory_order_relaxed);
    if (s.schema_cache_lookups_total > 0) {
        s.schema_cache_hit_rate_bp = static_cast<std::uint64_t>(::aura::core::consts::basis_points(
            s.schema_cache_hits_total, s.schema_cache_lookups_total));
    } else {
        s.schema_cache_hit_rate_bp = 0;
    }
    // Issue #409: fine-grained constraint
    // dependency tracking observability. Mirror
    // the 2 lifetime counters and compute the
    // derived ratio (basis points: processed /
    // total * 10000).
    s.delta_constraints_processed_total =
        metrics_.delta_constraints_processed_total.load(std::memory_order_relaxed);
    s.delta_constraints_total = metrics_.delta_constraints_total.load(std::memory_order_relaxed);
    s.delta_conflict_reverify_total =
        metrics_.delta_conflict_reverify_total.load(std::memory_order_relaxed);
    s.delta_conflict_detected_total =
        metrics_.delta_conflict_detected_total.load(std::memory_order_relaxed);
    s.reverify_truncated_total = metrics_.reverify_truncated_total.load(std::memory_order_relaxed);
    s.constraint_blame_chain_complete_total =
        metrics_.constraint_blame_chain_complete_total.load(std::memory_order_relaxed);
    s.constraint_reverify_narrow_hits_total =
        metrics_.constraint_reverify_narrow_hits_total.load(std::memory_order_relaxed);
    s.constraint_reverify_timeout_prevented_total =
        metrics_.constraint_reverify_timeout_prevented_total.load(std::memory_order_relaxed);
    s.constraint_stale_blame_invalidation_total =
        metrics_.constraint_stale_blame_invalidation_total.load(std::memory_order_relaxed);
    s.solve_delta_full_solve_fallback_total =
        metrics_.solve_delta_full_solve_fallback_total.load(std::memory_order_relaxed);
    if (s.delta_constraints_total > 0) {
        s.delta_solve_constraints_ratio_bp =
            static_cast<std::uint64_t>(::aura::core::consts::basis_points(
                s.delta_constraints_processed_total, s.delta_constraints_total));
    } else {
        s.delta_solve_constraints_ratio_bp = 0;
    }
    // Issue #341: match + Occurrence Typing
    // observability. Mirror the 2 lifetime
    // counters and compute the derived ratio
    // (basis points: narrowed / total * 10000).
    s.match_subject_narrowed_total =
        metrics_.match_subject_narrowed_total.load(std::memory_order_relaxed);
    s.match_subject_total = metrics_.match_subject_total.load(std::memory_order_relaxed);
    if (s.match_subject_total > 0) {
        s.match_narrowed_ratio_bp = static_cast<std::uint64_t>(::aura::core::consts::basis_points(
            s.match_subject_narrowed_total, s.match_subject_total));
    } else {
        s.match_narrowed_ratio_bp = 0;
    }
    // Issue #612: ADT/match exhaustiveness post-mutation
    // reliability observability.
    s.adt_exhaust_rechecks_total =
        metrics_.adt_exhaust_rechecks_total.load(std::memory_order_relaxed);
    s.adt_variant_mutate_impacts_total =
        metrics_.adt_variant_mutate_impacts_total.load(std::memory_order_relaxed);
    s.adt_stale_exhaust_prevented_total =
        metrics_.adt_stale_exhaust_prevented_total.load(std::memory_order_relaxed);
    s.adt_occurrence_narrow_in_match_total =
        metrics_.adt_occurrence_narrow_in_match_total.load(std::memory_order_relaxed);
    s.adt_pattern_narrow_refreshes_total =
        metrics_.adt_pattern_narrow_refreshes_total.load(std::memory_order_relaxed);
    s.adt_non_exhaustive_caught_total =
        metrics_.adt_non_exhaustive_caught_total.load(std::memory_order_relaxed);
    s.adt_pattern_provenance_complete_total =
        metrics_.adt_pattern_provenance_complete_total.load(std::memory_order_relaxed);
    s.hardware_backend_hook_calls_total =
        metrics_.hardware_backend_hook_calls_total.load(std::memory_order_relaxed);
    s.commercial_reemits_total = metrics_.commercial_reemits_total.load(std::memory_order_relaxed);
    s.feedback_mutate_hits_total =
        metrics_.feedback_mutate_hits_total.load(std::memory_order_relaxed);
    s.ppa_savings_total = metrics_.ppa_savings_total.load(std::memory_order_relaxed);
    s.verification_loop_success_total =
        metrics_.verification_loop_success_total.load(std::memory_order_relaxed);
    s.sv_emit_parse_success_total =
        metrics_.sv_emit_parse_success_total.load(std::memory_order_relaxed);
    s.sv_emit_parse_fail_total = metrics_.sv_emit_parse_fail_total.load(std::memory_order_relaxed);
    s.commercial_simulator_runs_total =
        metrics_.commercial_simulator_runs_total.load(std::memory_order_relaxed);
    s.sv_diff_emits_total = metrics_.sv_diff_emits_total.load(std::memory_order_relaxed);
    s.sva_structured_mutate_hits_total =
        metrics_.sva_structured_mutate_hits_total.load(std::memory_order_relaxed);
    s.primitive_skeleton_generations_total =
        metrics_.primitive_skeleton_generations_total.load(std::memory_order_relaxed);
    // Issue #342: narrowing provenance
    // observability. Mirrors the lifetime
    // counter in CompilerMetrics.
    s.narrowing_provenance_total =
        metrics_.narrowing_provenance_total.load(std::memory_order_relaxed);
    s.occurrence_stale_refreshes_total =
        metrics_.occurrence_stale_refreshes_total.load(std::memory_order_relaxed);
    s.occurrence_blame_chain_complete_total =
        metrics_.occurrence_blame_chain_complete_total.load(std::memory_order_relaxed);
    // Issue #639: narrow blame + stale invalidation.
    s.narrow_stale_caught_total =
        metrics_.narrow_stale_caught_total.load(std::memory_order_relaxed);
    s.narrow_blame_attached_total =
        metrics_.narrow_blame_attached_total.load(std::memory_order_relaxed);
    s.narrow_invalidation_post_mutate_total =
        metrics_.narrow_invalidation_post_mutate_total.load(std::memory_order_relaxed);
    if (auto* ws = evaluator_.workspace_flat()) {
        s.narrow_invalidation_post_mutate_total += ws->narrow_invalidation_post_mutate_count();
    }
    s.narrow_safe_fallback_total =
        metrics_.narrow_safe_fallback_total.load(std::memory_order_relaxed);
    // Issue #627: bidirectional check-mode narrow observability.
    s.check_mode_narrow_hits_total =
        metrics_.check_mode_narrow_hits_total.load(std::memory_order_relaxed);
    s.synthesize_check_switch_count_total =
        metrics_.synthesize_check_switch_count_total.load(std::memory_order_relaxed);
    s.post_mutate_narrow_consistency_total =
        metrics_.post_mutate_narrow_consistency_total.load(std::memory_order_relaxed);
    s.stale_check_narrow_prevented_total =
        metrics_.stale_check_narrow_prevented_total.load(std::memory_order_relaxed);
    // Issue #383: ConstraintSystem worklist +
    // consistent_unify observability. Mirror
    // the 3 lifetime counters in
    // CompilerMetrics.
    s.consistent_unify_total = metrics_.consistent_unify_total.load(std::memory_order_relaxed);
    s.consistent_subtype_total = metrics_.consistent_subtype_total.load(std::memory_order_relaxed);
    s.worklist_restart_total = metrics_.worklist_restart_total.load(std::memory_order_relaxed);
    // Issue #385: Let-Poly caching observability.
    // Mirror the 3 lifetime counters and compute
    // the derived dedup ratio (basis points:
    // dedup_hits / register * 10000).
    s.poly_register_total = metrics_.poly_register_total.load(std::memory_order_relaxed);
    s.poly_dedup_hits_total = metrics_.poly_dedup_hits_total.load(std::memory_order_relaxed);
    s.poly_instantiate_total = metrics_.poly_instantiate_total.load(std::memory_order_relaxed);
    if (s.poly_register_total > 0) {
        s.poly_dedup_ratio_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.poly_dedup_hits_total, s.poly_register_total));
    } else {
        s.poly_dedup_ratio_bp = 0;
    }
    const std::uint64_t narrow_total = s.narrowing_applied_total + s.narrowing_skipped_total;
    if (narrow_total > 0) {
        s.narrowing_applied_ratio_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.narrowing_applied_total, narrow_total));
    } else {
        s.narrowing_applied_ratio_bp = 0;
    }
    // Issue #259: type metadata propagation observability.
    // Read lifetime totals from CompilerMetrics, compute
    // the derived coverage (basis points: 0-10000).
    s.ir_instructions_total = metrics_.ir_instructions_total.load(std::memory_order_relaxed);
    s.ir_instructions_with_type_total =
        metrics_.ir_instructions_with_type_total.load(std::memory_order_relaxed);
    if (s.ir_instructions_total > 0) {
        s.type_propagation_coverage_bp =
            static_cast<std::uint64_t>(::aura::core::consts::basis_points(
                s.ir_instructions_with_type_total, s.ir_instructions_total));
    } else {
        s.type_propagation_coverage_bp = 0;
    }
    // Issue #410: per-symbol dirty observability. Mirror
    // the 2 lifetime counters and compute the derived
    // reduction ratio (basis points). The ancestor-avg is
    // computed from the mark_dirty_total_nodes /
    // mark_dirty_upward_call_count ratio that the
    // observable already exposes (Issue #256). When that
    // avg is 0 (no calls yet) the derived ratio stays 0.
    s.per_symbol_dirty_lookups_total =
        metrics_.per_symbol_dirty_lookups_total.load(std::memory_order_relaxed);
    s.per_symbol_dirty_uses_total =
        metrics_.per_symbol_dirty_uses_total.load(std::memory_order_relaxed);
    if (s.per_symbol_dirty_lookups_total > 0 && s.mark_dirty_upward_call_count > 0) {
        const std::uint64_t avg_ancestor_depth =
            s.mark_dirty_total_nodes / s.mark_dirty_upward_call_count;
        const std::uint64_t est_ancestor_uses =
            avg_ancestor_depth * s.per_symbol_dirty_lookups_total;
        s.per_symbol_dirty_reduction_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.per_symbol_dirty_uses_total, est_ancestor_uses));
    } else {
        s.per_symbol_dirty_reduction_bp = 0;
    }
    // Issue #411: post-mutation auto-incremental typecheck
    // observability. Mirror the 2 lifetime counters and
    // compute the derived average (basis points:
    // re_inferred * 10000 / max(auto_invocations, 1)).
    // The average is 0 when no auto-invocations have
    // happened yet (i.e. before any typed_mutate or when
    // the mode is set to Lazy/Disabled).
    s.incremental_typecheck_auto_invocations_total =
        metrics_.incremental_typecheck_auto_invocations_total.load(std::memory_order_relaxed);
    s.incremental_typecheck_re_inferred_total =
        metrics_.incremental_typecheck_re_inferred_total.load(std::memory_order_relaxed);
    if (s.incremental_typecheck_auto_invocations_total > 0) {
        s.incremental_typecheck_avg_re_inferred_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.incremental_typecheck_re_inferred_total,
                                               s.incremental_typecheck_auto_invocations_total));
    } else {
        s.incremental_typecheck_avg_re_inferred_bp = 0;
    }
    // Issue #411 follow-up #1: mirror the 4 per-symbol
    // counters and compute the derived path-share
    // metric. 0 when no re-inference has happened yet.
    s.per_symbol_reinfer_used_total =
        metrics_.per_symbol_reinfer_used_total.load(std::memory_order_relaxed);
    s.per_symbol_reinfer_visited_total =
        metrics_.per_symbol_reinfer_visited_total.load(std::memory_order_relaxed);
    s.ancestor_reinfer_used_total =
        metrics_.ancestor_reinfer_used_total.load(std::memory_order_relaxed);
    s.ancestor_reinfer_visited_total =
        metrics_.ancestor_reinfer_visited_total.load(std::memory_order_relaxed);
    const std::uint64_t total_visited =
        s.per_symbol_reinfer_visited_total + s.ancestor_reinfer_visited_total;
    if (total_visited > 0) {
        s.per_symbol_path_share_bp = static_cast<std::uint64_t>(
            ::aura::core::consts::basis_points(s.per_symbol_reinfer_visited_total, total_visited));
    } else {
        s.per_symbol_path_share_bp = 0;
    }
    // Issue #411 fu1 follow-up #2: mirror the 3
    // per-DefUseIndex counters and compute the
    // derived average (basis points:
    // per_defuse_index_visited / max(per_defuse_index_used, 1) * 10000).
    // 0 when no per-DefUseIndex invocations have
    // happened yet.
    s.per_defuse_index_used_total =
        metrics_.per_defuse_index_used_total.load(std::memory_order_relaxed);
    s.per_defuse_index_visited_total =
        metrics_.per_defuse_index_visited_total.load(std::memory_order_relaxed);
    s.per_defuse_index_walk_fallback_total =
        metrics_.per_defuse_index_walk_fallback_total.load(std::memory_order_relaxed);
    if (s.per_defuse_index_used_total > 0) {
        s.per_defuse_index_visited_avg_bp =
            static_cast<std::uint64_t>(::aura::core::consts::basis_points(
                s.per_defuse_index_visited_total, s.per_defuse_index_used_total));
    } else {
        s.per_defuse_index_visited_avg_bp = 0;
    }
    // Issue #247: populate marker distribution by walking
    // workspace_flat_->marker_column(). We grab a
    // shared_lock on workspace_mtx_ to keep the flat
    // pointer stable during the read. If no workspace is
    // set (workspace_flat_ is null), all counts stay 0.
    //
    // Note: snapshot() is const but lock_workspace_shared is
    // non-const (it modifies the mutex's internal state). We
    // const_cast the Evaluator reference. This is safe
    // because the shared_mutex's internal state is mutable
    // (its lock/unlock operations don't change the logical
    // contents of the Evaluator).
    //
    // Re-entrancy: snapshot() can be called from the IR
    // interpreter via Aura primitives (e.g. (query:*) that
    // compute hash fields from runtime stats). If the
    // interpreter runs while set-code / restore-ast /
    // mutate holds workspace_mtx_ unique_lock, calling
    // lock_workspace_shared() here would deadlock
    // (EDEADLK / "Resource deadlock avoided"). Use
    // try_lock_shared() and skip the marker read on
    // contention — the marker counts are observability
    // hints, not correctness state, so a missed read is
    // acceptable.
    {
        auto& eval_mut = const_cast<Evaluator&>(evaluator_);
        if (eval_mut.try_lock_workspace_shared()) {
            struct UnlockGuard : ::aura::core::NoCopy {
                Evaluator& e;
                ~UnlockGuard() { e.unlock_workspace_shared(); }
            } guard{{}, eval_mut};
            const auto* wf = eval_mut.workspace_flat();
            if (wf) {
                const auto& markers = wf->marker_column();
                s.marker_total_count = markers.size();
                for (auto m : markers) {
                    auto val = static_cast<int>(m);
                    if (val == 0)
                        ++s.marker_user_count;
                    else if (val == 1)
                        ++s.marker_macro_introduced_count;
                    else if (val == 2)
                        ++s.marker_bool_literal_count;
                }
            }
        }
        // else: contended — the caller already holds unique_lock
        // (e.g. set-code, restore-ast, mutate:*). Skip marker read.
    }
    // Populate per-function metrics from the JIT cache.
    // Issue #968: fill total_calls / deopt / hit / miss / hit_rate /
    // specialized_for from ShapeProfiler + global specialization counters
    // (previously left at zero → --metrics / evo-explain always zeros).
    {
        std::shared_lock cache_read(jit_cache_mtx_);
        const auto hits = metrics_.specialization_hits.load(std::memory_order_relaxed);
        const auto misses = metrics_.specialization_misses.load(std::memory_order_relaxed);
        for (auto& [name, entry] : jit_cache_) {
            FnMetrics fm;
            fm.name = name;
            fm.has_shape_map = entry.has_shape_map;
            auto fn_key = shape::make_fn_key(session_id_, name);
            auto sm = shape_profiler_.metrics(fn_key);
            fm.total_calls = sm.total_calls;
            fm.deopt_count = sm.deopt_count;
            // Distribute global specialization hit/miss proportionally is
            // hard without per-fn counters; surface profile stability as
            // hit when shape-stable, miss otherwise when profiled.
            if (sm.total_calls > 0) {
                if (shape_profiler_.is_stable(fn_key)) {
                    fm.hit_count =
                        sm.total_calls > sm.deopt_count ? sm.total_calls - sm.deopt_count : 0;
                    fm.miss_count = sm.deopt_count;
                } else {
                    fm.hit_count = 0;
                    fm.miss_count = sm.total_calls;
                }
                const auto denom = fm.hit_count + fm.miss_count;
                fm.hit_rate = denom > 0
                                  ? static_cast<double>(fm.hit_count) / static_cast<double>(denom)
                                  : 0.0;
                fm.specialized_for =
                    static_cast<std::uint32_t>(shape_profiler_.dominant_shape(fn_key));
            } else if (entry.has_shape_map) {
                // Compiled with shape map but not yet profiled: still mark
                // specialized path available using global hit/miss ratio.
                fm.hit_count = hits;
                fm.miss_count = misses;
                const auto denom = hits + misses;
                fm.hit_rate =
                    denom > 0 ? static_cast<double>(hits) / static_cast<double>(denom) : 0.0;
            }
            s.functions.push_back(std::move(fm));
        }
        // Issue #1674: surface render hot-path activity as synthetic FnMetrics
        // so --metrics / agents see non-zero total_calls for present even when
        // the function is not in the JIT IR cache (EDSL primitive path).
        {
            FnMetrics rf;
            rf.name = "terminal-present-batch";
            rf.has_shape_map = false;
            rf.total_calls = metrics_.terminal_present_batch_total.load(std::memory_order_relaxed);
            const auto skips = metrics_.render_hotpath_skip_total.load(std::memory_order_relaxed);
            if (rf.total_calls > 0) {
                rf.miss_count = skips <= rf.total_calls ? skips : rf.total_calls;
                rf.hit_count = rf.total_calls > rf.miss_count ? rf.total_calls - rf.miss_count : 0;
                const auto denom = rf.hit_count + rf.miss_count;
                rf.hit_rate = denom > 0
                                  ? static_cast<double>(rf.hit_count) / static_cast<double>(denom)
                                  : 0.0;
                rf.deopt_count = metrics_.render_jit_deopt_applied.load(std::memory_order_relaxed);
                s.functions.push_back(std::move(rf));
            }
        }
    }
    return s;
}
namespace {
    // Issue #6070: pure, side-effect-free primitives that are safe to invoke via
    // Op::Primitive + Op::Call from a tier-JIT native frame. On any deopt or
    // error return, whole-function re-run on the interpreter is idempotent.
    bool tier_pure_prim_safe(std::string_view name) {
        static const std::unordered_set<std::string_view> kPure = {
            "abs",
            "inexact->exact",
            "exact",
            "current-time",
            "current-time-ms",
            "monotonic-ms",
            "string?",
            "number?",
            "char?",
            "symbol?",
            "boolean?",
            "void?",
            "null?",
            "pair?",
            "vector?",
            "hash?",
            "error?",
            "exact?",
            "inexact?",
            "integer?",
            "eqv?",
            "modulo",
            "quotient",
            "remainder",
            "floor",
            "ceiling",
            "round",
            "truncate",
            "min",
            "max",
            "sqrt",
            "inexact",
            "number->string",
            "string->number",
            "+",
            "-",
            "*",
            "/",
            "<",
            ">",
            "=",
            "<=",
            ">=",
            "string-append",
            "string-length",
            "string-ref",
            "substring",
            "string=?",
            "string<?",
            "string>?",
            "string<=?",
            "string>=?",
            "string-prefix?",
            "string-suffix?",
            "string-contains?",
            "hash-ref",
            "hash-has-key?",
            "hash-length",
            "hash-count",
            "char=?",
            "char<?",
            "char->integer",
            "integer->char",
            "bytes?",
            "bytes-length",
            "bytes-ref",
            "bytes-compare",
            "bytes=?",
            // Issue #6181: service-mode JSON / string / channel / atomic /
            // hash primitives reached as primitive values (OpPrimitive+Call).
            "json-encode",
            "json-parse",
            "json-get-string",
            "string-join",
            "string-trim",
            "string-split",
            "string-upcase",
            "string-downcase",
            "hash-set!",
            "hash-remove!",
            "channel:create",
            "channel:send",
            "channel:recv",
            "channel:try-recv",
            "channel:close",
            "atomic:counter",
            "atomic:add!",
            "atomic:counter-value",
            "atomic:update!",
            "atomic:hash-update!",
        };
        return kPure.contains(name);
    }

    // Issue #6170: profile-guided devirtualization. A callee eligible for
    // inlining is a small, user-origin, capture-free IRFunction whose body
    // only uses scalar/branch/return ops (so cloning slots and returns into
    // the caller is mechanical and cannot introduce hidden closure state).
    bool profile_inline_opcode(uint32_t opcode) noexcept {
        switch (static_cast<aura::ir::IROpcode>(opcode)) {
            case aura::ir::IROpcode::Nop:
            case aura::ir::IROpcode::ConstI64:
            case aura::ir::IROpcode::ConstBool:
            case aura::ir::IROpcode::ConstVoid:
            case aura::ir::IROpcode::Local:
            case aura::ir::IROpcode::Arg:
            case aura::ir::IROpcode::Add:
            case aura::ir::IROpcode::Sub:
            case aura::ir::IROpcode::Mul:
            case aura::ir::IROpcode::Div:
            case aura::ir::IROpcode::Eq:
            case aura::ir::IROpcode::Lt:
            case aura::ir::IROpcode::Gt:
            case aura::ir::IROpcode::Le:
            case aura::ir::IROpcode::Ge:
            case aura::ir::IROpcode::And:
            case aura::ir::IROpcode::Or:
            case aura::ir::IROpcode::Not:
            case aura::ir::IROpcode::Branch:
            case aura::ir::IROpcode::Jump:
            case aura::ir::IROpcode::Return:
            case aura::ir::IROpcode::IsError:
                return true;
            default:
                return false;
        }
    }

    bool profile_inline_eligible(const aura::ir::IRFunction& fn) noexcept {
        if (!fn.free_vars.empty() || fn.variadic || fn.marker != 0 || fn.local_count == 0 ||
            fn.local_count > 64 || fn.arg_count > fn.local_count || fn.blocks.empty())
            return false;
        std::size_t total_instr = 0;
        bool entry_found = false;
        for (const auto& block : fn.blocks) {
            if (block.id == fn.entry_block)
                entry_found = true;
            if (block.instructions.empty())
                return false;
            total_instr += block.instructions.size();
            if (total_instr > 128)
                return false;
            for (const auto& in : block.instructions) {
                if (!profile_inline_opcode(static_cast<uint32_t>(in.opcode)))
                    return false;
                if (in.opcode == aura::ir::IROpcode::Local && in.operands[2] != 0)
                    return false;
                if (in.opcode == aura::ir::IROpcode::Arg && in.operands[1] >= fn.arg_count)
                    return false;
            }
            const auto last_op = static_cast<aura::ir::IROpcode>(block.instructions.back().opcode);
            if (last_op != aura::ir::IROpcode::Branch && last_op != aura::ir::IROpcode::Jump &&
                last_op != aura::ir::IROpcode::Return)
                return false;
        }
        return entry_found;
    }

    const aura::ir::IRFunction* find_inline_callee(const aura::ir::IRModule& mod,
                                                   const aura::compiler::feedback::Site& site,
                                                   std::uint32_t slot) noexcept {
        constexpr std::uint32_t kInvalid = 0xffffffffu;
        const std::uint64_t source_id = site.target_source_id[slot].load(std::memory_order_acquire);
        const std::uint32_t define_sym =
            site.target_define_sym[slot].load(std::memory_order_acquire);
        const std::uint32_t source_node =
            site.target_source_node[slot].load(std::memory_order_acquire);
        const std::uint32_t body_id = site.target_body_id[slot].load(std::memory_order_acquire);
        if (source_id == 0 && define_sym == kInvalid && source_node == kInvalid &&
            body_id == kInvalid)
            return nullptr;
        const aura::ir::IRFunction* match = nullptr;
        for (const auto& fn : mod.functions) {
            if (source_id != 0 && fn.hot_source_id != source_id)
                continue;
            if (define_sym != kInvalid && fn.hot_define_sym != define_sym)
                continue;
            if (source_node != kInvalid && fn.hot_source_node != source_node)
                continue;
            if (body_id != kInvalid && fn.hot_body_id != body_id)
                continue;
            if (!profile_inline_eligible(fn))
                continue;
            if (match != nullptr)
                return nullptr; // ambiguous unit key: do not guess
            match = &fn;
        }
        return match;
    }

    struct InlineExpansion {
        std::uint32_t entry_block = 0;
        std::vector<std::uint32_t> block_ids;
        std::vector<std::vector<aura::jit::FlatInstruction>> blocks;
    };

    bool build_inline_expansion(const aura::ir::IRFunction& callee, std::uint32_t slot_offset,
                                std::uint32_t caller_arg_base, std::uint32_t caller_result_slot,
                                std::uint32_t cont_block_id, std::uint32_t& next_block_id,
                                InlineExpansion& out) {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> id_map;
        id_map.reserve(callee.blocks.size());
        std::uint32_t tentative = next_block_id;
        for (const auto& block : callee.blocks) {
            for (const auto& existing : id_map)
                if (existing.first == block.id)
                    return false;
            id_map.emplace_back(block.id, tentative++);
        }
        auto remap = [&](std::uint32_t old_id, std::uint32_t& new_id) {
            for (const auto& entry : id_map) {
                if (entry.first == old_id) {
                    new_id = entry.second;
                    return true;
                }
            }
            return false;
        };
        out.entry_block = 0;
        if (!remap(callee.entry_block, out.entry_block))
            return false;
        out.block_ids.clear();
        out.blocks.clear();
        for (const auto& block : callee.blocks) {
            std::uint32_t new_id = 0;
            if (!remap(block.id, new_id))
                return false;
            std::vector<aura::jit::FlatInstruction> lowered;
            lowered.reserve(block.instructions.size() + 2);
            for (const auto& in : block.instructions) {
                const auto op = static_cast<aura::ir::IROpcode>(in.opcode);
                aura::jit::FlatInstruction fi{};
                fi.opcode = static_cast<std::uint32_t>(op);
                fi.ops[0] = in.operands[0];
                fi.ops[1] = in.operands[1];
                fi.ops[2] = in.operands[2];
                fi.ops[3] = in.operands[3];
                fi.narrow_evidence = in.narrow_evidence;
                fi.type_id = in.type_id;
                fi.linear_ownership_state = in.linear_ownership_state;
                fi.source_marker = in.source_marker;
                fi.provenance = in.provenance;
                auto add_slot = [&](std::uint32_t& operand) -> bool {
                    if (operand >= callee.local_count)
                        return false;
                    operand += slot_offset;
                    return true;
                };
                switch (op) {
                    case aura::ir::IROpcode::Nop:
                        break;
                    case aura::ir::IROpcode::ConstI64:
                    case aura::ir::IROpcode::ConstBool:
                    case aura::ir::IROpcode::ConstVoid:
                        if (!add_slot(fi.ops[0]))
                            return false;
                        break;
                    case aura::ir::IROpcode::Local:
                        if (!add_slot(fi.ops[0]) || !add_slot(fi.ops[1]))
                            return false;
                        break;
                    case aura::ir::IROpcode::Arg: {
                        const std::uint32_t arg_index = in.operands[1];
                        if (!add_slot(fi.ops[0]) || arg_index >= callee.arg_count)
                            return false;
                        fi.opcode = static_cast<std::uint32_t>(aura::ir::IROpcode::Local);
                        fi.ops[1] = caller_arg_base + arg_index;
                        fi.ops[2] = 0;
                        fi.ops[3] = 0;
                        break;
                    }
                    case aura::ir::IROpcode::Add:
                    case aura::ir::IROpcode::Sub:
                    case aura::ir::IROpcode::Mul:
                    case aura::ir::IROpcode::Div:
                    case aura::ir::IROpcode::Eq:
                    case aura::ir::IROpcode::Lt:
                    case aura::ir::IROpcode::Gt:
                    case aura::ir::IROpcode::Le:
                    case aura::ir::IROpcode::Ge:
                    case aura::ir::IROpcode::And:
                    case aura::ir::IROpcode::Or:
                        if (!add_slot(fi.ops[0]) || !add_slot(fi.ops[1]) || !add_slot(fi.ops[2]))
                            return false;
                        break;
                    case aura::ir::IROpcode::Not:
                    case aura::ir::IROpcode::IsError:
                        if (!add_slot(fi.ops[0]) || !add_slot(fi.ops[1]))
                            return false;
                        break;
                    case aura::ir::IROpcode::Branch: {
                        if (!add_slot(fi.ops[0]))
                            return false;
                        std::uint32_t true_id = 0;
                        std::uint32_t false_id = 0;
                        if (!remap(in.operands[1], true_id) || !remap(in.operands[2], false_id))
                            return false;
                        fi.ops[1] = true_id;
                        fi.ops[2] = false_id;
                        break;
                    }
                    case aura::ir::IROpcode::Jump: {
                        std::uint32_t target_id = 0;
                        if (!remap(in.operands[0], target_id))
                            return false;
                        fi.ops[0] = target_id;
                        break;
                    }
                    case aura::ir::IROpcode::Return: {
                        if (!add_slot(fi.ops[0]))
                            return false;
                        aura::jit::FlatInstruction copy{};
                        copy.opcode = static_cast<std::uint32_t>(aura::ir::IROpcode::Local);
                        copy.ops[0] = caller_result_slot;
                        copy.ops[1] = fi.ops[0];
                        lowered.push_back(copy);
                        aura::jit::FlatInstruction jump{};
                        jump.opcode = static_cast<std::uint32_t>(aura::ir::IROpcode::Jump);
                        jump.ops[0] = cont_block_id;
                        lowered.push_back(jump);
                        continue;
                    }
                    default:
                        return false;
                }
                lowered.push_back(fi);
            }
            out.block_ids.push_back(new_id);
            out.blocks.push_back(std::move(lowered));
        }
        next_block_id = tentative;
        return true;
    }

    struct ProfileInlineCandidate {
        const aura::ir::IRFunction* callee = nullptr;
        std::uint64_t expected_word = 0;
    };

    bool unit_matches_target(const aura::ir::IRFunction& fn,
                             const aura::compiler::feedback::Site& site,
                             std::uint32_t slot) noexcept {
        constexpr std::uint32_t kInvalid = 0xffffffffu;
        const std::uint64_t source_id = site.target_source_id[slot].load(std::memory_order_acquire);
        const std::uint32_t define_sym =
            site.target_define_sym[slot].load(std::memory_order_acquire);
        const std::uint32_t source_node =
            site.target_source_node[slot].load(std::memory_order_acquire);
        const std::uint32_t body_id = site.target_body_id[slot].load(std::memory_order_acquire);
        if (source_id == 0 && define_sym == kInvalid && source_node == kInvalid &&
            body_id == kInvalid)
            return false;
        if (source_id != 0 && fn.hot_source_id != source_id)
            return false;
        if (define_sym != kInvalid && fn.hot_define_sym != define_sym)
            return false;
        if (source_node != kInvalid && fn.hot_source_node != source_node)
            return false;
        if (body_id != kInvalid && fn.hot_body_id != body_id)
            return false;
        return true;
    }

    std::size_t apply_profile_guided_specialization(
        CompilerService::TierJob4682& job, const aura::ir::IRFunction& caller,
        const aura::ir::IRModule& mod, std::uint32_t& expanded_local_count,
        const std::vector<ProfileInlineCandidate>& pre_resolved) {
        if (job.feedback_profile == nullptr || !job.feedback_profile->sites ||
            job.feedback_profile->site_count == 0)
            return 0;
        const auto& prof = *job.feedback_profile;
        const aura::compiler::feedback::Site* call_site = nullptr;
        const aura::compiler::feedback::Site* branch_site = nullptr;
        for (std::uint32_t si = 0; si < prof.site_count; ++si) {
            const auto& site = prof.sites[si];
            const auto kind = site.kind.load(std::memory_order_relaxed);
            if (kind == aura::compiler::feedback::kKindCall && call_site == nullptr &&
                site.mega.load(std::memory_order_relaxed) == 0) {
                const auto ntargets = site.ntargets.load(std::memory_order_relaxed);
                if (ntargets >= 1 && ntargets <= 2)
                    call_site = &site;
            } else if (kind == aura::compiler::feedback::kKindBranch && branch_site == nullptr) {
                const auto taken = site.taken.load(std::memory_order_relaxed);
                const auto not_taken = site.not_taken.load(std::memory_order_relaxed);
                if (taken + not_taken > 0)
                    branch_site = &site;
            }
        }
        std::size_t inline_sites = 0;
        if (call_site != nullptr) {
            struct Candidate {
                const aura::ir::IRFunction* callee = nullptr;
                std::uint64_t expected_word = 0;
            };
            std::vector<Candidate> candidates;
            if (!pre_resolved.empty()) {
                for (const auto& pre : pre_resolved) {
                    if (pre.callee != nullptr)
                        candidates.push_back({pre.callee, pre.expected_word});
                }
            } else {
                for (std::uint32_t slot = 0; slot < 2; ++slot) {
                    const auto target_id = call_site->target[slot].load(std::memory_order_acquire);
                    if (target_id == aura::compiler::feedback::kEmptyTarget)
                        continue;
                    const auto* callee = find_inline_callee(mod, *call_site, slot);
                    if (callee != nullptr)
                        candidates.push_back({callee, static_cast<std::uint64_t>(target_id)});
                }
            }
            if (!candidates.empty()) {
                std::uint32_t next_block_id = 1;
                for (const auto& blk : job.blocks)
                    next_block_id = std::max(next_block_id, blk.id + 1U);
                std::uint32_t next_local = expanded_local_count;
                for (std::size_t bi = 0; bi < job.blocks.size(); ++bi) {
                    auto& instrs = job.instrs[bi];
                    for (std::size_t ii = 0; ii < instrs.size(); ++ii) {
                        const auto op = static_cast<aura::ir::IROpcode>(instrs[ii].opcode);
                        if (op != aura::ir::IROpcode::Call && op != aura::ir::IROpcode::Apply)
                            continue;
                        const auto& inst = instrs[ii];
                        std::uint32_t arg_base = 0;
                        std::uint32_t arg_count = 0;
                        std::uint32_t result_slot = 0;
                        if (op == aura::ir::IROpcode::Call) {
                            arg_base = inst.ops[1];
                            arg_count = inst.ops[2];
                            result_slot = inst.ops[3];
                        } else {
                            arg_base = inst.ops[0] + 1U;
                            arg_count = inst.ops[1];
                            result_slot = inst.ops[2];
                        }
                        const std::uint32_t call_block_id = job.blocks[bi].id;
                        const std::uint32_t cont_block_id = next_block_id++;
                        std::vector<InlineExpansion> expansions;
                        std::vector<aura::jit::FlatDevirtSpec> specs;
                        std::uint32_t tentative_next_local = next_local;
                        for (const auto& cand : candidates) {
                            if (cand.callee->arg_count != arg_count)
                                continue;
                            if (specs.size() + job.fn.num_devirt_specs >=
                                aura::jit::FlatFunction::kMaxDevirtSpecs)
                                break;
                            if (job.instrs.size() + cand.callee->blocks.size() > 256)
                                break;
                            std::uint32_t tentative_block = next_block_id;
                            InlineExpansion expansion;
                            if (!build_inline_expansion(*cand.callee, tentative_next_local,
                                                        arg_base, result_slot, cont_block_id,
                                                        tentative_block, expansion))
                                continue;
                            next_block_id = tentative_block;
                            tentative_next_local += cand.callee->local_count;
                            specs.push_back({call_block_id, static_cast<std::uint32_t>(ii),
                                             expansion.entry_block, 0, cand.expected_word});
                            expansions.push_back(std::move(expansion));
                        }
                        if (expansions.empty())
                            continue;
                        std::vector<aura::jit::FlatInstruction> trailing(
                            instrs.begin() + static_cast<std::ptrdiff_t>(ii + 1), instrs.end());
                        instrs.resize(ii + 1);
                        aura::jit::FlatInstruction jump{};
                        jump.opcode = static_cast<std::uint32_t>(aura::ir::IROpcode::Jump);
                        jump.ops[0] = cont_block_id;
                        instrs.push_back(jump);
                        job.blocks[bi].num_instructions = static_cast<std::uint32_t>(instrs.size());
                        job.blocks.push_back(
                            {cont_block_id, nullptr, static_cast<std::uint32_t>(trailing.size())});
                        job.instrs.push_back(std::move(trailing));
                        for (auto& expansion : expansions) {
                            for (std::size_t k = 0; k < expansion.blocks.size(); ++k) {
                                job.blocks.push_back(
                                    {expansion.block_ids[k], nullptr,
                                     static_cast<std::uint32_t>(expansion.blocks[k].size())});
                                job.instrs.push_back(std::move(expansion.blocks[k]));
                            }
                        }
                        for (const auto& spec : specs)
                            job.fn.devirt_specs[job.fn.num_devirt_specs++] = spec;
                        next_local = tentative_next_local;
                        expanded_local_count = next_local;
                        ++inline_sites;
                        break;
                    }
                }
            }
        }
        if (branch_site != nullptr &&
            branch_site->taken.load(std::memory_order_relaxed) +
                    branch_site->not_taken.load(std::memory_order_relaxed) >
                0) {
            const std::uint32_t taken = branch_site->taken.load(std::memory_order_relaxed) > 0
                                            ? branch_site->taken.load(std::memory_order_relaxed)
                                            : 1U;
            const std::uint32_t not_taken =
                branch_site->not_taken.load(std::memory_order_relaxed) > 0
                    ? branch_site->not_taken.load(std::memory_order_relaxed)
                    : 1U;
            for (std::size_t bi = 0;
                 bi < job.blocks.size() &&
                 job.fn.num_branch_weights < aura::jit::FlatFunction::kMaxBranchWeights;
                 ++bi) {
                for (std::size_t ii = 0;
                     ii < job.instrs[bi].size() &&
                     job.fn.num_branch_weights < aura::jit::FlatFunction::kMaxBranchWeights;
                     ++ii) {
                    if (job.instrs[bi][ii].opcode !=
                        static_cast<std::uint32_t>(aura::ir::IROpcode::Branch))
                        continue;
                    job.fn.branch_weights[job.fn.num_branch_weights++] = {
                        job.blocks[bi].id, static_cast<std::uint32_t>(ii), taken, not_taken};
                }
            }
        }
        return inline_sites;
    }
} // namespace
std::unique_ptr<CompilerService::TierJob4682> CompilerService::tier_snapshot(
    const aura::ir::IRModule& mod, types::EvalValue self_word, TierSlot4682& slot,
    const std::string& name, std::uint32_t mk_self_cell, std::uint32_t target_func_id,
    std::uint32_t self_env_index, std::uint32_t env_prefix, bool allow_zero_self_refs) {
    (void)allow_zero_self_refs;
    using Op = aura::ir::IROpcode;
    // Issue #5491: under the tier trace, name the structural refusal. The
    // per-opcode refusal is named by the default arm of the scan below.
    const auto tier_refuse = [&](const char* why) -> std::unique_ptr<TierJob4682> {
        if (tier_jit_trace()) {
            std::fprintf(stderr, "[tier4682] %s ineligible: %s", name.c_str(), why);
            std::fputc(10, stderr);
        }
        return nullptr;
    };
    const aura::ir::IRFunction* fnp = nullptr;
    if (target_func_id != UINT32_MAX) {
        // Issue #5491: the target is one function of a multi-function
        // module (named-let loop or a top-level define body); its free
        // variables arrive as leading args from the interpreted entry, so
        // the single-body/no-free-vars rules do not apply. Id 0 is a real
        // function id (lowering adds lambdas before __top__), so the
        // "unspecified" sentinel is UINT32_MAX.
        for (const auto& f : mod.functions)
            if (f.id == target_func_id)
                fnp = &f;
        if (!fnp)
            return tier_refuse("named-let target function not found");
    } else {
        for (const auto& f : mod.functions) {
            if (f.id == mod.entry_function_id)
                continue;
            if (fnp)
                return tier_refuse("more than one body (nested lambdas): out of scope");
            fnp = &f;
        }
        if (!fnp)
            return tier_refuse("no body");
        if (!fnp->free_vars.empty())
            return tier_refuse("free variables (closure env)");
    }
    if (fnp->local_count == 0 || fnp->arg_count > fnp->local_count || fnp->marker == 1 ||
        fnp->blocks.empty())
        return tier_refuse("locals/args/marker/blocks");
    const auto& f = *fnp;
    // Issue #5491: the named-let loop reads its own closure out of an env
    // cell (CellGet of a slot loaded from Arg(self_env_index)). Locate that
    // slot once; the scan below rewrites the read to the private self cell.
    std::uint32_t self_env_slot = UINT32_MAX;
    if (target_func_id != UINT32_MAX && self_env_index != UINT32_MAX) {
        for (const auto& blk : f.blocks) {
            for (const auto& in : blk.instructions) {
                if (in.opcode == Op::Arg && in.operands[1] == self_env_index)
                    self_env_slot = in.operands[0];
            }
        }
        if (self_env_slot == UINT32_MAX || mk_self_cell == UINT32_MAX)
            return tier_refuse("named-let self env arg not found");
    }
    std::uint32_t self_cell = UINT32_MAX;
    std::uint64_t self_calls = 0;
    bool job_makes_ref = false;
    bool job_zero_self_unsafe = false;
    bool has_const_string = false;
    // Issue #5969: top-level value cells this body reads. They are not the
    // self cell; the runner retires the body when top_bind_gen moves.
    std::vector<std::uint32_t> job_globals;
    std::vector<std::uint8_t> self_slot(f.local_count, 0);
    // Issue #6070: slots holding a pure RefPrimitive loaded by Op::Primitive.
    std::vector<std::uint8_t> prim_slot(f.local_count, 0);
    // Issue #5749 (cell slice): a NewCell made by this function is safe to
    // read/write natively — on a whole-function fallback the cell is local
    // garbage, so a re-run cannot observe a duplicate write. Cells that
    // arrive in the env/args are refused: those writes are observable.
    std::vector<std::uint8_t> local_cell(f.local_count, 0);
    for (const auto& blk : f.blocks) {
        for (const auto& in : blk.instructions) {
            if (in.source_marker == 1)
                return tier_refuse("macro-introduced source marker");
            switch (in.opcode) {
                case Op::Nop:
                case Op::ConstI64:
                // Issue #5747: a float body carries its literals as
                // ConstF64 (bits in operands[1..2]); the JIT boxes them
                // through aura_alloc_float, so the tier can accept the
                // opcode without a new value representation.
                case Op::ConstF64:
                case Op::ConstBool:
                case Op::Local:
                case Op::Arg:
                case Op::Add:
                case Op::Sub:
                case Op::Mul:
                // Issue #5747: Div is the float quotient; integer / 0
                // returns the RefError tag, which the runner's result
                // guard rejects and re-runs on the interpreter.
                case Op::Div:
                case Op::Eq:
                case Op::Lt:
                case Op::Gt:
                case Op::Le:
                case Op::Ge:
                case Op::Not:
                case Op::Branch:
                case Op::Jump:
                case Op::Return:
                    break;
                case Op::TopCellLoad:
                    if (in.operands[0] >= f.local_count)
                        return tier_refuse("TopCellLoad destination slot out of range");
                    if (mk_self_cell != UINT32_MAX && in.operands[1] == mk_self_cell) {
                        if (self_cell != UINT32_MAX && self_cell != in.operands[1])
                            return tier_refuse("multiple self cells");
                        self_cell = in.operands[1];
                        self_slot[in.operands[0]] = 1;
                    } else {
                        // Issue #5969: a global value cell. It is a plain
                        // value load, never a call target.
                        job_globals.push_back(in.operands[1]);
                        self_slot[in.operands[0]] = 0;
                    }
                    break;
                case Op::IsError:
                    break;
                // Issue #5749 (list/pair slice): the JIT has native
                // MakePair/Car/Cdr lowering; root mode mirrors every
                // tagged slot, and pair reads do not mutate. PrimCall is
                // allowed only for pure list reads: pair?/null? for
                // traversal and length/list-ref for indexed reads. A
                // list-ref bounds error is a RefError result, which the
                // runner rejects and re-runs on the interpreter.
                case Op::MakePair:
                    // Issue #5965: a pair returned by a native frame is not
                    // registered in the caller's TW frame before a GC can
                    // run; keep the zero-self shape scalar-only.
                    job_makes_ref = true;
                    job_zero_self_unsafe = true;
                    break;
                case Op::Car:
                case Op::Cdr:
                case Op::ConstVoid:
                    job_zero_self_unsafe = true;
                    break;
                case Op::HashRef:
                    // Issue #6021: read-only hash lookup is lowered natively
                    // by the JIT. Keep the zero-self guard: a returned heap
                    // value can escape the native frame without a self cell.
                    if (in.operands[0] >= f.local_count || in.operands[1] >= f.local_count ||
                        in.operands[2] >= f.local_count)
                        return tier_refuse("HashRef slot out of range");
                    job_zero_self_unsafe = true;
                    break;
                case Op::PrimCall: {
                    // Issue #6021: keep the proven pure list-read primitives
                    // and extend only with scalar-returning primitives on
                    // pair/hash/vector inputs. Scalar-only PrimCalls are
                    // safe for zero-self (non-recursive) bodies; ListRef can
                    // return an escaping heap ref, so it keeps the #5965
                    // zero-self-unsafe mark.
                    using aura::ir::PrimId;
                    const auto prim = static_cast<PrimId>(in.operands[0]);
                    switch (prim) {
                        case PrimId::ListRef:
                            job_zero_self_unsafe = true;
                            break;
                        case PrimId::PairP:
                        case PrimId::NullP:
                        case PrimId::ListLength:
                        case PrimId::HashLength:
                        case PrimId::HashHasKey:
                        case PrimId::VectorLength:
                        case PrimId::VectorP:
                        case PrimId::ErrorP:
                        case PrimId::Quotient:
                        case PrimId::Remainder:
                        case PrimId::CharEq:
                        case PrimId::CharLt:
                        case PrimId::CharToInteger:
                        case PrimId::IntegerToChar:
                        case PrimId::StringEq:
                        case PrimId::StringLt:
                        case PrimId::StringGt:
                        case PrimId::StringGe:
                        case PrimId::StringLe:
                        case PrimId::StringLength:
                        case PrimId::StringRef:
                        case PrimId::Substring:
                        case PrimId::StringAppend:
                        case PrimId::NumberToString:
                        case PrimId::StringToNumber:
                        case PrimId::VectorRef:
                            break;
                        default:
                            return tier_refuse("PrimCall outside the pure subset");
                    }
                    break;
                }
                case Op::MakeClosure:
                    // Issue #5965/#5988: the only MakeClosure accepted here
                    // is the guarded self reference, rewritten below to a
                    // private-cell TopCellLoad (no heap allocation remains).
                    // Marking it makes_ref wrongly rejected every recursive
                    // scalar/list loop and module_cache_tier.
                    // TW tier: the self reference is rewritten to a load
                    // of a private cell holding the TW closure word.
                    if (mk_self_cell == UINT32_MAX || in.operands[1] != f.id ||
                        in.operands[2] != 0 || in.operands[0] >= f.local_count ||
                        (self_cell != UINT32_MAX && self_cell != mk_self_cell))
                        return tier_refuse(
                            "MakeClosure is not the guarded self closure (or slot out of range)");
                    self_cell = mk_self_cell;
                    self_slot[in.operands[0]] = 1;
                    break;
                case Op::NewCell:
                    job_zero_self_unsafe = true;
                    if (in.operands[0] >= f.local_count)
                        return tier_refuse("NewCell destination slot out of range");
                    local_cell[in.operands[0]] = 1;
                    break;
                case Op::CellSet:
                    job_zero_self_unsafe = true;
                    if (in.operands[0] >= f.local_count || local_cell[in.operands[0]] == 0 ||
                        in.operands[1] >= f.local_count)
                        return tier_refuse("CellSet outside a function-local cell");
                    break;
                case Op::TopCellStore:
                    // Issue #6181: nonlocal set! of a top-level value cell.
                    // The native tier calls the evaluator TopCellStore bridge
                    // (arena promotion + SATB/card barriers + workspace seal).
                    if (in.operands[1] >= f.local_count)
                        return tier_refuse("TopCellStore value slot out of range");
                    break;
                case Op::CellGet:
                    job_zero_self_unsafe = true;
                    // Issue #5491: the named-let self read. The env-arg slot
                    // is rewritten into a TopCellLoad of the private self
                    // cell. Issue #5749: a read of a NewCell made by this
                    // function is a plain local-cell read.
                    if (self_env_slot != UINT32_MAX && in.operands[1] == self_env_slot) {
                        if (in.operands[0] >= f.local_count)
                            return tier_refuse("named-let self CellGet destination out of range");
                        self_cell = mk_self_cell;
                        self_slot[in.operands[0]] = 1;
                        break;
                    }
                    if (in.operands[0] >= f.local_count || in.operands[1] >= f.local_count ||
                        local_cell[in.operands[1]] == 0)
                        return tier_refuse("CellGet outside a function-local cell");
                    break;
                case Op::ConstString:
                    if (in.operands[0] >= f.local_count ||
                        in.operands[1] >= mod.string_pool.size() || in.operands[2] > 2)
                        return tier_refuse("ConstString operand out of range");
                    has_const_string = true;
                    break;
                case Op::Primitive: {
                    if (in.operands[0] >= f.local_count ||
                        in.operands[1] >= evaluator_.primitives().slot_count())
                        return tier_refuse("Primitive slot out of range");
                    const std::string& pname =
                        evaluator_.primitives().name_for_slot(in.operands[1]);
                    if (!tier_pure_prim_safe(pname)) {
                        if (tier_jit_trace()) {
                            std::fprintf(stderr, "[tier4682] %s ineligible: Primitive %s\n",
                                         name.c_str(), pname.c_str());
                        }
                        return nullptr;
                    }
                    prim_slot[in.operands[0]] = 1;
                    break;
                }
                case Op::Call:
                    if (in.operands[0] < f.local_count && self_slot[in.operands[0]] &&
                        in.operands[2] == f.arg_count) {
                        ++self_calls;
                        break;
                    }
                    if (in.operands[0] < f.local_count && prim_slot[in.operands[0]] &&
                        in.operands[3] < f.local_count &&
                        static_cast<std::uint64_t>(in.operands[1]) + in.operands[2] <=
                            f.local_count) {
                        break;
                    }
                    // Issue #6181: ordinary Aura function call -> native
                    // OpCall dispatches through the service TW-closure bridge.
                    if (in.operands[0] < f.local_count && in.operands[3] < f.local_count &&
                        static_cast<std::uint64_t>(in.operands[1]) + in.operands[2] <=
                            f.local_count)
                        break;
                    return tier_refuse("Call slot/arg range out of range");
                case Op::Apply:
                    // Issue #6181: generic closure apply (map/filter callbacks).
                    if (in.operands[0] >= f.local_count || in.operands[2] >= f.local_count ||
                        static_cast<std::uint64_t>(in.operands[0]) + in.operands[1] >=
                            f.local_count)
                        return tier_refuse("Apply slot/arg range out of range");
                    break;
                default:
                    if (tier_jit_trace()) {
                        std::fprintf(stderr, "[tier4682] %s ineligible: opcode %u at block %zu",
                                     name.c_str(), static_cast<unsigned>(in.opcode),
                                     static_cast<std::size_t>(&blk - f.blocks.data()));
                        std::fputc(10, stderr);
                    }
                    return nullptr;
            }
            // A slot written by anything but TopCellLoad is no longer
            // the self word.
            if (in.opcode != Op::TopCellLoad && in.opcode != Op::TopCellStore &&
                in.opcode != Op::MakeClosure && in.opcode != Op::CellGet &&
                in.opcode != Op::CellSet && in.opcode != Op::Call && in.opcode != Op::Apply &&
                in.opcode != Op::Branch && in.opcode != Op::Jump && in.opcode != Op::Return &&
                in.opcode != Op::Nop && in.operands[0] < f.local_count)
                self_slot[in.operands[0]] = 0;
            if (in.opcode == Op::Call && in.operands[3] < f.local_count)
                self_slot[in.operands[3]] = 0;
            if (in.opcode == Op::Apply && in.operands[2] < f.local_count)
                self_slot[in.operands[2]] = 0;
            // PrimCall's slots are (prim_id, arg_base, arg_count, result);
            // the generic reset above read the prim id as its zero operand.
            if (in.opcode == Op::PrimCall && in.operands[3] < f.local_count)
                self_slot[in.operands[3]] = 0;
            // Issue #6070: maintain prim_slot liveness across slot writes/copies.
            if (in.opcode == Op::Local && in.operands[0] < f.local_count &&
                in.operands[1] < f.local_count) {
                prim_slot[in.operands[0]] = prim_slot[in.operands[1]];
            } else if (in.opcode != Op::Primitive && in.opcode != Op::Call &&
                       in.opcode != Op::PrimCall && in.opcode != Op::Apply &&
                       in.opcode != Op::Branch && in.opcode != Op::Jump &&
                       in.opcode != Op::Return && in.opcode != Op::Nop &&
                       in.opcode != Op::CellSet && in.opcode != Op::TopCellStore &&
                       in.operands[0] < f.local_count) {
                prim_slot[in.operands[0]] = 0;
            }
            if ((in.opcode == Op::Call || in.opcode == Op::PrimCall) &&
                in.operands[3] < f.local_count)
                prim_slot[in.operands[3]] = 0;
            if (in.opcode == Op::Apply && in.operands[2] < f.local_count)
                prim_slot[in.operands[2]] = 0;
        }
    }
    // The self cell must currently hold this binding's closure word, or
    // the direct self-call guard would miss and leave native code.
    if (self_cell != UINT32_MAX) {
        if (self_cell >= evaluator_.cells().size() || evaluator_.cells()[self_cell] != self_word)
            return tier_refuse("self cell does not hold this closure word");
    }
    auto job = std::make_unique<TierJob4682>();
    // Issue #6026: attach the IR/TW feedback profile before promotion.
    job->feedback_profile = feedback::find_row(name);
    // Issue #6027: compile-unit key + dependency snapshot at the same point
    // as the tier snapshot (workspace shared lock discipline).
    job->adaptive_key.source_id =
        f.hot_source_id != 0 ? f.hot_source_id
                             : static_cast<std::uint64_t>(std::hash<std::string_view>{}(name));
    job->adaptive_key.define_sym = f.hot_define_sym;
    job->adaptive_key.source_node = f.hot_source_node;
    job->adaptive_key.body_id = f.hot_body_id;
    tier_policy::Inputs tier_inputs;
    tier_inputs.calls = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(slot.calls.load(std::memory_order_relaxed), 0xffffffffu));
    tier_inputs.current_tier = 1;
    const bool profile_stable =
        job->feedback_profile &&
        job->feedback_profile->entries.load(std::memory_order_relaxed) >= ::aura::scale::kBits16;
    tier_inputs.profile_stable = profile_stable;
    const double cpu_ms =
        static_cast<double>(std::clock()) * 1000.0 /
        static_cast<double>(CLOCKS_PER_SEC > 0 ? CLOCKS_PER_SEC : ::aura::scale::kOneMillion);
    tier_inputs.elapsed_ms = static_cast<std::uint64_t>(cpu_ms);
    tier_inputs.queue_depth = static_cast<std::uint32_t>(
        std::min<std::size_t>(adaptive::compile_queue().queued(), 0xffffffffu));
    const auto tier_decision = tier_policy::decide_tier(tier_inputs);
    // Issue #6106 (I8): Online cost model / UCB Bandit tiered compilation router.
    if (::aura::compiler::jit_cache::disk_cache_enabled()) {
        static std::atomic<bool> bandit_weights_loaded{false};
        if (!bandit_weights_loaded.exchange(true, std::memory_order_relaxed)) {
            (void)tier_bandit::global_router().load_weights_from_cache(
                ::aura::compiler::jit_cache::global_disk_cache());
        }
    }
    const std::uint64_t bandit_fn_key =
        job->adaptive_key.source_id ^ (static_cast<std::uint64_t>(f.hot_body_id) << 17u);
    tier_bandit::TierFeatures bandit_features;
    std::uint32_t ir_ops = 0;
    std::uint32_t loop_depth = 0;
    for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
        const auto& blk = f.blocks[bi];
        ir_ops += static_cast<std::uint32_t>(blk.instructions.size());
        for (const auto& ins : blk.instructions) {
            if (ins.opcode == Op::Jump && ins.operands[0] <= bi)
                loop_depth = std::min<std::uint32_t>(loop_depth + 1u, 8u);
            else if (ins.opcode == Op::Branch && (ins.operands[1] <= bi || ins.operands[2] <= bi))
                loop_depth = std::min<std::uint32_t>(loop_depth + 1u, 8u);
        }
    }
    bandit_features.ir_ops = ir_ops;
    bandit_features.loop_depth = loop_depth;
    bandit_features.hist_calls = tier_inputs.calls;
    if (::aura::compiler::jit_cache::disk_cache_enabled() &&
        ::aura::compiler::jit_cache::global_disk_cache().has_hot_profile_seed(
            name, ::aura::compiler::pure_init::current_config_bits())) {
        bandit_features.hist_calls = std::max<std::uint32_t>(bandit_features.hist_calls, 256u);
    }
    bandit_features.last_compile_us =
        tier_bandit::global_router().lookup_last_compile_us(bandit_fn_key);
    bandit_features.is_startup_once =
        evaluator_.in_startup_phase() && tier_inputs.calls <= 1u && loop_depth == 0u;
    const bool force_t2 = slot.force_tier2.load(std::memory_order_acquire);
    const auto bandit_outcome = tier_bandit::global_router().route(
        bandit_fn_key, bandit_features, tier_decision.promote && tier_decision.target_tier == 2);
    if (!force_t2 && bandit_outcome.startup_skipped)
        return tier_refuse("bandit: startup-once function routed to FastBaseline");
    const bool bandit_wants_offload =
        bandit_outcome.decision == tier_bandit::TierDecision::AsyncLlvmOffload;
    job->adaptive_key.tier =
        (aura::compiler::adaptive::adaptive_enabled() &&
         (force_t2 ||
          (tier_decision.promote && tier_decision.target_tier == 2 && bandit_wants_offload)))
            ? 2
            : 1;
    job->adaptive_key.spec_hash = 0;
    auto add_adaptive_dep = [&](std::string_view dep_name) {
        if (dep_name.empty() || dep_name.starts_with("__"))
            return;
        auto* word = aura::compiler::jit_assume::DefineVersions::instance().word(dep_name);
        if (word == nullptr)
            return;
        job->adaptive_deps.push_back({aura::compiler::adaptive::dep_define_key(&word->v),
                                      word->v.load(std::memory_order_acquire)});
    };
    std::string_view own = f.name;
    if (auto hash = own.find('#'); hash != std::string_view::npos)
        own = own.substr(0, hash);
    add_adaptive_dep(own);
    for (const auto& fv : f.free_vars)
        add_adaptive_dep(fv);
    job->adaptive_profile_hash =
        job->feedback_profile ? std::hash<std::string_view>{}(job->feedback_profile->name) : 0;
    // Issue #6102: on a prewarmed first call there is no live feedback row
    // yet; recover the profile hash recorded with the hot seed so the object
    // cache key matches the cold run that stored the native artifact.
    if (job->adaptive_profile_hash == 0 && ::aura::compiler::jit_cache::disk_cache_enabled()) {
        std::string hot_seed;
        if (::aura::compiler::jit_cache::global_disk_cache().lookup_hot_profile_seed(
                name, ::aura::compiler::pure_init::current_config_bits(), hot_seed)) {
            constexpr std::string_view kPrefix = "profile=";
            if (hot_seed.starts_with(kPrefix)) {
                const auto rest = std::string_view(hot_seed).substr(kPrefix.size());
                const auto colon = rest.find(':');
                const auto first = rest.substr(0, colon);
                if (!first.empty()) {
                    std::uint64_t parsed = 0;
                    bool ok = true;
                    for (const char ch : first) {
                        if (ch < '0' || ch > '9') {
                            ok = false;
                            break;
                        }
                        parsed = parsed * 10u + static_cast<std::uint64_t>(ch - '0');
                    }
                    if (ok)
                        job->adaptive_profile_hash = parsed;
                }
            }
        }
    }
    job->adaptive_ast_hash = std::hash<std::string_view>{}(name);
    // Issue #6036/#6037: persistent cache key uses cross-process content
    // hashes (never raw DefineVersion numbers) plus target/build/ABI bits.
    {
        std::string deps_fp(own);
        for (const auto& fv : f.free_vars) {
            deps_fp += '|';
            deps_fp += fv;
        }
        ::aura::compiler::jit_cache::KeyInputs ki;
        const std::string ast_key = name + "|" + deps_fp;
        ki.ast_canonical = ast_key;
        ki.dependency_fingerprint = deps_fp;
        const std::string profile_desc = std::to_string(job->adaptive_profile_hash) + ":" +
                                         std::to_string(job->adaptive_ast_hash);
        ki.profile_summary = profile_desc;
        ki.tier = job->adaptive_key.tier;
        ki.target_triple =
#if defined(__aarch64__)
            "aarch64-linux-gnu";
#elif defined(__x86_64__)
            "x86_64-linux-gnu";
#else
            "unknown-linux-gnu";
#endif
        ki.cpu_features = "baseline";
        ki.build_id = "aura-adaptive";
        ki.llvm_version = "23.1.7";
        ki.abi_version = 4;
        ki.config_bits = ::aura::compiler::pure_init::current_config_bits();
        job->adaptive_cache_tier = job->adaptive_key.tier;
        const auto cache_key = ::aura::compiler::jit_cache::compute_key(ki);
        job->adaptive_cache_key = cache_key;
        if (::aura::compiler::jit_cache::disk_cache_enabled()) {
            auto& dc = ::aura::compiler::jit_cache::global_disk_cache();
            const std::string seed_payload = "profile=" + profile_desc;
            (void)dc.enqueue_profile_seed(cache_key, seed_payload);
            (void)dc.enqueue_hot_profile_seed(name, ki.config_bits, seed_payload);
        }
    }
    if (job->feedback_profile) {
        const auto& prof = *job->feedback_profile;
        for (std::uint32_t si = 0; si < prof.site_count && prof.sites; ++si) {
            const auto& site = prof.sites[si];
            for (int ti = 0; ti < 4; ++ti) {
                const auto cell_raw = site.target_version_cell[ti].load(std::memory_order_acquire);
                if (cell_raw == 0)
                    continue;
                const auto ver = site.target_define_version[ti].load(std::memory_order_acquire);
                auto* cell = reinterpret_cast<const std::atomic<std::uint64_t>*>(cell_raw);
                job->adaptive_deps.push_back({aura::compiler::adaptive::dep_define_key(cell), ver});
            }
        }
    }
    static std::atomic<std::uint64_t> seq{0};
    job->name =
        "__tier4682__" + name + "#" + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    std::uint32_t expanded_local_count = f.local_count;
    job->instrs.resize(f.blocks.size());
    job->blocks.resize(f.blocks.size());
    for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
        for (const auto& in0 : f.blocks[bi].instructions) {
            auto in = in0;
            if (in.opcode == Op::MakeClosure) {
                in.opcode = Op::TopCellLoad;
                in.operands[1] = mk_self_cell;
                in.operands[2] = 0;
                in.operands[3] = 0;
            } else if (in.opcode == Op::CellGet && in.operands[1] == self_env_slot) {
                // Issue #5491: the named-let self read becomes a load of the
                // private cell that carries this call's loop closure word.
                in.opcode = Op::TopCellLoad;
                in.operands[1] = mk_self_cell;
                in.operands[2] = 0;
                in.operands[3] = 0;
            }
            job->instrs[bi].push_back(
                {static_cast<std::uint32_t>(in.opcode),
                 {in.operands[0], in.operands[1], in.operands[2], in.operands[3]},
                 0,
                 in.narrow_evidence,
                 in.type_id,
                 in.linear_ownership_state,
                 0,
                 in.source_marker,
                 in.provenance});
        }
        job->blocks[bi] = {f.blocks[bi].id, nullptr,
                           static_cast<std::uint32_t>(job->instrs[bi].size())};
    }
    // Issue #6030: tier2 profile-driven constant specialization. Only
    // immediate fixnum constants are folded into machine code; entry guards
    // in tier_run_native verify them and fall back to the interpreter.
    // A tier2 unit forced by a cold-start cache hit can reach its first
    // compile after a single feedback sample (the native tier hook bypasses
    // feedback_enter_call once a body is compiled). Specializing on that one
    // sample would fold a varying argument into a constant and make the entry
    // guard deopt every later call, so only specialize once the profile has
    // enough samples to be stable.
    if (job->adaptive_key.tier == 2 && env_prefix == 0 && profile_stable && job->feedback_profile &&
        !job->instrs.empty()) {
        std::unordered_map<std::uint32_t, std::int64_t> const_args;
        const auto& prof = *job->feedback_profile;
        const std::uint32_t nargs = std::min<std::uint32_t>(prof.arg_count, 8);
        for (std::uint32_t i = 0; i < nargs; ++i) {
            if (prof.arg_val_state[i].load(std::memory_order_acquire) !=
                aura::compiler::feedback::kValStateSingle)
                continue;
            if (prof.arg_val_kind[i].load(std::memory_order_acquire) !=
                aura::compiler::feedback::kValKindFixnum)
                continue;
            const auto word = prof.arg_val_word[i].load(std::memory_order_acquire);
            const auto value = static_cast<std::int64_t>(word) >> 1;
            const_args.emplace(i, value);
            job->spec_const_args.push_back({i, value});
        }
        if (!const_args.empty()) {
            std::unordered_map<std::uint32_t, std::unordered_map<std::uint32_t, std::int64_t>>
                block_vals;
            block_vals[f.entry_block].clear();
            std::size_t branches_eliminated = 0;
            for (std::size_t bi = 0; bi < job->instrs.size(); ++bi) {
                const auto bid = f.blocks[bi].id;
                auto vals = block_vals[bid];
                for (auto& in : job->instrs[bi]) {
                    const auto op = static_cast<aura::ir::IROpcode>(in.opcode);
                    if (op == Op::Arg) {
                        const auto it_arg = const_args.find(in.ops[1]);
                        if (it_arg == const_args.end())
                            continue;
                        const auto v = it_arg->second;
                        const auto bits = static_cast<std::uint64_t>(v);
                        in.opcode = static_cast<std::uint32_t>(Op::ConstI64);
                        in.ops[1] = static_cast<std::uint32_t>(bits & 0xffffffffu);
                        in.ops[2] = static_cast<std::uint32_t>(bits >> ::aura::scale::kBits32);
                        in.ops[3] = 0;
                        vals[in.ops[0]] = v;
                    } else if (op == Op::ConstI64) {
                        const auto bits =
                            static_cast<std::uint64_t>(in.ops[1]) |
                            (static_cast<std::uint64_t>(in.ops[2]) << ::aura::scale::kBits32);
                        vals[in.ops[0]] = static_cast<std::int64_t>(bits);
                    } else if (op == Op::Add || op == Op::Sub || op == Op::Mul) {
                        const auto a = vals.find(in.ops[1]);
                        const auto b = vals.find(in.ops[2]);
                        if (a == vals.end() || b == vals.end())
                            continue;
                        std::int64_t folded = 0;
                        bool ok = false;
                        if (op == Op::Add)
                            ok = !__builtin_add_overflow(a->second, b->second, &folded);
                        else if (op == Op::Sub)
                            ok = !__builtin_sub_overflow(a->second, b->second, &folded);
                        else
                            ok = !__builtin_mul_overflow(a->second, b->second, &folded);
                        if (!ok)
                            continue;
                        const auto v = folded;
                        const auto bits = static_cast<std::uint64_t>(v);
                        in.opcode = static_cast<std::uint32_t>(Op::ConstI64);
                        in.ops[1] = static_cast<std::uint32_t>(bits & 0xffffffffu);
                        in.ops[2] = static_cast<std::uint32_t>(bits >> ::aura::scale::kBits32);
                        in.ops[3] = 0;
                        vals[in.ops[0]] = v;
                    } else if (op == Op::Eq || op == Op::Lt || op == Op::Gt || op == Op::Le ||
                               op == Op::Ge) {
                        const auto a = vals.find(in.ops[1]);
                        const auto b = vals.find(in.ops[2]);
                        if (a == vals.end() || b == vals.end())
                            continue;
                        bool res = false;
                        if (op == Op::Eq)
                            res = a->second == b->second;
                        else if (op == Op::Lt)
                            res = a->second < b->second;
                        else if (op == Op::Gt)
                            res = a->second > b->second;
                        else if (op == Op::Le)
                            res = a->second <= b->second;
                        else
                            res = a->second >= b->second;
                        in.opcode = static_cast<std::uint32_t>(Op::ConstI64);
                        in.ops[1] = res ? 1u : 0u;
                        in.ops[2] = 0;
                        in.ops[3] = 0;
                        vals[in.ops[0]] = res ? 1 : 0;
                    } else if (op == Op::Branch) {
                        const auto it_cond = vals.find(in.ops[0]);
                        if (it_cond == vals.end())
                            continue;
                        const std::uint32_t target = it_cond->second != 0 ? in.ops[1] : in.ops[2];
                        in.opcode = static_cast<std::uint32_t>(Op::Jump);
                        in.ops[0] = target;
                        in.ops[1] = 0;
                        in.ops[2] = 0;
                        in.ops[3] = 0;
                        block_vals[target] = vals;
                        ++branches_eliminated;
                    } else if (op == Op::Jump) {
                        block_vals[in.ops[0]] = vals;
                    }
                }
                block_vals[bid] = std::move(vals);
            }
            static const bool spec_trace = [] {
                const char* e = ::aura::config::raw(::aura::config::Key::AURA_JIT_SPEC_TRACE);
                return e && e[0] != '\0' && e[0] != '0';
            }();
            if (spec_trace) {
                std::fprintf(stderr, "[tier2-spec] %s const-args=%zu branches-eliminated=%zu\n",
                             name.c_str(), const_args.size(), branches_eliminated);
            }
        }
    }
    std::vector<aura::ir::IRFunction> external_storage;
    external_storage.reserve(4);
    std::vector<ProfileInlineCandidate> pre_resolved;
    if (job->feedback_profile != nullptr && job->feedback_profile->sites &&
        job->feedback_profile->site_count > 0) {
        const auto& prof = *job->feedback_profile;
        const aura::compiler::feedback::Site* call_site = nullptr;
        for (std::uint32_t si = 0; si < prof.site_count; ++si) {
            const auto& site = prof.sites[si];
            if (site.kind.load(std::memory_order_relaxed) == aura::compiler::feedback::kKindCall &&
                site.mega.load(std::memory_order_relaxed) == 0) {
                const auto ntargets = site.ntargets.load(std::memory_order_relaxed);
                if (ntargets >= 1 && ntargets <= 2) {
                    call_site = &site;
                    break;
                }
            }
        }
        if (call_site != nullptr) {
            for (std::uint32_t slot = 0; slot < 2; ++slot) {
                const auto target_id = call_site->target[slot].load(std::memory_order_acquire);
                if (target_id == aura::compiler::feedback::kEmptyTarget)
                    continue;
                bool resolved = false;
                {
                    IrCacheGate gate(ir_cache_gate_);
                    const auto try_binding =
                        [&](const std::shared_ptr<IRDefineEnvBinding>& binding) -> bool {
                        if (!binding)
                            return false;
                        const auto bound_word =
                            static_cast<std::uint64_t>(binding->bound_closure.val);
                        const auto closure_id = static_cast<std::uint64_t>(binding->closure_id);
                        const bool id_match =
                            target_id == static_cast<std::uint32_t>(bound_word) ||
                            target_id == static_cast<std::uint32_t>(closure_id) ||
                            target_id ==
                                static_cast<std::uint32_t>(types::ir_closure_id_index(bound_word));
                        if (!id_match)
                            return false;
                        for (const auto& fn : binding->module.functions) {
                            if (!profile_inline_eligible(fn) ||
                                !unit_matches_target(fn, *call_site, slot))
                                continue;
                            external_storage.push_back(fn);
                            pre_resolved.push_back(
                                {&external_storage.back(), static_cast<std::uint64_t>(bound_word)});
                            return true;
                        }
                        return false;
                    };
                    for (const auto& [binding_name, binding] : ir_define_env_bindings_) {
                        (void)binding_name;
                        if (try_binding(binding)) {
                            resolved = true;
                            break;
                        }
                    }
                    if (!resolved) {
                        for (const auto& [binding_key, binding] : ir_value_define_closure_owners_) {
                            (void)binding_key;
                            if (try_binding(binding)) {
                                resolved = true;
                                break;
                            }
                        }
                    }
                }
                // Tree-walker defines keep their source in the workspace AST.
                // Unparse + lower the target define on demand so the caller can
                // inline a monomorphic callee with a closure-word guard.
                if (!resolved) {
                    auto* ws_flat = evaluator_.workspace_flat();
                    auto* ws_pool = evaluator_.workspace_pool();
                    if (ws_flat != nullptr && ws_pool != nullptr) {
                        std::string define_name;
                        std::string define_source;
                        {
                            Evaluator::WorkspaceSharedLock workspace_hold(evaluator_);
                            auto soa_guard = ws_flat->try_acquire_soa_reader_lock();
                            std::shared_lock<std::shared_mutex> publish_guard(
                                ws_flat->node_slot_publish_mutex());
                            auto structural_guard = ws_flat->try_acquire_reader_lock();
                            aura::ast::NodeId node = aura::ast::NULL_NODE;
                            const auto source_node =
                                call_site->target_source_node[slot].load(std::memory_order_acquire);
                            const auto body_id =
                                call_site->target_body_id[slot].load(std::memory_order_acquire);
                            if (source_node < ws_flat->size() &&
                                ws_flat->tag(source_node) == aura::ast::NodeTag::Define)
                                node = source_node;
                            else if (body_id < ws_flat->size()) {
                                auto cur = static_cast<aura::ast::NodeId>(body_id);
                                for (int hop = 0; hop < 64 && cur != aura::ast::NULL_NODE &&
                                                  cur < ws_flat->size();
                                     ++hop) {
                                    if (ws_flat->tag(cur) == aura::ast::NodeTag::Define) {
                                        node = cur;
                                        break;
                                    }
                                    cur = ws_flat->parent_of(cur);
                                }
                            }
                            if (node != aura::ast::NULL_NODE &&
                                ws_flat->sym_id(node) != aura::ast::INVALID_SYM) {
                                define_name = std::string(ws_pool->resolve(ws_flat->sym_id(node)));
                                if (!define_name.empty())
                                    define_source =
                                        aura::ast::unparse_to_string(*ws_flat, *ws_pool, node);
                            }
                        }
                        if (!define_name.empty() && !define_source.empty()) {
                            std::uint64_t expected_word = 0;
                            if (auto bound = evaluator_.top_env().lookup_binding(define_name)) {
                                types::EvalValue val = *bound;
                                if (types::is_cell(val)) {
                                    const auto ci = types::as_cell_id(val);
                                    if (ci < evaluator_.cells().size())
                                        val = types::EvalValue(evaluator_.cells()[ci]);
                                }
                                if (types::is_closure(val))
                                    expected_word = static_cast<std::uint64_t>(val.val);
                            }
                            if (expected_word != 0) {
                                std::scoped_lock lower_lock(tw_lower_mu);
                                std::pmr::monotonic_buffer_resource scratch;
                                const auto alloc =
                                    std::pmr::polymorphic_allocator<std::byte>(&scratch);
                                aura::ast::StringPool pool(alloc);
                                aura::ast::FlatAST flat(alloc);
                                auto pr = aura::parser::parse_to_flat(define_source, flat, pool);
                                if (pr.success && pr.root != aura::ast::NULL_NODE) {
                                    flat.root = pr.root;
                                    auto value_cells = tw_value_cells_snapshot();
                                    auto callee_mod = [&] {
                                        const IrCacheGate ir_gate(ir_cache_gate_);
                                        return lower_to_ir_with_cache_tracked(
                                            flat, pool, arena_, nullptr, nullptr,
                                            &evaluator_.primitives(), nullptr, nullptr,
                                            &define_name, &type_registry_, &value_cells);
                                    }();
                                    for (const auto& fn : callee_mod.functions) {
                                        if (fn.name != define_name || !profile_inline_eligible(fn))
                                            continue;
                                        external_storage.push_back(fn);
                                        pre_resolved.push_back(
                                            {&external_storage.back(), expected_word});
                                        resolved = true;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    const std::size_t inline_sites =
        apply_profile_guided_specialization(*job, f, mod, expanded_local_count, pre_resolved);
    if (inline_sites > 0 || job->fn.num_branch_weights > 0) {
        static const bool spec_trace = [] {
            const char* e = ::aura::config::raw(::aura::config::Key::AURA_JIT_SPEC_TRACE);
            return e && e[0] != '\0' && e[0] != '0';
        }();
        if (spec_trace) {
            std::fprintf(
                stderr, "[tier2-spec] %s inline-sites=%zu devirt-specs=%u branch-weights=%u\n",
                name.c_str(), inline_sites, static_cast<unsigned>(job->fn.num_devirt_specs),
                static_cast<unsigned>(job->fn.num_branch_weights));
        }
    }
    job->self_calls = self_calls;
    job->makes_ref = job_makes_ref;
    job->zero_self_unsafe = job_zero_self_unsafe;
    if (has_const_string)
        job->string_pool = mod.string_pool;
    slot.global_cells = std::move(job_globals);
    slot.global_cell_words.clear();
    slot.global_cell_words.reserve(slot.global_cells.size());
    {
        const auto& cells = evaluator_.cells();
        for (const auto idx : slot.global_cells)
            slot.global_cell_words.push_back(idx < cells.size() ? cells[idx].val : 0);
    }
    slot.top_gen = evaluator_.top_bind_generation();
    slot.debug_name = name;
    job->fn.entry_block = f.entry_block;
    job->fn.local_count = expanded_local_count;
    // Issue #5491: keep the IR arity (user params only) and record the
    // env prefix separately. The L1 self-call lowering compares the call
    // site argc against fn.arg_count and copies fn.env_count leading
    // buffer words from the entry OpArg slots; the native entry point is
    // still called with env_prefix + arg_count actuals (slot.arg_count).
    job->fn.arg_count = f.arg_count;
    job->fn.env_count = env_prefix;
    job->fn.variadic = f.variadic;
    job->fn.func_id_map = nullptr;
    job->fn.num_callees = 0;
    job->fn.const_tags = nullptr;
    job->fn.shape_map = nullptr;
    // Issue #6174: carry the interprocedural 3-tier escape analysis map into
    // the native FlatFunction. The IR pass already classified Pair / closure
    // env / temporary containers using module callee summaries; inlined
    // slots are scalar-only and default NoEscape. JIT uses this for stack
    // scalar replacement and arena-vs-heap allocation routing.
    job->escape_map.assign(expanded_local_count, 0);
    if (expanded_local_count > 0) {
        if (!f.escape_map.empty()) {
            const std::size_t copy_n =
                std::min<std::size_t>(expanded_local_count, f.escape_map.size());
            std::copy_n(f.escape_map.begin(), copy_n, job->escape_map.begin());
        } else if (aura::escape::escape_enabled()) {
            std::uint32_t max_func_id = f.id;
            for (const auto& mfn : mod.functions)
                max_func_id = std::max(max_func_id, mfn.id);
            std::vector<aura::escape::FuncEscapeSummary> summaries(
                static_cast<std::size_t>(max_func_id) + 1U);
            auto prim_lookup = [&](std::uint32_t slot_id) -> std::string_view {
                if (slot_id < evaluator_.primitives().slot_count())
                    return evaluator_.primitives().name_for_slot(slot_id);
                return {};
            };
            auto analyze_ir_fn = [&](const aura::ir::IRFunction& fn,
                                     std::vector<std::uint8_t>* map) {
                auto for_each = [&](auto&& visitor) {
                    for (const auto& blk : fn.blocks) {
                        for (const auto& in : blk.instructions) {
                            aura::escape::InstrView view;
                            view.block_id = blk.id;
                            view.opcode = static_cast<std::uint32_t>(in.opcode);
                            view.ops[0] = in.operands[0];
                            view.ops[1] = in.operands[1];
                            view.ops[2] = in.operands[2];
                            view.ops[3] = in.operands[3];
                            view.linear_state = in.linear_ownership_state;
                            visitor(view);
                        }
                    }
                };
                std::vector<std::uint8_t> scratch;
                auto& out_map = map != nullptr ? *map : scratch;
                aura::escape::analyze_function_escape(
                    fn.id, fn.local_count, fn.arg_count, !fn.free_vars.empty(), for_each,
                    &summaries, prim_lookup, out_map,
                    map == nullptr && fn.id < summaries.size() ? &summaries[fn.id] : nullptr);
            };
            for (int pass_idx = 0; pass_idx < 2; ++pass_idx) {
                for (const auto& mfn : mod.functions)
                    analyze_ir_fn(mfn, nullptr);
            }
            auto for_each_job = [&](auto&& visitor) {
                for (std::size_t bi = 0; bi < job->instrs.size(); ++bi) {
                    for (const auto& in : job->instrs[bi]) {
                        aura::escape::InstrView view;
                        view.block_id = bi < job->blocks.size() ? job->blocks[bi].id
                                                                : static_cast<std::uint32_t>(bi);
                        view.opcode = in.opcode;
                        view.ops[0] = in.ops[0];
                        view.ops[1] = in.ops[1];
                        view.ops[2] = in.ops[2];
                        view.ops[3] = in.ops[3];
                        view.linear_state = in.linear_ownership_state;
                        visitor(view);
                    }
                }
            };
            std::vector<std::uint8_t> computed;
            aura::escape::analyze_function_escape(f.id, expanded_local_count, f.arg_count,
                                                  !f.free_vars.empty(), for_each_job, &summaries,
                                                  prim_lookup, computed, nullptr);
            const std::size_t copy_n = std::min<std::size_t>(expanded_local_count, computed.size());
            std::copy_n(computed.begin(), copy_n, job->escape_map.begin());
        }
        job->fn.escape_map = job->escape_map.data();
    } else {
        job->fn.escape_map = nullptr;
    }
    job->fn.region = static_cast<std::uint8_t>(f.region);
    job->fn.source_marker = 0;
    job->fn.provenance = 0;
    // Issue #6266: carry the hotness/lifecycle unit key into the native tier
    // so LLVM-compiled prologues call aura_hotness_record_call with the same
    // identity the interpreter reports.
    job->fn.hotness_source_id = f.hot_source_id;
    job->fn.hotness_define_sym = f.hot_define_sym;
    job->fn.hotness_source_node = f.hot_source_node;
    job->fn.hotness_body_id = f.hot_body_id;
    slot.local_count = expanded_local_count;
    slot.arg_count = f.arg_count + env_prefix;
    slot.self_cell = self_cell;
    return job;
}
} // namespace aura::compiler
