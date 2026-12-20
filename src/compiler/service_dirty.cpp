// service_dirty.cpp — Wave 5/6: CompilerService dirty-mark / cascade / invalidate out-of-line
// aura.compiler.service module partition (first service implementation unit).
//
// mark_define_dirty, mark_all_defines_dirty, and invalidate_function (hard
// invalidate + cascade re-lower) leave service.ixx so the interface unit
// stays thinner. Declarations remain on CompilerService.

module;
#include "rebind_phase_stats.h" // per-phase rebind timing (opt-in)

#include "lock_order_audit.h"
#include "gc_coord_scope.h" // Issue #2131: pin → cascade → audit
#include "observability_metrics.h"
#include "jit_typed_mutation_stats.h" // ir_soa_migration::record_capture_dirty_mark
#include "aura_jit.h"
#include "aura_jit_bridge.h"        // aura_reemit_aot_for_dirty (#2035)
#include "hot_update_registry.hh"   // HotUpdateRegistry notify + region mask (#2035)
#include "render_prim_template.hh"  // #2050 aura_is_render_evolution_name
#include "compiler/frame_budget.hh" // #2137 frame-budget cascade isolation
#include "compiler/ownership_escape_lowering_gate.h" // #2286: set_current_escape_key
#include "compiler/mutate_type_gate.hh"              // #2219 / #2319 hard gate check
#include "compiler/mark_all_owner_clear.hh"          // #4360: replace-only owner clear
#include "compiler/castop_density_policy.hh"         // #2358 HARD force-JIT policy
#include "core/arena_auto_policy_stats.h"            // in_render_hotpath
#include "core/transparent_string_hash.hh"           // TransparentStringHash for ir_cache_index
#include "compiler/jit_assumptions.hh"               // #4569 DefineVersion bump
#include "compiler/adaptive_jit.hh"                  // Issue #6027: graph invalidation
#include "compiler/type_feedback.h"                  // #5147: reset one define's feedback
#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/runtime_config.hh"

module aura.compiler.service;

import std;
import aura.compiler.ast_walkers;

extern "C" int aura_fiber_body_active() noexcept;
extern "C" int aura_fiber_bodies_running_other() noexcept;

namespace aura::compiler {

// Issue #2730: function_sources_ for multi-define set-code often holds the
// *full* multi-define text for every name. Re-lower must select the define
// named `fname`, not pr.root (first form).
[[nodiscard]] static aura::ast::NodeId resolve_named_define_expand_root(aura::ast::FlatAST& flat,
                                                                        aura::ast::StringPool& pool,
                                                                        aura::ast::NodeId root,
                                                                        const std::string& fname) {
    if (root == aura::ast::NULL_NODE || root >= flat.size())
        return root;
    const auto defs = find_top_level_defines(flat, pool, root);
    for (const auto& [n, id] : defs) {
        if (n != fname || id >= flat.size())
            continue;
        auto dv = flat.get(id);
        if (dv.tag == aura::ast::NodeTag::Define && !dv.children.empty()) {
            const auto body = dv.child(0);
            if (body < flat.size() && flat.get(body).tag == aura::ast::NodeTag::Lambda)
                return body;
            return id;
        }
        return id;
    }
    auto dv = flat.get(root);
    if (dv.tag == aura::ast::NodeTag::Define && !dv.children.empty()) {
        const auto body = dv.child(0);
        if (body < flat.size() && flat.get(body).tag == aura::ast::NodeTag::Lambda)
            return body;
    }
    return root;
}

// Issue #2244: source_to_ir Strict-mode toggle (file-scope; mirrors
// g_macro_expand_sandbox_strict pattern from #2235). Default Off
// (unit-test safe). When set via aura_source_to_ir_set_strict(1),
// ensure_source_to_ir_or_rebuild reports hard_failed=true on any
// inconsistency so the cascade forces mark_all_blocks_dirty
// instead of serving stale clean blocks (under-invalidate fix).
std::atomic<std::uint8_t> g_source_to_ir_strict{0};

extern "C" std::uint64_t aura_source_to_ir_strict_v_read() noexcept {
    return g_source_to_ir_strict.load(std::memory_order_relaxed);
}

extern "C" void aura_source_to_ir_set_strict(int strict_mode) noexcept {
    g_source_to_ir_strict.store(strict_mode != 0 ? 1 : 0, std::memory_order_relaxed);
}

extern "C" void aura_test_set_source_to_ir_strict(int v) noexcept {
    aura_source_to_ir_set_strict(v);
}

static inline bool source_to_ir_strict_enabled() noexcept {
    return g_source_to_ir_strict.load(std::memory_order_relaxed) != 0;
}

// Issue #3226: one-shot inject so the REAL prod sample compare (not the
// #2245 force-mismatch short-circuit) observes IR divergence.
static std::atomic<int> g_test_soundness_inject_under_dirty{0};

extern "C" void aura_test_set_soundness_inject_under_dirty(int v) noexcept {
    g_test_soundness_inject_under_dirty.store(v != 0 ? 1 : 0, std::memory_order_relaxed);
}

[[nodiscard]] static bool test_soundness_inject_under_dirty_for_next_sample() noexcept {
    int expected = 1;
    return g_test_soundness_inject_under_dirty.compare_exchange_strong(
        expected, 0, std::memory_order_acq_rel, std::memory_order_relaxed);
}

// ── Issue #2035 / #2046: HotUpdateRegistry cascade notify + region-mask reemit
// + joint AOT/JIT epoch identity. Soft/hard invalidate already advanced
// bridge + AOT table epoch under mutate_mtx_ via atomic_bump_epochs; this
// path marks AOT region identity for root+dependents and optionally reemits.
void CompilerService::notify_hot_update_after_cascade_(const std::string& name,
                                                       const std::vector<std::string>& dependents) {
    // Issue #2137: under frame budget, skip HotUpdate reemit fan-out for
    // non-render roots (cascade body already deferred in mark_define_dirty;
    // this is a safety net if hard invalidate still reaches here).
    // Issue #3864: production hard-force bypasses the frame-budget
    // defer — the cascade fans out immediately (no deferred clean-hit
    // window after a production mutate/abort). Soft/non-render defer
    // path unchanged.
    if (frame_budget::active() && !aura::compiler::typed_audit::production_defaults_active() &&
        frame_budget::should_defer_cascade(name)) {
        frame_budget::defer_cascade(name);
        for (const auto& d : dependents)
            frame_budget::defer_cascade(d);
        metrics_.frame_budget_deferred_cascade_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto& reg = hot_update_registry();
    // Always fan-out dirty listeners (agents / plugins / tests).
    reg.notify_dirty_define(name.c_str());
    // Issue #3373: cascade root feeds the production candidate ring so
    // aura_reemit_aot_for_dirty sees the dirty set under production. Soft
    // / Off stay zero-cost (probe gates the push). Body-region bit default
    // — the reemit pipeline filters by emit_region_mask, not per-candidate.
    if (aura_production_defaults_active_probe() != 0)
        aura_production_dirty_ring_push(name.c_str(), 1ULL << 1, 0);
    std::uint64_t mask = 0;
    if (auto it = ir_cache_v2_.find(name); it != ir_cache_v2_.end())
        mask |= it->second.compute_region_mask_from_dirty();
    for (const auto& d : dependents) {
        if (d.empty() || d == name)
            continue;
        reg.notify_dirty_define(d.c_str());
        // Issue #3373: each cascade dependent feeds the ring too. Cascading
        // duplicates are bounded by ring cap (256); the reemit pipeline
        // is idempotent on the second pass (entry already restamped).
        if (aura_production_defaults_active_probe() != 0)
            aura_production_dirty_ring_push(d.c_str(), 1ULL << 1, 0);
        if (auto it = ir_cache_v2_.find(d); it != ir_cache_v2_.end())
            mask |= it->second.compute_region_mask_from_dirty();
    }
    // Body-only / soft dirty with empty bitmasks still needs a selective bit.
    if (mask == 0) {
        if (auto it = ir_cache_v2_.find(name); it != ir_cache_v2_.end() && it->second.dirty)
            mask = (1ULL << 1);
    }
    if (mask != 0) {
        // Strips Evolution bit (1<<2) inside aura_set_aot_emit_region_mask.
        // Issue #3744: this is the IR-dirty emit filter (body often 1<<1),
        // not the force-JIT reason-group word (bits 0–4). Do not OR emit
        // bits into last_reemit_success_region_mask (#3445).
        reg.set_emit_region_mask(mask);
        reg.on_region_mask_from_dirty(mask);
    }
    // Issue #2046: observe joint epoch after cascade (already bumped by
    // atomic_bump_epochs_and_stamp_bridge). Root + dependents share the
    // global AOT table epoch — probe rejects generation-behind slots.
    const auto joint = aura_aot_func_table_epoch();
    metrics_.aot_cascade_joint_epoch_observe_total.fetch_add(1, std::memory_order_relaxed);
    // Dependent count (including root) for region-stale fan-out observability.
    const std::uint64_t region_n = 1u + static_cast<std::uint64_t>(dependents.size());
    metrics_.aot_cascade_region_stale_names_total.fetch_add(region_n, std::memory_order_relaxed);
    (void)joint;
    // Selective AOT re-emit only when the host wired a reemit candidate provider.
    // Stable func ids are preserved inside aura_reemit_aot_for_dirty on success.
    if (reg.reemit_provider_wired()) {
        reg.on_cascade_reemit_trigger();
        // Issue #2606: stamp reemit + register owner to this Evaluator so
        // multi-AotState candidate filter drops foreign-owned slots and
        // successful re-registers stamp ownership for later invalidate.
        // Soft single-eval: owner is set but slots are typically unowned
        // (owner==0) → filter is a no-op (zero behavioral change).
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
        } owner_guard(static_cast<void*>(&evaluator_));
        // Issue #3059: cascade reemit goes through the Registry facade
        // (decide_and_reemit → aura_reemit_aot_for_dirty) so coverage /
        // only_covered match the pipeline path.
        const auto n = reg.decide_and_reemit(evaluator_.defuse_version(),
                                             HotUpdateRegistry::ReemitReason::Cascade);
        // Always count the cascade-driven reemit attempt (#1640 / #2035).
        metrics_.aot_incremental_reemit_triggered.fetch_add(1, std::memory_order_relaxed);
        if (n > 0)
            metrics_.commercial_reemits_total.fetch_add(n, std::memory_order_relaxed);
        // Issue #2183 AC3 / Issue #3481: after successful AOT reemit, ack peer
        // + abort-force gen always. Content restamp (mutation/bridge/
        // defuse/soa) only when the cached irs was stored / AST-relowered
        // this epoch — n>0 against still-dirty pre-mutate IR must not
        // make should_relower(dirty=false) return false.
        if (n > 0) {
            if (auto it = ir_cache_v2_.find(name); it != ir_cache_v2_.end()) {
                ack_peer_ir_stale_on_restamp_(it->second, name);
                it->second.version_stamp_.abort_force_generation =
                    abort_force_generation_.load(std::memory_order_acquire);
                if (!it->second.dirty && !it->second.abort_map_invalid &&
                    it->second.content_stored_this_epoch) {
                    // Issue #4341: re-assert the already-stamped sampled
                    // mutation_count — never advance to live (a concurrent
                    // Workspace-rank bump between store and this restamp
                    // must keep the entry needs-relower).
                    restamp_cache_entry_live_(it->second, it->second.version_stamp_.mutation_count,
                                              name);
                    metrics_.cache_stamp_aot_restamp_total.fetch_add(1, std::memory_order_relaxed);
                    // Issue #3136: success-path bitmap coherence — root restamp
                    // (cascade-reemit path). Issue #3383: must use the SAME
                    // hash as `store_define_v2` (fnv1a_64 via
                    // relower_success_region_bit) — std::hash<std::string_view>
                    // split the 64-bit region bit between store + cascade-restamp
                    // so residual_force_mask = force & ~last_success could not
                    // clear the same define across a store + cascade-restamp
                    // pair (half-cover / sticky force-JIT / missed re-promote).
                    if (aura_production_defaults_active_probe() != 0) {
                        hot_update_registry().note_relower_success_coverage(
                            relower_success_region_bit(name));
                        // Issue #3229: define-id side set (6-bit collision).
                        hot_update_registry().note_relower_success_define(
                            relower_success_define_id(name));
                    }
                }
            }
            for (const auto& d : dependents) {
                if (d.empty() || d == name)
                    continue;
                if (auto it = ir_cache_v2_.find(d); it != ir_cache_v2_.end()) {
                    ack_peer_ir_stale_on_restamp_(it->second, d);
                    it->second.version_stamp_.abort_force_generation =
                        abort_force_generation_.load(std::memory_order_acquire);
                    if (!it->second.dirty && !it->second.abort_map_invalid &&
                        it->second.content_stored_this_epoch) {
                        // Issue #4341: re-assert the stored sampled
                        // mutation_count (see root restamp above).
                        restamp_cache_entry_live_(it->second,
                                                  it->second.version_stamp_.mutation_count, d);
                        metrics_.cache_stamp_aot_restamp_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
                        // Issue #3136: success-path bitmap coherence — dependent
                        // restamp (cascade-reemit path, see root comment above).
                        // #3383: same fnv1a_64 bit as store_define_v2 + the root
                        // restamp above — single bitmap identity for the define.
                        if (aura_production_defaults_active_probe() != 0) {
                            hot_update_registry().note_relower_success_coverage(
                                relower_success_region_bit(d));
                            // Issue #3229: define-id side set (6-bit collision).
                            hot_update_registry().note_relower_success_define(
                                relower_success_define_id(d));
                        }
                    }
                }
            }
        }
        // Issue #2162 AC3: cascade path is single-owner for this defuse when
        // reemit actually ran — Guard dtor must not double-reemit.
        if (n > 0)
            evaluator_.note_hot_update_recovery_done(evaluator_.defuse_version());
    }
}

// ── Issue #2137: drain deferred non-render cascades after present ────────
void CompilerService::flush_frame_budget_deferred_() {
    // Re-enter mark_define_dirty for each coalesced name. Guard against
    // nested flush (thread-local) so a deferred name that re-defers is safe.
    static thread_local int t_flushing = 0;
    if (t_flushing > 0)
        return;
    if (aura::core::arena_policy::in_render_hotpath() || frame_budget::active())
        return;
    auto pending = frame_budget::drain_deferred();
    if (pending.empty())
        return;
    ++t_flushing;
    for (const auto& n : pending) {
        if (!n.empty())
            mark_define_dirty(n);
    }
    --t_flushing;
    metrics_.frame_budget_flush_total.fetch_add(1, std::memory_order_relaxed);
    metrics_.frame_budget_pending.store(frame_budget::deferred_pending(),
                                        std::memory_order_relaxed);
    const auto snap = frame_budget::snapshot();
    metrics_.frame_budget_deferred_cascade_total.store(snap.deferred_cascade_total,
                                                       std::memory_order_relaxed);
    metrics_.present_p99_under_cascade_us.store(snap.present_p99_us, std::memory_order_relaxed);
    metrics_.render_hotpath_hold_ns.store(snap.hold_ns_total, std::memory_order_relaxed);
}

// ── mark_define_dirty (#1476 / #1523 / #1627 / #1505 / #2131 / #2137) ─────
void CompilerService::mark_define_dirty(const std::string& name) {
    aura::compiler::phase_stats::Scope phase_mark_dirty(aura::compiler::phase_stats::MarkDirty);
    // Issue #2137: outside hotpath, drain deferred cascades first (eventual run).
    if (!aura::core::arena_policy::in_render_hotpath() && !frame_budget::active()) {
        if (frame_budget::deferred_pending() > 0)
            flush_frame_budget_deferred_();
    }
    // Issue #2137: while present/frame budget holds, defer non-render cascade.
    // Render-related names (draw/present/tui/…) proceed; others coalesce.
    // Issue #3864: production hard-force bypasses the frame-budget
    // defer — the cascade proceeds immediately (no deferred clean-hit
    // window after a production mutate/abort). Soft/non-render defer
    // path unchanged.
    if (!aura::compiler::typed_audit::production_defaults_active() &&
        (frame_budget::should_defer_cascade(name) ||
         (aura::core::arena_policy::in_render_hotpath() &&
          !frame_budget::is_render_related_name(name) &&
          !evaluator_.is_render_critical_define(name)))) {
        frame_budget::defer_cascade(name);
        metrics_.frame_budget_deferred_cascade_total.fetch_add(1, std::memory_order_relaxed);
        metrics_.frame_budget_pending.store(frame_budget::deferred_pending(),
                                            std::memory_order_relaxed);
        metrics_.frame_budget_wired.store(1, std::memory_order_relaxed);
        return;
    }
    if (aura::core::arena_policy::in_render_hotpath() || frame_budget::active()) {
        if (frame_budget::is_render_related_name(name) ||
            evaluator_.is_render_critical_define(name))
            frame_budget::note_render_allowed_cascade();
    }

    // Issue #1476 + #1523: unify dirty mark + dual-epoch; acquire
    // mutate FIRST when safe (skip if would invert lock order).
    using aura::compiler::lock_order::Level;
    using aura::compiler::lock_order::OrderedUniqueLock;
    OrderedUniqueLock<std::shared_mutex> mutate_guard;
    if (!lock_order::is_held(Level::Mutate)) {
        if (lock_order::is_held(Level::Workspace) || lock_order::is_held(Level::EnvFrames) ||
            lock_order::is_held(Level::DepGraph)) {
            metrics_.lock_inversion_detected_total.fetch_add(1, std::memory_order_relaxed);
            lock_order::g_lock_inversion_detected_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            mutate_guard = OrderedUniqueLock<std::shared_mutex>(mutate_mtx_, Level::Mutate);
            sync_lock_order_metrics_();
        }
    }

    // Issue #4717 (P4): shared IR / closure cache gate, inside Mutate.
    IrCacheGate ir_gate(ir_cache_gate_); // #4765 parks exec holds while waiting
    // Issue #3112: production + mutate-driven dirty → forward to HotUpdateRegistry
    // facade (decide_and_reemit) so the centralized AotReloadConsistencyProof
    // fail-stamp + owner-scope filtering + region mask are always taken under
    // production multi-eval. Soft / Off / non-production keep the lightweight
    // direct path (zero-cost contract preserved per #3012 / #3043).
    if (aura::compiler::typed_audit::production_defaults_active()) {
        HotUpdateRegistry::g_dual_track_bypass_prevented_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        // Issue #3751: stamp reemit-owner TLS so multi-eval C ABI does
        // not reject the facade decide_and_reemit (empty owner).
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
        } owner_guard(static_cast<void*>(&evaluator_));
        if (aura::compiler::hot_update_registry().hard_invalidate_via_facade(
                name.c_str(), HotUpdateRegistry::ReemitReason::Cascade)) {
            // Issue #3221: cascade dirty is Cascade, not ResidualForceHeal
            // (reserve ResidualForceHeal for #3096 age-gated auto-heal).
            // Facade took ownership: bump the "facade took ownership" counter
            // (distinct from "entered forwarding"). Direct path below is the
            // Soft / Off fallback only — skipped here.
            HotUpdateRegistry::g_dual_track_bypass_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3219: dual-write Evaluator/core joint after C-ABI
            // facade bumps so is_bridge_stale / defuse_version_ lockstep
            // with g_aot_table_epoch / g_aot_defuse_version. Does not
            // re-bump AOT table epoch (owner-scoped #2951). Soft/Off
            // never reach this (facade returns false).
            stamp_eval_core_joint_after_production_facade_(name);
            // Issue #3749: evict CompilerService jit_cache_ + AuraJIT
            // native in the same lock as Soft #1378 so try_jit_execute
            // cannot cache-hit pre-mutate ScalarFn.
            evict_jit_cache_after_production_facade_(name);
            // Issue #3188 AC1: residual of #3150 — facade owns joint epoch
            // + AOT dirty + reemit, but `notify_dirty_define` is listener
            // fan-out only (does NOT mark ir_cache_v2_ body-dirty or walk
            // dep_graph_). Under production, still drive a minimal IR
            // body-dirty + shape invalidate for the mutated define under
            // the same mutate_mtx_ the caller already holds so hybrid /
            // interpreter paths that still consult IR cache see the dirty
            // bit. Mirrors the Soft path body below but skips the dep_graph
            // BFS cascade (Soft owns that, production keeps AOT-authoritative
            // re-promote via decide_and_reemit). Same surface as Soft body
            // for the single mutated define, so byte-identical semantics
            // on the IR cache side. Soft / Off zero-cost unchanged (this
            // block only runs when production_defaults_active() AND the
            // facade took ownership — both early-return false otherwise).
            prepare_unified_invalidation_pre_cascade_(name);
            if (auto vit = ir_cache_v2_.find(name); vit != ir_cache_v2_.end()) {
                (void)vit->second.mark_body_only_dirty();
                finish_cascade_soa_dirty_sync_(vit->second);
                metrics_.dirty_propagation_block_marks.fetch_add(
                    static_cast<std::uint64_t>(vit->second.dirty_block_count()),
                    std::memory_order_relaxed);
            }
            invalidate_shape(name);
            // Issue #3345: hybrid depth-1 called_by body-only dirty.
            // Not Soft BFS. Empty IR cache → no dep_graph lock.
            mark_direct_hybrid_dependents_body_dirty_(name);
            // Issue #3474: FIFO called_by cone so transitive callers are
            // IR-dirty before the next lookup / peel. #3345 stays
            // direct-only. Shared lock, no dep_graph erase.
            mark_called_by_cone_body_dirty_(name);
            // Issue #3823: union node-dep dependents (Soft-erased /
            // node-only callers) into the same body-dirty set before
            // return — closes clean-hit window until #3761 peel.
            mark_node_dep_dependents_body_dirty_(name);
            return;
        }
    }

    // Issue #5147: a rebind must not bump the process bridge epoch.
    // atomic_bump_epochs_and_stamp_bridge walks every captured JIT
    // function (walk_active_closures) and drops its compile cache, so
    // one define made the rest of the module 40-60% slower — including
    // a rebind whose new body was byte-identical. Drop native code for
    // this name and its called_by cone. Unrelated captured epochs stay.
    // The same-body short-circuit never reaches here.
    auto rebind_precise_drop_cone = [&](const std::string& root) {
        if (root.empty())
            return;
        std::vector<std::string> cone;
        cone.push_back(root);
        {
            std::shared_lock dep_read(dep_graph_mtx_);
            std::deque<std::string> bfs;
            std::unordered_set<std::string> seen;
            bfs.push_back(root);
            seen.insert(root);
            while (!bfs.empty()) {
                auto current = std::move(bfs.front());
                bfs.pop_front();
                auto it = dep_graph_.find(current);
                if (it == dep_graph_.end())
                    continue;
                for (const auto& caller : it->second.called_by) {
                    if (caller.empty() || !seen.insert(caller).second)
                        continue;
                    cone.push_back(caller);
                    bfs.push_back(caller);
                }
            }
        }
        for (const auto& n : cone) {
            aura::compiler::feedback::reset_name(n);
            aura::compiler::jit_assume::DefineVersions::instance().bump(n);
            (void)aura::compiler::adaptive::units().invalidate_define_name(
                n, aura::compiler::adaptive::InvalidateReason::Rebind);
            aura_aot_mark_peer_jit_name_soft_stale(n.c_str());
            aura_aot_mark_peer_ir_name_soft_stale(n.c_str());
            std::unique_lock cache_write(jit_cache_mtx_);
            jit_cache_.erase(n);
            jit_.invalidate_prefix(n.c_str());
        }
    };

    // Issue #4357: a one-line Soft rebind calls this several times (body,
    // nested cascade, outer cascade, drain restamp). The first call drops
    // the cone; later calls only stamp IR dirty bits on this name and its
    // direct callers. Production returns above and is unchanged.
    if (evaluator_.rebind_light_path()) {
        if (!evaluator_.rebind_light_stamped()) {
            rebind_precise_drop_cone(name);
            evaluator_.note_rebind_light_stamped();
        }
        auto stamp_body = [&](const std::string& n) {
            if (n.empty())
                return;
            if (auto vit = ir_cache_v2_.find(n); vit != ir_cache_v2_.end()) {
                (void)vit->second.mark_body_only_dirty();
                vit->second.dirty = true;
                finish_cascade_soa_dirty_sync_(vit->second);
            }
        };
        stamp_body(name);
        std::vector<std::string> direct;
        {
            std::shared_lock dep_read(dep_graph_mtx_);
            if (auto it = dep_graph_.find(name); it != dep_graph_.end())
                direct = it->second.called_by;
        }
        for (const auto& dep : direct)
            stamp_body(dep);
        return;
    }

    // Issue #2131: GcCoordScope PrePin → Cascade → PostAudit around soft dirty.
    gc_coord::Scope gc_coord_scope(gc_coord::Path::SoftDirty);

    // Issue #1627: soft-path pre-cascade parity with invalidate_function
    // (live closures + linear + GC root audit before epoch publish).
    prepare_unified_invalidation_pre_cascade_(name);
    gc_coord_scope.enter_cascade();

    // Issue #2050: render-critical define protection (draw/present closures).
    // Auto-register evolution-named defines; soft-dirty prefers body-only +
    // deopt throttle so high-frequency Agent set-body does not storm JIT.
    // Issue #2051: time render-critical soft-dirty for Agent closed-loop
    // ("was this mutate cheap enough for 60 fps?").
    const bool render_critical =
        evaluator_.is_render_critical_define(name) || aura_is_render_evolution_name(name);
    const auto render_mutate_t0 = render_critical ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
    if (render_critical) {
        evaluator_.register_render_critical_define(name);
        metrics_.render_critical_define_dirty_total.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue #1261 / #1476 / #1627: bump both epochs via unified helper.
    // Issue #5147: a mutate:rebind already dropped its cone. A second
    // process-wide bump here is what made unmodified defines leave native.
    if (evaluator_.rebind_precise_deopt()) {
        if (!evaluator_.rebind_light_stamped()) {
            rebind_precise_drop_cone(name);
            evaluator_.note_rebind_light_stamped();
        }
    } else {
        atomic_bump_epochs_and_stamp_bridge(name);
    }

    // Issue #2050: under deopt throttle, clear deopt_pending + re-stamp JIT
    // epoch so previous native draw/present keeps serving frames.
    if (render_critical) {
        const bool apply = evaluator_.bump_render_jit_deopt_throttled();
        if (!apply) {
            metrics_.render_critical_deopt_throttled_total.fetch_add(1, std::memory_order_relaxed);
            const auto kept = jit_.clear_deopt_pending_keep_native(name.c_str(), bridge_epoch());
            metrics_.render_critical_jit_keep_total.fetch_add(kept > 0 ? kept : 1,
                                                              std::memory_order_relaxed);
        } else {
            metrics_.render_critical_deopt_applied_total.fetch_add(1, std::memory_order_relaxed);
        }
    }

    auto it = ir_cache_v2_.find(name);
    if (it != ir_cache_v2_.end()) {
        auto& primary = it->second;
        primary.dirty = true;
        // Issue #3373: single-name IR dirty fills the production candidate
        // ring even if cascade fan-out is deferred (frame budget / soft /
        // before dep_graph BFS completes). Cascade path also pushes — ring
        // is bounded and pipeline is idempotent, so duplicates are safe.
        if (aura_production_defaults_active_probe() != 0)
            aura_production_dirty_ring_push(name.c_str(), 1ULL << 1, 0);
        // Issue #1495 / #1505 / #1506 / #2126: prefer impact-scope instr/block
        // dirty under partial threshold, then body-only; last resort full.
        // Shapes:
        //   - synthetic / dual: irs[0]=__top__, irs[1]=body
        //   - real lower bundle: only non-entry funcs → body at irs[0]
        // Nested (irs[2..N] or >1 with free-ref self): free-var scan.
        const bool nested_primary = primary.irs.size() > 2;
        bool minimal_applied = false;
        // Issue #2126 AC1/AC2: compute_impact_scope first when source map ready.
        if (try_apply_impact_minimal_dirty_(primary, name)) {
            minimal_applied = true;
            if (render_critical)
                metrics_.render_critical_partial_prefer_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            // Free-var backup: nested that reference self may be outside
            // impact map — still target only those blocks, never full entry.
            if (nested_primary) {
                for (std::size_t fi = 2; fi < primary.irs.size(); ++fi)
                    (void)mark_nested_lambda_blocks_targeted(primary, fi, name);
                metrics_.dep_graph_nested_lambda_targeted_dirty_total.fetch_add(
                    1, std::memory_order_relaxed);
                metrics_.nested_lambda_full_dirty_avoided_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
            metrics_.selfevo_instr_dirty_total.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #1915: unified body-only dirty stamp (partial re-lower path).
        // Issue #2050: render-critical always prefers body-only when possible.
        if (!minimal_applied) {
            const auto body_blocks = primary.mark_body_only_dirty();
            if (body_blocks > 0 && !primary.irs.empty()) {
                minimal_applied = true;
                if (render_critical)
                    metrics_.render_critical_partial_prefer_total.fetch_add(
                        1, std::memory_order_relaxed);
                // Issue #1505 / #1625: free-var + per-block targeted dirty
                // of nested lambdas for self (not whole nested fn).
                if (nested_primary) {
                    for (std::size_t fi = 2; fi < primary.irs.size(); ++fi)
                        (void)mark_nested_lambda_blocks_targeted(primary, fi, name);
                    metrics_.dep_graph_nested_lambda_targeted_dirty_total.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics_.nested_lambda_full_dirty_avoided_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
                metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
                metrics_.selfevo_instr_dirty_total.fetch_add(1, std::memory_order_relaxed);
                metrics_.dirty_propagation_block_marks.fetch_add(body_blocks,
                                                                 std::memory_order_relaxed);
                // Issue #2126 / #1915: credit nested/__top__ left clean.
                const auto dirty_fns = primary.dirty_func_count();
                const auto total_fns = primary.irs.size();
                if (total_fns > dirty_fns) {
                    metrics_.minimal_recompile_clean_funcs_saved.fetch_add(
                        total_fns - dirty_fns, std::memory_order_relaxed);
                    metrics_.minimal_recompile_scope_samples.fetch_add(1,
                                                                       std::memory_order_relaxed);
                }
            }
        }
        if (!minimal_applied) {
            primary.mark_all_blocks_dirty();
            // Issue #946/#950 Phase 1: instruction dirty bitmask.
            primary.mark_all_instruction_dirty();
            metrics_.selfevo_instr_dirty_total.fetch_add(1, std::memory_order_relaxed);
            metrics_.dirty_propagation_full_func_marks.fetch_add(1, std::memory_order_relaxed);
            metrics_.instr_level_impact_prefer_fallback_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            if (nested_primary) {
                metrics_.dep_graph_nested_lambda_full_dirty.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Issue #598 / #1494: post-mutate linear runtime enforcement
        // on mutate:rebind / set-body paths (ir_cache_v2 dirty).
        // Scan Moved captures so long-lived closures cannot apply
        // through stale linear EnvFrame state after dirty mark.
        metrics_.linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
        metrics_.selfevo_linear_enforce_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #4680: the scan is global (all live closures) and no
        // evaluation runs inside a dirty batch, so once per batch suffices.
        if (!(dirty_batch_depth_ > 0 && dirty_batch_linear_scan_done_)) {
            (void)evaluator_.scan_live_closures_for_linear_captures(
                /*mark_invalid=*/true, /*only_if_moved=*/true);
            if (dirty_batch_depth_ > 0)
                dirty_batch_linear_scan_done_ = true;
        }
        // Issue #1920 / #1046 / #2126: capture dirty tracking — record
        // metric + free-var targeted nested only. Do NOT
        // soa_mod.mark_all_blocks_dirty() here: that wiped body-only /
        // impact-scope precision and forced full re-lower cascades.
        bool has_captures = false;
        for (const auto& irf : primary.irs) {
            if (!irf.free_vars.empty()) {
                has_captures = true;
                break;
            }
        }
        if (has_captures) {
            aura::compiler::ir_soa_migration::record_capture_dirty_mark(1);
            if (nested_primary) {
                for (std::size_t fi = 2; fi < primary.irs.size(); ++fi)
                    (void)mark_nested_lambda_blocks_targeted(primary, fi, name);
            }
        }
        // Issue #2034: force SoA instruction_dirty_ after primary cascade
        // (mirrors existing AoS block/instr bits only — no full wipe).
        finish_cascade_soa_dirty_sync_(primary);
    }
    // Cascade: BFS over called_by. Use std::queue (FIFO) for proper BFS
    // ordering — vector-as-stack is technically DFS, which is fine for
    // correctness but std::queue is more idiomatic and self-documenting.
    //
    // Issue #224 cycle 4: dep_graph_-aware cascade. For each
    // dependent that we reach via the BFS, we know via the
    // dep_graph_ that the dependent *calls* the mutated
    // function (the edge `dependent → name` exists in
    // dep_graph_[dependent].calls). The CALL is in the
    // dependent's body Lambda (irs[1] in the entry, by
    // convention — irs[0] is the __top__ entry function).
    // Nested lambdas in the dependent (irs[2..N]) are
    // self-contained; they don't reference the mutated
    // function, so their blocks don't need re-lowering.
    //
    // Cycle-4 win: for a dependent with K nested lambdas,
    // we mark only the body function's blocks dirty (not
    // all functions in the entry). When the bitmask
    // consumer (relower_define_blocks) sees this, the
    // re-lower-define-function path can re-lower just
    // irs[1] and leave the nested lambdas alone.
    //
    // Fallback: if the convention doesn't hold (e.g., the
    // dependent has 0 or 1 IRFunction, or the body is at
    // a different index), we conservatively mark all
    // blocks dirty. This preserves correctness; the cycle-4
    // win is "typical define bodies" (single body Lambda,
    // no nested lambdas → no fallback needed).
    //
    // Issue #1261: when dependent has nested lambdas (irs.size()>2)
    // OR macro-hygiene markers on the workspace define, force full
    // dirty so defuse_version_ + hygiene edges do not under-invalidate.
    std::queue<std::string> bfs;
    std::unordered_set<std::string> visited;
    std::vector<std::string> cascade_dependents; // Issue #2035: hot-update fan-out
    bfs.push(name);
    visited.insert(name);
    std::size_t depth = 0;
    while (!bfs.empty()) {
        ++depth;
        auto cur = bfs.front();
        bfs.pop();
        std::vector<std::string> called_by_snap;
        {
            // Issue #1523: dep_graph is LAST in canonical order
            // (mutate already held or intentionally skipped).
            lock_order::OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_,
                                                                      Level::DepGraph);
            auto dit = dep_graph_.find(cur);
            if (dit == dep_graph_.end())
                continue;
            called_by_snap = dit->second.called_by;
        }
        for (auto& dependent : called_by_snap) {
            // Issue #4681: slot caller of a same-arity define stays valid.
            if (slot_edge_skippable_4681_(cur, dependent, cur == name))
                continue;
            if (!visited.insert(dependent).second)
                continue;
            bfs.push(dependent);
            cascade_dependents.push_back(dependent);
            // Issue #1476: per-dependent atomic bump (closure
            // captures for the dependent need new epoch too —
            // paired with the helper that pairs with #1475's
            // is_bridge_stale / is_env_frame_stale dual check).
            atomic_bump_epochs_and_stamp_bridge(dependent);
            auto cit = ir_cache_v2_.find(dependent);
            if (cit == ir_cache_v2_.end())
                continue;
            auto& centry = cit->second;
            const bool nested_lambdas = centry.irs.size() > 2;
            // Issue #1514 / #1505: dep_graph_-aware cascade for
            // dependents. Convention: irs[0]=__top__, irs[1]=body.
            // The CALL to `cur` lives in the body → mark body blocks.
            // Nested lambdas (irs[2..N]) are only marked when their
            // free_vars free-reference `cur` (the mutated/cascaded
            // name) — not a full-entry dirty. Falls back to full
            // dirty only when body bitmasks are missing.
            if (centry.irs.size() >= 2 && 1 < centry.block_dirty_per_func_.size()) {
                centry.dirty = true;
                if (centry.block_dirty_per_func_.size() < centry.irs.size())
                    centry.block_dirty_per_func_.resize(centry.irs.size());
                // Body (call site of `cur`).
                for (auto& b : centry.block_dirty_per_func_[1]) {
                    b = 1;
                }
                // Issue #1505 / #1625: free-var + per-block targeted
                // dirty of nested lambdas. Match against `cur`
                // (immediate cascade predecessor). Only blocks that
                // reference the name (or entry_block fallback) are
                // marked — not the whole nested function.
                if (nested_lambdas) {
                    bool any_nested_targeted = false;
                    for (std::size_t fi = 2; fi < centry.irs.size(); ++fi) {
                        if (mark_nested_lambda_blocks_targeted(centry, fi, cur) > 0)
                            any_nested_targeted = true;
                    }
                    if (any_nested_targeted) {
                        metrics_.dep_graph_nested_lambda_targeted_dirty_total.fetch_add(
                            1, std::memory_order_relaxed);
                    } else {
                        // Nested present but none free-ref `cur` —
                        // still count as body-only targeted cascade
                        // (body marked above; nested kept clean).
                        metrics_.dep_graph_nested_lambda_targeted_dirty_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
                metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
                if (nested_lambdas) {
                    metrics_.nested_lambda_full_dirty_avoided_total.fetch_add(
                        1, std::memory_order_relaxed);
                    const auto dirty_fns = centry.dirty_func_count();
                    const auto total_fns = centry.irs.size();
                    if (total_fns > dirty_fns) {
                        metrics_.minimal_recompile_clean_funcs_saved.fetch_add(
                            total_fns - dirty_fns, std::memory_order_relaxed);
                        metrics_.minimal_recompile_scope_samples.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
                // Issue #2034: AoS body bits set directly above —
                // force SoA instruction_dirty_ parity.
                finish_cascade_soa_dirty_sync_(centry);
            } else if (nested_lambdas) {
                // Issue #2126: no body bitmask layout — prefer body-only
                // + free-var targeted nested over mark_all_blocks_dirty.
                centry.dirty = true;
                const auto n = centry.mark_body_only_dirty();
                if (n > 0) {
                    for (std::size_t fi = 2; fi < centry.irs.size(); ++fi)
                        (void)mark_nested_lambda_blocks_targeted(centry, fi, cur);
                    finish_cascade_soa_dirty_sync_(centry);
                    metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
                    metrics_.dep_graph_nested_lambda_targeted_dirty_total.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics_.nested_lambda_full_dirty_avoided_total.fetch_add(
                        1, std::memory_order_relaxed);
                    const auto dirty_fns = centry.dirty_func_count();
                    const auto total_fns = centry.irs.size();
                    if (total_fns > dirty_fns) {
                        metrics_.minimal_recompile_clean_funcs_saved.fetch_add(
                            total_fns - dirty_fns, std::memory_order_relaxed);
                        metrics_.minimal_recompile_scope_samples.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                } else {
                    centry.mark_all_blocks_dirty();
                    finish_cascade_soa_dirty_sync_(centry);
                    metrics_.cascade_full_count.fetch_add(1, std::memory_order_relaxed);
                    metrics_.dep_graph_nested_lambda_full_dirty.fetch_add(
                        1, std::memory_order_relaxed);
                    metrics_.instr_level_impact_prefer_fallback_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            } else {
                // Issue #2126: convention doesn't hold — still try body-only
                // before full-function degradation.
                centry.dirty = true;
                const auto n = centry.mark_body_only_dirty();
                if (n > 0) {
                    finish_cascade_soa_dirty_sync_(centry);
                    metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
                } else {
                    centry.mark_all_blocks_dirty();
                    finish_cascade_soa_dirty_sync_(centry);
                    metrics_.cascade_full_count.fetch_add(1, std::memory_order_relaxed);
                    metrics_.instr_level_impact_prefer_fallback_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
    }
    // Issue #1476 / #1496 AC5: track invalidate_cascade_depth_max
    // via CAS + sum depth for avg (depth_total / protocol calls).
    const auto final_depth = static_cast<std::uint64_t>(depth);
    metrics_.invalidate_cascade_depth_total.fetch_add(final_depth, std::memory_order_relaxed);
    auto expected = metrics_.invalidate_cascade_depth_max.load(std::memory_order_relaxed);
    while (final_depth > expected &&
           !metrics_.invalidate_cascade_depth_max.compare_exchange_weak(expected, final_depth)) {
        // retry
    }
    metrics_.dep_graph_hygiene_propagate.fetch_add(1, std::memory_order_relaxed);
    // Issue #2209: feed cascade depth + dirty_rate into adaptive partial
    // threshold (maybe_adapt reads these on the next cost sample).
    aura::compiler::dirty::dirty_cascade_depth_sum.fetch_add(final_depth,
                                                             std::memory_order_relaxed);
    aura::compiler::dirty::dirty_cascade_depth_samples.fetch_add(1, std::memory_order_relaxed);
    // Issue #4681: the O(#defines) dirty-rate sample feeds only the #2209
    // adaptive threshold; take it once per dirty batch, not per name.
    const bool skip_rate_sample = dirty_batch_depth_ > 0 && dirty_batch_rate_sampled_;
    if (dirty_batch_depth_ > 0)
        dirty_batch_rate_sampled_ = true;
    if (!skip_rate_sample && !boundary_rate_sample_skip_()) {
        std::size_t dirty_funcs = 0;
        for (const auto& kv : ir_cache_v2_) {
            if (kv.second.dirty || kv.second.any_block_dirty())
                ++dirty_funcs;
        }
        const auto total = ir_cache_v2_.size();
        if (total > 0) {
            const auto bp = static_cast<std::uint32_t>((dirty_funcs * 10000ull) / total);
            note_adaptive_dirty_rate_bp(bp);
        }
    }
    // Issue #2035: HotUpdateRegistry dirty notify + region-mask reemit.
    notify_hot_update_after_cascade_(name, cascade_dependents);

    // Issue #2110: hybrid NodeId cascade after string BFS (precise body
    // marks; nested free-var targeting remains authority for nested bits).
    (void)hybrid_node_cascade_(name, cascade_dependents);
    // Issue #3067: drain stale-reject queue after soft cascade too.
    drain_deferred_hybrid_cascade_();

    // Issue #2043: close linear+GC window under mutate_mtx_ before return
    // so concurrent apply / fiber steal cannot observe half-updated
    // linear_ownership_state or stale GC roots after soft dirty.
    finalize_linear_gc_invalidation_window_(name);

    // Issue #2051: publish render-critical mutate cost (relaxed atomics only).
    if (render_critical) {
        const auto ns =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - render_mutate_t0)
                                           .count());
        metrics_.render_mutate_cost_ns_total.fetch_add(ns, std::memory_order_relaxed);
        metrics_.render_mutate_cost_samples.fetch_add(1, std::memory_order_relaxed);
        metrics_.render_mutate_last_ns.store(ns, std::memory_order_relaxed);
    }
}

// Mark all defines dirty. Called when (set-code ...) re-parses the whole
// workspace (which can change any define's body).
// Issue #196: also flips every block in every entry to dirty.

// ── mark_all_defines_dirty (#196 / #1999 Wave2 bulk invalidate) ───────────
void CompilerService::mark_all_defines_dirty() {
    // Issue #4717 (P4): shared IR / closure cache gate.
    IrCacheGate ir_gate(ir_cache_gate_); // #4765 parks exec holds while waiting
    // Issue #2026-07-17 (EDSL SIGSEGV audit, surgical fix):
    // Clear the cid→name map only. Reasoning:
    // - ir_define_closure_owner_ (cid→name) holds ClosureIds from
    //   the PREVIOUS workspace. After (set-code ...) replaces
    //   workspace, those cids point at closures backed by the OLD
    //   flat/pool (alive in arena but logically detached).
    //   dispatch_ir_define_closure(cid) finding a stale cid →
    //   use-after-free → SIGSEGV at +24.
    // - ir_define_env_bindings_ (name→binding) KEEPS bindings
    //   (with their interpreter, module, context) tied to the OLD
    //   workspace. When eval-current later re-caches defines,
    //   it re-uses or replaces these bindings via
    //   install_ir_define_env_binding, and adds fresh cid→name
    //   entries for the NEW workspace closures.
    // Earlier attempts (reverted): clearing BOTH maps removed
    // SIGSEGV but broke normal dispatch (new closures not found);
    // adding stale-check via binding->interpreter->flat/pool failed
    // to compile because IRInterpreter doesn't expose flat/pool.
    // Minimal surgical change: only ir_define_closure_owner_.clear().
    // Issue #4360: a workspace replace (set-code / snapshot restore) arms
    // the flag. Flush and define-add still dirty every cache entry below,
    // but a sibling IR closure must stay dispatchable.
    if (::aura::compiler::mark_all_clears_ir_owners()) {
        ir_define_closure_owner_.clear();
        // Issue #4715 regression: the one-generation retirement history is a
        // continuation of this index. A workspace replace / ast:restore is
        // exactly the case where the previous publication must NOT resurrect
        // (#4349), so drop it with the index it belongs to.
        // Issue #4715 residual: keep the retirement history while a fiber
        // body is live. A body that resolved a define just before the
        // replace still dispatches that id; clearing the history turned
        // that into "invalid closure reference". The history only names
        // the define, and dispatch runs the LIVE publication (#4712), so
        // keeping it does not resurrect a rolled-back body - the #4349
        // rule is enforced by resolving to the binding/cell that exists
        // now, not by erasing the name. A quiescent replace still clears,
        // so a workload with no running body keeps the old exactness.
        if (aura_fiber_body_active() == 0 && aura_fiber_bodies_running_other() == 0) {
            retired_define_closure_owner_.clear();
            retired_define_closure_order_.clear();
        }
        // Issue #4753: the dropped tree-walker publication record belongs to
        // the same replaced workspace. Kept under the same live-body rule as
        // the IR history above: a running body may still hold a tw id and
        // needs it to resolve to the define's current publication.
        if (aura_fiber_body_active() == 0 && aura_fiber_bodies_running_other() == 0) {
            std::scoped_lock<std::mutex> tw_lock(retired_tw_closure_mtx_);
            retired_tw_closure_owner_.clear();
            retired_tw_closure_order_.clear();
        }
    }
    // Issue #1999 / #600 AC5 + Wave2: set-code soft-dirty is the
    // invalidate path for a full workspace replace. Mark every
    // ir_cache_v2 entry dirty, then ONE bulk jit_.invalidate_all()
    // (not per-name invalidate+prefix — that was O(N·T) map walks
    // and N× linear-live scans). Still bumps jit-sync once so
    // query:incremental-closure-stats jit-sync-count observes redefine.
    std::size_t dirty_n = 0;
    std::vector<std::string> dirty_names;
    dirty_names.reserve(ir_cache_v2_.size());
    for (auto& [name, entry] : ir_cache_v2_) {
        entry.dirty = true;
        entry.mark_all_blocks_dirty();
        entry.content_stored_this_epoch = false;
        // Issue #2034: force SoA instruction_dirty_ on bulk invalidate.
        finish_cascade_soa_dirty_sync_(entry);
        dirty_names.push_back(name);
        ++dirty_n;
    }
    if (dirty_n > 0) {
        // Issue #4577: a second set-code does not move the mutation epoch,
        // so name# jit_cache_ rows stay epoch-hits and try_jit republishes
        // the pre-replace ScalarFn. Bundle-erase and drop each dirty
        // define. The cache lock is not held across the native drop. No
        // process C-bridge / table / mutation bump. Soft / Off skips this
        // and keeps the bulk invalidate_all below.
        if (aura_production_defaults_active_probe() != 0) {
            for (const auto& n : dirty_names) {
                {
                    std::unique_lock cache_write(jit_cache_mtx_);
                    erase_jit_cache_bundle_rows_for_define_(n);
                }
                aura_drop_jit_fn_native_for_define(n.c_str());
            }
        }
        const auto evicted = jit_.invalidate_all();
        metrics_.jit_hotswap_invalidate_total.fetch_add(evicted > 0 ? evicted : dirty_n,
                                                        std::memory_order_relaxed);
        evaluator_.bump_incremental_closure_jit_sync();
        // Issue #2035: bulk set-code soft-dirty still notifies HotUpdateRegistry
        // (one region-mask reemit for the whole workspace replace).
        std::vector<std::string> rest;
        if (dirty_names.size() > 1)
            rest.assign(dirty_names.begin() + 1, dirty_names.end());
        notify_hot_update_after_cascade_(dirty_names.front(), rest);
    }
}


// ── invalidate_function (#59 / #1378 / #1476 / #1627 / #2131) ─────────────
void CompilerService::invalidate_function(const std::string& name) {
    aura::compiler::phase_stats::Scope phase_invalidate_fn(
        aura::compiler::phase_stats::InvalidateFn);
    // Issue #4569: DefineVersion(name) first — release store, before any
    // early return below — so JIT code compiled against the old binding
    // (own body or a captured reference) fails its assumption check even
    // if a cache entry survives this call's teardown.
    aura::compiler::jit_assume::DefineVersions::instance().bump(name);
    (void)aura::compiler::adaptive::units().invalidate_define_name(
        name, aura::compiler::adaptive::InvalidateReason::Rebind);
    // Issue #59 Iter 3 + #1378: acquire the Mutation Lock FIRST so
    // epoch bump, block-dirty, BFS, and cache/JIT teardown are
    // atomic w.r.t. concurrent invalidate_function / mutate.
    // A mutate:* that triggers this must drain any in-flight compile
    // before erasing the cache entry, otherwise another fiber could
    // observe a half-erased state.
    //
    // Issue #166 historically bumped mutation_epoch_ BEFORE the lock
    // for "early visibility". That opened a multi-fiber re-entrancy
    // window (Issue #1378): another invalidate could interleave after
    // epoch publish but before dep_graph_ cleanup, producing
    // non-deterministic cascade topology. Epoch still uses
    // memory_order_release; readers load acquire (L739/L966/L1013).
    //
    // Issue #2812 + ubsan-smoke: when drain_cascade_bfs_invalidate runs
    // from ~MutationBoundaryGuard while typed_mutate already holds
    // mutate_mtx_ (lock order: mutate FIRST, then workspace), a
    // recursive unique_lock throws std::system_error "Resource deadlock
    // avoided" (test_ir exit -6). Use acquire_if_needed so nested
    // outer ownership is skipped (same pattern as typed_mutate).
    using aura::compiler::lock_order::Level;
    using aura::compiler::lock_order::OrderedUniqueLock;
    OrderedUniqueLock<std::shared_mutex> mutate_lock =
        OrderedUniqueLock<std::shared_mutex>::acquire_if_needed(mutate_mtx_, Level::Mutate);
    sync_lock_order_metrics_();
    // Issue #4717 (P4): serialize the shared IR / closure cache. Taken
    // AFTER Mutate (innermost rank) so a mutate caller that already holds
    // Mutate and then enters a gated compile helper keeps the same order.
    IrCacheGate ir_gate(ir_cache_gate_); // #4765 parks exec holds while waiting

    // Issue #4357: drain of a one-line Soft rebind still counts as
    // invalidate_function (callers are re-stamped by the drain). Skip the
    // impact parse and the second partial re-lower; the interpreter bind
    // after the guard installs the new body. set-body does not arm this.
    // Issue #5147: a larger rebind takes the same name-precise return.
    // The hard path below bumps the process bridge epoch.
    if (evaluator_.rebind_light_path() || evaluator_.rebind_precise_deopt()) {
        metrics_.invalidate_function_calls.fetch_add(1, std::memory_order_relaxed);
        if (auto vit = ir_cache_v2_.find(name); vit != ir_cache_v2_.end()) {
            (void)vit->second.mark_body_only_dirty();
            vit->second.dirty = true;
            finish_cascade_soa_dirty_sync_(vit->second);
        }
        {
            std::unique_lock cache_write(jit_cache_mtx_);
            jit_cache_.erase(name);
            jit_.invalidate(name.c_str());
        }
        clear_ir_define_env_binding(name);
        return;
    }

    // Issue #2131: GcCoordScope PrePin → Cascade → PostAudit (hard path).
    gc_coord::Scope gc_coord_scope(gc_coord::Path::Invalidate);

    // Issue #1545 / #1494 / #1606 / #1627: shared pre-cascade
    // (live closures + linear + GC root audit) — same helper as
    // mark_define_dirty soft path.
    prepare_unified_invalidation_pre_cascade_(name);
    gc_coord_scope.enter_cascade();

    // Issue #1496 / #1476: SINGLE dual-epoch + bridge stamp + JIT
    // soft-deopt protocol — same helper as mark_define_dirty.
    // Readers (apply_closure / aura_closure_call) that acquire-load
    // either domain see both advanced before hard JIT erase /
    // dep_graph teardown below. Replaces the historical hand-rolled
    // bump_bridge_epoch + defuse + aot sequence that could desync
    // with the soft path.
    // Issue #3112: production + hard invalidate → forward to HotUpdateRegistry
    // facade (hard_invalidate_via_facade) so the centralized
    // AotReloadConsistencyProof fail-stamp + owner-scoped filtering + region
    // mask are always taken under production multi-eval. Soft / Off keep the
    // lightweight direct path (zero-cost contract preserved per #3012 / #3043).
    if (aura::compiler::typed_audit::production_defaults_active()) {
        HotUpdateRegistry::g_dual_track_bypass_prevented_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        // Issue #3751: stamp reemit-owner TLS so multi-eval C ABI does
        // not reject the facade decide_and_reemit (empty owner).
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
        } owner_guard(static_cast<void*>(&evaluator_));
        if (aura::compiler::hot_update_registry().hard_invalidate_via_facade(
                name.c_str(), HotUpdateRegistry::ReemitReason::Cascade)) {
            // Issue #3221: hard invalidate is Cascade, not ResidualForceHeal
            // (reserve ResidualForceHeal for #3096 age-gated auto-heal).
            // Facade took ownership: bump the "facade took ownership" counter
            // (distinct from "entered forwarding"). Direct path below is the
            // Soft / Off fallback only — skipped here.
            HotUpdateRegistry::g_dual_track_bypass_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3219: same Evaluator/core dual-write as
            // mark_define_dirty after facade success (C-ABI already
            // advanced). Does not re-bump AOT table epoch.
            stamp_eval_core_joint_after_production_facade_(name);
            // Issue #3749: evict CompilerService jit_cache_ + AuraJIT
            // native in the same lock as Soft #1378 so try_jit_execute
            // cannot cache-hit pre-mutate ScalarFn.
            evict_jit_cache_after_production_facade_(name);
            // Issue #3188 AC1: residual of #3150 — same minimal IR/shape
            // step as mark_define_dirty. Facade owns joint epoch + AOT
            // dirty + reemit; we still need IR cache body-dirty + shape
            // invalidate under the mutate_mtx_ we already hold so hybrid /
            // interpreter paths that consult IR cache see the dirty bit.
            // Mirrors the Soft path body for the single mutated define
            // (skipping dep_graph BFS — production keeps AOT-authoritative
            // re-promote via decide_and_reemit). Soft / Off zero-cost
            // unchanged.
            prepare_unified_invalidation_pre_cascade_(name);
            if (auto vit = ir_cache_v2_.find(name); vit != ir_cache_v2_.end()) {
                (void)vit->second.mark_body_only_dirty();
                finish_cascade_soa_dirty_sync_(vit->second);
                metrics_.dirty_propagation_block_marks.fetch_add(
                    static_cast<std::uint64_t>(vit->second.dirty_block_count()),
                    std::memory_order_relaxed);
            }
            invalidate_shape(name);
            // Issue #3345: hybrid depth-1 called_by body-only dirty.
            mark_direct_hybrid_dependents_body_dirty_(name);
            // Issue #3474: FIFO called_by cone (transitive IR dirty).
            mark_called_by_cone_body_dirty_(name);
            // Issue #3823: node-dep dependents union (node-only callers).
            mark_node_dep_dependents_body_dirty_(name);
            return;
        }
    }
    // Issue #2951 / #2841 / #2744: hard invalidate under production
    // multi-eval prefers owner-scoped stale-slot invalidate (no peer
    // force-stale of g_aot_table_epoch). Soft / sandbox=off / env
    // AURA_CROSS_EVAL_HARD_OWNER_SCOPED=0 keep force-bump (#2841 Soft
    // ergonomics). True process-wide recovery (reload fall_back_jit_only)
    // still notes force-bump. Cascade owner TLS stamped in helper.
    if (aura_aot_cross_eval_hard_owner_scoped_armed() != 0) {
        aura_aot_note_cross_eval_hard_owner_scoped(); // Issue #2951
    } else {
        aura_aot_note_cross_eval_epoch_force_bump(); // Issue #2841 Soft/opt-out
    }
    atomic_bump_epochs_and_stamp_bridge(name);
    // Issue #531: bump closure_stale_refresh_count_ on
    // every invalidate_function — measures the closure
    // refresh frequency post-mutate. Stats-only
    // (relaxed-ordering); the follow-up wires the actual
    // IRClosure::invalidate_if_stale walk + the
    // bridge_epoch_hit_count_ bump in apply_closure.
    metrics_.closure_stale_refresh_count_.fetch_add(1, std::memory_order_relaxed);
    // Issue #401: lifetime counter for invalidate_function entry.
    // Bumped here (before the dep_graph_ walk) so the count is
    // observable even if the walk short-circuits on an empty graph.
    metrics_.invalidate_function_calls.fetch_add(1, std::memory_order_relaxed);
    // Issue #610: linear ownership JIT/closure refresh after
    // invalidate — pairs with closure_stale_refresh for the
    // post-mutate linear runtime contract path.
    metrics_.linear_deopt_on_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #598: post-mutate runtime enforcement hook on
    // invalidate_function — pairs with linear_deopt_on_invalidate
    // so GuardShape/linear state re-validates after re-lower.
    metrics_.linear_post_mutate_enforcements_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #638: invalidate ShapeProfiler profiles so
    // GuardShape + linear_ownership_state re-specialize
    // after post-mutate shape/ownership change.
    invalidate_shape(name);

    // Issue #1286 / #1915: per-block dirty on ir_cache_v2_ for the
    // mutated function. Prefer body-only stamp so partial re-lower
    // wins (nested / __top__ stay clean) instead of always
    // mark_all_blocks_dirty (full-function degradation).
    if (auto vit = ir_cache_v2_.find(name); vit != ir_cache_v2_.end()) {
        const auto n = vit->second.mark_body_only_dirty();
        // Issue #3373: hard-path single-name IR dirty feeds the production
        // candidate ring. mark_body_only_dirty already sets the dirty bit;
        // the push mirrors the soft-path site in mark_define_dirty.
        if (aura_production_defaults_active_probe() != 0)
            aura_production_dirty_ring_push(name.c_str(), 1ULL << 1, 0);
        metrics_.invalidate_per_block_dirty_total.fetch_add(1, std::memory_order_relaxed);
        if (n > 0) {
            // body-only path: n is blocks of body; precision = block marks
            metrics_.dirty_propagation_block_marks.fetch_add(n, std::memory_order_relaxed);
        } else {
            vit->second.mark_all_blocks_dirty();
            metrics_.dirty_propagation_full_func_marks.fetch_add(1, std::memory_order_relaxed);
        }
        // Issue #2034: force SoA instruction_dirty_ after invalidate root.
        finish_cascade_soa_dirty_sync_(vit->second);
        // When body-only left other funcs clean, credit minimal scope.
        const auto dirty_fns = vit->second.dirty_func_count();
        const auto total_fns = vit->second.irs.size();
        if (total_fns > dirty_fns) {
            metrics_.minimal_recompile_clean_funcs_saved.fetch_add(total_fns - dirty_fns,
                                                                   std::memory_order_relaxed);
            metrics_.minimal_recompile_scope_samples.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Issue #401: real BFS over called_by chain.
    //
    // The previous implementation used std::vector + push_back/pop_back,
    // which is stack/DFS behaviour (LIFO). The misleading comment claimed
    // "natural BFS order" but the iteration order was depth-first, which
    // made the re-lower order depend on the hash-map iteration order of
    // std::unordered_map<string, DepEntry>::called_by. For AI multi-round
    // mutate:rebind flows, that meant dep_graph_ calls/called_by edges
    // recorded by record_dependency during re-lower could land in
    // different orders across runs, producing non-deterministic dep-graph
    // shape.
    //
    // Fix: use std::deque + push_back/pop_front for FIFO BFS, then sort
    // the dependents vector lexicographically before re-lower. Sorting
    // gives a stable iteration order regardless of the underlying
    // unordered_map bucket layout.
    //
    // Issue #1376: exclusive dep_graph_mtx_ for the BFS + erase window
    // (lock order: mutate_mtx_ already held, then dep_graph_mtx_).
    // Snapshot dependents under the lock so re-lower below can proceed
    // without holding the graph mutex across IR work.
    std::vector<std::string> dependents;
    {
        // Issue #1523: mutate already held → dep_graph LAST is legal.
        OrderedUniqueLock<std::shared_mutex> dep_write(dep_graph_mtx_, Level::DepGraph);
        sync_lock_order_metrics_();
        std::deque<std::string> bfs;
        std::unordered_set<std::string> visited;

        bfs.push_back(name);
        visited.insert(name);

        while (!bfs.empty()) {
            auto current = bfs.front();
            bfs.pop_front();

            auto it = dep_graph_.find(current);
            if (it == dep_graph_.end())
                continue;

            for (auto& dependent : it->second.called_by) {
                // Issue #4681: slot caller of a same-arity define stays valid.
                if (slot_edge_skippable_4681_(current, dependent, current == name))
                    continue;
                if (!visited.insert(dependent).second)
                    continue;
                dependents.push_back(dependent);
                bfs.push_back(dependent);
            }
        }

        // Issue #401: stable re-lower order. Sort dependents lexicographically
        // so the iteration below doesn't depend on the unordered_map hash
        // layout. This is the determinism contract for the follow-up
        // record_dependency edge-creation order.
        std::sort(dependents.begin(), dependents.end());

        // Issue #1496: cascade depth for hard invalidate (root + dependents).
        // Pairs with mark_define_dirty cascade metrics so soft/hard share
        // the same observability surface.
        const auto inv_depth = static_cast<std::uint64_t>(1 + dependents.size()); // root + fan-out
        metrics_.invalidate_cascade_depth_total.fetch_add(inv_depth, std::memory_order_relaxed);
        auto inv_expected = metrics_.invalidate_cascade_depth_max.load(std::memory_order_relaxed);
        while (
            inv_depth > inv_expected &&
            !metrics_.invalidate_cascade_depth_max.compare_exchange_weak(inv_expected, inv_depth)) {
            // retry
        }

        // Clean up old dependency info for all affected functions
        // (the redefined function and all its transitives)
        for (auto& f : dependents) {
            auto fit = dep_graph_.find(f);
            if (fit != dep_graph_.end()) {
                for (auto& callee : fit->second.calls) {
                    auto& cb = dep_graph_[callee].called_by;
                    cb.erase(std::remove(cb.begin(), cb.end(), f), cb.end());
                }
                dep_graph_.erase(f);
            }
        }
        // Issue #2032: advance dep_graph generation so concurrent
        // record_dependency that raced the exclusive window rejects.
        dep_graph_generation_.fetch_add(1, std::memory_order_release);
        metrics_.dep_graph_generation_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2110 / #2187: drop NodeId mirror slots/edges for erased
        // names (fn + block-dep targets). Rebuild on next re-lower.
        for (auto& f : dependents) {
            auto sit = dep_name_to_slot_.find(f);
            if (sit == dep_name_to_slot_.end())
                continue;
            const auto slot = sit->second;
            const auto fn_node = aura::compiler::dirty::encode_fn_node(slot);
            node_dep_graph_.adj.erase(fn_node);
            // Drop inbound edges pointing at this fn node OR any block-dep
            // node owned by this caller slot.
            for (auto& [from, tos] : node_dep_graph_.adj) {
                tos.erase(std::remove_if(tos.begin(), tos.end(),
                                         [slot, fn_node](aura::compiler::dirty::NodeId n) {
                                             if (n == fn_node)
                                                 return true;
                                             if (aura::compiler::dirty::is_block_dep_node(n)) {
                                                 const auto d =
                                                     aura::compiler::dirty::decode_block_dep_node(
                                                         n);
                                                 return d.caller_slot == slot;
                                             }
                                             return false;
                                         }),
                          tos.end());
                (void)from;
            }
        }
    }
    // Issue #2110: hybrid cascade before JIT erase (body-only marks for
    // dependents still in ir_cache_v2_).
    (void)hybrid_node_cascade_(name, dependents);
    // Issue #3067: end of cascade window — drain stale record_dependency
    // rejects so NodeId graph does not lag the string graph.
    drain_deferred_hybrid_cascade_();
    // Invalidate JIT cache for affected functions.
    // Issue #491 + #1378: erase jit_cache_ AND jit_.invalidate in
    // the SAME jit_cache_mtx_ scope so a concurrent shared reader
    // never observes "cache miss but AuraJIT still has native code".
    // Lock order: mutate_mtx_ (already held) → jit_cache_mtx_.
    {
        std::unique_lock cache_write(jit_cache_mtx_);
        jit_cache_.erase(name);
        metrics_.jit_cache_evictions.fetch_add(1, std::memory_order_relaxed);
        for (auto& dep_name : dependents) {
            jit_cache_.erase(dep_name);
            metrics_.jit_cache_evictions.fetch_add(1, std::memory_order_relaxed);
            // Issue #1286 / #1915: cascade body-only dirty to dependents
            // (callers re-lower body, not nested lambdas) — avoids
            // full-function mark_all_blocks_dirty degradation.
            if (auto dit = ir_cache_v2_.find(dep_name); dit != ir_cache_v2_.end()) {
                const auto n = dit->second.mark_caller_body_dirty();
                metrics_.invalidate_per_block_dirty_total.fetch_add(1, std::memory_order_relaxed);
                if (n > 0) {
                    metrics_.dirty_propagation_block_marks.fetch_add(n, std::memory_order_relaxed);
                    const auto dirty_fns = dit->second.dirty_func_count();
                    const auto total_fns = dit->second.irs.size();
                    if (total_fns > dirty_fns) {
                        metrics_.minimal_recompile_clean_funcs_saved.fetch_add(
                            total_fns - dirty_fns, std::memory_order_relaxed);
                        metrics_.minimal_recompile_scope_samples.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                } else {
                    dit->second.mark_all_blocks_dirty();
                    metrics_.dirty_propagation_full_func_marks.fetch_add(1,
                                                                         std::memory_order_relaxed);
                }
                // Issue #2034: force SoA instruction_dirty_ after
                // dependent body-only / full cascade mark.
                finish_cascade_soa_dirty_sync_(dit->second);
            }
        }
        // Drop stale AuraJIT modules inside the same lock as erase.
        jit_.invalidate(name.c_str());
        jit_.invalidate_prefix(name.c_str());
        metrics_.jit_hotswap_invalidate_total.fetch_add(1, std::memory_order_relaxed);
        evaluator_.bump_incremental_closure_jit_sync();
        for (auto& dep_name : dependents) {
            jit_.invalidate(dep_name.c_str());
            jit_.invalidate_prefix(dep_name.c_str());
            metrics_.jit_hotswap_invalidate_total.fetch_add(1, std::memory_order_relaxed);
            evaluator_.bump_incremental_closure_jit_sync();
        }
    }

    // Issue #225 cycle 3: invalidate bridge data for
    // the mutated function and all its dependents.
    // Bumps the bridge_epoch_ field so any closure
    // holding a reference will detect staleness and
    // re-parse from body_source on next use.
    // Issue #741: quote/lambda defines use impact_scope-
    // selective shared_ptr refresh instead of full bridge wipe.
    // Issue #682: GC root coordination before bindings cleared.
    const auto invalidate_bridge_with_impact = [&](const std::string& affected_name) {
        on_compiler_invalidate_gc_coordination(affected_name);
        // Issue #2244: Strict-mode hard-fail gate BEFORE compute_impact_scope.
        // Detects source_to_ir_map desync, rebuilds the reverse index,
        // and (in Strict mode) forces mark_all_blocks_dirty so the next
        // lookup serves a fresh map instead of stale clean blocks
        // (under-invalidate fix). Off mode: rebuild only + bump
        // diagnostic counter, no hard-fail (preserves existing soft-path
        // tests per AC2).
        if (auto cit_strict = ir_cache_v2_.find(affected_name); cit_strict != ir_cache_v2_.end()) {
            const auto mode = source_to_ir_strict_enabled() ? SourceToIrStrictMode::Strict
                                                            : SourceToIrStrictMode::Off;
            auto audit_r = ensure_source_to_ir_or_rebuild(
                cit_strict->second.irs, cit_strict->second.source_to_ir_map, mode);
            if (!audit_r.was_consistent) {
                metrics_.source_to_ir_inconsistency_total.fetch_add(
                    static_cast<std::uint64_t>(audit_r.bad_entries), std::memory_order_relaxed);
            }
            if (audit_r.hard_failed) {
                metrics_.source_to_ir_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
                cit_strict->second.dirty = true;
                cit_strict->second.mark_all_blocks_dirty();
                finish_cascade_soa_dirty_sync_(cit_strict->second);
            }
        }
        const std::string* src_text = function_source_(affected_name);
        if (src_text == nullptr) {
            invalidate_bridge_for(affected_name);
            return;
        }
        // Issue #4583: impact / re-lower parses die with this call.
        // arena_ is monotonic, so one FlatAST per mutate:rebind never returned.
        std::pmr::monotonic_buffer_resource scratch;
        const auto alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(*src_text, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE || !flat_has_quote_or_lambda(flat)) {
            invalidate_bridge_for(affected_name);
            return;
        }
        flat.root = pr.root;
        // Issue #2031 / #2045: reverse-index from persisted entry map
        // (rebuilt after re-lower). Lazy ensure if empty.
        SourceToIrMap source_to_ir;
        std::unordered_map<std::string, std::size_t, aura::core::TransparentStringHash,
                           std::equal_to<>>
            ir_cache_index;
        if (auto cit = ir_cache_v2_.find(affected_name); cit != ir_cache_v2_.end()) {
            ensure_source_to_ir_map_(cit->second);
            source_to_ir = cit->second.source_to_ir_map;
            // Issue #2031: dirty path populates the reverse index from
            // lowered IR when the persisted map is still empty after ensure.
            if (source_to_ir.empty() && !cit->second.irs.empty())
                populate_source_to_ir_from_irs(cit->second.irs, source_to_ir);
            for (std::size_t fi = 0; fi < cit->second.irs.size(); ++fi)
                ir_cache_index[cit->second.irs[fi].name] = fi;
        }
        auto scope = compute_impact_scope(flat, pr.root, source_to_ir, ir_cache_index);
        // Issue #2179: cross-function instruction-level impact scope
        // (refine #2109). When irs + node_dep_graph_ are present in
        // the entry, run the cross-fn fan-out overload — it scans each
        // caller's IR for Call instructions whose callee resolves to
        // affected_name and merges precise (caller_func, caller_block,
        // caller_instr) into affected_instrs / affected_blocks.
        // Bumps metrics_.impact_scope_cross_fn_{blocks,instrs}_total
        // so AC3 dashboards can observe precision gain.
        if (auto cit2 = ir_cache_v2_.find(affected_name); cit2 != ir_cache_v2_.end()) {
            const auto fn_idx_before = scope.affected_blocks.size();
            const auto instr_before = scope.affected_instrs.size();
            scope = compute_impact_scope(flat, pr.root, source_to_ir, ir_cache_index,
                                         cit2->second.irs, node_dep_graph_, affected_name);
            metrics_.impact_scope_cross_fn_blocks_total.fetch_add(
                scope.affected_blocks.size() > fn_idx_before
                    ? static_cast<std::uint64_t>(scope.affected_blocks.size() - fn_idx_before)
                    : 0u,
                std::memory_order_relaxed);
            metrics_.impact_scope_cross_fn_instrs_total.fetch_add(
                scope.affected_instrs.size() > instr_before
                    ? static_cast<std::uint64_t>(scope.affected_instrs.size() - instr_before)
                    : 0u,
                std::memory_order_relaxed);
            // Issue #2246: refine #2179 — indirect (Apply / closure)
            // + unresolved callish block-level over-approx hits.
            metrics_.impact_scope_cross_fn_indirect_total.fetch_add(
                static_cast<std::uint64_t>(scope.cross_fn_indirect_hits),
                std::memory_order_relaxed);
            metrics_.impact_scope_unresolved_callee_total.fetch_add(
                static_cast<std::uint64_t>(scope.unresolved_callee_hits),
                std::memory_order_relaxed);
        }
        // Issue #2126 AC2: quote/lambda prefers impact instr/block dirty
        // under threshold; only unmapped/over-threshold falls back to
        // selective bridge without full AoS wipe (bridge path is selective).
        const auto thr = get_partial_relower_threshold();
        const bool instr_ok = !scope.affected_instrs.empty() && scope.affected_instrs.size() < thr;
        const bool block_ok = !scope.affected_blocks.empty() && scope.affected_blocks.size() < thr;
        if (auto cit = ir_cache_v2_.find(affected_name); cit != ir_cache_v2_.end()) {
            // Issue #3189 AC1: every production partial decision entry
            // must consult should_partial_relower_impact_checked. Here
            // the entry is `invalidate_bridge_with_impact` (quote/lambda
            // path inside invalidate_function). Issue #3691: use the
            // production helper (unknown ub==0 / ub>dirty fail-closed)
            // and on false actually mark_all_blocks_dirty — do not
            // apply_impact_scope_dirty a subset after the metric bump.
            // Soft/Off: keep selective impact peel (zero extra fail-closed).
            const std::size_t dirty_count_est =
                scope.affected_blocks.size() + scope.affected_instrs.size();
            const std::size_t impact_ub = impact_upper_bound_for_entry_(affected_name, cit->second);
            const bool production_consult =
                aura::compiler::typed_audit::production_defaults_active() ||
                aura::compiler::typed_audit::get_strategy() ==
                    aura::compiler::typed_audit::AuditStrategy::Full;
            const bool allow_partial = should_partial_relower_impact_checked_prod(
                dirty_count_est, impact_ub, production_consult);
            if (dirty_count_est > 0 && !allow_partial && production_consult) {
                cit->second.mark_all_blocks_dirty();
                cit->second.dirty = true;
                finish_cascade_soa_dirty_sync_(cit->second);
                metrics_.partial_forced_full_by_impact_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            } else if (instr_ok || block_ok) {
                (void)apply_impact_scope_dirty(cit->second, scope);
                metrics_.instr_level_impact_prefer_total.fetch_add(1, std::memory_order_relaxed);
            } else {
                // Still stamp what we have; count as fallback observability.
                if (!scope.affected_blocks.empty() || !scope.affected_instrs.empty())
                    (void)apply_impact_scope_dirty(cit->second, scope);
                metrics_.instr_level_impact_prefer_fallback_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        selective_invalidate_bridge_for_impact(affected_name, scope);
        metrics_.incremental_closure_quote_lambda_stale_prevented_total.fetch_add(
            1, std::memory_order_relaxed);
        evaluator_.bump_incremental_closure_quote_lambda_stale_prevented();
    };
    invalidate_bridge_with_impact(name);
    for (auto& dep_name : dependents)
        invalidate_bridge_with_impact(dep_name);

    // Issue #1536 / #2042: bulk JIT walk + comprehensive live-closure expire
    // (IR runtime_closures_ + tree-walker / fiber Closures + PrimCall cache).
    // Soft path already ran expire via atomic_bump_epochs_and_stamp_bridge;
    // re-run after per-name bridge invalidation so any late-stamped IRClosures
    // that still predate cur_epoch are expired before clear_ir_define_env_binding.
    // Issue #4680: inside a dirty batch the epoch is bumped once, so a
    // repeat walk/expire at the same epoch finds nothing new.
    if (!(dirty_batch_depth_ > 0 && dirty_batch_walk_epoch_ == bridge_epoch())) {
        notify_walk_active_closures_(bridge_epoch());
        (void)expire_stale_live_closures_(bridge_epoch());
        if (dirty_batch_depth_ > 0)
            dirty_batch_walk_epoch_ = bridge_epoch();
    } else {
        ++dirty_batch_coalesced_4678_;
    }

    // Issue #741: re-stamp EnvFrame version_ for live tree-walker
    // closures captured from quote/lambda paths in impacted blocks.
    (void)evaluator_.resync_live_closure_env_versions_on_invalidate();

    // Issue #272 Cycle 2: drop stale IR define env bindings before re-bind.
    clear_ir_define_env_binding(name);
    // Issue #4547: a dependent that is not a workspace lambda (a module
    // function cache_module recorded) keeps its binding.
    // Its IR resolves the callee through the top cell at call time (the
    // one-line rebind light path never drops it), and no later step
    // reinstalls a module function, so clearing it left the module's top
    // cell holding an owner-less IR closure id: every call after
    // mutate:atomic-batch failed with "eval_flat: invalid closure".
    // Only for a workspace rebind; other invalidations keep the old sweep.
    const bool ws_focus = is_workspace_lambda_define(name);
    for (auto& dep_name : dependents) {
        if (ws_focus && !is_workspace_lambda_define(dep_name))
            continue;
        clear_ir_define_env_binding(dep_name);
    }

    // Clean up the original function's dep info
    {
        std::unique_lock dep_write(dep_graph_mtx_);
        auto it = dep_graph_.find(name);
        if (it != dep_graph_.end()) {
            for (auto& callee : it->second.calls) {
                auto& cb = dep_graph_[callee].called_by;
                cb.erase(std::remove(cb.begin(), cb.end(), name), cb.end());
            }
            dep_graph_.erase(name);
        }
    }

    // Issue #2041: cascade re-lower prefers partial (should_partial_relower)
    // when ir_cache_v2_ has a small body-only dirty mask — then feeds JIT
    // via relower_define_blocks → partial_recompile. Full lower_to_ir only
    // when partial is not applicable or fails (no silent stale IR).
    //
    // Helper: try partial path for one define. Returns true when the
    // entry is clean / was partially re-lowered (caller must not full-lower).
    // Issue #2193: per-reason full-fallback so Agents branch recovery.
    auto note_fb = [&](RelowerFallbackReason r) { note_relower_fallback(metrics_, r); };
    auto try_partial_invalidate_relower = [&](const std::string& fname) -> bool {
        const std::string* src_text = function_source_(fname);
        if (src_text == nullptr) {
            note_fb(RelowerFallbackReason::NoSource);
            return false;
        }
        auto vit = ir_cache_v2_.find(fname);
        if (vit == ir_cache_v2_.end() || vit->second.irs.empty()) {
            note_fb(RelowerFallbackReason::EmptyIr);
            return false;
        }
        const std::size_t dirty_n = vit->second.dirty_block_count();
        // Clean entry — nothing to re-lower.
        if (dirty_n == 0 && !vit->second.dirty) {
            note_fb(RelowerFallbackReason::Ok); // AC4: clear last-reason
            return true;
        }
        // Issue #2041 / #2127: workload-adaptive partial gate (deopt + density).
        // Large dirty surfaces (≥ effective threshold) go to the full path below.
        // Issue #2181: SoA desync forces full before peel.
        // gate_partial_soa_dirty_sync_ already notes DesyncForceFull (#2193).
        if (!gate_partial_soa_dirty_sync_(vit->second))
            return false;
        // Issue #2206: recover_source_to_ir_map_desync lives in
        // prepare_source_to_ir_map_for_partial_ so workspace and
        // invalidate share one fail-closed map gate (ensure + recover
        // + missing-instr-loc). Recovered maps keep partial; only a
        // failed recover notes MapInconsistent. source_to_ir_desync_recovered_total
        // still advances on the recover path inside prepare.
        // Issue #3068: same prepare before the impact snapshot.
        if (!prepare_source_to_ir_map_for_partial_(vit->second)) {
            note_fb(RelowerFallbackReason::MapInconsistent);
            return false;
        }
        std::size_t total_blocks = 0;
        for (const auto& fb : vit->second.block_dirty_per_func_)
            total_blocks += fb.size();
        const auto adaptive = consult_workload_adaptive_partial_(dirty_n, total_blocks);
        // Issue #3034: cross-check ImpactScope / hybrid-cascade upper bound.
        // Monotonic — only upgrades partial → full, never lowers (storm
        // gates stay the outer envelope). Zero cost on clean / empty-impact
        // windows (helper returns 0 → no upgrade).
        if (dirty_n > 0 && adaptive.want_partial) {
            // Issue #3349: re-union DeadCoercion persist before impact_ub
            // (same decision-time cone as relower_dirty_defines_from_workspace).
            // Soft / empty persist → 0 extra.
            (void)aura::compiler::dirty::force_residual_castop_undermark_into_cone();
            const std::size_t impact_ub = impact_upper_bound_for_entry_(fname, vit->second);
            // Issue #3691: production unknown-ub / ub>dirty must fail-closed
            // (same helper as relower_dirty_defines_from_workspace). Returning
            // false takes the full-lower path; bump only when that happens.
            const bool production_consult =
                aura::compiler::typed_audit::production_defaults_active() ||
                aura::compiler::typed_audit::get_strategy() ==
                    aura::compiler::typed_audit::AuditStrategy::Full;
            if (!should_partial_relower_impact_checked_prod(dirty_n, impact_ub,
                                                            production_consult)) {
                metrics_.partial_forced_full_by_impact_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                note_fb(RelowerFallbackReason::Threshold);
                return false;
            }
        }
        if (dirty_n > 0 && !adaptive.want_partial) {
            // Issue #3986: Shape-flip + production persist-empty restored
            // full. Distinguisher + mark_all so the full path is not a
            // cone-limited leftover.
            if (adaptive.shape_flipped_full_to_partial) {
                vit->second.mark_all_blocks_dirty();
                vit->second.dirty = true;
                metrics_.partial_forced_full_by_impact_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            }
            note_fb(RelowerFallbackReason::Threshold);
            return false;
        }
        // Issue #4583: impact / re-lower parses die with this call.
        // arena_ is monotonic, so one FlatAST per mutate:rebind never returned.
        std::pmr::monotonic_buffer_resource scratch;
        const auto alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(*src_text, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE) {
            note_fb(RelowerFallbackReason::ParseFail);
            return false;
        }
        flat.root = pr.root;
        // Issue #2730: multi-define sources — expand the named define, not first root.
        const aura::ast::NodeId expanded =
            resolve_named_define_expand_root(flat, pool, pr.root, fname);
        const auto per_before =
            metrics_.relower_per_function_called_count.load(std::memory_order_relaxed);
        const auto blocks_before =
            metrics_.incremental_relower_blocks_total.load(std::memory_order_relaxed);
        if (!relower_only_dirty_blocks(fname, *src_text, flat, pool, expanded)) {
            note_fb(RelowerFallbackReason::RelowerReject);
            return false;
        }
        // True partial win (per-fn / per-block), not internal full-fallback.
        const bool true_partial =
            metrics_.relower_per_function_called_count.load(std::memory_order_relaxed) >
                per_before ||
            metrics_.incremental_relower_blocks_total.load(std::memory_order_relaxed) >
                blocks_before;
        if (true_partial) {
            metrics_.incremental_partial_relower_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #2127: keep threshold_used at last adaptive effective thr.
            metrics_.partial_relower_threshold_used.store(get_effective_partial_relower_threshold(),
                                                          std::memory_order_relaxed);
            note_fb(RelowerFallbackReason::Ok); // AC4
            // Issue #2245: prod soundness sample (default 1%, elevated
            // under StormLevel via storm_level_elevates_sample_bp).
            // On mismatch: force full relower + bump
            // incremental_soundness_mismatch_prod_total; never silent
            // keep with partial IR (closes "partial looks clean but
            // is wrong" hole for commercial AI self-mod).
            // Issue #3585: production-only shadow sample; skip while
            // frame_budget::active (do not empty the present budget).
            // Mismatch notes MapInconsistent so #2248 AdaptiveThrPolicy
            // raises thr (closed loop). Soft/Off: zero extra.
            static std::atomic<std::uint64_t> prod_sample_counter{0};
            const auto sample_eff_bp = should_sample_soundness_prod();
            if (sample_eff_bp > 0 &&
                (aura::compiler::typed_audit::production_defaults_active() ||
                 aura::compiler::typed_audit::get_strategy() ==
                     aura::compiler::typed_audit::AuditStrategy::Full) &&
                !frame_budget::active()) {
                const auto c = prod_sample_counter.fetch_add(1, std::memory_order_relaxed);
                // Knuth multiplicative hash mod 10000 (cheap + thread-safe).
                const auto roll = (c * 2654435761ULL) % 10000ULL;
                if (roll < static_cast<std::uint64_t>(sample_eff_bp)) {
                    metrics_.incremental_soundness_prod_runs_total.fetch_add(
                        1, std::memory_order_relaxed);
                    if (test_soundness_force_mismatch_for_next_partial()) {
                        // AC5: forced mismatch path (test hook).
                        metrics_.incremental_soundness_mismatch_prod_total.fetch_add(
                            1, std::memory_order_relaxed);
                        vit->second.mark_all_blocks_dirty();
                        finish_cascade_soa_dirty_sync_(vit->second);
                        note_fb(RelowerFallbackReason::MapInconsistent);
                    } else {
                        // Issue #3226: real same-lambda full lower + #2113
                        // IR equivalence. Replaces the #2245 deferred
                        // trivial prod_ok bump (partial vs partial).
                        // sample_bp==0 / Soft never-sampled already skipped
                        // above (zero extra lower).
                        auto lower_full_same_lambda =
                            [&](aura::ast::NodeId lambda_id) -> aura::ir::IRFunction {
                            auto fn = aura::compiler::lower_function_at(
                                flat, pool, arena_, lambda_id, &evaluator_.primitives());
                            if (fn.blocks.empty())
                                return fn;
                            aura::ir::IRModule one;
                            one.functions.push_back(std::move(fn));
                            // Not the module entry so the suite's DCE runs.
                            one.entry_function_id = 0xFFFFFFFFu;
                            (void)run_incremental_dirty_pass_suite_(one, nullptr);
                            if (one.functions.empty())
                                return {};
                            return std::move(one.functions[0]);
                        };
                        auto full_ir = lower_full_same_lambda(expanded);
                        std::size_t idx = 0;
                        for (std::size_t i = 0; i < vit->second.irs.size(); ++i) {
                            if (vit->second.irs[i].name != "__top__") {
                                idx = i;
                                break;
                            }
                        }
                        bool equiv = false;
                        if (!full_ir.blocks.empty() && idx < vit->second.irs.size()) {
                            auto partial = vit->second.irs[idx];
                            if (test_soundness_inject_under_dirty_for_next_sample())
                                inject_soundness_under_dirty_for_test(partial);
                            full_ir.id = partial.id;
                            // Module-level for the sampled define: one
                            // function vs the independent full lower.
                            auto ir_module_equivalent = [](const aura::ir::IRFunction& a,
                                                           const aura::ir::IRFunction& b) noexcept {
                                return ir_function_equivalent(a, b);
                            };
                            equiv = ir_module_equivalent(partial, full_ir);
                        }
                        if (!equiv) {
                            metrics_.incremental_soundness_mismatch_prod_total.fetch_add(
                                1, std::memory_order_relaxed);
                            vit->second.mark_all_blocks_dirty();
                            finish_cascade_soa_dirty_sync_(vit->second);
                            note_fb(RelowerFallbackReason::MapInconsistent);
                        } else {
                            metrics_.incremental_soundness_prod_ok_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        } else {
            // relower_define_blocks took full-fallback internally — still
            // counts as handled (IR + bitmask refreshed; no second full pass).
            metrics_.incremental_full_fallback_total.fetch_add(1, std::memory_order_relaxed);
            note_fb(RelowerFallbackReason::Other);
        }
        return true;
    };

    // Root: body-only dirty → partial re-lower + JIT partial_recompile when
    // should_partial_relower holds (AI multi-round mutate hot path).
    (void)try_partial_invalidate_relower(name);

    // Re-lower each dependent. Prefer partial; full lower only when needed.
    // Dependents vector is BFS + lexicographically sorted (Issue #401).
    for (auto& dep_name : dependents) {
        // Issue #4547: a module function cache_module recorded as a
        // dependent of a workspace lambda keeps its tree-walker closure
        // (which looks the callee up by name). Re-lowering it here parsed
        // function_sources_ (the whole module text) and
        // bind_function_define_via_ir replaced the module's top cell with
        // an IR closure whose call failed: "eval_flat: invalid closure"
        // for every caller after mutate:atomic-batch.
        if (ws_focus && !is_workspace_lambda_define(dep_name))
            continue;
        if (try_partial_invalidate_relower(dep_name))
            continue;

        const std::string* src_text = function_source_(dep_name);
        if (src_text == nullptr)
            continue;

        // Full cascade re-lower (large dirty mask or partial failed).
        metrics_.incremental_full_fallback_total.fetch_add(1, std::memory_order_relaxed);
        metrics_.relower_full_called_count.fetch_add(1, std::memory_order_relaxed);
        // Issue #4583: impact / re-lower parses die with this call.
        // arena_ is monotonic, so one FlatAST per mutate:rebind never returned.
        std::pmr::monotonic_buffer_resource scratch;
        const auto alloc = std::pmr::polymorphic_allocator<std::byte>{&scratch};
        aura::ast::StringPool pool(alloc);
        aura::ast::FlatAST flat(alloc);
        auto pr = aura::parser::parse_to_flat(*src_text, flat, pool);
        if (!pr.success || pr.root == aura::ast::NULL_NODE)
            continue;
        flat.root = pr.root;
        // Issue #2730: scope full re-lower to the named define.
        {
            const auto defs = find_top_level_defines(flat, pool, pr.root);
            for (const auto& [n, id] : defs) {
                if (n == dep_name) {
                    flat.root = id;
                    break;
                }
            }
        }

        // Issue #2044: snapshot dirty masks BEFORE lower so the incremental
        // pass suite can skip clean blocks (preserve shape/linear/fold state).
        DefineDirtyMaskView define_mask;
        std::vector<std::vector<std::uint8_t>> block_dirty_snap;
        std::vector<std::vector<std::uint8_t>> inst_dirty_snap;
        if (auto vit = ir_cache_v2_.find(dep_name); vit != ir_cache_v2_.end()) {
            block_dirty_snap = vit->second.block_dirty_per_func_;
            inst_dirty_snap = vit->second.instruction_dirty_per_func_;
            if (!block_dirty_snap.empty()) {
                define_mask.block_dirty_per_func = &block_dirty_snap;
                if (!inst_dirty_snap.empty())
                    define_mask.instruction_dirty_per_func = &inst_dirty_snap;
            }
        }
        const DefineDirtyMaskView* mask_ptr =
            define_mask.block_dirty_per_func ? &define_mask : nullptr;

        auto cache_ptr = ir_cache_any_empty_() ? nullptr : &ir_cache_;
        auto cache_strings_ptr = ir_cache_strings_.empty() ? nullptr : &ir_cache_strings_;
        std::vector<std::string> cache_hits;
        // Issue #2286: scope the OwnershipEscapeSummary gate by
        // (Evaluator TypeChecker*, cache_epoch) so the lowering's
        // escape_blocks_move_elision_for_current lookup matches the key
        // the TypeChecker published under (post_mutation_invariant_check).
        // Without this, lookup would miss under multi-eval hosts and
        // either wrongly elide or wrongly block (#2274 / #2275 lineage).
        aura::compiler::TypeChecker* _esc_tc =
            static_cast<aura::compiler::TypeChecker*>(evaluator_.ensure_typechecker());
        const std::uint64_t _esc_gen =
            _esc_tc ? _esc_tc->cache_epoch() : evaluator_.current_cache_epoch();
        // Issue #2286: eval identity must match the key the TypeChecker
        // publishes under (publish_escape_move_elision_gate_for_key uses
        // the metrics pointer as eval identity — TypeChecker::metrics_
        // which is set to evaluator_.compiler_metrics()). Without this
        // match, the lookup would miss and the gate would silently no-op.
        aura::compiler::set_current_escape_key(evaluator_.compiler_metrics(), _esc_gen);
        // Issue #4341: sample BEFORE the lower — the store_define_v2 below
        // stamps the IR with this sampled epoch (#4338 semantics).
        const std::uint64_t ir_sample_epoch = aura::core::current_mutation_epoch();
        auto ir_mod = lower_to_ir_with_cache_tracked(
            flat, pool, arena_, cache_ptr, &cache_hits, &evaluator_.primitives(), nullptr,
            cache_strings_ptr, &dep_name, &type_registry_, value_cells_for_lowering());
        aura::compiler::clear_current_escape_key();

        // Issue #2044: full incremental dirty suite (CK/CF/TypeProp/Shape/
        // Escape + DCE) — replaces prior CK+CF-only cascade path.
        metrics_.cascade_incremental_pass_pipeline_total.fetch_add(1, std::memory_order_relaxed);
        const auto clean_skipped = run_incremental_dirty_pass_suite_(ir_mod, mask_ptr);
        if (clean_skipped > 0) {
            metrics_.cascade_incremental_pass_clean_blocks_skipped.fetch_add(
                clean_skipped, std::memory_order_relaxed);
            metrics_.irsoa_cache_miss_reduction.fetch_add(clean_skipped, std::memory_order_relaxed);
        }

        // Issue #2287: CastOp density budget check (after lower +
        // DeadCoercionPass). density = 10000 * castop_emitted / max(1, insts).
        // If density > budget_bp, bump castop_density_over_budget_total and
        // expose castop-annotation-hint=1 on the query surface. Non-blocking
        // Agent guidance (#2282 layered elision handles the actual elision).
        // Budget is env AURA_CASTOP_DENSITY_BUDGET_BP (default 1500 = 15%).
        {
            const auto emitted =
                metrics_.coercion_castop_emitted_total.load(std::memory_order_relaxed);
            const auto insts = metrics_.soa_instructions_visited.load(std::memory_order_relaxed);
            const auto dens = (emitted * 10000ULL) / std::max<std::uint64_t>(1ULL, insts);
            std::uint64_t budget = 1500ULL;
            if (const char* env =
                    ::aura::config::raw(::aura::config::Key::AURA_CASTOP_DENSITY_BUDGET_BP)) {
                char* end = nullptr;
                const unsigned long val = std::strtoull(env, &end, 10);
                if (end != env && val > 0)
                    budget = static_cast<std::uint64_t>(val);
            }
            metrics_.castop_density_budget_bp.store(budget, std::memory_order_relaxed);
            metrics_.last_castop_density_bp.store(dens, std::memory_order_relaxed);
            if (dens > budget) {
                metrics_.castop_density_over_budget_total.fetch_add(1, std::memory_order_relaxed);
            }

            // Issue #2319 / #2358 / #2459: CastOp density closed-loop.
            // Soft: hint only. HARD env or production_defaults → force-JIT
            // (#2358); consecutive unannotated over-budget scopes accumulate
            // streak and may MutateTypeGate-reject after threshold (#2459).
            // First over-budget fire still allows mutate (AC4). Under budget
            // resets streak (AC3). Soft default: no gate reject (AC1).
            (void)castop_density::apply_hard_policy(metrics_, dens, budget);
            (void)mutate_type_gate::is_hard(); // #2219 lineage retained
        }

        // Issue #2045: update ir_cache_v2_ (not only v1) so source_to_ir_map
        // is rebuilt against the new IR layout after cascade full re-lower.
        // store_define_v2 rebuilds the map + dual-emit SoA and runs the
        // consistency check; mirror to v1 for legacy readers.
        std::vector<aura::ir::IRFunction> bundle;
        std::vector<aura::ir::ClosureBridgeData> bridge_bundle;
        for (auto& func : ir_mod.functions) {
            if (func.id != ir_mod.entry_function_id) {
                if (func.id < ir_mod.closure_bridge.size())
                    bridge_bundle.push_back(ir_mod.closure_bridge[func.id]);
                else
                    bridge_bundle.emplace_back();
                bundle.push_back(std::move(func));
            }
        }
        store_define_v2(dep_name, *src_text, std::move(bundle), std::move(bridge_bundle),
                        ir_mod.string_pool, ir_sample_epoch);
        if (auto vit = ir_cache_v2_.find(dep_name); vit != ir_cache_v2_.end()) {
            ir_cache_[dep_name] = vit->second.irs;
            ir_cache_bridge_[dep_name] = vit->second.bridges;
            ir_cache_strings_[dep_name] =
                std::make_shared<const std::vector<std::string>>(vit->second.strings);
        }
        snapshot_ir_for_disk(dep_name);

        for (auto& called_name : cache_hits) {
            record_dependency(dep_name, called_name);
        }
        note_slot_edges_4681_(dep_name);

        (void)bind_function_define_via_ir(ir_mod, dep_name);
    }

    // Issue #638: propagate shape invalidation to dependents.
    for (auto& dep_name : dependents)
        invalidate_shape(dep_name);

    // Mark dependent modules dirty
    mark_module_dirty(name);
    for (auto& d : dependents)
        mark_module_dirty(d);

    // Issue #683: post re-lower linear ownership revalidate probe.
    run_linear_ownership_revalidate_after_invalidate(name);

    // Issue #2035: HotUpdateRegistry dirty notify + region-mask reemit
    // after hard invalidate cascade (root + dependents).
    notify_hot_update_after_cascade_(name, dependents);
}

// Issue #2110 / #2187: hybrid NodeId cascade after string-keyed BFS.
// Mirrors function-level edges (encode_fn_node) and block-level edges
// (encode_block_dep_node). Prefer NodeId BFS when mirror is populated:
// Issue #3045 / #3358: AST exhaustiveness cone-force lives in
// dirty::force_adt_exhaust_sites_into_cone (infer_flat_partial /
// evaluator_typecheck). #3358 expands the enclosing parent (cone of 1)
// on ReplaceType / constructor mutate. This IR cascade stays
// function/block scoped; match sites enter via encode_ast_dep_node
// marks from that helper.
//   1. cascade_mark_dirty from root fn node
//   2. Apply block-precise dirty for any marked block-dep nodes first
//   3. Fallback body-only for string dependents lacking block marks
// Nested lambdas without free-ref remain clean (#1505 authority).
// Lock order: may take dep_graph shared; mutate should already be held
// by mark_define_dirty / invalidate_function public entry.
// Determinism: string_dependents stay FIFO/sorted for re-lower order.
std::size_t
CompilerService::hybrid_node_cascade_(const std::string& root_name,
                                      const std::vector<std::string>& string_dependents) {
    using aura::compiler::dirty::cascade_mark_dirty;
    using aura::compiler::dirty::decode_block_dep_node;
    using aura::compiler::dirty::decode_fn_slot;
    using aura::compiler::dirty::DirtySet;
    using aura::compiler::dirty::encode_fn_node;
    using aura::compiler::dirty::is_block_dep_node;
    using aura::compiler::dirty::is_fn_node;
    using lock_order::Level;
    using lock_order::OrderedSharedLock;

    std::uint32_t root_slot = UINT32_MAX;
    aura::compiler::dirty::DepGraph graph_snap;
    {
        OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
        auto it = dep_name_to_slot_.find(root_name);
        if (it == dep_name_to_slot_.end()) {
            // No mirror yet (edges not recorded) — nothing to cascade.
            return 0;
        }
        root_slot = it->second;
        graph_snap = node_dep_graph_; // copy adj under lock
    }

    DirtySet set;
    // Prefer NodeId BFS when mirror has edges (#2187 AC2).
    const auto marked = cascade_mark_dirty(set, encode_fn_node(root_slot), graph_snap);
    metrics_.dep_graph_hybrid_cascade_hits.fetch_add(1, std::memory_order_relaxed);

    // Names that received a block-precise mark (skip full body-only).
    std::unordered_set<std::string> block_precise_names;

    // Issue #2187: apply block-precise dirty from block-dep nodes first.
    auto apply_block_precise = [&](std::uint32_t caller_slot, std::uint16_t func_idx,
                                   std::uint16_t block_idx) {
        std::string name;
        {
            OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
            if (caller_slot >= dep_slot_to_name_.size())
                return;
            name = dep_slot_to_name_[caller_slot];
        }
        if (name.empty() || name == root_name)
            return;
        auto cit = ir_cache_v2_.find(name);
        if (cit == ir_cache_v2_.end())
            return;
        auto& centry = cit->second;
        const std::size_t fi = static_cast<std::size_t>(func_idx);
        if (centry.block_dirty_per_func_.size() < centry.irs.size())
            centry.block_dirty_per_func_.resize(centry.irs.size());
        if (fi >= centry.block_dirty_per_func_.size()) {
            if (fi < centry.irs.size())
                centry.block_dirty_per_func_.resize(fi + 1);
            else
                return;
        }
        auto& fb = centry.block_dirty_per_func_[fi];
        if (fb.empty() && fi < centry.irs.size())
            fb.assign(centry.irs[fi].blocks.size(), std::uint8_t{0});
        if (block_idx < fb.size()) {
            fb[block_idx] = 1;
            centry.dirty = true;
            block_precise_names.insert(name);
            metrics_.dep_graph_node_cascade_block_hits.fetch_add(1, std::memory_order_relaxed);
            // Nested free-var targeting only (no full nested dirty).
            if (centry.irs.size() > 2) {
                for (std::size_t nfi = 2; nfi < centry.irs.size(); ++nfi)
                    (void)mark_nested_lambda_blocks_targeted(centry, nfi, root_name);
            }
            finish_cascade_soa_dirty_sync_(centry);
        }
    };

    for (const auto nid : set.dirty_nodes()) {
        if (!is_block_dep_node(nid))
            continue;
        const auto dec = decode_block_dep_node(nid);
        apply_block_precise(dec.caller_slot, dec.func_idx, dec.block_idx);
    }

    // Apply body-only dirty for string dependents without block-precise mark.
    // Prefer string_dependents list for determinism (#401 FIFO/sorted order).
    auto apply_body_only = [&](const std::string& dep_name) {
        if (block_precise_names.count(dep_name))
            return; // already precise — do not over-dirty body
        auto cit = ir_cache_v2_.find(dep_name);
        if (cit == ir_cache_v2_.end())
            return;
        auto& centry = cit->second;
        // Convention: legacy bundles mark the module entry __top__ at slot 0
        // and keep the body at irs[1]; the #4311 production cache_define
        // dropped the marker, so those bundles are [body, nested...] and the
        // body lives at irs[0]. Resolve by marker, never by size — the size
        // guess dirtied the nested slot on #4311 bundles, the relower then
        // restamped the wrong slot, and lookup served a stale body
        // (issue #4331).
        const bool top_marker = !centry.irs.empty() && centry.irs[0].name == "__top__";
        const std::size_t body_idx = (top_marker && centry.irs.size() >= 2) ? 1 : 0;
        if (body_idx >= centry.block_dirty_per_func_.size()) {
            if (centry.block_dirty_per_func_.size() < centry.irs.size())
                centry.block_dirty_per_func_.resize(centry.irs.size());
        }
        if (body_idx < centry.block_dirty_per_func_.size()) {
            centry.dirty = true;
            if (centry.block_dirty_per_func_[body_idx].empty() && body_idx < centry.irs.size()) {
                // Ensure body mask length matches block count.
                centry.block_dirty_per_func_[body_idx].assign(centry.irs[body_idx].blocks.size(),
                                                              1);
            } else {
                for (auto& b : centry.block_dirty_per_func_[body_idx])
                    b = 1;
            }
            // Nested lambdas: only free-var targeted (do not full-dirty).
            // Start after the body slot (issue #4331 slot rule above).
            for (std::size_t fi = body_idx + 1; fi < centry.irs.size(); ++fi)
                (void)mark_nested_lambda_blocks_targeted(centry, fi, root_name);
            finish_cascade_soa_dirty_sync_(centry);
        }
    };

    // Walk string dependents first (stable / known cascade set).
    for (const auto& d : string_dependents)
        apply_body_only(d);

    // Also any fn node marked by NodeId cascade not in string list.
    for (const auto nid : set.dirty_nodes()) {
        if (!is_fn_node(nid))
            continue;
        const auto slot = decode_fn_slot(nid);
        std::string name;
        {
            OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
            if (slot >= dep_slot_to_name_.size())
                continue;
            name = dep_slot_to_name_[slot];
        }
        if (name == root_name)
            continue;
        if (std::find(string_dependents.begin(), string_dependents.end(), name) !=
            string_dependents.end())
            continue;
        apply_body_only(name);
    }

    return marked;
}

std::size_t CompilerService::precompute_callee_cascade_for_partial(const std::string& name) {
    // Cleared on every entry so a prior caller's safe set cannot leak.
    embed_safe_callees_4436_.clear();
    using aura::compiler::kUnknownCalleeConeBlocks;
    using aura::compiler::dirty::cascade_mark_dirty;
    using aura::compiler::dirty::DirtySet;
    using aura::compiler::dirty::encode_fn_node;
    using lock_order::Level;
    using lock_order::OrderedSharedLock;

    if (!(aura::compiler::typed_audit::production_defaults_active() ||
          aura::compiler::typed_audit::get_strategy() ==
              aura::compiler::typed_audit::AuditStrategy::Full)) {
        g_partial_relower_callee_cascade_precompute_observe_total.fetch_add(
            1, std::memory_order_relaxed);
        return 0;
    }
    auto eit = ir_cache_v2_.find(name);
    // Issue #3760: empty map is unknown cone, not "no callees". Abort /
    // #3551 / #3324 clear the map; prepare_source_to_ir_map_for_partial_
    // may rebuild it later. Returning 0 here let the peel treat
    // callee_cone as skip and partial without this-sweep callee relower.
    // Soft already returned 0 above. Keep #3656 nonempty-map empty-calls.
    if (eit == ir_cache_v2_.end() || eit->second.source_to_ir_map.empty())
        return kUnknownCalleeConeBlocks;
    std::vector<std::string> callees;
    aura::compiler::dirty::DepGraph graph_snap;
    std::uint32_t self_slot = UINT32_MAX;
    {
        OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
        auto dit = dep_graph_.find(name);
        auto sit = dep_name_to_slot_.find(name);
        if (sit != dep_name_to_slot_.end())
            self_slot = sit->second;
        graph_snap = node_dep_graph_;
        // Issue #3656: map nonempty + string calls empty is a fake "no
        // callee" when the node graph still has encode_fn_node edges
        // (unslotted / lockless miss). Unknown cone — peel fail-closed
        // full. Do not return 0 (that used to skip the cone).
        if (dit == dep_graph_.end() || dit->second.calls.empty()) {
            if (self_slot != UINT32_MAX &&
                aura::compiler::dirty::node_dep_has_fn_edges_for_slot(graph_snap, self_slot))
                return kUnknownCalleeConeBlocks;
            return 0;
        }
        callees = dit->second.calls;
    }
    DirtySet set;
    // Issue #3584: return Σ dirty blocks (already-dirty only; #3656
    // does not count clean hub callees we just marked).
    std::size_t callee_dirty_blocks = 0;
    for (const auto& callee : callees) {
        if (callee == name)
            continue;
        auto cit = ir_cache_v2_.find(callee);
        if (cit != ir_cache_v2_.end()) {
            const bool already = cit->second.dirty || cit->second.dirty_block_count() > 0;
            if (already) {
                callee_dirty_blocks += cit->second.dirty_block_count();
            } else {
                // Issue #4436: a clean content-stored callee is marked so the
                // cone is scheduled. The mark does not rewrite irs. The full
                // arm may still embed that copy.
                if (cit->second.content_stored_this_epoch && !cit->second.abort_map_invalid)
                    embed_safe_callees_4436_.push_back(callee);
                cit->second.dirty = true;
                const auto n = cit->second.mark_body_only_dirty();
                if (n == 0)
                    cit->second.mark_all_blocks_dirty();
                finish_cascade_soa_dirty_sync_(cit->second);
            }
        }
        std::uint32_t slot = UINT32_MAX;
        {
            OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
            auto sit = dep_name_to_slot_.find(callee);
            if (sit != dep_name_to_slot_.end())
                slot = sit->second;
        }
        if (slot != UINT32_MAX)
            (void)cascade_mark_dirty(set, encode_fn_node(slot), graph_snap);
    }
    g_partial_relower_callee_cascade_precompute_total.fetch_add(1, std::memory_order_relaxed);
    return callee_dirty_blocks;
}

void CompilerService::mark_direct_hybrid_dependents_body_dirty_(const std::string& name) {
    // Issue #3345: production hybrid residual after facade early-return.
    // Soft owns full dep_graph BFS. Production stays AOT-authoritative
    // (no recursive cascade, no per-dependent epoch bump). Direct
    // called_by with an IR cache entry get body-only dirty so
    // interpreter/hybrid cannot exec unmarked stale IR. Empty IR cache
    // → no dep_graph lock (pure-AOT never-lowered).
    if (ir_cache_v2_.empty())
        return;
    std::vector<std::string> direct;
    {
        using aura::compiler::lock_order::Level;
        using aura::compiler::lock_order::OrderedSharedLock;
        OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
        auto dit = dep_graph_.find(name);
        if (dit == dep_graph_.end() || dit->second.called_by.empty())
            return;
        direct = dit->second.called_by;
    }
    for (const auto& dependent : direct) {
        if (dependent == name)
            continue;
        auto cit = ir_cache_v2_.find(dependent);
        if (cit == ir_cache_v2_.end())
            continue;
        cit->second.dirty = true;
        const auto n = cit->second.mark_body_only_dirty();
        if (n > 0) {
            finish_cascade_soa_dirty_sync_(cit->second);
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
            metrics_.dirty_propagation_block_marks.fetch_add(n, std::memory_order_relaxed);
        } else {
            cit->second.mark_all_blocks_dirty();
            finish_cascade_soa_dirty_sync_(cit->second);
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void CompilerService::mark_called_by_cone_body_dirty_(const std::string& name) {
    // Issue #3474: production transitive called_by IR dirty after facade.
    // Soft invalidate_function owns exclusive BFS teardown. This walk
    // only marks IR dirty under a shared lock so lookup_define_v2 cannot
    // clean-hit a transitive caller (h in f ← g ← h) before peel. Empty
    // IR cache → no dep_graph lock (pure-AOT never-lowered) unless
    // Issue #3514 peer fanout (production + multi-eval) still needs the
    // called_by names for peer JIT/IR stale marks.
    const bool peer_fanout =
        aura::compiler::typed_audit::production_defaults_active() && aura_aot_state_map_size() > 1;
    if (ir_cache_v2_.empty() && !peer_fanout)
        return;
    std::vector<std::string> dependents;
    {
        using aura::compiler::lock_order::Level;
        using aura::compiler::lock_order::OrderedSharedLock;
        OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
        std::deque<std::string> bfs;
        std::unordered_set<std::string> visited;
        bfs.push_back(name);
        visited.insert(name);
        while (!bfs.empty()) {
            auto current = bfs.front();
            bfs.pop_front();
            auto dit = dep_graph_.find(current);
            if (dit == dep_graph_.end())
                continue;
            for (const auto& caller : dit->second.called_by) {
                if (!visited.insert(caller).second)
                    continue;
                dependents.push_back(caller);
                bfs.push_back(caller);
            }
        }
    }
    // Issue #3514: peer JIT+IR stale for the mutated name and every
    // called_by caller (owner-scoped does not bump g_aot_table_epoch).
    // Idempotent with the facade's root-name mark. Empty local IR cache
    // still fans out so pure-AOT peers cannot clean-hit old caller native.
    if (peer_fanout) {
        aura_aot_mark_peer_jit_name_soft_stale(name.c_str());
        aura_aot_mark_peer_ir_name_soft_stale(name.c_str());
        for (const auto& dependent : dependents) {
            aura_aot_mark_peer_jit_name_soft_stale(dependent.c_str());
            aura_aot_mark_peer_ir_name_soft_stale(dependent.c_str());
        }
    }
    if (ir_cache_v2_.empty())
        return;
    for (const auto& dependent : dependents) {
        if (dependent == name)
            continue;
        auto cit = ir_cache_v2_.find(dependent);
        if (cit == ir_cache_v2_.end())
            continue;
        cit->second.dirty = true;
        const auto n = cit->second.mark_caller_body_dirty();
        finish_cascade_soa_dirty_sync_(cit->second);
        if (n > 0) {
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
            metrics_.dirty_propagation_block_marks.fetch_add(n, std::memory_order_relaxed);
        } else {
            cit->second.mark_all_blocks_dirty();
            finish_cascade_soa_dirty_sync_(cit->second);
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
}


void CompilerService::mark_node_dep_dependents_body_dirty_(const std::string& name) {
    // Issue #3823: Production mark-time body-dirty for node-dep
    // dependents of encode_fn_node(slot(name)). #3474 walks string
    // called_by only; Soft-erased / inject / lockless forks leave
    // node-only callers clean until #3761 peel. Reuse #3761 decode
    // walk under shared lock — no remirror, no generation bump, no
    // dep_graph erase. Soft / Off never call this (facade-success
    // path only); Soft inject remains observe-only.
    if (ir_cache_v2_.empty())
        return;
    std::vector<std::string> dependents;
    {
        using aura::compiler::dirty::decode_block_dep_node;
        using aura::compiler::dirty::decode_fn_slot;
        using aura::compiler::dirty::encode_fn_node;
        using aura::compiler::dirty::is_block_dep_node;
        using aura::compiler::dirty::is_fn_node;
        using aura::compiler::lock_order::Level;
        using aura::compiler::lock_order::OrderedSharedLock;
        OrderedSharedLock<std::shared_mutex> dep_read(dep_graph_mtx_, Level::DepGraph);
        const auto slot_it = dep_name_to_slot_.find(name);
        if (slot_it == dep_name_to_slot_.end())
            return;
        const auto* deps = node_dep_graph_.dependents(encode_fn_node(slot_it->second));
        if (!deps)
            return;
        std::unordered_set<std::string> seen;
        seen.insert(name);
        for (const auto n : *deps) {
            std::uint32_t slot = UINT32_MAX;
            if (is_fn_node(n))
                slot = decode_fn_slot(n);
            else if (is_block_dep_node(n))
                slot = decode_block_dep_node(n).caller_slot;
            else
                continue;
            if (slot >= dep_slot_to_name_.size())
                continue;
            const auto& nm = dep_slot_to_name_[slot];
            if (nm.empty() || !seen.insert(nm).second)
                continue;
            dependents.push_back(nm);
        }
    }
    for (const auto& dependent : dependents) {
        auto cit = ir_cache_v2_.find(dependent);
        if (cit == ir_cache_v2_.end())
            continue;
        cit->second.dirty = true;
        const auto n = cit->second.mark_caller_body_dirty();
        finish_cascade_soa_dirty_sync_(cit->second);
        if (n > 0) {
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
            metrics_.dirty_propagation_block_marks.fetch_add(n, std::memory_order_relaxed);
        } else {
            cit->second.mark_all_blocks_dirty();
            finish_cascade_soa_dirty_sync_(cit->second);
            metrics_.cascade_body_only_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void CompilerService::record_dependency(const std::string& caller, const std::string& callee) {
    // Issue #687: idempotent — skip if (caller, callee) is
    // already recorded. Without this, dep edges double
    // (32 vs 16 expected) when both
    // populate_dep_graph_from_workspace (lightweight AST
    // walker) AND populate_ir_cache_v2_from_workspace
    // (heavy via cache_define) fire on the same set-code
    // — both find the same Variable refs and call this
    // function. The walker uses a per-name `seen` set,
    // but cache_define's cache_hits vector does not,
    // leading to 2× edge counts.
    //
    // Issue #1376: the #687 find+push TOCTOU is only safe under
    // an exclusive lock. Concurrent populate / cache_define /
    // invalidate_function writers race on dep_graph_ without it.
    //
    // Issue #2032: reject insert if mutation_epoch advanced while
    // waiting for the lock (stale concurrent cascade window), or if
    // dep_graph_generation_ advanced (exclusive erase/rebuild).
    metrics_.dep_graph_record_total.fetch_add(1, std::memory_order_relaxed);
    const auto epoch_before = aura::core::current_mutation_epoch();
    const auto gen_before = dep_graph_generation_.load(std::memory_order_acquire);
    // Issue #1523: dep_graph is LAST — safe alone or under mutate.
    lock_order::OrderedUniqueLock<std::shared_mutex> write(dep_graph_mtx_,
                                                           lock_order::Level::DepGraph);
    sync_lock_order_metrics_();
    const auto epoch_after = aura::core::current_mutation_epoch();
    const auto gen_after = dep_graph_generation_.load(std::memory_order_acquire);
    if (epoch_before != epoch_after || gen_before != gen_after) {
        metrics_.dep_graph_edge_reject_stale_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3067: do not leave NodeId cascade permanently lagging
        // the string graph — queue (caller, callee) for deferred hybrid
        // drain at next relower / end of cascade window.
        // Issue #3135: acquire cascade_decision_mtx_ around the
        // emplace_back + store(1) pair to serialize against the
        // drain → impact_ub consult → partial/full decision window
        // in relower_dirty_defines_from_workspace. Lock order: this
        // mutex is held AFTER dep_graph_mtx_ + mutate_mtx_ (so it's
        // safe to acquire here without risk of inversion).
        std::scoped_lock<std::mutex> cascade_guard(cascade_decision_mtx_);
        deferred_hybrid_edges_.emplace_back(caller, callee);
        // Issue #3657: reject MUST arm so deferred_hybrid_pending_
        // upper_bound_ (armed==0 → 0) includes this edge on the
        // next impact_ub consult. Drain clears armed at cascade end.
        deferred_hybrid_armed_.store(1, std::memory_order_release);
        // Issue #3283: bump the queue generation so a concurrent
        // relower decision window can detect the re-arm after its
        // entry drain / size snapshot (fail-closed before partial).
        deferred_hybrid_gen_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto& caller_entry = dep_graph_[caller];
    if (std::find(caller_entry.calls.begin(), caller_entry.calls.end(), callee) !=
        caller_entry.calls.end()) {
        metrics_.dep_graph_record_dedup_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3067: string dedup must still restore a missing NodeId
        // fn mirror (graphs_consistent is fn-level). Do not remirror
        // the default body-block edge — that would hide #2187 counter
        // growth on explicit record_block_dependency.
        const auto caller_slot = ensure_dep_fn_slot_(caller);
        const auto callee_slot = ensure_dep_fn_slot_(callee);
        node_dep_graph_.add_edge(aura::compiler::dirty::encode_fn_node(callee_slot),
                                 aura::compiler::dirty::encode_fn_node(caller_slot));
        return;
    }
    caller_entry.calls.push_back(callee);
    dep_graph_[callee].called_by.push_back(caller);
    metrics_.dep_graph_record_inserted.fetch_add(1, std::memory_order_relaxed);
    // Issue #2110: mirror into NodeId DepGraph (callee → caller so
    // dirty propagates along called_by). Dedup handled by DepGraph::add_edge.
    // Issue #2187: also mirror a block-level edge to the caller's body
    // entry block (func_idx=1 when multi-fn convention, else 0; block 0).
    // Precise call-site block can be refined via record_block_dependency.
    {
        mirror_fn_dep_edge_unlocked_(caller, callee);
    }
    // Issue #2247: dual-write parity gate (chokepoint for all 4
    // gate points in issue body: store_define_v2 / invalidate_bridge /
    // free-var / finish_dirty_sync all flow through record_dependency).
    // AC1: graphs_consistent check after dual-write. AC2: Off mode
    // (default) is soft — rebuild optional, no force. AC3: happy
    // path zero extra cost when consistent.
    metrics_.dual_dep_graph_parity_check_total.fetch_add(1, std::memory_order_relaxed);
    aura::compiler::dirty::g_dual_dep_graph_parity_check_total_atomic().fetch_add(
        1, std::memory_order_relaxed);
    if (!aura::compiler::dirty::graphs_consistent(dep_graph_, node_dep_graph_, dep_name_to_slot_)) {
        metrics_.dual_dep_graph_parity_fail_total.fetch_add(1, std::memory_order_relaxed);
        aura::compiler::dirty::g_dual_dep_graph_parity_fail_total_atomic().fetch_add(
            1, std::memory_order_relaxed);
        // AC2: Off mode is soft — rebuild + no force.
        aura::compiler::dirty::rebuild_node_dep_graph_from_string(node_dep_graph_, dep_graph_,
                                                                  dep_name_to_slot_);
        // Issue #3165: Strict mode (production) must fail-closed force
        // dirty of ALL callers in the graph (not just called_by of the
        // current callee) so a concurrent partial peel that already
        // decided based on pre-rebuild impact_ub is forced full. The
        // residual was: parity fail can be observed on a *subset* of
        // edges, and the previous code only walked called_by of the
        // specific callee just added — callers of OTHER affected
        // edges would still peel partial and miss the rebuilt edge.
        // Walk all callers across dep_graph_ (set dedupes) under the
        // same dep_graph_mtx_ exclusive window as the rebuild.
        // Issue #3187: production fail-closed default — the Strict
        // gate now fires under production_defaults_active() (or
        // AuditStrategy::Full) too, not just the explicit Strict
        // toggle. Closes the residual dual-graph fork window under
        // lockless batch / cross-fiber record_dependency.
        if (aura::compiler::dirty::dual_dep_graph_strict_or_production()) {
            std::unordered_set<std::string, aura::core::TransparentStringHash, std::equal_to<>>
                affected;
            for (const auto& [callee_name, callee_entry] : dep_graph_) {
                (void)callee_name;
                for (const auto& caller_name : callee_entry.called_by) {
                    affected.insert(caller_name);
                }
            }
            for (const auto& caller_name : affected) {
                auto cit2 = ir_cache_v2_.find(caller_name);
                if (cit2 != ir_cache_v2_.end()) {
                    cit2->second.dirty = true;
                    cit2->second.mark_all_blocks_dirty();
                    finish_cascade_soa_dirty_sync_(cit2->second);
                }
            }
        }
    }
}

void CompilerService::force_ir_cache_dirty_after_abort() {
    IrCacheGate ir_gate(ir_cache_gate_); // #4717 shared IR/closure cache
    // Issue #3069 / #3117: publish the fence before the walk. When
    // begin_abort_ir_cache_force_fence already ran (restore window),
    // do not bump generation a second time.
    if (abort_force_in_progress_.load(std::memory_order_acquire) == 0)
        begin_abort_ir_cache_force_fence();
    // Issue #4256: bump dep_graph_generation_ under exclusive
    // dep_graph_mtx_ so concurrent record_dependency mid-abort
    // stale-rejects into deferred_hybrid_edges_ (abort does not
    // bump mutation epoch — #4084). Lock order: DepGraph last
    // (safe under mutate if held). Soft/Off: gen bump is abort-
    // path only; IR observe-only contract unchanged.
    {
        lock_order::OrderedUniqueLock<std::shared_mutex> dep_write(dep_graph_mtx_,
                                                                   lock_order::Level::DepGraph);
        dep_graph_generation_.fetch_add(1, std::memory_order_release);
        metrics_.dep_graph_generation_total.fetch_add(1, std::memory_order_relaxed);
        // Arm deferred so a mid-abort reject after this bump is
        // visible to the next peel impact_ub / force-full path.
        std::scoped_lock<std::mutex> cascade_guard(cascade_decision_mtx_);
        deferred_hybrid_armed_.store(1, std::memory_order_release);
        deferred_hybrid_gen_.fetch_add(1, std::memory_order_relaxed);
    }
    const auto gen = abort_force_generation_.load(std::memory_order_acquire);
    if (abort_force_hold_.load(std::memory_order_acquire) != 0) {
        while (abort_force_hold_.load(std::memory_order_acquire) != 0)
            std::this_thread::yield();
    }
    std::size_t forced = 0;
    for (auto& [name, entry] : ir_cache_v2_) {
        entry.dirty = true;
        entry.mark_all_blocks_dirty();
        // Zero stamps → should_relower forced true on every domain
        // (mutation/bridge/defuse/soa) regardless of live counters.
        entry.stamp_version(0, 0, 0, 0);
        // Ack this abort gen last so a lookup that sees seen==gen
        // also sees dirty + zero stamps (in_progress covers mid-loop).
        entry.version_stamp_.abort_force_generation = gen;
        // finish_cascade_soa_dirty_sync_ handles empty/absent SoA
        // (force_soa_instruction_dirty_sync is a no-op on empty module).
        finish_cascade_soa_dirty_sync_(entry);
        // Issue #3117: clear — do not rebuild from pre-abort IR.
        // Issue #3324: lookup_define_v2 / relower refuse clean-hit
        // or partial peel while abort_map_invalid (pre-abort identity).
        // ensure_source_to_ir_map_ refuses to refill until store.
        entry.source_to_ir_map.clear();
        entry.abort_map_invalid = true;
        // Issue #3481: abort zeros stamps + invalidates the map; content
        // is untrusted until the next store. Do not restamp-on-AOT.
        entry.content_stored_this_epoch = false;
        // Issue #3551: drop pre-abort irs (abort_define_set = cache keys).
        clear_cache_v2_for_define(name);
        ++forced;
    }
    if (forced > 0)
        metrics_.abort_ir_cache_force_dirty_total.fetch_add(static_cast<std::uint64_t>(forced),
                                                            std::memory_order_relaxed);
    // Issue #3852: production abort IR fence also invalidates AOT so
    // aura_aot_probe_fn_ptr cannot return mid-mutate / pre-abort native
    // while lookup_define_v2 correctly needs-relower. Soft / Off: AOT
    // untouched (IR clear observe-only; Soft not scored). Reuse the
    // process-wide recovery SSOT (force-bump + table epoch) already
    // used by reload fall_back — do not invent a second AOT table or
    // gate probe on abort_force_generation.
    if (aura::compiler::typed_audit::production_defaults_active() ||
        aura::compiler::typed_audit::get_strategy() ==
            aura::compiler::typed_audit::AuditStrategy::Full) {
        aura_aot_note_cross_eval_epoch_force_bump();
        aura_aot_bump_func_table_epoch();
        // Issue #4084: abort does not bump the mutation epoch, so
        // try_jit_execute still cache-hits. The epoch prologue then
        // returns fixnum 0 and eval published that as success.
        // Same jit_cache_mtx_ window as invalidate_function: erase
        // the define and name# rows and invalidate native so the
        // next eval misses and the interpreter runs restored IR.
        // Soft/Off stays outside this gate (AOT bump contract).
        {
            std::unique_lock cache_write(jit_cache_mtx_);
            std::uint64_t n_inv = 0;
            for (const auto& [name, entry] : ir_cache_v2_) {
                (void)entry;
                const std::string prefix = name + "#";
                for (auto it = jit_cache_.begin(); it != jit_cache_.end();) {
                    if (it->first == name || it->first.rfind(prefix, 0) == 0) {
                        it = jit_cache_.erase(it);
                        metrics_.jit_cache_evictions.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        ++it;
                    }
                }
                jit_.invalidate(name.c_str());
                jit_.invalidate_prefix(name.c_str());
                ++n_inv;
            }
            if (n_inv != 0)
                metrics_.jit_hotswap_invalidate_total.fetch_add(n_inv, std::memory_order_relaxed);
        }
        for (const auto& [name, entry] : ir_cache_v2_) {
            (void)entry;
            aura_drop_jit_fn_native_for_define(name.c_str());
        }
    }
    // Issue #4513: cache_define's LambdaBodyWalker treats ir_cache_
    // hits as resolvable and lower_to_ir_with_cache_tracked copies that
    // v1 bundle into the next define, so the pre-abort callee bytes
    // would be republished after the v2 freshness refuse. Production /
    // Full also drops the walked names' v1 / bridge / strings rows so
    // the aborted bytes are gone. Soft / Off keeps the observe-only IR
    // contract (#3551) — the consults refuse the copy instead.
    if (forced > 0 && (aura::compiler::typed_audit::production_defaults_active() ||
                       aura::compiler::typed_audit::get_strategy() ==
                           aura::compiler::typed_audit::AuditStrategy::Full)) {
        for (const auto& [name4513, entry4513] : ir_cache_v2_) {
            (void)entry4513;
            ir_cache_.erase(name4513);
            lazy_ir_cache_.erase(name4513);
            ir_cache_bridge_.erase(name4513);
            ir_cache_strings_.erase(name4513);
        }
    }

    abort_force_in_progress_.store(0, std::memory_order_release);
    aura::util::thread_fence(std::memory_order_release);
}

} // namespace aura::compiler
