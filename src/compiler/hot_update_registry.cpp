// hot_update_registry.cpp — Issue #1956 / #2014 / #2114
// Process-wide HotUpdateRegistry singleton.

#include "core/runtime_config.hh"
#include "compiler/hot_update_registry.hh"

#include "compiler/aot_reload_consistency_proof.h" // Issue #2845: fail-proof stamp on force-JIT
#include "compiler/aot_host_abi.h"
#include "compiler/aura_jit_bridge.h"
#include "compiler/lock_order_audit.h"      // Issue #2316: lock-order audit wire
#include "compiler/observability_metrics.h" // CompilerMetrics for #2604 auto-drain bumps
#include "compiler/runtime_shared.h"        // storm C ABI register
#include "compiler/typed_mutation_audit.h"  // #3101 should_hard_reject_soft_sibling

#include <chrono>
#include <cstdio> // storm slot overflow diagnostic message
#include <print>
#include <cstdlib> // Issue #2236: std::getenv for AURA_STORM_ISOLATION resolver
#include <cstring> // Issue #2236: std::strcmp for resolver
#include <utility>

// C-linkage boundary probes (strong in evaluator_fiber_mutation; weak stubs).
extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
extern "C" int aura_evaluator_mutation_boundary_held();
// Issue #2928: residual remount tick (production in aura_jit_runtime.cpp).
extern "C" std::uint64_t aura_residual_remount_budget_default() noexcept;
// Issue #2978: reemit-success sync covered-named remount.
extern "C" void aura_sync_remount_covered_named_live_closures(std::uint64_t mask,
                                                              std::uint64_t cap);
extern "C" void aura_note_reemit_success_sync_covered_budget_skip() noexcept;
extern "C" std::uint64_t aura_reemit_success_sync_covered_cap_default() noexcept;
extern "C" void aura_residual_live_closure_remount_tick(std::uint64_t budget);
extern "C" int aura_residual_remount_tick_coalesce(std::uint64_t budget);
extern "C" void aura_residual_remount_quiet_nudge() noexcept;
extern "C" int aura_residual_remount_quiet_nudge_pending() noexcept;
// Issue #2950: pure-anon bg remount drain (never steal-complete #2715).
extern "C" void aura_pure_anon_bg_remount_drain(std::uint64_t max_n) noexcept;
extern "C" std::uint64_t aura_pure_anon_bg_pending() noexcept;
extern "C" std::uint64_t aura_sync_remount_pure_anon_budget_base() noexcept;
// Issue #2949: production_defaults_active probe (strong in
// typed_mutation_audit_hooks; weak no-op in fiber.cpp).
extern "C" int aura_production_defaults_active_probe() noexcept;
// Issue #2902 / #3101: defined in ir_cache_pure.ixx so this non-module
// TU (also compiled into test_concurrent) does not import that module.
extern "C" void aura_clear_partial_relower_threshold_force(void);
// HotUpdateRegistry bridge hooks (defined in aura_jit_bridge.cpp).
// Forward-declared here so hard_invalidate_via_facade (L150–151) can
// bump bridge_epoch + defuse_version without an include cycle. Per
// #3166 ci-build-fix: same pattern as #3162 sticky_fail move — declarations
// must be visible at the call site.
extern "C" void aura_hot_update_bump_bridge_epoch(void) noexcept;
extern "C" void aura_hot_update_bump_defuse_version(void) noexcept;

namespace aura::compiler {

namespace {

    std::uint64_t steady_ms_now() noexcept {
        using namespace std::chrono;
        return static_cast<std::uint64_t>(
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    }

    // Issue #2114: TLS soft reemit boundary depth (per-thread reemit call).
    thread_local int g_soft_reemit_boundary_depth = 0;

} // namespace

HotUpdateRegistry& HotUpdateRegistry::instance() noexcept {
    static HotUpdateRegistry reg;
    return reg;
}

void HotUpdateRegistry::on_reemit_provider_set(bool wired) noexcept {
    reemit_wired_.store(wired, std::memory_order_relaxed);
    register_calls_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_define_dirty_provider_set(bool wired) noexcept {
    define_dirty_wired_.store(wired, std::memory_order_relaxed);
    register_calls_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_aot_emit_provider_set(bool wired) noexcept {
    aot_emit_wired_.store(wired, std::memory_order_relaxed);
    register_calls_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_emit_region_mask_set(std::uint64_t mask) noexcept {
    emit_region_mask_.store(mask, std::memory_order_relaxed);
    register_calls_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_stable_func_id_preserve(bool preserved) noexcept {
    if (preserved)
        stable_id_preserve_.fetch_add(1, std::memory_order_relaxed);
    else
        stable_id_assign_.fetch_add(1, std::memory_order_relaxed);
}

// Issue #3059: sole production reemit entry. Does not re-apply storm /
// Defer / SoftEnter / owner gates (those stay inside the C ABI so
// existing handshake tests stay identical). On n>0, coverage is the
// same stamp the pipeline uses so cascade / BoundaryExit cannot
// restamp IR while leaving last_success / only_covered stale.
std::uint64_t HotUpdateRegistry::decide_and_reemit(std::uint64_t defuse_version,
                                                   ReemitReason reason) noexcept {
    // Issue #3221: remember why we entered so cascade dirty is not
    // indistinguishable from ResidualForceHeal auto-heal.
    last_reemit_reason_.store(static_cast<std::uint8_t>(reason), std::memory_order_relaxed);
    // Always call the low-level C ABI (storm / Defer / SoftEnter / owner /
    // provider-not-wired already no-op there). Extra work only on n>0
    // when force-JIT bits are live and last_success was not stamped.
    const auto n = aura_reemit_aot_for_dirty(defuse_version);
    // Issue #4306: n is the candidate count when no host emit installed a
    // ScalarFn (skeleton / default-LLVM miss returns to_re_emit). Heal
    // coverage is an install. g_last_reemit_success_count is that count.
    // Public return stays n.
    const auto installed = aura_reemit_success_count();
    if (n > 0 && installed > 0) {
        const auto demoted = force_jit_regions_mask_.load(std::memory_order_relaxed);
        if (demoted != 0) {
            // Pipeline body already called on_reemit_pipeline_call.
            // If last_success is still 0, publish the same coverage
            // the pipeline would have (override or full demoted mask).
            // Issue #3413: skip the fallback `covered = demoted` stamp.
            // Issue #3445: never stamp `candidates & emit_region_mask_`
            // (count is not a mask) and never the full demoted mask.
            // Issue #3745 / #3885 / #4023: heal-path n>0 ORs covered
            // demoted bits (emit ∩ demoted). Cascade dirty still must
            // not (#3682). Pipeline usually stamped first; this belt
            // ORs a later heal face when last_success is already
            // non-zero (partial heal still leaves residual).
            maybe_stamp_heal_reason_last_success(demoted);
        }
    }
    return n;
}

// Issue #3112: production-only facade for hard invalidate. Sole entry
// under production_defaults_active() for service.ixx mark_define_dirty +
// invalidate_function (and audit-clean call sites elsewhere). Routes
// through decide_and_reemit so the centralized AotReloadConsistencyProof
// fail-stamp + owner-scope filtering + region mask are always taken
// under production multi-eval. Soft / Off: caller should use the
// lightweight direct path (zero cost). Returns true if the facade was
// taken (production + reemit routed through decide_and_reemit).
bool HotUpdateRegistry::hard_invalidate_via_facade(const char* name, ReemitReason reason) noexcept {
    if (aura_production_defaults_active_probe() == 0) {
        // Soft / Off / non-production: caller should use the direct path.
        // Returning false lets the caller fall through to the legacy
        // dirty / dual-epoch / dep-graph teardown body (zero-cost contract
        // preserved per #3012 / #3043).
        return false;
    }
    // Issue #3129: facade must own the *full* invalidate / soft-dirty
    // contract under production — not just AOT table epoch + reemit.
    // The #3129 fix added aura_aot_bump_func_table_epoch +
    // aura_aot_note_cross_eval_hard_owner_scoped. Issue #3150 extends
    // this to advance the joint epoch domains (bridge_epoch +
    // defuse_version + AOT table epoch) under the same release/acq-rel
    // discipline as atomic_bump_epochs_and_stamp_bridge so the dual-
    // fresh check (aura_is_jit_closure_fresh) and mangle _vN cannot
    // observe a half-updated world. Then publish the mutated define
    // into the dirty set so aura_reemit_aot_for_dirty sees a non-empty
    // candidate set for that define. decide_and_reemit then handles
    // the C-ABI reemit + region-mask coverage. Soft / Off path above
    // is unchanged (zero extra work; returns false).
    //
    // Order matches atomic_bump_epochs_and_stamp_bridge:
    // bridge_epoch (release) → defuse_version (acq-rel) → aot table
    // epoch (release). Each bumper is independent under the same
    // mutate_mtx_ discipline the caller holds in
    // CompilerService::invalidate_function / mark_define_dirty.
    // Issue #3605: predict the table bumper's scope BEFORE the joint C
    // bump. Production multi-eval owner-scoped (#2951 default) must NOT
    // advance the process C-bridge / defuse clocks — aura_is_jit_closure_
    // fresh samples both, and a process bump makes every live closure on
    // every eval fail dual-fresh: fail-closed, but it defeats the
    // owner-scope isolation #2841 named and contradicts the #3300
    // contract ("bridge_epoch not advanced") the peer name tables rely
    // on. Single-eval / force / env-opt-out keep the #3150 joint process
    // bump. Fail-safe: a prediction mismatch still force-stales peers
    // through the table domain (global bump) — same fail-closed posture.
    const bool c_clocks_owner_skipped = aura_aot_bump_will_be_owner_scoped() != 0;
    if (c_clocks_owner_skipped) {
        // Arm hard-owner-scoped attribution BEFORE the bump so the
        // bumper's owner branch skips the #3070 all-slot peer mark
        // (name-level bits #3300/#3351 + owner slot clear #3377 carry
        // the signal without staling unrelated peers' AOT slots).
        aura_aot_note_cross_eval_hard_owner_scoped();
    } else {
        aura_hot_update_bump_bridge_epoch();
        aura_hot_update_bump_defuse_version();
    }
    const std::uint64_t epoch_before = aura_aot_func_table_epoch();
    aura_aot_bump_func_table_epoch();
    // Issue #3300 / #3351: owner-scoped hard success does not advance
    // g_aot_table_epoch (preserve #2841/#2951) — peers' dual-fresh stays
    // green, so arm the name-level peer JIT + IR-cache soft-stale bits.
    // Global-bump (force) paths skip here: peers are already epoch
    // force-staled. mark itself no-ops unless multi-eval live > 1
    // (Soft/Off zero-cost).
    if (aura_aot_func_table_epoch() == epoch_before && aura_aot_state_map_size() > 1) {
        aura_aot_mark_peer_jit_name_soft_stale(name);
        // Issue #3977: name table now holds F. Later batch_deopt_for(F)
        // must not bump process deopt_pending_count (unnamed peer
        // availability). AuraJIT::batch_deopt_for early-returns when
        // last bump is owner-scoped and this name is already stale.
        // Issue #3351: same owner-scoped fanout for peer IR-cache. Do not
        // bump g_aot_table_epoch. Mark no-ops unless multi-eval live > 1.
        aura_aot_mark_peer_ir_name_soft_stale(name);
        // Issue #3750: name-precise peer AOT slot stale so probe_fn_ptr
        // refuses F without #3070 all-slot fanout. Owner skipped.
        {
            void* owner = aura_aot_get_reemit_owner_eval();
            if (!owner)
                owner = aura_aot_get_register_owner_eval();
            aura_aot_soft_stale_peer_slots_for_name(name, owner);
        }
    }
    // Issue #3377: owner-scoped hard invalidate must physically clear the
    // owner AOT slot for the mutated define. The owner-scoped branch of
    // aura_aot_bump_func_table_epoch does NOT advance g_aot_table_epoch
    // (preserve #2841/#2951), so aot_invalidate_all_stale_slots_for_eval
    // skips every owner slot with table_generation == cur_epoch and the
    // invalidate count stays 0. Without this call, pre-mutate native can
    // ride the same table epoch on the owner eval and dual-fresh / AOT
    // probes return the stale fn_ptr. Fix: for the mutated define's
    // stable func_id, zero fn_ptr + set soft_stale=1 on the OWNER slot
    // (do not touch foreign / unowned slots) in the same mutate_mtx_
    // window as the facade. Gated on the same condition as the peer
    // JIT-name soft-stale above (epoch didn't move AND multi-eval live
    // > 1). Reuses existing slot-invalidate counters + new
    // g_aot_owner_scoped_slot_invalidate_total so Agent dashboards
    // can distinguish the physical clear from the generation-behind path.
    if (aura_aot_func_table_epoch() == epoch_before && aura_aot_state_map_size() > 1) {
        int preserved = 0;
        const std::uint32_t fid = aura_get_or_preserve_stable_func_id(name, &preserved);
        if (fid != 0) {
            void* owner = aura_aot_get_reemit_owner_eval();
            if (!owner)
                owner = aura_aot_get_register_owner_eval();
            if (owner)
                aura_aot_invalidate_owner_slot_for_func_id(static_cast<std::int64_t>(fid), owner);
        }
    }
    // Issue #3150: publish the mutated define into the dirty set that
    // aura_reemit_aot_for_dirty reads. Without this, production-path
    // reemit could observe an empty candidate set / mismatched dual-
    // fresh domains even though bridge_epoch / defuse_version / AOT
    // table epoch all advanced — closing the mutate → dirty → reemit
    // closed loop under production (#3150 AC2). Soft / Off unchanged
    // (returns false before reaching this).
    notify_dirty_define(name);
    // Issue #3751: notify_dirty_define is listener fan-out only.
    // Production reemit pops the dirty ring; feed it before
    // decide_and_reemit so store/facade are not n==0. Soft never
    // reaches this (facade returns false). Region 0 = no preference
    // (1ULL<<1 is Evolution *index* 2 and would skip the candidate).
    if (aura_production_defaults_active_probe() != 0)
        aura_production_dirty_ring_push(name, 0, 0);
    // decide_and_reemit is the canonical production reemit entry; it
    // forwards to aura_reemit_aot_for_dirty (the low-level C ABI which
    // owns storm / Defer / SoftEnter / owner / provider-not-wired gates)
    // and stamps last_reemit_success_region_mask for only_covered
    // re-promote (#2895). The decide_and_reemit body never re-emits
    // when force-JIT bits are idle (early-exit at the ABI level).
    // Issue #3481: this call may emit against pre-mutate cache irs.
    // IR cache is NOT restamped here; mark_body_only_dirty +
    // content_stored_this_epoch=false keep lookup_define_v2==1 until
    // store_define_v2 / true per-fn. last_reemit_success_region_mask
    // stays coverage-only (#3445) — not content promotion.
    // Issue #3513: arm the native-untrusted latch BEFORE decide_and_reemit
    // so coverage stamp cannot re-promote / remount / would_allow_native
    // / clear peer stale against pre-store irs. store_define_v2 clears it.
    // Stamp would_allow_native=false here so ABI early-exits (no candidate
    // fn / Defer / storm) cannot leave a green proof from a prior store.
    note_ir_content_untrusted_for_native();
    {
        AotReloadConsistencyProof p = load_aot_reload_consistency_proof_snapshot();
        p.would_allow_native = false;
        p.schema = kAotReloadConsistencyProofIssue;
        stamp_aot_reload_consistency_proof(p);
    }
    decide_and_reemit(aura_get_aot_defuse_version(), reason);
    // Issue #3219: C-ABI joint (bridge/defuse/table) lives here.
    // Evaluator/core dual-write is CompilerService::
    // stamp_eval_core_joint_after_production_facade_ after this
    // returns true (same mutate_mtx_). Soft never reaches it.
    return true;
}

void HotUpdateRegistry::on_reemit_pipeline_call(std::uint64_t candidates,
                                                std::uint64_t successes) noexcept {
    reemit_pipeline_calls_.fetch_add(1, std::memory_order_relaxed);
    reemit_candidates_.fetch_add(candidates, std::memory_order_relaxed);
    reemit_success_.fetch_add(successes, std::memory_order_relaxed);
    // Issue #2502 / #2895: feed clean reemit successes into the re-promote
    // window (zero-cost when force_jit_regions_mask_ is already 0). Stamp
    // last success coverage before the window check so partial re-promote
    // sees the bits this clean success covered.
    if (successes > 0) {
        const auto demoted = force_jit_regions_mask_.load(std::memory_order_relaxed);
        if (demoted != 0) {
            // Issue #3445: last_reemit_success is a reason-group bitmap
            // (bits 0–4 via aot_reload_fail_to_force_jit_mask). Pipeline
            // `candidates` is a COUNT of names that passed the AOT region
            // filter — not a reason mask. Do not stamp
            // `covered = candidates & emit_region_mask_` (count ∩ emit
            // can set low reason bits by accident, e.g. 3 & mask) and
            // do not fall back to the full demoted mask (same over-cover
            // #3413 named). Relower hashed-name bits stay on the define
            // side set (#3136 / #3229), not this reason word.
            // Issue #3466: Agent override stays sticky opt-in and wins
            // when set. Issue #3682: idle override + Cascade dirty n>0
            // stamps NOTHING — last_force_jit_reason_ is not "this emit
            // healed that reason". Issue #3745 / #3885 / #4023: heal-path
            // reemit ORs covered demoted bits (emit ∩ demoted).
            // Multi-reason + partial heal leaves residual. Agent
            // note_reemit_success_coverage still wins. Count ∩ emit
            // and the full demoted mask stay forbidden (#3445/#3413).
            const auto covered = reemit_success_coverage_override_.load(std::memory_order_relaxed);
            if (covered != 0) {
                last_reemit_success_region_mask_.store(covered, std::memory_order_relaxed);
                stamp_eval_last_success(force_owner_tls(), covered);
            } else {
                maybe_stamp_heal_reason_last_success(demoted);
            }
        }
        // Issue #3513: coverage stamp stays (#3445). Do not re-promote or
        // remount-as-healed while the facade emit still sees pre-store irs.
        // Soft / latch idle: existing path (one acquire).
        if (!ir_content_untrusted_for_native()) {
            maybe_force_jit_repromote_on_clean_success();
            // Issue #2978 / #3812: production + non-zero coverage → sync
            // remount named closures in the just-covered region bits
            // (budget-exempt vs residual outside storm). Soft / mask idle /
            // cap=0 → zero extra work. Runs after coverage stamp so
            // last_success is visible.
            // Issue #3812: Soft Global/Both storm gate is the missing
            // conjunct with cap. Critical-bypass reemit (#2132/#3636) does
            // not waive remount by default (opt-in allow policy); default
            // deny matches residual budget_skip so ok/fail cannot amplify.
            // Shape-only (storm==Shape) pass-through unchanged (#2172).
            if (aura_production_defaults_active_probe() != 0) {
                const auto cov = last_reemit_success_region_mask_.load(std::memory_order_relaxed);
                if (cov != 0) {
                    const auto cap = aura_reemit_success_sync_covered_cap_default();
                    if (cap > 0) {
                        const auto storm = static_cast<std::uint8_t>(current_storm_level());
                        constexpr auto kGlobal = static_cast<std::uint8_t>(StormLevel::Global);
                        const bool soft_global = (storm & kGlobal) != 0;
                        if (soft_global && !allow_critical_bypass_sync_covered_remount()) {
                            // Default deny under Soft Global/Both — same
                            // residual face; count budget_skip without a
                            // named FIFO walk.
                            aura_note_reemit_success_sync_covered_budget_skip();
                        } else {
                            aura_sync_remount_covered_named_live_closures(cov, cap);
                        }
                    }
                }
            }
            // Issue #3812: one-shot critical-bypass arm — clear on every
            // clean success so Soft Global attribution cannot leak.
            clear_critical_bypass_remount_armed();
        }
    } else if (force_jit_regions_mask_.load(std::memory_order_relaxed) != 0)
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    // Issue #2855: amortized force-drain check. Invoked from
    // on_reemit_pipeline_call (NOT steal-complete path — #2715 regression
    // guard). Soft zero-cost when force_deadline == 0 or pending is
    // empty (should_force_drain_deferred_remit short-circuits). When
    // production + pending + age >= force_deadline + depth==0 →
    // single force-drain body runs. CAS re-entry guard prevents
    // concurrent force-drain; BoundaryExit concurrent drain bumps
    // double-prevented via drain_pending_recovery (above).
    (void)force_drain_deferred_reemit();
    // Issue #2601: lazy retry hook. Zero-cost when force_jit_regions_mask_ == 0
    // (idle path) — the decide_exhausted_min_dirty_retry() short-circuits.
    // The bridge owns the actual reemit drive (counter bumps + reemit call).
    if (force_jit_regions_mask_.load(std::memory_order_relaxed) != 0)
        aura_hot_update_maybe_retry_exhausted_min_dirty();
    // Issue #2639: storm-clear edge detection. Detects non-None → None
    // storm level transition with pending state (deferred/force-JIT/
    // region mask) and fires a health pass. Amortized — only does
    // work on the transition edge. Soft zero-cost on quiet path.
    maybe_storm_clear_health_pass();
    // Issue #2928: residual live-closure remount on quiet pipeline
    // (no reemit candidates). Closes residual MustDeopt without waiting
    // for the next reemit-success walk (#2602/#2691/#2850). Soft /
    // budget=0 → one relaxed load then return. Hard storm / throttle
    // skip inside the tick (budget_skip). Never on candidates>0 success
    // path — avoids double-remount with the reemit-success sync walk.
    // Issue #3886: coalesce with BoundaryExit so one quiet exit does
    // not walk residual remount twice.
    // Issue #4025: quiet-window nudge also forces one residual tick after
    // heal cleared define-active (even on candidates>0 success path).
    // Soft Global / throttle still budget_skip inside the tick; MustDeopt
    // / dual-fresh leave-native hold until a quiet walk succeeds.
    if (candidates == 0 || aura_residual_remount_quiet_nudge_pending() != 0) {
        const auto b = aura_residual_remount_budget_default();
        if (b > 0)
            (void)aura_residual_remount_tick_coalesce(b);
    }
    // Issue #2950: pure-anon background remount drain (amortized).
    // Empty queue → single relaxed load. Never steal-complete (#2715).
    // Drain after residual tick so reemit-success enqueue in this call
    // can also be drained on quiet follow-up pipeline ticks.
    if (aura_pure_anon_bg_pending() > 0) {
        const auto max_n = aura_sync_remount_pure_anon_budget_base();
        if (max_n > 0)
            aura_pure_anon_bg_remount_drain(max_n);
    }
}

// Issue #2639: storm-clear edge detection (lazy hook). On the
// non-None → None storm level transition, check for pending state
// (deferred reemit / force-JIT region mask / last dirty region
// mask) and fire a health pass. The health pass drives the existing
// #2604 auto-drain / #2601 exhausted-min-dirty retry machinery —
// the bridge owns the actual reemit body. Re-entry mid-pass bumps
// skipped_reentered_storm (deferred not silently dropped).
//   AC1: non-None → None + pending → health pass fires
//   AC2: quiet path (storm already None, no pending) → zero extra work
//   AC3: storm re-enters mid-pass → skip + bump skipped_reentered
//   AC4: #2604 / #2601 / #2502 surfaces still work (additive)
//   AC5: counters additive; query surface on reload-recovery-state
void HotUpdateRegistry::maybe_storm_clear_health_pass() noexcept {
    const auto now = current_storm_level();
    const auto prev = prev_storm_level_.load(std::memory_order_acquire);
    prev_storm_level_.store(now, std::memory_order_release);

    // AC1: edge detection — non-None → None transition
    if (prev == StormLevel::None || now != StormLevel::None)
        return; // No transition (quiet path AC2 — zero extra work)

    // AC2: quiet path — no pending state
    if (!has_deferred_reemit() && force_jit_regions_mask_.load(std::memory_order_relaxed) == 0 &&
        last_region_mask_from_dirty_.load(std::memory_order_relaxed) == 0)
        return; // No pending work to drain — still no extra cost

    // Issue #3744: cap the production dirty-ring drain to the storm-clear
    // budget before unified drain / decide_and_reemit. Cascade still
    // pushed names under storm (C ABI no-ops); without this trim, clear
    // dumps up to 256 names in one tick. Soft never filled the ring.
    if (aura_production_defaults_active_probe() != 0)
        aura_production_dirty_ring_trim_to(kStormClearDirtyRingBudget);

    // Issue #2690: unified drain. Exchange the pending recovery bits and
    // drive the 3 branches atomically. Storm re-entry mid-drain bumps
    // skipped_reentered and does NOT drop deferred (exchange semantics).
    aura_hot_update_drain_pending_recovery(static_cast<std::uint8_t>(DrainReason::StormClear));

    reemit_storm_clear_health_pass_total_.fetch_add(1, std::memory_order_relaxed);

    // AC3: storm re-entry mid-pass → skip body, bump skipped_reentered
    // (deferred not silently dropped — counter observable).
    if (current_storm_level() != StormLevel::None) {
        reemit_storm_clear_health_pass_skipped_reentered_storm_total_.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }

    // Issue #2669: drive recovery body on storm-clear success path.
    // Bridge owns aura_reemit_aot_for_dirty body; registry only schedules.
    // Branch order: deferred reemit (only branch that explicitly consumes
    // a pending state via take_deferred_reemit_version exchange) → #2601
    // exhausted-min-dirty retry (success via aot_exhausted_min_dirty_retry_
    // success_total, no double-count here) → #2502 cascade trigger (success
    // via cascade_reemit_trigger_total, no double-count here).
    bool drove_recovery = false;
    std::uint64_t reemit_pipeline_returned_n = 0;
    if (has_deferred_reemit()) {
        // Take deferred version (exchange clears pending). v=0 means
        // pending was already cleared by a concurrent path — pass
        // counts as driven (exchange-not-check is reentry-safe) but
        // we skip the reemit call (no version to reemit).
        const auto v = take_deferred_reemit_version();
        if (v != 0)
            reemit_pipeline_returned_n = decide_and_reemit(v, ReemitReason::StormClear);
        drove_recovery = true;
    } else if (force_jit_regions_mask_.load(std::memory_order_relaxed) != 0) {
        // Issue #2952: production residual coverage-verify may re-seed
        // min-dirty for force & ~last_success and drive one #2601 retry.
        // Soft / residual==0 → falls through to existing #2601 path.
        if (!maybe_coverage_verify_min_dirty(ReemitReason::StormClear)) {
            // #2601 one-shot retry. Bridge owns decide_exhausted_min_dirty_retry
            // + aura_reemit_aot_for_dirty. Success is observable via the
            // existing aot_exhausted_min_dirty_retry_success_total counter.
            aura_hot_update_maybe_retry_exhausted_min_dirty();
        }
        drove_recovery = true;
    } else if (last_region_mask_from_dirty_.load(std::memory_order_relaxed) != 0) {
        // #2502 cascade trigger: dirty-listener pipeline. Success via
        // cascade_reemit_trigger_total (#2502 additive).
        on_cascade_reemit_trigger(/*candidates_hint=*/1);
        drove_recovery = true;
    }

    if (drove_recovery)
        reemit_storm_clear_health_pass_reemit_driven_total_.fetch_add(1, std::memory_order_relaxed);

    // Issue #2669 AC4: success_total bumps only when reemit pipeline
    // accepted (branch 1 with n>0). Branches 2/3 do not reemit directly;
    // their success is tracked by #2601/#2502 counters (no double-count).
    if (reemit_pipeline_returned_n > 0)
        reemit_storm_clear_health_pass_success_total_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_storm_clear_health_pass_for_test() noexcept {
    reemit_storm_clear_health_pass_total_.store(0, std::memory_order_relaxed);
    reemit_storm_clear_health_pass_success_total_.store(0, std::memory_order_relaxed);
    reemit_storm_clear_health_pass_skipped_reentered_storm_total_.store(0,
                                                                        std::memory_order_relaxed);
    // Issue #2669: clear body-driven counter on test reset.
    reemit_storm_clear_health_pass_reemit_driven_total_.store(0, std::memory_order_relaxed);
    prev_storm_level_.store(StormLevel::None, std::memory_order_relaxed);
}

// Issue #2952: production default coverage-verify min-dirty on residual
// force-JIT bits after storm clear / force drain. Priority mirrors #2949:
//   1. AURA_COVERAGE_VERIFY_MIN_DIRTY=0 → off (opt-out)
//   2. AURA_COVERAGE_VERIFY_MIN_DIRTY=1 → on (force)
//   3. Soft / AURA_SANDBOX=off → off (observe residual only)
//   4. production_defaults_active → on
//   5. else off
bool HotUpdateRegistry::resolve_coverage_verify_min_dirty_enabled() const noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_COVERAGE_VERIFY_MIN_DIRTY);
    if (e != nullptr && e[0] == '0' && e[1] == '\0')
        return false;
    if (e != nullptr && e[0] == '1' && e[1] == '\0')
        return true;
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    if (sb != nullptr && sb[0] != '\0' && std::strcmp(sb, "off") == 0)
        return false;
    if (aura_production_defaults_active_probe() != 0)
        return true;
    return false;
}

void HotUpdateRegistry::reset_coverage_verify_for_test() noexcept {
    coverage_verify_scheduled_total_.store(0, std::memory_order_relaxed);
    coverage_verify_success_total_.store(0, std::memory_order_relaxed);
    coverage_verify_residual_uncovered_total_.store(0, std::memory_order_relaxed);
    coverage_verify_storm_skip_total_.store(0, std::memory_order_relaxed);
}

// Issue #2952: auto-seed min-dirty for residual = force & ~last_success and
// drive one #2601 retry. Soft / mask idle → zero-cost (residual observe only
// under Soft when residual != 0). Returns true when scheduled (seed + drive
// attempted via #2601 machinery). Cap/backoff/storm-skip from #2601 respected.
bool HotUpdateRegistry::maybe_coverage_verify_min_dirty(ReemitReason reason) noexcept {
    const auto force = force_jit_regions_mask_.load(std::memory_order_relaxed);
    if (force == 0)
        return false; // idle zero-cost
    // Deferred reemit already scheduled — leave that path sole owner.
    if (has_deferred_reemit())
        return false;

    const auto last_cov = last_reemit_success_region_mask_.load(std::memory_order_relaxed);
    const auto residual = force & ~last_cov;
    if (residual == 0)
        return false; // fully covered — #2502/#2895 re-promote owns clear

    // Soft / opt-out: observe residual only (no auto seed).
    if (!resolve_coverage_verify_min_dirty_enabled()) {
        coverage_verify_residual_uncovered_total_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Storm re-entry / still active → skip + counter; do not drop force mask.
    if (current_storm_level() != StormLevel::None || hard_storm_active()) {
        coverage_verify_storm_skip_total_.fetch_add(1, std::memory_order_relaxed);
        coverage_verify_residual_uncovered_total_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Seed min-dirty for residual bits only (reuse #2544 region_mask + cascade).
    on_region_mask_from_dirty(residual);
    on_cascade_reemit_trigger(/*candidates_hint=*/1);

    // Ensure #2601 has budget for at least this pass. Cap/backoff still gate
    // the actual retry via decide_exhausted_min_dirty_retry(). When budget is
    // empty after prior cap hits, re-seed full cap with last_at=0 so the first
    // coverage-verify attempt is immediate (mirrors on_exhausted_min_dirty_queue).
    const auto attempts_left =
        exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed);
    if (attempts_left == 0) {
        const auto cap = exhausted_min_dirty_retry_attempts_cap_.load(std::memory_order_relaxed);
        if (cap == 0)
            return false; // policy disabled
        exhausted_min_dirty_retry_attempts_left_.store(cap, std::memory_order_relaxed);
        exhausted_min_dirty_retry_last_at_ms_.store(0, std::memory_order_relaxed);
        // Preserve last_reason when set; else stamp last force-JIT reason.
        if (exhausted_min_dirty_retry_last_reason_.load(std::memory_order_relaxed) == 0) {
            exhausted_min_dirty_retry_last_reason_.store(
                last_force_jit_reason_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }
    }

    coverage_verify_residual_uncovered_total_.fetch_add(1, std::memory_order_relaxed);
    coverage_verify_scheduled_total_.fetch_add(1, std::memory_order_relaxed);

    // Gate drive through #2601 decide (cap/backoff/storm). Drive reemit
    // here so coverage-verify-success sees the pipeline return value
    // (bridge driver updates CompilerMetrics only — not registry counters).
    const auto decision = decide_exhausted_min_dirty_retry();
    if (decision == ExhaustedMinDirtyRetryDecision::StormActive) {
        coverage_verify_storm_skip_total_.fetch_add(1, std::memory_order_relaxed);
        return true; // seeded; drive deferred until next quiet pass
    }
    if (decision != ExhaustedMinDirtyRetryDecision::Retry) {
        // Backoff / no-attempts / no-force: seeded; lazy #2601 hook fires later.
        return true;
    }

    consume_exhausted_min_dirty_retry_attempt();
    aot_exhausted_min_dirty_retry_total_.fetch_add(1, std::memory_order_relaxed);
    const auto n = decide_and_reemit(aura_get_aot_defuse_version(), reason);
    // Issue #4306: a would-reemit (n>0, nothing installed) is not covered.
    const auto installed = aura_reemit_success_count();
    if (n > 0 && installed > 0) {
        aot_exhausted_min_dirty_retry_success_total_.fetch_add(1, std::memory_order_relaxed);
        coverage_verify_success_total_.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

void HotUpdateRegistry::on_reload_success() noexcept {
    aot_reload_success_.fetch_add(1, std::memory_order_relaxed);
    // Issue #2302: clear force_jit_regions_mask (wholesale — successful
    // reload un-forces all regions) + reset attempts_left to 0.
    force_jit_regions_mask_.store(0, std::memory_order_relaxed);
    clear_eval_force_slots(); // Issue #3541: overlay follows wholesale clear
    attempts_left_.store(0, std::memory_order_relaxed);
    // Clear deferred-reemit flag too — successful reload means the
    // deferred reemit (if any) has been processed.
    deferred_reemit_pending_v2_.store(0, std::memory_order_relaxed);
    // Issue #2502: wholesale clear ends the re-promote streak (mask
    // already idle; streak is only meaningful while demoted).
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    // Issue #2895: clear sticky coverage override on full recovery.
    reemit_success_coverage_override_.store(0, std::memory_order_relaxed);
    // Issue #3229: reload success is wholesale — drop define-id side set.
    // Issue #4025: quiet residual nudge if define-active was live.
    const bool define_was_active = relower_success_define_active();
    clear_relower_success_defines();
    if (define_was_active)
        aura_residual_remount_quiet_nudge();
    // Issue #2601: clear retry state (reload succeeded — no more
    // bounded retries needed; the next exhaust will re-seed).
    exhausted_min_dirty_retry_attempts_left_.store(0, std::memory_order_relaxed);
    exhausted_min_dirty_retry_last_at_ms_.store(0, std::memory_order_relaxed);
    exhausted_min_dirty_retry_last_reason_.store(0, std::memory_order_relaxed);
    // Issue #2982: success closes the Staging retry window + ops kind.
    last_ops_fail_kind_.store(0, std::memory_order_relaxed);
    staging_retry_eligible_.store(0, std::memory_order_relaxed);
    staging_retry_window_armed_.store(0, std::memory_order_relaxed);
}

void HotUpdateRegistry::invalidate_reloaded_name(const char* name, void* owner) noexcept {
    if (name == nullptr || name[0] == '\0')
        return;
    std::uint32_t fid = aura_lookup_stable_func_id_for_eval(owner, name);
    if (fid == 0)
        fid = aura_lookup_stable_func_id(name);
    if (fid == 0)
        return;
    aura_aot_invalidate_owner_slot_for_func_id(static_cast<std::int64_t>(fid), owner);
}

extern "C" void aura_host_invalidate_reloaded_name(const char* name, void* owner) {
    aura::compiler::hot_update_registry().invalidate_reloaded_name(name, owner);
}

// Issue #2502: auto re-promote force-JIT regions after a stable window of
// consecutive clean successes. Policy:
//   - Soft zero-cost when force_jit_regions_mask_ == 0
//   - Require StormLevel::None (no global / shape storm)
//   - Require attempts_left_ == 0 (not mid multi-round reload)
//   - Optionally require pending_dirty_count_ == 0 (default on)
//   - N consecutive clean reemit successes (window knob, default 3)
// Storm / fail / zero-success reemit resets the streak (no re-promote).
void HotUpdateRegistry::maybe_force_jit_repromote_on_clean_success() noexcept {
    const auto mask = force_jit_regions_mask_.load(std::memory_order_relaxed);
    if (mask == 0) {
        // Idle demotion: keep streak zero (zero-cost path for hot reemit).
        if (force_jit_stable_successes_.load(std::memory_order_relaxed) != 0)
            force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        return;
    }
    const auto window = force_jit_repromote_window_.load(std::memory_order_relaxed);
    if (window == 0) {
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        return; // policy disabled
    }
    // Preconditions: storm idle + attempts idle + optional pending idle.
    if (current_storm_level() != StormLevel::None) {
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        return;
    }
    if (attempts_left_.load(std::memory_order_relaxed) != 0) {
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        return;
    }
    if (force_jit_repromote_require_pending_idle_.load(std::memory_order_relaxed) != 0 &&
        pending_dirty_count_.load(std::memory_order_relaxed) != 0) {
        // Issue #2601 AC2: optional policy knob — when enabled, advance
        // the streak even with pending_dirty > 0 if the success covered
        // the force-JIT reason regions (force_jit_regions_mask_ != 0 AND
        // successes > 0 on this reemit pipeline call). Default off
        // preserves #2502 require-pending-idle behavior.
        if (force_jit_repromote_allow_pending_idle_when_force_jit_covered_.load(
                std::memory_order_relaxed) == 0) {
            force_jit_stable_successes_.store(0, std::memory_order_relaxed);
            return;
        }
        // Fall through with the knob enabled — caller-side successes
        // already proved the reemit covered the force-JIT regions.
    }
    const auto streak = force_jit_stable_successes_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (streak < window)
        return;
    // Window met: clear demoted mask bits. Stamp last repromoted reason
    // from the demotion that put us here for agent correlation.
    // Issue #2895 / #2949: partial clear — only force_mask ∩ last_success
    // when resolve_force_jit_repromote_only_covered() is true.
    // Soft / auto → wholesale (#2502); production default only_covered
    // (#2949). Soft residual stays force-JIT under partial.
    const auto reason = last_force_jit_reason_.load(std::memory_order_relaxed);
    const auto last_cov = last_reemit_success_region_mask_.load(std::memory_order_relaxed);
    const bool partial = resolve_force_jit_repromote_only_covered();
    if (partial && last_cov == 0) {
        // Issue #3682: production only_covered with no positive coverage —
        // do not fall through to the #2502 wholesale clear (that would
        // clear force bits whose reason never re-emitted this window).
        // Agent must set the override (note_reemit_success_coverage)
        // before any re-promote; reset the streak so the window rebuilds
        // on actual covered successes.
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        return;
    }
    if (partial && last_cov != 0) {
        // Issue #3229: hashed-name 6-bit coverage is not define-complete.
        // Do not clear force-JIT bits while the define-id side set is
        // active (a colliding peer is still residual). Pipeline
        // note_reemit_success_coverage clears the set first.
        if (relower_success_define_active_.load(std::memory_order_relaxed) != 0) {
            force_jit_stable_successes_.store(0, std::memory_order_relaxed);
            return;
        }
        std::uint64_t residual = 0;
        std::uint64_t scoped_cleared = 0;
        if (try_partial_clear_eval_force(last_cov, &residual, &scoped_cleared)) {
            // Per-eval overlay handled the store. Peer slots keep their bits
            // even when last_cov would have cleared the same reason group
            // on the process word.
            if (scoped_cleared == 0) {
                force_jit_stable_successes_.store(0, std::memory_order_relaxed);
                return;
            }
        } else if (eval_force_live_.load(std::memory_order_relaxed) != 0) {
            // Issue #4289: overlay is live but this owner has no slot
            // (cap full, or TLS miss). Do not process-word-clear bits peer
            // slots still hold. Keep the demotion and rebuild the streak.
            force_mask_peer_residual_total_.fetch_add(1, std::memory_order_relaxed);
            force_jit_stable_successes_.store(0, std::memory_order_relaxed);
            return;
        } else {
            const auto clear_bits = mask & last_cov;
            if (clear_bits == 0) {
                // No overlap — leave mask; window already consumed so reset
                // streak (Agent must re-cover). Keep sticky override.
                force_jit_stable_successes_.store(0, std::memory_order_relaxed);
                return;
            }
            residual = mask & ~clear_bits;
            force_jit_regions_mask_.store(residual, std::memory_order_relaxed);
        }
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        if (residual != 0) {
            force_jit_repromote_partial_total_.fetch_add(1, std::memory_order_relaxed);
            // Residual still demoted — keep override so next window can
            // continue covering the same recovered bits if still sticky.
        } else {
            force_jit_repromote_total_.fetch_add(1, std::memory_order_relaxed);
            reemit_success_coverage_override_.store(0, std::memory_order_relaxed);
        }
        last_force_jit_repromote_reason_.store(reason, std::memory_order_release);
        last_force_jit_repromote_at_epoch_notify_.store(
            epoch_notify_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return;
    }
    // Default (#2502): wholesale clear — process-wide stability → all
    // demoted reasons eligible.
    force_jit_regions_mask_.store(0, std::memory_order_relaxed);
    clear_eval_force_slots();
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    reemit_success_coverage_override_.store(0, std::memory_order_relaxed);
    force_jit_repromote_total_.fetch_add(1, std::memory_order_relaxed);
    last_force_jit_repromote_reason_.store(reason, std::memory_order_release);
    last_force_jit_repromote_at_epoch_notify_.store(epoch_notify_.load(std::memory_order_relaxed),
                                                    std::memory_order_relaxed);
}

void HotUpdateRegistry::set_force_jit_repromote_window(std::uint32_t n) noexcept {
    force_jit_repromote_window_.store(n, std::memory_order_relaxed);
}

std::uint32_t HotUpdateRegistry::force_jit_repromote_window() const noexcept {
    return force_jit_repromote_window_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::set_force_jit_repromote_require_pending_idle(bool require) noexcept {
    force_jit_repromote_require_pending_idle_.store(require ? 1 : 0, std::memory_order_relaxed);
}

bool HotUpdateRegistry::force_jit_repromote_require_pending_idle() const noexcept {
    return force_jit_repromote_require_pending_idle_.load(std::memory_order_relaxed) != 0;
}

std::uint32_t HotUpdateRegistry::force_jit_stable_successes() const noexcept {
    return force_jit_stable_successes_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::force_jit_repromote_total() const noexcept {
    return force_jit_repromote_total_.load(std::memory_order_relaxed);
}

std::uint8_t HotUpdateRegistry::last_force_jit_repromote_reason() const noexcept {
    return last_force_jit_repromote_reason_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::last_force_jit_repromote_at_epoch_notify() const noexcept {
    return last_force_jit_repromote_at_epoch_notify_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_force_jit_repromote_for_test() noexcept {
    force_jit_repromote_window_.store(3, std::memory_order_relaxed);
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    force_jit_repromote_require_pending_idle_.store(1, std::memory_order_relaxed);
    force_jit_repromote_total_.store(0, std::memory_order_relaxed);
    last_force_jit_repromote_reason_.store(0, std::memory_order_relaxed);
    last_force_jit_repromote_at_epoch_notify_.store(0, std::memory_order_relaxed);
    // Issue #2895 / #2949: coverage + partial knobs / counters.
    // Auto mode (override=0) → Soft wholesale; production injects only_covered.
    last_reemit_success_region_mask_.store(0, std::memory_order_relaxed);
    last_reemit_reason_.store(0, std::memory_order_relaxed);
    clear_eval_force_slots();
    force_mask_peer_residual_total_.store(0, std::memory_order_relaxed);
    clear_relower_success_defines();
    force_jit_repromote_only_covered_bits_.store(0, std::memory_order_relaxed);
    force_jit_repromote_only_covered_override_.store(0, std::memory_order_relaxed);
    force_jit_repromote_partial_total_.store(0, std::memory_order_relaxed);
    reemit_success_coverage_override_.store(0, std::memory_order_relaxed);
}

// Issue #2895: last clean-reemit coverage (force-JIT reason bits).
std::uint64_t HotUpdateRegistry::last_reemit_success_region_mask() const noexcept {
    return last_reemit_success_region_mask_.load(std::memory_order_relaxed);
}

// Issue #3026: residual = force & ~last_success. Two relaxed loads.
std::uint64_t HotUpdateRegistry::residual_force_mask() const noexcept {
    const auto force = force_jit_regions_mask_.load(std::memory_order_relaxed);
    if (force == 0)
        return 0;
    return force & ~last_reemit_success_region_mask_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::residual_force_stale_observe_total() const noexcept {
    return residual_force_stale_observe_total_.load(std::memory_order_relaxed);
}

// Issue #3096: production-only bounded auto-heal accessors.
std::uint64_t HotUpdateRegistry::residual_force_auto_heal_total() const noexcept {
    return residual_force_auto_heal_total_.load(std::memory_order_relaxed);
}
std::uint64_t HotUpdateRegistry::residual_force_auto_heal_last_mask() const noexcept {
    return residual_force_auto_heal_last_mask_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_residual_force_observe_for_test() noexcept {
    residual_force_stale_observe_total_.store(0, std::memory_order_relaxed);
    residual_force_observe_age_.store(0, std::memory_order_relaxed);
    residual_force_observe_last_mask_.store(0, std::memory_order_relaxed);
    // Issue #3096: clear auto-heal state so test isolation is clean.
    residual_force_auto_heal_total_.store(0, std::memory_order_relaxed);
    residual_force_auto_heal_last_mask_.store(0, std::memory_order_relaxed);
}

// Issue #3026: production-only residual-age observe. Soft / Off is one
// production_defaults load. Never reemits. Rate-limit: bump every 32
// outermost BoundaryExits with unchanged residual bits.
// Issue #3248: age on any outermost exit (success or fail) — not
// success-only. Auto-heal still gated by attempts_left==0 / !storm /
// one-shot-per-mask.
//
// Issue #3096: production-only bounded auto-heal. After
// kAutoHealExits=256 BoundaryExits with residual_force_mask != 0 AND
// exhausted_min_dirty_retry_attempts_left == 0 AND not storm active AND
// cap not fired for this mask generation, drive one bounded min-dirty
// / coverage-verify pass via maybe_coverage_verify_min_dirty (reuses
// the existing #2952 / #2601 machinery; respects
// resolve_force_jit_repromote_only_covered). At most one auto-heal per
// residual mask generation (capped via
// residual_force_auto_heal_last_mask_). Soft / Off is zero-cost:
// early-returned before the auto-heal check. Never auto-heal under
// Soft / Off / budget=0 / storm still active.
//
// Issue #3814: extend the same age belt to the FallBackJit face
// (force_jit_regions_mask != 0 && residual_force_mask == 0). Playbook
// FallBackJit stays observe-only (#2953). maybe_coverage_verify_min_dirty
// no-ops when residual==0 (#2952 — re-promote owns clear), so this face
// clears covered demotion bits after the same 256-exit gate (production
// only; never Soft wholesale). Caps one-shot per force-mask generation.
//
// Issue #4147: a no-op heal (decide_and_reemit returned n==0,
// coverage-verify deferred / disabled, only_covered shrank nothing) must
// not leave the per-generation cap sticky — the playbook is observe-only,
// so nothing else would ever shrink residual. After the ResidualForceHeal
// pass the residual path re-reads residual_force_mask() and clears
// residual_force_auto_heal_last_mask_ when it still equals the armed
// generation, so a later 256-exit BoundaryExit window can retry (at most
// one in-flight heal per window — the age reset above still gates). A
// shrunk / cleared residual re-arms via the prev != gen branch on the
// next observe. The FallBackJit path cannot no-op: its covered clear
// always changes the face, so no re-arm is needed there. Still no
// playbook auto-execution.
//
// Issue #4290: multi-eval overlay (eval_force_live_ > 1) also drives one
// ResidualForceHeal min-dirty pass per peer slot whose mask is still
// outside last_reemit_success, with force_owner_tls set to that peer.
// The owner word is restored. live<=1 / idle / Soft add no drive, and
// peer bits are not wholesale-cleared.
void HotUpdateRegistry::observe_residual_force_stale() noexcept {
    if (aura_production_defaults_active_probe() == 0)
        return; // Soft / Off: zero extra walk
    const auto force = force_jit_regions_mask_.load(std::memory_order_relaxed);
    const auto residual = residual_force_mask();
    if (residual == 0 && force == 0) {
        residual_force_observe_age_.store(0, std::memory_order_relaxed);
        residual_force_observe_last_mask_.store(0, std::memory_order_relaxed);
        // Issue #3096: idle mask → reset auto-heal cap (next residual
        // generation starts fresh).
        residual_force_auto_heal_last_mask_.store(0, std::memory_order_relaxed);
        return;
    }
    // Issue #3814: FallBackJit face — force sticky, residual empty
    // (fully covered). Age the force mask itself; heal clears demotion
    // (covered clear — Soft already returned above).
    const auto gen = residual != 0 ? residual : force;
    const auto prev = residual_force_observe_last_mask_.load(std::memory_order_relaxed);
    if (prev != gen) {
        residual_force_observe_last_mask_.store(gen, std::memory_order_relaxed);
        residual_force_observe_age_.store(1, std::memory_order_relaxed);
        // Issue #3096 / #3814: mask/face changed → next auto-heal fires
        // for this new generation (cap reset).
        residual_force_auto_heal_last_mask_.store(0, std::memory_order_relaxed);
        return;
    }
    const auto age = residual_force_observe_age_.fetch_add(1, std::memory_order_relaxed) + 1;
    constexpr std::uint64_t kStaleExits = 32;
    if (age >= kStaleExits) {
        residual_force_stale_observe_total_.fetch_add(1, std::memory_order_relaxed);
        // Issue #3096: do NOT reset age here — the auto-heal check below
        // needs accumulating age. The existing observe counter bump is
        // rate-limited per 32 BoundaryExits (matches #3026 contract); the
        // auto-heal threshold (kAutoHealExits=256) is a separate gate that
        // only fires after 8 stale observations without recovery.
    }
    // Issue #3096 / #3814: production-only bounded auto-heal gate.
    constexpr std::uint64_t kAutoHealExits = 256;
    if (age >= kAutoHealExits) {
        // Cap: at most one auto-heal per residual/force mask generation.
        const auto last_heal_mask =
            residual_force_auto_heal_last_mask_.load(std::memory_order_relaxed);
        if (last_heal_mask == gen) {
            return; // already fired for this mask generation
        }
        // Check exhausted retry budget == 0 (#3096 AC1).
        const auto attempts_left =
            exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed);
        if (attempts_left != 0)
            return;
        // Check storm is not active (#3096 AC: never auto-heal under
        // storm). current_storm_level() = None && !hard_storm_active().
        if (current_storm_level() != StormLevel::None || hard_storm_active())
            return;
        // Trigger auto-heal: bump counter, set cap flag, reset age.
        residual_force_auto_heal_last_mask_.store(gen, std::memory_order_relaxed);
        residual_force_auto_heal_total_.fetch_add(1, std::memory_order_relaxed);
        residual_force_observe_age_.store(0, std::memory_order_relaxed);
        if (residual != 0) {
            // Drive coverage-verify min-dirty. Issue #3221: this age-gated
            // auto-heal is ResidualForceHeal (not Cascade dirty). Storm-clear
            // / drain still use CoverageVerify via the default argument.
            (void)maybe_coverage_verify_min_dirty(ReemitReason::ResidualForceHeal);
            nudge_peer_residual_force_heal();
            // Issue #4147: re-arm the one-shot cap when the heal was a
            // no-op. If the residual mask is unchanged vs the armed
            // generation, the cap above would block every later retry
            // while the Agent never acts on the observe-only playbook —
            // sticky force-JIT (fail-closed, but zero-downtime re-promote
            // dead until manual intervention). Clear the armed mask so the
            // next 256-exit age window can retry; the age reset above
            // still bounds this to at most one in-flight heal per window.
            // A shrunk / cleared residual keeps the cap armed — the
            // prev != gen branch re-arms the new generation on the next
            // observe. Not playbook auto-execution: only the existing
            // bounded heal window re-opens.
            if (residual_force_mask() == gen)
                residual_force_auto_heal_last_mask_.store(0, std::memory_order_relaxed);
            return;
        }
        // Issue #3814: residual empty + force sticky (FallBackJit).
        // maybe_coverage_verify_min_dirty returns false when residual==0
        // (re-promote owns clear). Clear covered demotion here — force ⊆
        // last_success by construction of residual==0. Not Soft wholesale
        // (Soft early-returned). Not playbook auto-FallBackJit execution.
        const auto reason = last_force_jit_reason_.load(std::memory_order_relaxed);
        force_jit_regions_mask_.store(0, std::memory_order_relaxed);
        clear_eval_force_slots();
        force_jit_stable_successes_.store(0, std::memory_order_relaxed);
        reemit_success_coverage_override_.store(0, std::memory_order_relaxed);
        force_jit_repromote_total_.fetch_add(1, std::memory_order_relaxed);
        last_force_jit_repromote_reason_.store(reason, std::memory_order_release);
        last_force_jit_repromote_at_epoch_notify_.store(
            epoch_notify_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
}

void HotUpdateRegistry::nudge_peer_residual_force_heal() noexcept {
    // Single-eval and idle overlay: the owner drive is the only pass.
    // Do not walk slots (#3096 / #4147 windows stay one heal).
    if (eval_force_live_.load(std::memory_order_relaxed) <= 1)
        return;
    const auto saved = force_eval_owner_.load(std::memory_order_relaxed);
    void* saved_tls = aura_aot_get_reemit_owner_eval();
    const auto cov = last_reemit_success_region_mask_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        const auto key = eval_force_slots_[i].eval.load(std::memory_order_relaxed);
        if (key == 0 || key == saved)
            continue;
        const auto smask = eval_force_slots_[i].mask.load(std::memory_order_relaxed);
        if ((smask & ~cov) == 0)
            continue;
        force_eval_owner_.store(key, std::memory_order_relaxed);
        aura_aot_set_reemit_owner_eval(reinterpret_cast<void*>(key));
        (void)maybe_coverage_verify_min_dirty(ReemitReason::ResidualForceHeal);
    }
    force_eval_owner_.store(saved, std::memory_order_relaxed);
    aura_aot_set_reemit_owner_eval(saved_tls);
}

extern "C" std::uint64_t aura_hot_update_residual_force_mask(void) {
    return aura::compiler::hot_update_registry().residual_force_mask();
}
extern "C" int aura_hot_update_relower_success_define_active(void) {
    return aura::compiler::hot_update_registry().relower_success_define_active() ? 1 : 0;
}
extern "C" int aura_hot_update_relower_success_covers_define(std::uint32_t id) {
    return aura::compiler::hot_update_registry().relower_success_covers_define(id) ? 1 : 0;
}
extern "C" std::uint64_t aura_hot_update_residual_force_stale_observe_total(void) {
    return aura::compiler::hot_update_registry().residual_force_stale_observe_total();
}
// Issue #3096: C-linkage accessor for residual_force_auto_heal_total.
extern "C" std::uint64_t aura_hot_update_residual_force_auto_heal_total(void) {
    return aura::compiler::hot_update_registry().residual_force_auto_heal_total();
}
// Issue #3096: test-only C-linkage shims (used by test_issue_3096.cpp).
// Stamp force_jit_regions_mask_ directly for test isolation (avoids
// pulling in AotReloadFail enum + side-effects from on_force_jit_for_reason).
extern "C" void aura_hot_update_force_jit_stamp_for_test(std::uint64_t mask) noexcept {
    aura::compiler::hot_update_registry().force_jit_stamp_for_test(mask);
}
// Set exhausted retry budget == 0 (the auto-heal gate requires this).
extern "C" void aura_hot_update_exhaust_retry_for_test(void) noexcept {
    aura::compiler::hot_update_registry().exhaust_retry_for_test();
}
// Reset storm state (storm_active → None, hard_storm_active → 0) so the
// auto-heal gate's storm check passes. Reuses the existing
// aura_hot_update_reset_deopt_storm_state_for_test helper.
extern "C" void aura_hot_update_clear_storm_for_test(void) noexcept {
    aura_hot_update_reset_deopt_storm_state_for_test();
}
extern "C" void aura_hot_update_observe_residual_force_stale(void) {
    aura::compiler::hot_update_registry().observe_residual_force_stale();
}
extern "C" void aura_hot_update_reset_residual_force_observe_for_test(void) {
    aura::compiler::hot_update_registry().reset_residual_force_observe_for_test();
}

std::uint64_t HotUpdateRegistry::force_jit_regions_mask() const noexcept {
    return force_jit_regions_mask_.load(std::memory_order_relaxed);
}

void* HotUpdateRegistry::force_owner_tls() noexcept {
    const auto o = force_eval_owner_.load(std::memory_order_relaxed);
    if (o != 0)
        return reinterpret_cast<void*>(o);
    void* ev = aura_aot_get_reemit_owner_eval();
    if (!ev)
        ev = aura_aot_get_register_owner_eval();
    return ev;
}

void HotUpdateRegistry::set_force_eval_owner(void* eval_ptr) noexcept {
    force_eval_owner_.store(reinterpret_cast<std::uintptr_t>(eval_ptr), std::memory_order_relaxed);
}

HotUpdateRegistry::EvalForceSlot* HotUpdateRegistry::find_eval_force_slot(void* ev,
                                                                          bool create) noexcept {
    if (!ev)
        return nullptr;
    const auto key = reinterpret_cast<std::uintptr_t>(ev);
    int empty = -1;
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        const auto cur = eval_force_slots_[i].eval.load(std::memory_order_relaxed);
        if (cur == key)
            return &eval_force_slots_[i];
        if (cur == 0 && empty < 0)
            empty = static_cast<int>(i);
    }
    if (!create || empty < 0)
        return nullptr;
    std::uintptr_t expected = 0;
    if (eval_force_slots_[static_cast<std::size_t>(empty)].eval.compare_exchange_strong(
            expected, key, std::memory_order_relaxed)) {
        eval_force_live_.fetch_add(1, std::memory_order_relaxed);
        return &eval_force_slots_[static_cast<std::size_t>(empty)];
    }
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        if (eval_force_slots_[i].eval.load(std::memory_order_relaxed) == key)
            return &eval_force_slots_[i];
    }
    return nullptr;
}

void HotUpdateRegistry::or_eval_force_bit(void* ev, std::uint64_t bit) noexcept {
    if (!ev || bit == 0)
        return;
    auto* s = find_eval_force_slot(ev, /*create=*/true);
    if (!s)
        return; // cap full — leave process aggregate; do not steal a peer slot
    s->mask.fetch_or(bit, std::memory_order_relaxed);
}

void HotUpdateRegistry::stamp_eval_last_success(void* ev, std::uint64_t cov) noexcept {
    if (!ev || cov == 0)
        return;
    auto* s = find_eval_force_slot(ev, /*create=*/false);
    if (!s)
        return;
    s->last_success.store(cov, std::memory_order_relaxed);
}

void HotUpdateRegistry::maybe_stamp_heal_reason_last_success(std::uint64_t demoted) noexcept {
    if (demoted == 0)
        return;
    if (reemit_success_coverage_override_.load(std::memory_order_relaxed) != 0)
        return;
    // Soft / Off: wholesale re-promote does not need last_success; skip
    // extra stores (AC4).
    if (aura_production_defaults_active_probe() == 0)
        return;
    const auto why = static_cast<ReemitReason>(last_reemit_reason_.load(std::memory_order_relaxed));
    if (why != ReemitReason::ReloadRecovery && why != ReemitReason::CoverageVerify &&
        why != ReemitReason::StormClear && why != ReemitReason::ResidualForceHeal &&
        why != ReemitReason::ExhaustedMinDirty)
        return;
    // Issue #3885 / Issue #4023: multi-heal ORs covered demoted bits (emit ∩ demoted),
    // not one last_force_jit_reason proxy alone (#3911). Do not
    // wholesale-store demoted on ordinary heals (#3413). Agent
    // note_reemit_success_coverage still wins (override early-out). Soft
    // wholesale re-promote unchanged. Cascade still stamps nothing (#3682).
    // Issue #3976: covered remount is define-side only (idle skips the
    // named FIFO).
    std::uint64_t emit = 0;
    if (why == ReemitReason::ResidualForceHeal) {
        // Age-belt multi-heal (#3096/#4023): this heal targets the residual
        // generation — emit is the uncovered demoted faces (residual).
        emit = residual_force_mask();
    } else {
        // Single-face heal (#3885): one last_force_jit_reason group bit.
        // Multi-reason force + single-bit heal leaves residual (fail-closed).
        const auto fail =
            static_cast<AotReloadFail>(last_force_jit_reason_.load(std::memory_order_relaxed));
        emit = aot_reload_fail_to_force_jit_mask(fail);
    }
    const auto covered = emit & demoted;
    if (covered == 0)
        return;
    const auto prev = last_reemit_success_region_mask_.load(std::memory_order_relaxed);
    const auto next = prev | covered;
    if (next == prev)
        return;
    last_reemit_success_region_mask_.store(next, std::memory_order_relaxed);
    stamp_eval_last_success(force_owner_tls(), next);
}

void HotUpdateRegistry::clear_eval_force_slots() noexcept {
    force_eval_owner_.store(0, std::memory_order_relaxed);
    if (eval_force_live_.load(std::memory_order_relaxed) == 0)
        return;
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        eval_force_slots_[i].eval.store(0, std::memory_order_relaxed);
        eval_force_slots_[i].mask.store(0, std::memory_order_relaxed);
        eval_force_slots_[i].last_success.store(0, std::memory_order_relaxed);
    }
    eval_force_live_.store(0, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::rebuild_force_mask_from_slots() noexcept {
    std::uint64_t agg = 0;
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        if (eval_force_slots_[i].eval.load(std::memory_order_relaxed) == 0)
            continue;
        agg |= eval_force_slots_[i].mask.load(std::memory_order_relaxed);
    }
    // Issue #3636: the aggregate merge can arm new bits — stamp watermark.
    note_force_bits_armed(force_jit_regions_mask_.load(std::memory_order_relaxed), agg);
    force_jit_regions_mask_.store(agg, std::memory_order_relaxed);
    return agg;
}

bool HotUpdateRegistry::try_partial_clear_eval_force(std::uint64_t last_cov,
                                                     std::uint64_t* out_residual,
                                                     std::uint64_t* out_cleared) noexcept {
    if (out_residual)
        *out_residual = 0;
    if (out_cleared)
        *out_cleared = 0;
    // Idle overlay: one relaxed load, then the legacy process-word path.
    if (eval_force_live_.load(std::memory_order_relaxed) == 0)
        return false;
    void* ev = force_owner_tls();
    if (!ev)
        return false;
    auto* s = find_eval_force_slot(ev, /*create=*/false);
    if (!s)
        return false;
    auto cov = s->last_success.load(std::memory_order_relaxed);
    if (cov == 0)
        cov = last_cov;
    const auto smask = s->mask.load(std::memory_order_relaxed);
    const auto clear_bits = smask & cov;
    if (out_cleared)
        *out_cleared = clear_bits;
    if (clear_bits != 0)
        s->mask.store(smask & ~clear_bits, std::memory_order_relaxed);
    const auto key = reinterpret_cast<std::uintptr_t>(ev);
    std::uint64_t peer = 0;
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        const auto slot_ev = eval_force_slots_[i].eval.load(std::memory_order_relaxed);
        if (slot_ev == 0 || slot_ev == key)
            continue;
        peer |= eval_force_slots_[i].mask.load(std::memory_order_relaxed);
    }
    if (peer != 0)
        force_mask_peer_residual_total_.fetch_add(1, std::memory_order_relaxed);
    const auto agg = rebuild_force_mask_from_slots();
    if (out_residual)
        *out_residual = agg;
    return true;
}

std::uint64_t HotUpdateRegistry::force_jit_regions_mask_for_eval(void* eval_ptr) const noexcept {
    if (!eval_ptr)
        return force_jit_regions_mask_.load(std::memory_order_relaxed);
    const auto key = reinterpret_cast<std::uintptr_t>(eval_ptr);
    for (std::size_t i = 0; i < kEvalForceSlotCap; ++i) {
        if (eval_force_slots_[i].eval.load(std::memory_order_relaxed) == key)
            return eval_force_slots_[i].mask.load(std::memory_order_relaxed);
    }
    return 0;
}

std::uint64_t HotUpdateRegistry::force_mask_peer_residual_total() const noexcept {
    return force_mask_peer_residual_total_.load(std::memory_order_relaxed);
}

// Issue #2977: residual remount prefer (aura_jit_runtime.cpp) reads these
// via C ABI so the runtime TU does not include this header.
extern "C" std::uint64_t aura_hot_update_force_jit_regions_mask(void) {
    return aura::compiler::hot_update_registry().force_jit_regions_mask();
}

extern "C" std::uint64_t aura_hot_update_last_reemit_success_region_mask(void) {
    return aura::compiler::hot_update_registry().last_reemit_success_region_mask();
}

void HotUpdateRegistry::note_reemit_success_coverage(
    std::uint64_t covered_force_jit_bits) noexcept {
    // Sticky override applied on subsequent successes > 0 reemit calls
    // until wholesale clear / reset. Also stamp immediately so Agents
    // can read last-success mask before the next pipeline call.
    reemit_success_coverage_override_.store(covered_force_jit_bits, std::memory_order_relaxed);
    last_reemit_success_region_mask_.store(covered_force_jit_bits, std::memory_order_relaxed);
    stamp_eval_last_success(force_owner_tls(), covered_force_jit_bits);
    // Issue #3229: pipeline coverage is region-complete — drop hashed-name
    // define-id granularity so remount / re-promote stay #2978/#2895.
    // Issue #3976: clearing the precise set idles covered remount (not
    // a full named FIFO); residual tick + call-time MustDeopt own leftover.
    // Issue #4025: after heal clears define-active, arm quiet residual nudge.
    const bool define_was_active = relower_success_define_active();
    clear_relower_success_defines();
    if (define_was_active)
        aura_residual_remount_quiet_nudge();
}

// Issue #2949: production default only_covered partial re-promote.
// Priority (mirrors #2838 / #2946 production-default inject):
//   1. AURA_FORCE_JIT_REPROMOTE_ONLY_COVERED=0 → wholesale (opt-out)
//   2. AURA_FORCE_JIT_REPROMOTE_ONLY_COVERED=1 → only_covered (force)
//   3. sticky set via set_force_jit_repromote_only_covered_bits → sticky
//   4. Soft / AURA_SANDBOX=off → wholesale (#2502 unit ergonomics)
//   5. production_defaults_active → only_covered (#2949)
//   6. else wholesale
bool HotUpdateRegistry::resolve_force_jit_repromote_only_covered() const noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_FORCE_JIT_REPROMOTE_ONLY_COVERED);
    if (e != nullptr && e[0] == '0' && e[1] == '\0')
        return false;
    if (e != nullptr && e[0] == '1' && e[1] == '\0')
        return true;
    if (force_jit_repromote_only_covered_override_.load(std::memory_order_relaxed) != 0) {
        return force_jit_repromote_only_covered_bits_.load(std::memory_order_relaxed) != 0;
    }
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    if (sb != nullptr && sb[0] != '\0' && std::strcmp(sb, "off") == 0)
        return false;
    if (aura_production_defaults_active_probe() != 0)
        return true;
    return false;
}

void HotUpdateRegistry::set_force_jit_repromote_only_covered_bits(bool only_covered) noexcept {
    force_jit_repromote_only_covered_bits_.store(only_covered ? 1 : 0, std::memory_order_relaxed);
    force_jit_repromote_only_covered_override_.store(1, std::memory_order_relaxed);
}

bool HotUpdateRegistry::force_jit_repromote_only_covered_bits() const noexcept {
    return resolve_force_jit_repromote_only_covered();
}

std::uint64_t HotUpdateRegistry::force_jit_repromote_partial_total() const noexcept {
    return force_jit_repromote_partial_total_.load(std::memory_order_relaxed);
}

// ── Issue #2601: exhausted min-dirty retry closed loop ──
// Setters / getters (zero-cost reads; set is rare).
void HotUpdateRegistry::set_exhausted_min_dirty_retry_cap(std::uint32_t n) noexcept {
    exhausted_min_dirty_retry_attempts_cap_.store(n, std::memory_order_relaxed);
}

std::uint32_t HotUpdateRegistry::exhausted_min_dirty_retry_cap() const noexcept {
    return exhausted_min_dirty_retry_attempts_cap_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::set_exhausted_min_dirty_retry_backoff_ms(std::uint64_t ms) noexcept {
    exhausted_min_dirty_retry_backoff_ms_.store(ms, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::exhausted_min_dirty_retry_backoff_ms() const noexcept {
    return exhausted_min_dirty_retry_backoff_ms_.load(std::memory_order_relaxed);
}

std::uint32_t HotUpdateRegistry::exhausted_min_dirty_retry_attempts_left() const noexcept {
    return exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::exhausted_min_dirty_retry_last_at_ms() const noexcept {
    return exhausted_min_dirty_retry_last_at_ms_.load(std::memory_order_relaxed);
}

std::uint8_t HotUpdateRegistry::exhausted_min_dirty_retry_last_reason() const noexcept {
    return exhausted_min_dirty_retry_last_reason_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::aot_exhausted_min_dirty_retry_total() const noexcept {
    return aot_exhausted_min_dirty_retry_total_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::aot_exhausted_min_dirty_retry_success_total() const noexcept {
    return aot_exhausted_min_dirty_retry_success_total_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::aot_exhausted_min_dirty_retry_storm_skip_total() const noexcept {
    return aot_exhausted_min_dirty_retry_storm_skip_total_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::aot_exhausted_min_dirty_retry_cap_hit_total() const noexcept {
    return aot_exhausted_min_dirty_retry_cap_hit_total_.load(std::memory_order_relaxed);
}

// Issue #2601 AC2: policy knob.
void HotUpdateRegistry::set_force_jit_repromote_allow_pending_idle_when_force_jit_covered(
    bool allow) noexcept {
    force_jit_repromote_allow_pending_idle_when_force_jit_covered_.store(allow ? 1 : 0,
                                                                         std::memory_order_relaxed);
}

bool HotUpdateRegistry::force_jit_repromote_allow_pending_idle_when_force_jit_covered()
    const noexcept {
    return force_jit_repromote_allow_pending_idle_when_force_jit_covered_.load(
               std::memory_order_relaxed) != 0;
}

// Issue #2601: pure decision helper. Caller (bridge) reads this and
// dispatches based on the outcome. Zero-cost when force_jit_regions_mask_
// is 0 (idle path) — short-circuits on the first load.
HotUpdateRegistry::ExhaustedMinDirtyRetryDecision
HotUpdateRegistry::decide_exhausted_min_dirty_retry() const noexcept {
    if (force_jit_regions_mask_.load(std::memory_order_relaxed) == 0)
        return ExhaustedMinDirtyRetryDecision::NoForceJit;
    const auto attempts_left =
        exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed);
    if (attempts_left == 0)
        return ExhaustedMinDirtyRetryDecision::NoAttemptsLeft;
    const auto last_at = exhausted_min_dirty_retry_last_at_ms_.load(std::memory_order_relaxed);
    if (last_at != 0) {
        const auto now = steady_ms_now();
        const auto backoff = exhausted_min_dirty_retry_backoff_ms_.load(std::memory_order_relaxed);
        if (now < last_at || (now - last_at) < backoff)
            return ExhaustedMinDirtyRetryDecision::BackoffNotElapsed;
    }
    if (current_storm_level() != StormLevel::None)
        return ExhaustedMinDirtyRetryDecision::StormActive;
    if (hard_storm_active())
        return ExhaustedMinDirtyRetryDecision::StormActive;
    return ExhaustedMinDirtyRetryDecision::Retry;
}

// Issue #2601: consume one retry attempt. Single bookkeeping site —
// CAS loop on attempts_left, then stamp last_at_ms.
void HotUpdateRegistry::consume_exhausted_min_dirty_retry_attempt() noexcept {
    auto attempts_left = exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed);
    while (attempts_left > 0) {
        if (exhausted_min_dirty_retry_attempts_left_.compare_exchange_weak(
                attempts_left, attempts_left - 1, std::memory_order_relaxed))
            break;
    }
    exhausted_min_dirty_retry_last_at_ms_.store(steady_ms_now(), std::memory_order_relaxed);
}

// Issue #2601: test isolation. Clear retry state + counters without
// touching force_jit_regions_mask_ (use on_reload_success for that).
void HotUpdateRegistry::reset_exhausted_min_dirty_retry_for_test() noexcept {
    exhausted_min_dirty_retry_attempts_left_.store(0, std::memory_order_relaxed);
    exhausted_min_dirty_retry_attempts_cap_.store(3, std::memory_order_relaxed);
    exhausted_min_dirty_retry_backoff_ms_.store(100, std::memory_order_relaxed);
    exhausted_min_dirty_retry_last_at_ms_.store(0, std::memory_order_relaxed);
    exhausted_min_dirty_retry_last_reason_.store(0, std::memory_order_relaxed);
    aot_exhausted_min_dirty_retry_total_.store(0, std::memory_order_relaxed);
    aot_exhausted_min_dirty_retry_success_total_.store(0, std::memory_order_relaxed);
    aot_exhausted_min_dirty_retry_storm_skip_total_.store(0, std::memory_order_relaxed);
    aot_exhausted_min_dirty_retry_cap_hit_total_.store(0, std::memory_order_relaxed);
    force_jit_repromote_allow_pending_idle_when_force_jit_covered_.store(0,
                                                                         std::memory_order_relaxed);
}

void HotUpdateRegistry::on_reload_rollback(AotReloadFail reason) noexcept {
    aot_reload_rollback_.fetch_add(1, std::memory_order_relaxed);
    // Issue #2502: any fail in the window breaks the clean-success streak.
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    last_aot_reload_fail_reason_.store(static_cast<std::uint8_t>(reason),
                                       std::memory_order_release);
    switch (reason) {
        case AotReloadFail::Dlopen:
            aot_reload_fail_dlopen_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Version:
            aot_reload_fail_version_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Region:
            aot_reload_fail_region_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Defuse:
            aot_reload_fail_defuse_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Env:
            aot_reload_fail_env_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Linear:
            aot_reload_fail_linear_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Staging:
            aot_reload_fail_staging_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Other:
            aot_reload_fail_other_.fetch_add(1, std::memory_order_relaxed);
            break;
        case AotReloadFail::Ok:
            // Success path uses on_reload_success() instead — Ok here is
            // a no-op (no counter to bump).
            break;
    }
    // Issue #2982: Staging/Dlopen ops surface. Soft: last_reason only
    // (zero extra stores). Production: kind + optional one deferred
    // Staging retry. Dlopen never auto-retries (path/errno only).
    if (aura_production_defaults_active_probe() == 0)
        return;
    if (reason == AotReloadFail::Staging) {
        last_ops_fail_kind_.store(1, std::memory_order_relaxed);
        if (last_staging_detail_.load(std::memory_order_relaxed) == 0)
            last_staging_detail_.store(1, std::memory_order_relaxed); // handshake default
        // One boundary-tick deferred retry per policy window (#2249
        // max_reemit stays 2; this is eligibility + schedule, not a
        // second dlopen). Storm ≥ Global skips schedule.
        const auto storm = static_cast<std::uint64_t>(current_storm_level());
        if (storm >= 2) {
            staging_retry_eligible_.store(0, std::memory_order_relaxed);
        } else if (staging_retry_window_armed_.load(std::memory_order_relaxed) == 0) {
            staging_retry_eligible_.store(1, std::memory_order_relaxed);
            deferred_reemit_pending_v2_.store(1, std::memory_order_relaxed);
            staging_retry_scheduled_total_.fetch_add(1, std::memory_order_relaxed);
            staging_retry_window_armed_.store(1, std::memory_order_relaxed);
        }
        // Window already armed: keep eligible=1, do not schedule again.
    } else if (reason == AotReloadFail::Dlopen) {
        last_ops_fail_kind_.store(2, std::memory_order_relaxed);
        staging_retry_eligible_.store(0, std::memory_order_relaxed);
    } else {
        last_ops_fail_kind_.store(0, std::memory_order_relaxed);
        staging_retry_eligible_.store(0, std::memory_order_relaxed);
    }
}

void HotUpdateRegistry::on_reload_rollback() noexcept {
    aot_reload_rollback_.fetch_add(1, std::memory_order_relaxed);
    // Issue #2502: any fail in the window breaks the clean-success streak.
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    last_aot_reload_fail_reason_.store(static_cast<std::uint8_t>(AotReloadFail::Other),
                                       std::memory_order_release);
    aot_reload_fail_other_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::note_ops_fail_dlopen(std::uint64_t path_hash,
                                             std::int32_t errno_class) noexcept {
    // Soft: caller must not invoke (bridge gates). Store is production-only
    // extra path surface — still a relaxed write when called.
    last_dlopen_path_hash_.store(path_hash, std::memory_order_relaxed);
    last_dlopen_errno_class_.store(errno_class, std::memory_order_relaxed);
}

void HotUpdateRegistry::note_ops_fail_staging(std::uint64_t detail_hash) noexcept {
    last_staging_detail_.store(detail_hash == 0 ? 1 : detail_hash, std::memory_order_relaxed);
}

std::uint8_t HotUpdateRegistry::last_ops_fail_kind() const noexcept {
    return last_ops_fail_kind_.load(std::memory_order_relaxed);
}
std::uint64_t HotUpdateRegistry::last_dlopen_path_hash() const noexcept {
    return last_dlopen_path_hash_.load(std::memory_order_relaxed);
}
std::int32_t HotUpdateRegistry::last_dlopen_errno_class() const noexcept {
    return last_dlopen_errno_class_.load(std::memory_order_relaxed);
}
std::uint64_t HotUpdateRegistry::last_staging_detail() const noexcept {
    return last_staging_detail_.load(std::memory_order_relaxed);
}
std::uint8_t HotUpdateRegistry::staging_retry_eligible() const noexcept {
    return staging_retry_eligible_.load(std::memory_order_relaxed);
}
std::uint64_t HotUpdateRegistry::staging_retry_scheduled_total() const noexcept {
    return staging_retry_scheduled_total_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_ops_fail_surface_for_test() noexcept {
    last_ops_fail_kind_.store(0, std::memory_order_relaxed);
    last_dlopen_path_hash_.store(0, std::memory_order_relaxed);
    last_dlopen_errno_class_.store(0, std::memory_order_relaxed);
    last_staging_detail_.store(0, std::memory_order_relaxed);
    staging_retry_eligible_.store(0, std::memory_order_relaxed);
    staging_retry_window_armed_.store(0, std::memory_order_relaxed);
    staging_retry_scheduled_total_.store(0, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_force_jit_for_reason(AotReloadFail reason) noexcept {
    // Issue #2232: visible Agent-facing callback when reload policy
    // exhausts multi-round reemit and falls back to JIT-only. Slot
    // invalidation is deferred; counters make the decision observable.
    force_jit_for_reason_total_.fetch_add(1, std::memory_order_relaxed);
    last_force_jit_reason_.store(static_cast<std::uint8_t>(reason), std::memory_order_release);
    // Issue #2367: stamp epoch_notify_ progress at fall-back so agents
    // can correlate force-JIT reason with the last recovery epoch.
    last_force_jit_at_epoch_notify_.store(epoch_notify_.load(std::memory_order_relaxed),
                                          std::memory_order_relaxed);
    // Issue #2927: set only the mapped group bit (Version|Defuse→0,
    // Env→1, Linear→2, Region|Staging→3, Dlopen|Other→4). Never silent
    // full-mask; Ok maps to zero bits (no fetch_or). Agents query
    // force_jit_regions_mask via query:reload-recovery-state.
    const auto bit_index = aot_reload_fail_to_force_jit_bit_index(reason);
    last_force_jit_mapped_bit_.store(bit_index, std::memory_order_relaxed);
    const auto bit_mask = aot_reload_fail_to_force_jit_mask(reason);
    std::uint64_t new_mask = 0;
    if (bit_mask != 0) {
        const auto prev_mask =
            force_jit_regions_mask_.fetch_or(bit_mask, std::memory_order_relaxed);
        new_mask = prev_mask | bit_mask;
        // Issue #3636: stamp the first-armed watermark for newly set bits.
        note_force_bits_armed(prev_mask, new_mask);
        or_eval_force_bit(force_owner_tls(), bit_mask);
    } else {
        new_mask = force_jit_regions_mask_.load(std::memory_order_relaxed);
    }
    // attempts_left exhausted on fall-back (matches the policy_for()
    // loop terminal condition in aura_jit_bridge.cpp).
    attempts_left_.store(0, std::memory_order_relaxed);
    last_aot_reload_fail_reason_.store(static_cast<std::uint8_t>(reason),
                                       std::memory_order_release);
    // Issue #2502: new force-JIT reason resets the re-promote streak
    // (window must rebuild after demotion recurrence).
    force_jit_stable_successes_.store(0, std::memory_order_relaxed);
    // Issue #2845: re-stamp AotReloadConsistencyProof so Agents never
    // observe would_allow_native=true (or a stale pre-demotion force
    // mask) after Env/Linear/Version exhaust → force-JIT. Uses the sole
    // fail-path helper (would_allow_native=false + matching registry mask).
    stamp_aot_reload_consistency_proof_fail_after_force_jit(static_cast<std::uint8_t>(reason),
                                                            new_mask);
}

void HotUpdateRegistry::on_exhausted_min_dirty_queue(AotReloadFail reason) noexcept {
    // Issue #2544 / #2927: minimal dirty set from last fail reason —
    // same stable group-bit encoding as force_jit_regions_mask_
    // (aot_reload_fail_to_force_jit_mask). Cascade trigger marks
    // "reemit wanted" for agents + cascade path without a full-module
    // dirty fan-out.
    const auto mask = aot_reload_fail_to_force_jit_mask(reason);
    on_region_mask_from_dirty(mask);
    on_cascade_reemit_trigger(/*candidates_hint=*/1);
    // Issue #2601: seed retry closed loop. attempts_left = cap (default 3),
    // last_reason = reason, last_at_ms = 0 (the first retry is ready
    // immediately when storm clears — no backoff on the first attempt).
    // Subsequent retries await a steady_ms_now() >= last_at + backoff_ms.
    const auto cap = exhausted_min_dirty_retry_attempts_cap_.load(std::memory_order_relaxed);
    if (cap > 0) {
        exhausted_min_dirty_retry_attempts_left_.store(cap, std::memory_order_relaxed);
        exhausted_min_dirty_retry_last_reason_.store(static_cast<std::uint8_t>(reason),
                                                     std::memory_order_relaxed);
        exhausted_min_dirty_retry_last_at_ms_.store(0, std::memory_order_relaxed);
    }
}

void HotUpdateRegistry::on_live_closure_remap(std::uint64_t count) noexcept {
    if (count == 0)
        return;
    live_closure_remap_.fetch_add(count, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_region_mask_adapt_clear(std::uint64_t /*region*/) noexcept {
    region_mask_adapt_clears_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_region_mask_adapt_restore(std::uint64_t /*region*/) noexcept {
    region_mask_adapt_restores_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_region_mask_from_dirty(std::uint64_t mask) noexcept {
    region_mask_from_dirty_total_.fetch_add(1, std::memory_order_relaxed);
    last_region_mask_from_dirty_.store(mask, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_cascade_reemit_trigger(std::uint64_t /*candidates_hint*/) noexcept {
    cascade_reemit_trigger_total_.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2014 / #2132: sliding-window deopt rate. Under threshold this is:
//   1× fetch_add (observed) + 1× load start + 1× load window + branch.
// Clock is read only when the window may have rolled or on first deopt.
// Soft storm (threshold) sets reemit_throttled_; hard ceiling (default 4×)
// sets hard_storm_active_ so critical-region bypass is disabled.
void HotUpdateRegistry::on_stale_deopt() noexcept {
    deopt_observed_total_.fetch_add(1, std::memory_order_relaxed);

    const std::uint64_t window_ms = deopt_storm_window_ms_.load(std::memory_order_relaxed);
    const std::uint64_t threshold = deopt_storm_threshold_.load(std::memory_order_relaxed);
    // Defensive: zero window/threshold means detection disabled (zero overhead path).
    if (window_ms == 0 || threshold == 0)
        return;

    const std::uint64_t now = steady_ms_now();
    std::uint64_t start = deopt_window_start_ms_.load(std::memory_order_relaxed);

    if (start == 0 || now < start || (now - start) >= window_ms) {
        // Open a new window. Concurrent openers may race; last writer wins
        // on start, and counts restart — acceptable for rate estimation.
        deopt_window_start_ms_.store(now, std::memory_order_relaxed);
        deopt_window_count_.store(1, std::memory_order_relaxed);
        // Fresh window clears reemit throttle so recovery can proceed.
        reemit_throttled_.store(false, std::memory_order_relaxed);
        hard_storm_active_.store(false, std::memory_order_relaxed);
        return;
    }

    const std::uint64_t n = deopt_window_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n < threshold)
        return;

    // Trip soft throttle for the remainder of this window.
    reemit_throttled_.store(true, std::memory_order_relaxed);
    // Count storm once when the threshold is first crossed.
    if (n == threshold) {
        deopt_storm_detected_.fetch_add(1, std::memory_order_relaxed);
        notify_deopt_storm_locked(n, window_ms);
    }

    // Issue #2132: hard ceiling — no critical bypass once crossed.
    std::uint64_t hard_thr = hard_deopt_storm_threshold_.load(std::memory_order_relaxed);
    if (hard_thr == 0) {
        // Auto: 4× soft threshold (at least soft+1).
        hard_thr = threshold * 4;
        if (hard_thr <= threshold)
            hard_thr = threshold + 1;
    }
    if (n >= hard_thr) {
        const bool was = hard_storm_active_.exchange(true, std::memory_order_relaxed);
        if (!was)
            hard_storm_detected_.fetch_add(1, std::memory_order_relaxed);
    }
}

bool HotUpdateRegistry::should_throttle_reemit() const noexcept {
    // Process-global soft (or hard) storm flag — StormLevel / legacy callers.
    return reemit_throttled_.load(std::memory_order_relaxed) ||
           hard_storm_active_.load(std::memory_order_relaxed);
}

bool HotUpdateRegistry::is_critical_region(std::uint64_t region_or_priority) const noexcept {
    const auto mask = critical_region_mask_.load(std::memory_order_relaxed);
    return mask != 0 && region_or_priority != 0 && (region_or_priority & mask) != 0;
}

bool HotUpdateRegistry::hard_storm_active() const noexcept {
    return hard_storm_active_.load(std::memory_order_relaxed);
}

bool HotUpdateRegistry::should_throttle_reemit(std::uint64_t region_or_priority) const noexcept {
    // Issue #2132: hard ceiling always throttles (critical cannot bypass).
    if (hard_storm_active_.load(std::memory_order_relaxed))
        return true;
    const auto mode = storm_isolation_mode();
    if (mode == StormIsolation::Global) {
        if (!reemit_throttled_.load(std::memory_order_relaxed))
            return false;
        // Soft storm: critical region / priority bits may still reemit.
        if (is_critical_region(region_or_priority))
            return false;
        return true;
    }
    // Issue #2236 / #2370: PerRegion + PerEval. Critical bypass first
    // (still global per #2132). Then read this region's window; under
    // PerEval fold TLS storm eval context into the key (#2370).
    if (is_critical_region(region_or_priority))
        return false;
    std::uint64_t key = region_or_priority;
    if (mode == StormIsolation::PerEval) {
        const auto eval_key = reinterpret_cast<std::uintptr_t>(aura_get_storm_eval_context());
        key = (eval_key << 16) ^ region_or_priority;
        if (key == 0)
            key = 1;
    }
    RegionWindow* w = nullptr;
    {
        // Issue #2316: wire HotUpdateRegistry region_windows_mtx_
        // acquisition to lock_order audit (Level::HotUpdate rank).
        (void)::aura::compiler::lock_order::on_acquire(
            ::aura::compiler::lock_order::Level::HotUpdate, __builtin_FILE(), __builtin_LINE());
        std::scoped_lock<std::mutex> lock(region_windows_mtx_);
        auto it = region_windows_.find(key);
        if (it != region_windows_.end() && it->second)
            w = it->second.get();
    }
    if (!w)
        return reemit_throttled_.load(std::memory_order_relaxed);
    if (w->hard_throttled_.load(std::memory_order_relaxed))
        return true;
    return w->soft_throttled_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::on_reemit_throttled() noexcept {
    on_reemit_throttled(ThrottleReason::Global);
}

void HotUpdateRegistry::on_reemit_throttled(ThrottleReason reason) noexcept {
    reemit_throttle_skips_.fetch_add(1, std::memory_order_relaxed);
    switch (reason) {
        case ThrottleReason::Global:
            reemit_throttle_skips_global_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ThrottleReason::Region:
            reemit_throttle_skips_region_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ThrottleReason::Hard:
            reemit_throttle_skips_hard_.fetch_add(1, std::memory_order_relaxed);
            break;
        case ThrottleReason::CriticalBypass:
            // Not a skip — use on_reemit_critical_bypass instead.
            break;
    }
}

void HotUpdateRegistry::on_reemit_critical_bypass() noexcept {
    reemit_critical_bypass_.fetch_add(1, std::memory_order_relaxed);
    // Issue #3812: arm one-shot so opt-in covered remount policy can
    // attribute this soft-Global success (default policy still denies).
    critical_bypass_remount_armed_.store(true, std::memory_order_relaxed);
}

bool HotUpdateRegistry::allow_critical_bypass_sync_covered_remount() const noexcept {
    return allow_critical_bypass_sync_covered_remount_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::set_allow_critical_bypass_sync_covered_remount(bool allow) noexcept {
    allow_critical_bypass_sync_covered_remount_.store(allow, std::memory_order_relaxed);
}

bool HotUpdateRegistry::critical_bypass_remount_armed() const noexcept {
    return critical_bypass_remount_armed_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::clear_critical_bypass_remount_armed() noexcept {
    critical_bypass_remount_armed_.store(false, std::memory_order_relaxed);
}

// Issue #3636: stamp the first-armed watermark for every force bit that
// transitioned 0→1. Residual / aggregate re-stores of already-set bits
// keep the original arm time (only true 0→1 transitions re-stamp).
void HotUpdateRegistry::note_force_bits_armed(const std::uint64_t old_mask,
                                              const std::uint64_t new_mask) noexcept {
    const auto armed = new_mask & ~old_mask;
    if (armed == 0)
        return;
    const auto now = steady_ms_now();
    for (std::uint64_t bit = 0; bit < 64; ++bit) {
        if (((armed >> bit) & 1ULL) == 0)
            continue;
        region_force_first_armed_ms_[bit].store(now, std::memory_order_relaxed);
    }
}

std::uint64_t
HotUpdateRegistry::region_force_first_armed_ms(const std::uint64_t bit_index) const noexcept {
    if (bit_index >= 64)
        return 0;
    return region_force_first_armed_ms_[bit_index].load(std::memory_order_relaxed);
}

// Advisory: max age across set force bits (0 when none watermarked).
std::uint64_t HotUpdateRegistry::max_region_force_age_ms() const noexcept {
    const auto mask = force_jit_regions_mask_.load(std::memory_order_relaxed);
    if (mask == 0)
        return 0;
    const auto now = steady_ms_now();
    std::uint64_t max_age = 0;
    for (std::uint64_t bit = 0; bit < 64; ++bit) {
        if (((mask >> bit) & 1ULL) == 0)
            continue;
        const auto armed = region_force_first_armed_ms_[bit].load(std::memory_order_relaxed);
        if (armed == 0)
            continue; // armed before the feature landed — no watermark
        const auto age = now > armed ? now - armed : 0;
        if (age > max_age)
            max_age = age;
    }
    return max_age;
}

void HotUpdateRegistry::note_throttle_cause_mask(const std::uint64_t mask) noexcept {
    reemit_throttle_cause_mask_.store(mask, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::reemit_throttle_cause_mask() const noexcept {
    return reemit_throttle_cause_mask_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::bump_reemit_soft_storm_region_skips(const std::uint64_t n) noexcept {
    if (n != 0)
        reemit_soft_storm_region_skips_.fetch_add(n, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::reemit_soft_storm_region_skips() const noexcept {
    return reemit_soft_storm_region_skips_.load(std::memory_order_relaxed);
}

// Issue #2236 / #2370: StormIsolation mode setter / getter. Default =
// Global (process-wide window). PerRegion = per-region windows (cap 64).
// PerEval (#2370): per-eval windows keyed by TLS storm eval context
// (aura_set_storm_eval_context); SpecJIT isolation epoch is per-controller.
void HotUpdateRegistry::set_storm_isolation_mode(StormIsolation mode) noexcept {
    storm_isolation_mode_.store(static_cast<std::uint8_t>(mode), std::memory_order_relaxed);
}

HotUpdateRegistry::StormIsolation HotUpdateRegistry::storm_isolation_mode() const noexcept {
    return static_cast<StormIsolation>(storm_isolation_mode_.load(std::memory_order_relaxed));
}

// Issue #2274: cap overflow bumper + getter impls.
void HotUpdateRegistry::bump_deopt_storm_region_overflow_total() noexcept {
    deopt_storm_region_overflow_total_.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deopt_storm_region_overflow_total() const noexcept {
    return deopt_storm_region_overflow_total_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::storm_isolation_region_count() const noexcept {
    std::scoped_lock<std::mutex> lock(region_windows_mtx_);
    return static_cast<std::uint64_t>(region_windows_.size());
}

std::uint64_t HotUpdateRegistry::deopt_storm_region_last_id() const noexcept {
    return deopt_storm_region_last_id_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deopt_storm_region_detected_total() const noexcept {
    return deopt_storm_region_detected_total_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_region_storm_windows_for_test() noexcept {
    std::scoped_lock<std::mutex> lock(region_windows_mtx_);
    region_windows_.clear();
    deopt_storm_region_last_id_.store(0, std::memory_order_relaxed);
    // deopt_storm_region_detected_total_ is cumulative lifetime count — keep.
}

void HotUpdateRegistry::test_pump_deopt_for_region(std::uint64_t region, std::uint64_t n) noexcept {
    if (n == 0)
        return;
    // Region 0 is the process-global window (AC2 Global mode).
    if (region == 0) {
        for (std::uint64_t i = 0; i < n; ++i)
            on_stale_deopt();
        return;
    }
    const auto threshold = deopt_storm_threshold_.load(std::memory_order_relaxed);
    const auto window_ms = deopt_storm_window_ms_.load(std::memory_order_relaxed);
    if (window_ms == 0 || threshold == 0)
        return;
    auto hard_thr = hard_deopt_storm_threshold_.load(std::memory_order_relaxed);
    if (hard_thr == 0) {
        hard_thr = threshold * 4;
        if (hard_thr <= threshold)
            hard_thr = threshold + 1;
    }
    deopt_observed_total_.fetch_add(n, std::memory_order_relaxed);
    std::scoped_lock<std::mutex> lock(region_windows_mtx_);
    auto it = region_windows_.find(region);
    if (it == region_windows_.end()) {
        if (region_windows_.size() >= kStormIsolationRegionCap)
            return; // overflow → drop (matches issue AC2 "Cap map size; overflow falls back to
                    // global")
        it = region_windows_.emplace(region, std::make_unique<RegionWindow>()).first;
    }
    if (!it->second)
        return;
    feed_region_deopt_locked(*it->second, n, threshold, window_ms, hard_thr, region);
}

bool HotUpdateRegistry::feed_region_deopt_locked(RegionWindow& w, std::uint64_t n,
                                                 std::uint64_t threshold, std::uint64_t window_ms,
                                                 std::uint64_t hard_thr,
                                                 std::uint64_t region) noexcept {
    const auto now = steady_ms_now();
    auto start = w.window_start_ms_.load(std::memory_order_relaxed);
    if (start == 0 || now < start || (now - start) >= window_ms) {
        w.window_start_ms_.store(now, std::memory_order_relaxed);
        w.window_count_.store(n, std::memory_order_relaxed);
        // Batch pump / first-window n may already be >= threshold
        // (test_pump_deopt_for_region(A, 5) with threshold 3).
        const bool trip = n >= threshold;
        w.soft_throttled_.store(trip, std::memory_order_relaxed);
        w.hard_throttled_.store(n >= hard_thr, std::memory_order_relaxed);
        if (trip) {
            deopt_storm_region_detected_total_.fetch_add(1, std::memory_order_relaxed);
            deopt_storm_region_last_id_.store(region, std::memory_order_relaxed);
        }
        return trip;
    }
    const auto cnt = w.window_count_.fetch_add(n, std::memory_order_relaxed) + n;
    if (cnt < threshold)
        return false;
    if (cnt >= threshold && (cnt - n) < threshold) {
        // First crossing of the soft threshold for this window.
        w.soft_throttled_.store(true, std::memory_order_relaxed);
        deopt_storm_region_detected_total_.fetch_add(1, std::memory_order_relaxed);
        deopt_storm_region_last_id_.store(region, std::memory_order_relaxed);
    }
    if (cnt >= hard_thr)
        w.hard_throttled_.store(true, std::memory_order_relaxed);
    return true;
}

// Issue #2236 / #2370: region/eval-aware feed. Global → process-wide
// window. PerRegion → per-region window. PerEval (#2370) → per-eval
// window keyed by (TLS storm eval context XOR region) so concurrent
// evals do not share sliding windows.
void HotUpdateRegistry::on_stale_deopt(std::uint64_t region) noexcept {
    const auto mode = storm_isolation_mode();
    if (mode == StormIsolation::Global || region == 0) {
        on_stale_deopt();
        return;
    }
    // Issue #2370: under PerEval, fold TLS eval context into the key so
    // two evals using the same region id do not share a storm window.
    if (mode == StormIsolation::PerEval) {
        const auto eval_key = reinterpret_cast<std::uintptr_t>(aura_get_storm_eval_context());
        // Mix eval identity into the high bits; keep region in low bits.
        region = (eval_key << 16) ^ region;
        if (region == 0)
            region = 1; // avoid Global fallback for empty TLS
    }
    const auto threshold = deopt_storm_threshold_.load(std::memory_order_relaxed);
    const auto window_ms = deopt_storm_window_ms_.load(std::memory_order_relaxed);
    if (window_ms == 0 || threshold == 0)
        return; // detection disabled
    auto hard_thr = hard_deopt_storm_threshold_.load(std::memory_order_relaxed);
    if (hard_thr == 0) {
        hard_thr = threshold * 4;
        if (hard_thr <= threshold)
            hard_thr = threshold + 1;
    }
    deopt_observed_total_.fetch_add(1, std::memory_order_relaxed);
    std::scoped_lock<std::mutex> lock(region_windows_mtx_);
    auto it = region_windows_.find(region);
    if (it == region_windows_.end()) {
        if (region_windows_.size() >= kStormIsolationRegionCap) {
            // Issue #2274: cap overflow counter (Agent-visible fallback to global).
            bump_deopt_storm_region_overflow_total();
            // Overflow: skip per-region entry (cap); callers use Global path.
            return;
        }
        it = region_windows_.emplace(region, std::make_unique<RegionWindow>()).first;
    }
    if (!it->second)
        return;
    feed_region_deopt_locked(*it->second, 1, threshold, window_ms, hard_thr, region);
}

// Issue #2094: ShapeProfiler publishes its deopt_storm_active state
// here so current_storm_level() can OR both detectors without
// importing shape_profiler.h. Tests can call this directly to
// simulate shape-only storms (AC2) without spinning up the
// profile machinery.
void HotUpdateRegistry::set_shape_storm_active(bool active) noexcept {
    shape_storm_active_.store(active, std::memory_order_release);
}

bool HotUpdateRegistry::shape_storm_active() const noexcept {
    return shape_storm_active_.load(std::memory_order_acquire);
}

// Issue #3070: one default-threshold window of consults after storm exit.
static constexpr std::uint32_t kStormExitForceFullConsults = 8;

bool HotUpdateRegistry::storm_exit_force_full_active() noexcept {
    const auto now = static_cast<std::uint8_t>(current_storm_level());
    const auto prev = hysteresis_prev_storm_level_.exchange(now, std::memory_order_acq_rel);
    const bool lost_global = (prev & 2u) != 0 && (now & 2u) == 0;
    if (now == 0 && prev != 0) {
        // Issue #3515: Shape→None arms even when deopt_window_count==0
        // (previously `had_shape && win>0` skipped the cooldown).
        storm_exit_force_full_remaining_.store(kStormExitForceFullConsults,
                                               std::memory_order_release);
        storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_release);
        // Issue #4255: Shape cleared — Shape-widen suppress latch drops.
        storm_exit_suppress_shape_widen_.store(0, std::memory_order_release);
        // Issue #3101: on storm exit (Both/Global → None or Shape → None
        // with prior window), clear the partial_relower_threshold_forced
        // flag so the adaptive threshold can re-tighten from the existing
        // cost-history atomics. Without this clear, the forced flag
        // freezes the threshold at a storm-era (often higher) value, and
        // the force-full exit window ending flips back to a now-stale
        // partial → oscillation under high-freq self-mod. Production/Full
        // only (Soft/Off stays zero-cost — the flag was never forced
        // there in practice).
        if (aura::compiler::typed_audit::should_hard_reject_soft_sibling()) {
            // C-linkage accessor declared in ir_cache_pure.ixx; the call
            // is one cheap store (atomic_bool relaxed) when the flag was
            // set, zero work otherwise.
            aura_clear_partial_relower_threshold_force();
        }
        // Issue #3649: the storm-exit edge must not leave residual
        // coverage-verify waiting for the #3096 256-exit belt — drive one
        // maybe_coverage_verify_min_dirty here (storm already stopped, the
        // in-function storm skip cannot fire). Production/Full only (same
        // probe as the #3101 clear above — Soft/Off zero-cost); residual==0
        // is the function's idle no-op. The hysteresis exchange above makes
        // this branch single-shot per exit edge (no double-drive).
        if (aura::compiler::typed_audit::should_hard_reject_soft_sibling() &&
            residual_force_mask() != 0) {
            (void)maybe_coverage_verify_min_dirty();
        }
    } else if (lost_global && now != 0) {
        // Issue #3515: Both→Shape (deopt throttle drops, Shape stays)
        // skipped #3070 because now!=0. Refresh the 8-consult force-full
        // window and apply it while Shape is still on so partial↔full
        // cannot flip on consecutive mutates. None→Shape (#3163) does
        // not set apply_while_non_none — Shape-only widen stays (#2212).
        storm_exit_force_full_remaining_.store(kStormExitForceFullConsults,
                                               std::memory_order_release);
        storm_exit_force_full_apply_while_non_none_.store(1, std::memory_order_release);
        // Issue #4255: arm Shape-widen suppress for the post-hysteresis
        // Shape-still window (cleared on Shape→None or quiet deopt floor).
        storm_exit_suppress_shape_widen_.store(1, std::memory_order_release);
    } else if (now != 0 && prev == 0) {
        // Issue #3163: storm entry edge (None → non-None) refreshes the
        // hysteresis window so alternating Shape↔Global storms get a full
        // hysteresis on each exit instead of short-oscillating between a
        // decremented counter and a new storm entry. Without this refresh,
        // Shape exits, counter decrements over a few consults, a Global
        // storm enters, Global exits → counter might already be at 0 → no
        // hysteresis applied → decision flips partial↔full on consecutive
        // mutates despite each individual gate being correct.
        storm_exit_force_full_remaining_.store(kStormExitForceFullConsults,
                                               std::memory_order_release);
        storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_release);
    }
    const bool apply_while_non_none =
        storm_exit_force_full_apply_while_non_none_.load(std::memory_order_acquire) != 0;
    if (now != 0 && !apply_while_non_none)
        return false;
    auto left = storm_exit_force_full_remaining_.load(std::memory_order_acquire);
    while (left > 0) {
        if (storm_exit_force_full_remaining_.compare_exchange_weak(
                left, left - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            // Issue #4255: do not clear apply_while_non_none on the last
            // nominal consult while Shape still holds — quiet floor /
            // Shape→None clear it so Shape-widen cannot re-arm on expiry.
            if (left == 1 && now == 0)
                storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_release);
            return true;
        }
    }
    // Issue #4255: Both→Shape window expired while Shape remains.
    // Keep force-full until a quiet deopt floor holds, then clear
    // suppress so prefer_partial_under_shape_storm may widen again.
    if (apply_while_non_none && now != 0) {
        if (!storm_exit_quiet_deopt_floor_())
            return true;
        storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_release);
        storm_exit_suppress_shape_widen_.store(0, std::memory_order_release);
        return false;
    }
    storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_release);
    return false;
}

// Issue #4255: quiet floor for post-Both→Shape Shape-widen re-arm.
// deopt_window_count must sit below max(1, soft_thr/10) so near-
// threshold Global flicker cannot immediately re-trip after hysteresis.
bool HotUpdateRegistry::storm_exit_quiet_deopt_floor_() const noexcept {
    const auto deopts = deopt_window_count_.load(std::memory_order_relaxed);
    const auto thr = deopt_storm_threshold_.load(std::memory_order_relaxed);
    // Quiet = at or below 10% of soft Global threshold (min 1 when thr>0).
    const std::uint64_t floor = (thr == 0) ? 0 : ((thr / 10) > 0 ? (thr / 10) : 1);
    return deopts <= floor;
}

// Issue #2302: accessor for the 5-field ReloadRecovery state.
// Reads all 5 atomics in a single sweep so the query primitive
// gets a coherent view (relaxed loads — safe because the
// individual atomics are independently meaningful even if
// temporally skewed across the 5 reads; queries are advisory).
HotUpdateRegistry::ReloadRecoveryState HotUpdateRegistry::reload_recovery_state() const noexcept {
    ReloadRecoveryState s;
    s.attempts_left = attempts_left_.load(std::memory_order_relaxed);
    s.force_jit_regions_mask = force_jit_regions_mask_.load(std::memory_order_relaxed);
    s.last_reason = last_aot_reload_fail_reason_.load(std::memory_order_relaxed);
    s.pending_dirty_count = pending_dirty_count_.load(std::memory_order_relaxed);
    s.deferred_reemit_pending = deferred_reemit_pending_v2_.load(std::memory_order_relaxed);
    return s;
}

// Issue #2302: C-linkage reader for the pending-dirty count
// (Agent dashboard / linter helpers).
extern "C" std::uint64_t aura_hot_update_recovery_pending_dirty_total_v_read(void) {
    return aura::compiler::hot_update_registry().pending_dirty_count();
}

// Issue #2367: agent-facing ReloadRecovery snapshot. Pure relaxed
// atomic loads — free when idle (no alloc, no locks). recovery_active
// collapses "is anything pending?" into a single branch key.
extern "C" void aura_hot_update_reload_recovery_get_snapshot(aura_reload_recovery_snapshot* out) {
    if (!out)
        return;
    auto& reg = aura::compiler::hot_update_registry();
    const auto rs = reg.reload_recovery_state();
    const auto snap = reg.snapshot();
    out->schema = 2367;
    out->issue = 2367;
    out->attempts_left = static_cast<std::int64_t>(rs.attempts_left);
    out->force_jit_regions_mask = static_cast<std::int64_t>(rs.force_jit_regions_mask);
    out->last_reason = static_cast<std::int64_t>(rs.last_reason);
    out->pending_dirty_count = static_cast<std::int64_t>(rs.pending_dirty_count);
    out->deferred_reemit_pending = static_cast<std::int64_t>(rs.deferred_reemit_pending);
    out->storm_level = snap.storm_level;
    out->reemit_boundary_policy = snap.reemit_boundary_policy;
    out->emit_region_mask = snap.emit_region_mask;
    out->critical_region_mask = snap.critical_region_mask;
    out->storm_isolation_mode = snap.storm_isolation_mode;
    out->deopt_storm_region_last_id = snap.deopt_storm_region_last_id;
    out->deopt_storm_region_detected_total = snap.deopt_storm_region_detected_total;
    out->hard_storm_active = snap.hard_storm_active;
    out->reemit_deferred_pending_boundary = snap.reemit_deferred_pending;
    out->last_force_jit_reason = static_cast<std::int64_t>(reg.last_force_jit_reason());
    out->force_jit_for_reason_total = static_cast<std::int64_t>(reg.force_jit_for_reason_total());
    out->last_force_jit_at_epoch_notify =
        static_cast<std::int64_t>(reg.last_force_jit_at_epoch_notify());
    out->epoch_notify_total = snap.epoch_notify_total;
    // Issue #2502: re-promote window + totals (additive; zero when idle).
    out->force_jit_repromote_total = static_cast<std::int64_t>(reg.force_jit_repromote_total());
    out->last_force_jit_repromote_reason =
        static_cast<std::int64_t>(reg.last_force_jit_repromote_reason());
    out->last_force_jit_repromote_at_epoch_notify =
        static_cast<std::int64_t>(reg.last_force_jit_repromote_at_epoch_notify());
    out->force_jit_stable_successes = static_cast<std::int64_t>(reg.force_jit_stable_successes());
    out->force_jit_repromote_window = static_cast<std::int64_t>(reg.force_jit_repromote_window());
    out->force_jit_repromote_require_pending_idle =
        reg.force_jit_repromote_require_pending_idle() ? 1 : 0;
    out->schema_2502 = 2502;
    // Issue #2895: last success coverage + partial re-promote (additive).
    out->last_reemit_success_region_mask =
        static_cast<std::int64_t>(reg.last_reemit_success_region_mask());
    out->force_jit_repromote_only_covered_bits =
        reg.force_jit_repromote_only_covered_bits() ? 1 : 0;
    out->force_jit_repromote_partial_total =
        static_cast<std::int64_t>(reg.force_jit_repromote_partial_total());
    out->schema_2895 = 2895;
    out->issue_2895 = 2895;
    // Issue #2949: production default only_covered resolve (additive).
    out->force_jit_repromote_only_covered_default_wired = 1;
    out->schema_2949 = 2949;
    out->issue_2949 = 2949;
    // Issue #2952: coverage-verify min-dirty closed loop (additive).
    out->coverage_verify_scheduled_total =
        static_cast<std::int64_t>(reg.coverage_verify_scheduled_total());
    out->coverage_verify_success_total =
        static_cast<std::int64_t>(reg.coverage_verify_success_total());
    out->coverage_verify_residual_uncovered_total =
        static_cast<std::int64_t>(reg.coverage_verify_residual_uncovered_total());
    out->coverage_verify_storm_skip_total =
        static_cast<std::int64_t>(reg.coverage_verify_storm_skip_total());
    out->coverage_verify_min_dirty_wired = 1;
    out->schema_2952 = 2952;
    out->issue_2952 = 2952;
    // Issue #2601: exhausted min-dirty retry closed loop.
    out->aot_exhausted_min_dirty_retry_total =
        static_cast<std::int64_t>(reg.aot_exhausted_min_dirty_retry_total());
    out->aot_exhausted_min_dirty_retry_success_total =
        static_cast<std::int64_t>(reg.aot_exhausted_min_dirty_retry_success_total());
    out->aot_exhausted_min_dirty_retry_storm_skip_total =
        static_cast<std::int64_t>(reg.aot_exhausted_min_dirty_retry_storm_skip_total());
    out->aot_exhausted_min_dirty_retry_cap_hit_total =
        static_cast<std::int64_t>(reg.aot_exhausted_min_dirty_retry_cap_hit_total());
    out->exhausted_min_dirty_retry_attempts_left =
        static_cast<std::int64_t>(reg.exhausted_min_dirty_retry_attempts_left());
    out->exhausted_min_dirty_retry_attempts_cap =
        static_cast<std::int64_t>(reg.exhausted_min_dirty_retry_cap());
    out->exhausted_min_dirty_retry_backoff_ms =
        static_cast<std::int64_t>(reg.exhausted_min_dirty_retry_backoff_ms());
    out->exhausted_min_dirty_retry_last_at_ms =
        static_cast<std::int64_t>(reg.exhausted_min_dirty_retry_last_at_ms());
    out->exhausted_min_dirty_retry_last_reason =
        static_cast<std::int64_t>(reg.exhausted_min_dirty_retry_last_reason());
    out->force_jit_repromote_allow_pending_idle_when_force_jit_covered =
        reg.force_jit_repromote_allow_pending_idle_when_force_jit_covered() ? 1 : 0;
    // Issue #2639: storm-clear health pass counters (additive).
    out->reemit_storm_clear_health_pass_total =
        static_cast<std::int64_t>(reg.reemit_storm_clear_health_pass_total());
    out->reemit_storm_clear_health_pass_success_total =
        static_cast<std::int64_t>(reg.reemit_storm_clear_health_pass_success_total());
    out->reemit_storm_clear_health_pass_skipped_reentered_storm_total = static_cast<std::int64_t>(
        reg.reemit_storm_clear_health_pass_skipped_reentered_storm_total());
    // Issue #2669: body-driven pass counter (additive).
    out->reemit_storm_clear_health_pass_reemit_driven_total =
        static_cast<std::int64_t>(reg.reemit_storm_clear_health_pass_reemit_driven_total());
    out->schema_2639 = 2639;
    out->issue_2639 = 2639;
    out->schema_2601 = 2601;
    // Issue #2927: reason→bit map keys (additive; preserve schema-2367).
    {
        const auto mapped = reg.last_force_jit_mapped_bit();
        out->last_force_jit_mapped_bit =
            mapped == 0xFF ? static_cast<std::int64_t>(-1) : static_cast<std::int64_t>(mapped);
        out->force_jit_reason_bit_map_wired = 1;
        out->schema_2927 = 2927;
        out->issue_2927 = 2927;
    }
    // Issue #2982: Staging/Dlopen ops surface (additive; idle zeros).
    out->last_ops_fail_kind = static_cast<std::int64_t>(reg.last_ops_fail_kind());
    out->last_dlopen_path_hash = static_cast<std::int64_t>(reg.last_dlopen_path_hash());
    out->last_dlopen_errno_class = static_cast<std::int64_t>(reg.last_dlopen_errno_class());
    out->last_staging_detail = static_cast<std::int64_t>(reg.last_staging_detail());
    out->staging_retry_eligible = static_cast<std::int64_t>(reg.staging_retry_eligible());
    out->staging_retry_scheduled_total =
        static_cast<std::int64_t>(reg.staging_retry_scheduled_total());
    out->ops_fail_wired = 1;
    out->schema_2982 = 2982;
    out->issue_2982 = 2982;
    // Issue #3026: residual force bits + stale-observe (additive).
    out->residual_force_mask = static_cast<std::int64_t>(reg.residual_force_mask());
    out->residual_force_stale_observe_total =
        static_cast<std::int64_t>(reg.residual_force_stale_observe_total());
    out->residual_force_observe_wired = 1;
    out->schema_3026 = 3026;
    out->issue_3026 = 3026;
    // Issue #3096: production-only bounded auto-heal (refine #3026).
    out->residual_force_auto_heal_total =
        static_cast<std::int64_t>(reg.residual_force_auto_heal_total());
    out->residual_force_auto_heal_wired = 1;
    out->schema_3096 = 3096;
    out->issue_3096 = 3096;
    // Issue #3541: per-eval force overlay residual (additive).
    out->force_mask_peer_residual_total =
        static_cast<std::int64_t>(reg.force_mask_peer_residual_total());
    out->force_mask_peer_scope_wired = 1;
    out->schema_3541 = kForceMaskPeerScopeIssue;
    out->issue_3541 = kForceMaskPeerScopeIssue;
    const bool active = rs.attempts_left != 0 || rs.force_jit_regions_mask != 0 ||
                        rs.pending_dirty_count != 0 || rs.deferred_reemit_pending != 0 ||
                        snap.storm_level != 0 || snap.reemit_deferred_pending != 0 ||
                        reg.exhausted_min_dirty_retry_attempts_left() != 0;
    out->recovery_active = active ? 1 : 0;
    out->reload_recovery_wired = 1;
}

// Issue #2094: unified StormLevel facade. Combines the global
// deopt storm (should_throttle_reemit) with the shape storm
// (shape_storm_active) into a single bitmask for downstream
// consumers (SpecJITController, reemit entry, Agent dashboards).
// Policy table documented in hot_update_registry.hh.
HotUpdateRegistry::StormLevel HotUpdateRegistry::current_storm_level() const noexcept {
    const bool g = should_throttle_reemit();
    const bool s = shape_storm_active();
    return static_cast<StormLevel>((g ? 2 : 0) | (s ? 1 : 0));
}

void HotUpdateRegistry::set_deopt_storm_threshold(std::uint64_t deopts_per_window,
                                                  std::uint64_t window_ms) noexcept {
    deopt_storm_threshold_.store(deopts_per_window, std::memory_order_relaxed);
    deopt_storm_window_ms_.store(window_ms, std::memory_order_relaxed);
}

void HotUpdateRegistry::set_hard_deopt_storm_threshold(std::uint64_t deopts_per_window) noexcept {
    hard_deopt_storm_threshold_.store(deopts_per_window, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::hard_deopt_storm_threshold() const noexcept {
    return hard_deopt_storm_threshold_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::set_critical_region_mask(std::uint64_t mask) noexcept {
    critical_region_mask_.store(mask, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::critical_region_mask() const noexcept {
    return critical_region_mask_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deopt_storm_threshold() const noexcept {
    return deopt_storm_threshold_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deopt_storm_window_ms() const noexcept {
    return deopt_storm_window_ms_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_deopt_storm_state_for_test() noexcept {
    deopt_window_start_ms_.store(0, std::memory_order_relaxed);
    deopt_window_count_.store(0, std::memory_order_relaxed);
    reemit_throttled_.store(false, std::memory_order_relaxed);
    hard_storm_active_.store(false, std::memory_order_relaxed);
    // Issue #3070: test reset is a hard storm-clear — drop hysteresis
    // so existing None-path ACs stay partial immediately.
    hysteresis_prev_storm_level_.store(0, std::memory_order_relaxed);
    storm_exit_force_full_remaining_.store(0, std::memory_order_relaxed);
    storm_exit_force_full_apply_while_non_none_.store(0, std::memory_order_relaxed);
    storm_exit_suppress_shape_widen_.store(0, std::memory_order_relaxed);
    // Keep lifetime counters (detected / observed / skips / bypass) for dashboards.
}

void HotUpdateRegistry::clear_global_throttle_keep_hysteresis_for_test() noexcept {
    // Issue #3515 soak: drop Global throttle without zeroing
    // hysteresis_prev / remaining so Both→Shape is observable.
    reemit_throttled_.store(false, std::memory_order_relaxed);
    hard_storm_active_.store(false, std::memory_order_relaxed);
    deopt_window_count_.store(0, std::memory_order_relaxed);
}

// ── Issue #2114: reemit ↔ MutationBoundary handshake ──
void HotUpdateRegistry::set_reemit_boundary_policy(ReemitBoundaryPolicy p) noexcept {
    reemit_boundary_policy_.store(static_cast<int>(p), std::memory_order_relaxed);
}

HotUpdateRegistry::ReemitBoundaryPolicy HotUpdateRegistry::reemit_boundary_policy() const noexcept {
    return static_cast<ReemitBoundaryPolicy>(
        reemit_boundary_policy_.load(std::memory_order_relaxed));
}

bool HotUpdateRegistry::soft_enter_allowed() const noexcept {
    // Issue #2205 / #2208: SoftEnter only when policy is SoftEnter (explicit
    // opt-in via setter or AURA_REEMIT_SOFT_ENTER under production defaults).
    // TLS soft boundary is not steal-safe — never allow SoftEnter when
    // production policy is Defer/RequireRealBoundary.
    return reemit_boundary_policy() == ReemitBoundaryPolicy::SoftEnter;
}

bool HotUpdateRegistry::in_mutation_boundary_for_reemit() const noexcept {
    // Soft reemit boundary (this thread mid-reemit soft-enter).
    if (g_soft_reemit_boundary_depth > 0)
        return true;
    // Real MutationBoundary stack depth (enter/exit_mutation_boundary).
    if (aura_evaluator_mutation_boundary_depth() > 0)
        return true;
    // Outermost Guard held flag — still true during #2090 dtor reemit
    // (held cleared only after reemit pipeline).
    if (aura_evaluator_mutation_boundary_held() != 0)
        return true;
    return false;
}

void HotUpdateRegistry::soft_reemit_boundary_enter() noexcept {
    ++g_soft_reemit_boundary_depth;
}

void HotUpdateRegistry::soft_reemit_boundary_exit() noexcept {
    if (g_soft_reemit_boundary_depth > 0)
        --g_soft_reemit_boundary_depth;
}

int HotUpdateRegistry::soft_reemit_boundary_depth() const noexcept {
    return g_soft_reemit_boundary_depth;
}

void HotUpdateRegistry::on_reemit_outside_boundary() noexcept {
    reemit_outside_boundary_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_reemit_soft_boundary_entered() noexcept {
    reemit_soft_boundary_entered_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_reemit_deferred_for_boundary() noexcept {
    reemit_deferred_for_boundary_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::on_reemit_rejected_require_real() noexcept {
    reemit_rejected_require_real_.fetch_add(1, std::memory_order_relaxed);
}

void HotUpdateRegistry::defer_reemit_for_boundary(std::uint64_t defuse_version) noexcept {
    reemit_deferred_version_.store(defuse_version, std::memory_order_relaxed);
    // Issue #2748: stamp deferred_since_ms (steady clock) for age query.
    // Only stamp when not already pending so steal observes continuous age.
    if (!reemit_deferred_pending_.load(std::memory_order_relaxed)) {
        using clock = std::chrono::steady_clock;
        const auto ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch())
                .count());
        reemit_deferred_since_ms_.store(ms, std::memory_order_relaxed);
    }
    reemit_deferred_pending_.store(true, std::memory_order_release);
    on_reemit_deferred_for_boundary();
}

// Issue #2690: unified PendingRecovery drain. Exchange-not-check semantics:
// reads + clears the pending bits atomically so concurrent drains cannot
// silently drop deferred state. Both `maybe_storm_clear_health_pass` and
// outermost MutationBoundary success exit route through this single owner
// to close the residual unhealed window.
HotUpdateRegistry::PendingRecovery HotUpdateRegistry::exchange_pending_recovery() noexcept {
    PendingRecovery p;
    // Read each atomic under relaxed — exchange semantics are per-field.
    // Bits are set by `maybe_storm_clear_health_pass` (drives the body)
    // and the boundary exit (#2604 sets reemit_deferred_pending_v2_).
    const bool deferred = has_deferred_reemit();
    const std::uint64_t force_jit = force_jit_regions_mask_.load(std::memory_order_relaxed);
    const std::uint64_t region = last_region_mask_from_dirty_.load(std::memory_order_relaxed);
    if (deferred)
        p.kinds |= kPendingDeferred;
    if (force_jit != 0)
        p.kinds |= kPendingForceJit;
    if (region != 0)
        p.kinds |= kPendingRegionMask;
    if (deferred) {
        // Exchange the version atomically (clears pending on success path).
        p.defuse_version = take_deferred_reemit_version();
    }
    p.region_mask = region;
    return p;
}

// Issue #2690: drain the 3 recovery branches atomically. Exchange-not-check
// semantics ensure the second drain in the same ms observes `kinds == 0`
// (cheap) and bumps `double_drain_prevented` to surface the race.
void HotUpdateRegistry::drain_pending_recovery(std::uint8_t why) noexcept {
    // Issue #3744: StormClear always caps the ring. BoundaryExit caps
    // only inside the storm-exit force-full window so a clear+dtor
    // cannot dump the 256-name ring in one tick. Soft: probe false.
    const bool storm_clear = why == static_cast<std::uint8_t>(DrainReason::StormClear);
    const bool storm_exit_boundary =
        why == static_cast<std::uint8_t>(DrainReason::BoundaryExit) &&
        storm_exit_force_full_remaining_.load(std::memory_order_relaxed) != 0;
    if ((storm_clear || storm_exit_boundary) && aura_production_defaults_active_probe() != 0)
        aura_production_dirty_ring_trim_to(kStormClearDirtyRingBudget);
    auto p = exchange_pending_recovery();
    if (p.kinds == 0) {
        // Quiet path — no pending work, zero extra cost (AC2).
        return;
    }
    g_pending_recovery_driven_total_atomic().fetch_add(1, std::memory_order_relaxed);
    // Storm re-entry mid-drain → skip + bump skipped_reentered; deferred
    // not silently dropped (exchange semantics already captured it).
    if (current_storm_level() != StormLevel::None) {
        g_pending_recovery_skipped_reentered_total_atomic().fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Issue #2669: drive recovery body on drain success path.
    if (p.kinds & kPendingDeferred) {
        if (p.defuse_version != 0) {
            const auto n = decide_and_reemit(p.defuse_version, ReemitReason::ResidualPipeline);
            if (n > 0)
                g_pending_recovery_success_total_atomic().fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (p.kinds & kPendingForceJit) {
        // Issue #2952: production residual coverage-verify may re-seed
        // min-dirty + drive; else #2601 one-shot retry.
        if (!maybe_coverage_verify_min_dirty())
            aura_hot_update_maybe_retry_exhausted_min_dirty();
        g_pending_recovery_success_total_atomic().fetch_add(1, std::memory_order_relaxed);
    }
    if (p.kinds & kPendingRegionMask) {
        // #2502 cascade trigger.
        on_cascade_reemit_trigger(/*candidates_hint=*/1);
        g_pending_recovery_success_total_atomic().fetch_add(1, std::memory_order_relaxed);
    }
    // Surface concurrent drain race (AC1: only one body per drain window).
    if (current_storm_level() != StormLevel::None) {
        g_pending_recovery_skipped_reentered_total_atomic().fetch_add(1, std::memory_order_relaxed);
    }
    (void)why; // DrainReason is observational metadata for future Agent hook.
}

bool HotUpdateRegistry::has_deferred_reemit() const noexcept {
    return reemit_deferred_pending_.load(std::memory_order_acquire);
}

// Issue #2273: steal-path observability bumper.
void HotUpdateRegistry::on_deferred_reemit_seen_on_steal(std::int64_t fiber_id) noexcept {
    // Issue #2302: mark deferred_reemit_pending so the unified
    // recovery state reflects the steal-path reemit deferral.
    deferred_reemit_pending_v2_.store(1, std::memory_order_relaxed);
    // existing impl continues below
    reemit_deferred_seen_on_steal_total_.fetch_add(1, std::memory_order_relaxed);
    reemit_deferred_seen_on_steal_last_fiber_id_.store(fiber_id, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::take_deferred_reemit_version() noexcept {
    if (!reemit_deferred_pending_.exchange(false, std::memory_order_acq_rel))
        return 0;
    // Issue #2748: sample age into max_observed, then clear since stamp.
    const auto age = deferred_reemit_age_ms();
    if (age > 0) {
        auto prev = reemit_deferred_age_max_observed_ms_.load(std::memory_order_relaxed);
        while (age > prev && !reemit_deferred_age_max_observed_ms_.compare_exchange_weak(
                                 prev, age, std::memory_order_relaxed)) {
        }
    }
    reemit_deferred_since_ms_.store(0, std::memory_order_relaxed);
    return reemit_deferred_version_.exchange(0, std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deferred_reemit_age_ms() const noexcept {
    // Quiet path: no pending → 0 without clock read when since==0.
    if (!reemit_deferred_pending_.load(std::memory_order_acquire))
        return 0;
    const auto since = reemit_deferred_since_ms_.load(std::memory_order_relaxed);
    if (since == 0)
        return 0;
    using clock = std::chrono::steady_clock;
    const auto now_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch())
            .count());
    const auto age = (now_ms >= since) ? (now_ms - since) : 0;
    // Issue #2748 AC4: optional deadline env (metric only — no force drain).
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_DEFERRED_REEMIT_DEADLINE_MS);
        e && *e) {
        const auto deadline = static_cast<std::uint64_t>(std::strtoull(e, nullptr, 10));
        if (deadline > 0 && age > deadline) {
            // Best-effort bump; may overcount under concurrent readers — OK
            // for first-ship observability.
            const_cast<HotUpdateRegistry*>(this)->reemit_deferred_deadline_hit_total_.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    return age;
}

std::uint64_t HotUpdateRegistry::deferred_reemit_age_max_observed_ms() const noexcept {
    return reemit_deferred_age_max_observed_ms_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::deferred_reemit_deadline_hit_total() const noexcept {
    return reemit_deferred_deadline_hit_total_.load(std::memory_order_relaxed);
}

// ── Issue #2855: production deferred-reemit force-drain ──────────────────
std::uint64_t HotUpdateRegistry::force_drain_deadline_ms() noexcept {
    // Env-cached force-drain gate (distinct from #2748 observe-only deadline).
    // Default 0 = disabled (no force drain body).
    if (!g_force_drain_deadline_loaded_.load(std::memory_order_acquire)) {
        std::uint64_t v = 0;
        if (const char* e =
                ::aura::config::raw(::aura::config::Key::AURA_REEMIT_FORCE_DRAIN_DEADLINE_MS);
            e && *e)
            v = static_cast<std::uint64_t>(std::strtoull(e, nullptr, 10));
        g_force_drain_deadline_cached_.store(v, std::memory_order_relaxed);
        g_force_drain_deadline_loaded_.store(true, std::memory_order_release);
    }
    return g_force_drain_deadline_cached_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::reemit_deferred_force_drain_deadline_hit_env_read() noexcept {
    return g_force_drain_deadline_hit_total_.load(std::memory_order_relaxed);
}

bool HotUpdateRegistry::should_force_drain_deferred_reemit() const noexcept {
    const auto deadline = force_drain_deadline_ms();
    if (deadline == 0)
        return false; // observe-only / disabled
    if (!has_deferred_reemit())
        return false;
    // Soft re-entry: never force-drain while soft boundary depth > 0.
    if (soft_reemit_boundary_depth() > 0)
        return false;
    const auto age = deferred_reemit_age_ms();
    if (age < deadline)
        return false;
    g_force_drain_deadline_hit_total_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool HotUpdateRegistry::force_drain_deferred_reemit() noexcept {
    if (!should_force_drain_deferred_reemit())
        return false;
    // CAS re-entry guard — one force-drain body in flight process-wide.
    bool expected = false;
    if (!g_reemit_force_drain_in_flight_.compare_exchange_strong(expected, true,
                                                                 std::memory_order_acq_rel)) {
        g_reemit_deferred_force_drain_skipped_reentered_total_.fetch_add(1,
                                                                         std::memory_order_relaxed);
        return false;
    }
    // Drive unified pending recovery (BoundaryExit-equivalent drain).
    // Exchange-not-check: deferred clear is owned by drain_pending_recovery.
    aura_hot_update_drain_pending_recovery(static_cast<std::uint8_t>(DrainReason::BoundaryExit));
    g_reemit_deferred_force_drain_total_.fetch_add(1, std::memory_order_relaxed);
    g_reemit_force_drain_in_flight_.store(false, std::memory_order_release);
    return true;
}

std::uint64_t HotUpdateRegistry::reemit_deferred_force_drain_total() const noexcept {
    return g_reemit_deferred_force_drain_total_.load(std::memory_order_relaxed);
}

std::uint64_t
HotUpdateRegistry::reemit_deferred_force_drain_skipped_reentered_total() const noexcept {
    return g_reemit_deferred_force_drain_skipped_reentered_total_.load(std::memory_order_relaxed);
}

std::uint64_t
HotUpdateRegistry::reemit_deferred_force_drain_double_prevented_total() const noexcept {
    return g_reemit_deferred_force_drain_double_prevented_total_.load(std::memory_order_relaxed);
}

void HotUpdateRegistry::reset_reemit_force_drain_for_test() noexcept {
    g_reemit_deferred_force_drain_total_.store(0, std::memory_order_relaxed);
    g_reemit_deferred_force_drain_skipped_reentered_total_.store(0, std::memory_order_relaxed);
    g_reemit_deferred_force_drain_double_prevented_total_.store(0, std::memory_order_relaxed);
    g_reemit_force_drain_in_flight_.store(false, std::memory_order_relaxed);
    g_force_drain_deadline_hit_total_.store(0, std::memory_order_relaxed);
    g_force_drain_deadline_cached_.store(0, std::memory_order_relaxed);
    g_force_drain_deadline_loaded_.store(false, std::memory_order_release);
}

void HotUpdateRegistry::reset_reemit_boundary_handshake_for_test() noexcept {
    // Issue #2205 / #2208: reset to production default Defer (not SoftEnter).
    reemit_boundary_policy_.store(static_cast<int>(ReemitBoundaryPolicy::Defer),
                                  std::memory_order_relaxed);
    reemit_outside_boundary_.store(0, std::memory_order_relaxed);
    reemit_soft_boundary_entered_.store(0, std::memory_order_relaxed);
    reemit_deferred_for_boundary_.store(0, std::memory_order_relaxed);
    reemit_rejected_require_real_.store(0, std::memory_order_relaxed);
    reemit_deferred_pending_.store(false, std::memory_order_relaxed);
    reemit_deferred_version_.store(0, std::memory_order_relaxed);
    reemit_deferred_since_ms_.store(0, std::memory_order_relaxed);
    // max_observed + deadline_hit intentionally NOT cleared — lifetime
    // counters (tests that need zero call a separate clear if added).
    // Clear TLS soft depth for this thread (test isolation).
    g_soft_reemit_boundary_depth = 0;
}

void HotUpdateRegistry::set_emit_region_mask(std::uint64_t mask) noexcept {
    // C path calls on_emit_region_mask_set (single bookkeeping site).
    aura_set_aot_emit_region_mask(mask);
}

std::uint64_t HotUpdateRegistry::emit_region_mask() const noexcept {
    return emit_region_mask_.load(std::memory_order_relaxed);
}

std::uint64_t HotUpdateRegistry::register_epoch_listener(EpochListener fn) {
    // Issue #2316: wire HotUpdateRegistry listeners_mtx_ acquisition
    // to lock_order audit (Level::HotUpdate rank).
    (void)::aura::compiler::lock_order::on_acquire(::aura::compiler::lock_order::Level::HotUpdate,
                                                   __builtin_FILE(), __builtin_LINE());
    std::scoped_lock<std::mutex> lock(listeners_mtx_);
    epoch_listeners_.push_back(std::move(fn));
    register_calls_.fetch_add(1, std::memory_order_relaxed);
    return next_listener_id_++;
}

std::uint64_t HotUpdateRegistry::register_dirty_listener(DirtyListener fn) {
    std::scoped_lock<std::mutex> lock(listeners_mtx_);
    dirty_listeners_.push_back(std::move(fn));
    register_calls_.fetch_add(1, std::memory_order_relaxed);
    return next_listener_id_++;
}

std::uint64_t HotUpdateRegistry::register_storm_listener(StormListener fn) {
    std::scoped_lock<std::mutex> call_lock(storm_call_mtx_);
    std::scoped_lock<std::mutex> lock(listeners_mtx_);
    const auto id = next_listener_id_++;
    for (auto& slot : storm_slots_) {
        if (slot.id.load(std::memory_order_relaxed) != 0)
            continue;
        slot.fn = std::move(fn);
        slot.id.store(id, std::memory_order_release);
        register_calls_.fetch_add(1, std::memory_order_relaxed);
        return id;
    }
    // Issue #6139: bounded slots are a recoverable capacity error. Return
    // id 0 (the existing no-op sentinel for unregister) instead of aborting
    // the whole service when a listener side feature cannot register.
    std::println(stderr, "aura: storm listener slots exhausted ({})", kStormSlotCount);
    return 0;
}

void HotUpdateRegistry::unregister_storm_listener(std::uint64_t id) noexcept {
    std::scoped_lock<std::mutex> call_lock(storm_call_mtx_);
    std::scoped_lock<std::mutex> lock(listeners_mtx_);
    if (id == 0)
        return;
    for (auto& slot : storm_slots_) {
        if (slot.id.load(std::memory_order_acquire) == id) {
            slot.id.store(0, std::memory_order_release);
            slot.fn = nullptr;
            return;
        }
    }
}

void HotUpdateRegistry::clear_listeners() noexcept {
    std::scoped_lock<std::mutex> call_lock(storm_call_mtx_);
    std::scoped_lock<std::mutex> lock(listeners_mtx_);
    epoch_listeners_.clear();
    dirty_listeners_.clear();
    for (auto& slot : storm_slots_) {
        slot.id.store(0, std::memory_order_release);
        slot.fn = nullptr;
    }
}

void HotUpdateRegistry::notify_epoch_bump(std::uint64_t epoch) noexcept {
    epoch_notify_.fetch_add(1, std::memory_order_relaxed);
    std::vector<EpochListener> copy;
    {
        std::scoped_lock<std::mutex> lock(listeners_mtx_);
        copy = epoch_listeners_;
    }
    for (auto& fn : copy) {
        if (fn) {
            try {
                fn(epoch);
            } catch (...) {
                // [SILENCE-PRIM-#1956] listener errors must not poison hot-update path
            }
        }
    }
}

void HotUpdateRegistry::notify_dirty_define(const char* name) noexcept {
    dirty_notify_.fetch_add(1, std::memory_order_relaxed);
    std::vector<DirtyListener> copy;
    {
        std::scoped_lock<std::mutex> lock(listeners_mtx_);
        copy = dirty_listeners_;
    }
    for (auto& fn : copy) {
        if (fn) {
            try {
                fn(name);
            } catch (...) {
                // [SILENCE-PRIM-#1956] listener errors must not poison hot-update path
            }
        }
    }
}

void HotUpdateRegistry::notify_deopt_storm_locked(std::uint64_t deopts_in_window,
                                                  std::uint64_t window_ms) noexcept {
    std::vector<std::pair<std::uint64_t, StormListener>> storm_copy;
    std::vector<EpochListener> epoch_copy;
    {
        // Storm call-phase lock: hold across the snapshot AND the listener
        // invocation so unregister_storm_listener (~CompilerService) waits
        // for in-flight callbacks — the listener captures the service
        // `this`, and a concurrent worker registration's realloc must not
        // free the buffer another thread is walking.
        std::scoped_lock<std::mutex> call_lock(storm_call_mtx_);
        {
            std::scoped_lock<std::mutex> lock(listeners_mtx_);
            for (const auto& slot : storm_slots_) {
                const auto slot_id = slot.id.load(std::memory_order_acquire);
                if (slot_id != 0 && slot.fn)
                    storm_copy.emplace_back(slot_id, slot.fn);
            }
            epoch_copy = epoch_listeners_;
        }
        for (auto& [id, fn] : storm_copy) {
            (void)id;
            if (fn) {
                try {
                    fn(deopts_in_window, window_ms);
                } catch (...) {
                    // [SILENCE-PRIM-#2014] storm listener errors must not poison deopt path
                }
            }
        }
    }
    // Also fan-out epoch listeners with the deopt-storm sentinel so agents
    // that only subscribe to epoch bumps can still coalesce recovery.
    if (!epoch_copy.empty()) {
        epoch_notify_.fetch_add(1, std::memory_order_relaxed);
        for (auto& fn : epoch_copy) {
            if (fn) {
                try {
                    fn(kHotUpdateDeoptStormEpoch);
                } catch (...) {
                    // [SILENCE-PRIM-#2014]
                }
            }
        }
    }
}

HotUpdateRegistry::Snapshot HotUpdateRegistry::snapshot() const noexcept {
    Snapshot s;
    s.reemit_provider_wired = reemit_wired_.load(std::memory_order_relaxed) ? 1 : 0;
    s.define_dirty_provider_wired = define_dirty_wired_.load(std::memory_order_relaxed) ? 1 : 0;
    s.aot_emit_provider_wired = aot_emit_wired_.load(std::memory_order_relaxed) ? 1 : 0;
    s.emit_region_mask =
        static_cast<std::int64_t>(emit_region_mask_.load(std::memory_order_relaxed));
    {
        std::scoped_lock<std::mutex> lock(listeners_mtx_);
        s.epoch_listeners = static_cast<std::int64_t>(epoch_listeners_.size());
        s.dirty_listeners = static_cast<std::int64_t>(dirty_listeners_.size());
        {
            std::int64_t storm_count = 0;
            for (const auto& slot : storm_slots_)
                if (slot.id.load(std::memory_order_acquire) != 0)
                    ++storm_count;
            s.storm_listeners = storm_count;
        }
    }
    s.register_calls_total =
        static_cast<std::int64_t>(register_calls_.load(std::memory_order_relaxed));
    s.epoch_notify_total = static_cast<std::int64_t>(epoch_notify_.load(std::memory_order_relaxed));
    s.dirty_notify_total = static_cast<std::int64_t>(dirty_notify_.load(std::memory_order_relaxed));
    s.reemit_pipeline_calls_total =
        static_cast<std::int64_t>(reemit_pipeline_calls_.load(std::memory_order_relaxed));
    s.reemit_candidates_total =
        static_cast<std::int64_t>(reemit_candidates_.load(std::memory_order_relaxed));
    s.reemit_success_total =
        static_cast<std::int64_t>(reemit_success_.load(std::memory_order_relaxed));
    s.stable_id_preserve_total =
        static_cast<std::int64_t>(stable_id_preserve_.load(std::memory_order_relaxed));
    s.stable_id_assign_total =
        static_cast<std::int64_t>(stable_id_assign_.load(std::memory_order_relaxed));
    s.stable_func_id_map_size = static_cast<std::int64_t>(aura_stable_func_id_map_size());
    s.aot_reload_success_total =
        static_cast<std::int64_t>(aot_reload_success_.load(std::memory_order_relaxed));
    s.aot_reload_rollback_total =
        static_cast<std::int64_t>(aot_reload_rollback_.load(std::memory_order_relaxed));
    // Issue #2093: per-reason reload failure breakdown (refine #2012).
    s.aot_reload_fail_dlopen_total =
        static_cast<std::int64_t>(aot_reload_fail_dlopen_.load(std::memory_order_relaxed));
    s.aot_reload_fail_version_total =
        static_cast<std::int64_t>(aot_reload_fail_version_.load(std::memory_order_relaxed));
    s.aot_reload_fail_region_total =
        static_cast<std::int64_t>(aot_reload_fail_region_.load(std::memory_order_relaxed));
    s.aot_reload_fail_defuse_total =
        static_cast<std::int64_t>(aot_reload_fail_defuse_.load(std::memory_order_relaxed));
    s.aot_reload_fail_env_total =
        static_cast<std::int64_t>(aot_reload_fail_env_.load(std::memory_order_relaxed));
    s.aot_reload_fail_linear_total =
        static_cast<std::int64_t>(aot_reload_fail_linear_.load(std::memory_order_relaxed));
    s.aot_reload_fail_staging_total =
        static_cast<std::int64_t>(aot_reload_fail_staging_.load(std::memory_order_relaxed));
    s.aot_reload_fail_other_total =
        static_cast<std::int64_t>(aot_reload_fail_other_.load(std::memory_order_relaxed));
    s.aot_reload_last_fail_reason =
        static_cast<std::int64_t>(last_aot_reload_fail_reason_.load(std::memory_order_relaxed));
    s.live_closure_remap_total =
        static_cast<std::int64_t>(live_closure_remap_.load(std::memory_order_relaxed));
    s.deopt_storm_detected_total =
        static_cast<std::int64_t>(deopt_storm_detected_.load(std::memory_order_relaxed));
    s.deopt_observed_total =
        static_cast<std::int64_t>(deopt_observed_total_.load(std::memory_order_relaxed));
    s.deopt_window_count =
        static_cast<std::int64_t>(deopt_window_count_.load(std::memory_order_relaxed));
    s.deopt_storm_threshold =
        static_cast<std::int64_t>(deopt_storm_threshold_.load(std::memory_order_relaxed));
    s.deopt_storm_window_ms =
        static_cast<std::int64_t>(deopt_storm_window_ms_.load(std::memory_order_relaxed));
    s.reemit_throttle_active = (reemit_throttled_.load(std::memory_order_relaxed) ||
                                hard_storm_active_.load(std::memory_order_relaxed))
                                   ? 1
                                   : 0;
    s.reemit_throttle_skips_total =
        static_cast<std::int64_t>(reemit_throttle_skips_.load(std::memory_order_relaxed));
    // Issue #2132
    s.reemit_throttle_skips_global_total =
        static_cast<std::int64_t>(reemit_throttle_skips_global_.load(std::memory_order_relaxed));
    s.reemit_throttle_skips_region_total =
        static_cast<std::int64_t>(reemit_throttle_skips_region_.load(std::memory_order_relaxed));
    s.reemit_throttle_skips_hard_total =
        static_cast<std::int64_t>(reemit_throttle_skips_hard_.load(std::memory_order_relaxed));
    s.reemit_critical_bypass_total =
        static_cast<std::int64_t>(reemit_critical_bypass_.load(std::memory_order_relaxed));
    s.hard_storm_active = hard_storm_active_.load(std::memory_order_relaxed) ? 1 : 0;
    s.hard_storm_detected_total =
        static_cast<std::int64_t>(hard_storm_detected_.load(std::memory_order_relaxed));
    s.hard_deopt_storm_threshold =
        static_cast<std::int64_t>(hard_deopt_storm_threshold_.load(std::memory_order_relaxed));
    s.critical_region_mask =
        static_cast<std::int64_t>(critical_region_mask_.load(std::memory_order_relaxed));
    s.schema_2132 = 2132;
    s.issue_2132 = 2132;
    s.region_mask_adapt_clears_total =
        static_cast<std::int64_t>(region_mask_adapt_clears_.load(std::memory_order_relaxed));
    s.region_mask_adapt_restores_total =
        static_cast<std::int64_t>(region_mask_adapt_restores_.load(std::memory_order_relaxed));
    s.emit_region_mask_preferred =
        static_cast<std::int64_t>(aura_get_aot_emit_region_mask_preferred());
    // Issue #2035
    s.region_mask_from_dirty_total =
        static_cast<std::int64_t>(region_mask_from_dirty_total_.load(std::memory_order_relaxed));
    s.cascade_reemit_trigger_total =
        static_cast<std::int64_t>(cascade_reemit_trigger_total_.load(std::memory_order_relaxed));
    s.last_region_mask_from_dirty =
        static_cast<std::int64_t>(last_region_mask_from_dirty_.load(std::memory_order_relaxed));
    s.schema_2035 = 2035;
    s.issue_2035 = 2035;
    // Issue #2094: unified StormLevel facade (Shape|Global|Both).
    s.storm_level = static_cast<std::int64_t>(current_storm_level());
    // Issue #2114 / #2205 / #2208: reemit ↔ MutationBoundary handshake.
    s.reemit_outside_boundary_total =
        static_cast<std::int64_t>(reemit_outside_boundary_.load(std::memory_order_relaxed));
    s.reemit_soft_boundary_entered_total =
        static_cast<std::int64_t>(reemit_soft_boundary_entered_.load(std::memory_order_relaxed));
    s.reemit_deferred_for_boundary_total =
        static_cast<std::int64_t>(reemit_deferred_for_boundary_.load(std::memory_order_relaxed));
    s.reemit_boundary_policy =
        static_cast<std::int64_t>(reemit_boundary_policy_.load(std::memory_order_relaxed));
    s.reemit_deferred_pending = reemit_deferred_pending_.load(std::memory_order_relaxed) ? 1 : 0;
    // Issue #2273: steal-path observability fields.
    s.reemit_deferred_seen_on_steal_total = static_cast<std::int64_t>(
        reemit_deferred_seen_on_steal_total_.load(std::memory_order_relaxed));
    s.reemit_deferred_seen_on_steal_last_fiber_id =
        reemit_deferred_seen_on_steal_last_fiber_id_.load(std::memory_order_relaxed);
    s.reemit_rejected_require_real_total =
        static_cast<std::int64_t>(reemit_rejected_require_real_.load(std::memory_order_relaxed));
    s.schema_2114 = 2114;
    s.issue_2114 = 2114;
    s.schema_2205 = 2205;
    s.issue_2205 = 2205;
    s.schema_2208 = 2208;
    s.issue_2208 = 2208;
    // Issue #2236: StormIsolation mode + per-region storm trip counters.
    s.storm_isolation_mode = static_cast<std::int64_t>(storm_isolation_mode());
    // Issue #2274: cap overflow counter snapshot.
    s.deopt_storm_region_overflow_total = static_cast<std::int64_t>(
        deopt_storm_region_overflow_total_.load(std::memory_order_relaxed));
    s.deopt_storm_region_detected_total = static_cast<std::int64_t>(
        deopt_storm_region_detected_total_.load(std::memory_order_relaxed));
    s.deopt_storm_region_last_id =
        static_cast<std::int64_t>(deopt_storm_region_last_id_.load(std::memory_order_relaxed));
    s.schema_2236 = 2236;
    s.issue_2236 = 2236;
    // Issue #2601: exhausted min-dirty retry closed loop.
    s.aot_exhausted_min_dirty_retry_total = static_cast<std::int64_t>(
        aot_exhausted_min_dirty_retry_total_.load(std::memory_order_relaxed));
    s.aot_exhausted_min_dirty_retry_success_total = static_cast<std::int64_t>(
        aot_exhausted_min_dirty_retry_success_total_.load(std::memory_order_relaxed));
    s.aot_exhausted_min_dirty_retry_storm_skip_total = static_cast<std::int64_t>(
        aot_exhausted_min_dirty_retry_storm_skip_total_.load(std::memory_order_relaxed));
    s.aot_exhausted_min_dirty_retry_cap_hit_total = static_cast<std::int64_t>(
        aot_exhausted_min_dirty_retry_cap_hit_total_.load(std::memory_order_relaxed));
    s.exhausted_min_dirty_retry_attempts_left = static_cast<std::int64_t>(
        exhausted_min_dirty_retry_attempts_left_.load(std::memory_order_relaxed));
    s.exhausted_min_dirty_retry_attempts_cap = static_cast<std::int64_t>(
        exhausted_min_dirty_retry_attempts_cap_.load(std::memory_order_relaxed));
    s.exhausted_min_dirty_retry_backoff_ms = static_cast<std::int64_t>(
        exhausted_min_dirty_retry_backoff_ms_.load(std::memory_order_relaxed));
    s.exhausted_min_dirty_retry_last_at_ms = static_cast<std::int64_t>(
        exhausted_min_dirty_retry_last_at_ms_.load(std::memory_order_relaxed));
    s.exhausted_min_dirty_retry_last_reason = static_cast<std::int64_t>(
        exhausted_min_dirty_retry_last_reason_.load(std::memory_order_relaxed));
    s.force_jit_repromote_allow_pending_idle_when_force_jit_covered = static_cast<std::int64_t>(
        force_jit_repromote_allow_pending_idle_when_force_jit_covered_.load(
            std::memory_order_relaxed));
    // Issue #2639: storm-clear health pass counters.
    s.reemit_storm_clear_health_pass_total = static_cast<std::int64_t>(
        reemit_storm_clear_health_pass_total_.load(std::memory_order_relaxed));
    s.reemit_storm_clear_health_pass_success_total = static_cast<std::int64_t>(
        reemit_storm_clear_health_pass_success_total_.load(std::memory_order_relaxed));
    s.reemit_storm_clear_health_pass_skipped_reentered_storm_total = static_cast<std::int64_t>(
        reemit_storm_clear_health_pass_skipped_reentered_storm_total_.load(
            std::memory_order_relaxed));
    // Issue #2669: body-driven pass counter (any recovery branch drove work).
    s.reemit_storm_clear_health_pass_reemit_driven_total = static_cast<std::int64_t>(
        reemit_storm_clear_health_pass_reemit_driven_total_.load(std::memory_order_relaxed));
    // Issue #2952: coverage-verify min-dirty counters.
    s.coverage_verify_scheduled_total =
        static_cast<std::int64_t>(coverage_verify_scheduled_total_.load(std::memory_order_relaxed));
    s.coverage_verify_success_total =
        static_cast<std::int64_t>(coverage_verify_success_total_.load(std::memory_order_relaxed));
    s.coverage_verify_residual_uncovered_total = static_cast<std::int64_t>(
        coverage_verify_residual_uncovered_total_.load(std::memory_order_relaxed));
    s.coverage_verify_storm_skip_total = static_cast<std::int64_t>(
        coverage_verify_storm_skip_total_.load(std::memory_order_relaxed));
    s.coverage_verify_min_dirty_wired = 1;
    // Issue #3636: per-region force watermark + storm attribution.
    s.region_force_max_age_ms = static_cast<std::int64_t>(max_region_force_age_ms());
    s.reemit_throttle_cause_mask = static_cast<std::int64_t>(reemit_throttle_cause_mask());
    s.reemit_soft_storm_region_skips_total =
        static_cast<std::int64_t>(reemit_soft_storm_region_skips());
    s.schema_2952 = 2952;
    s.issue_2952 = 2952;
    // schema_2601 / issue_2601 / schema_2639 / issue_2639 / schema_2669 / issue_2669 are constexpr
    // defaults.
    return s;
}

} // namespace aura::compiler

// Issue #2953: pure recovery playbook decision (global C ABI section).
// Priority top→bottom — Agents branch on action alone (no multi-key OR).
// Observe-only: no reemit/drain/reload side effects.
ReloadRecoveryPlaybookResult
aura_reload_recovery_playbook_decide(const ReloadRecoveryPlaybookInput& in) noexcept {
    ReloadRecoveryPlaybookResult out{};
    out.storm_level = static_cast<std::int64_t>(in.storm_level);
    out.deferred_pending = in.deferred_pending ? 1 : 0;
    out.deferred_age_ms = static_cast<std::int64_t>(in.deferred_age_ms);
    out.force_drain_deadline_ms = static_cast<std::int64_t>(in.force_drain_deadline_ms);
    out.attempts_left = static_cast<std::int64_t>(in.attempts_left);
    out.last_reason = static_cast<std::int64_t>(in.last_reason);
    out.force_jit_regions_mask = static_cast<std::int64_t>(in.force_jit_regions_mask);
    const auto residual = in.force_jit_regions_mask & ~in.last_reemit_success_region_mask;
    out.residual_force_mask = static_cast<std::int64_t>(residual);
    out.pending_dirty_count = static_cast<std::int64_t>(in.pending_dirty_count);
    out.cross_ws_reject = static_cast<std::int64_t>(in.cross_ws_reject);
    out.recovery_active = in.recovery_active ? 1 : 0;
    out.playbook_wired = 1;
    out.schema_2953 = 2953;
    out.issue_2953 = 2953;
    // Issue #3026: observe-only hint — min-dirty residual then reemit.
    // Does not change action table (#2953 semantics preserved).
    out.playbook_hint_min_dirty_reemit = residual != 0 ? 1 : 0;
    out.schema_3026 = 3026;
    out.issue_3026 = 3026;

    // 1. reject-cross-ws
    if (in.cross_ws_reject != 0) {
        out.action = ReloadRecoveryPlaybookAction::RejectCrossWs;
        return out;
    }
    // 2. wait-storm
    if (in.storm_level != 0 || in.hard_storm_active != 0) {
        out.action = ReloadRecoveryPlaybookAction::WaitStorm;
        return out;
    }
    // 3. force-drain (deferred + age ≥ production force-drain deadline)
    if (in.deferred_pending != 0 && in.force_drain_deadline_ms > 0 &&
        in.deferred_age_ms >= in.force_drain_deadline_ms) {
        out.action = ReloadRecoveryPlaybookAction::ForceDrain;
        return out;
    }
    // 4. retry-reload (multi-round budget remaining on recoverable reasons)
    if (in.attempts_left > 0) {
        const auto r = static_cast<AotReloadFail>(in.last_reason);
        if (r == AotReloadFail::Version || r == AotReloadFail::Env || r == AotReloadFail::Linear ||
            r == AotReloadFail::Defuse) {
            out.action = ReloadRecoveryPlaybookAction::RetryReload;
            return out;
        }
    }
    // 5. reemit — pending dirty / deferred / residual force (storm already None)
    if (in.pending_dirty_count > 0 || in.deferred_pending != 0 || residual != 0) {
        out.action = ReloadRecoveryPlaybookAction::Reemit;
        return out;
    }
    // 6. fall-back-jit — force mask only (covered residual empty; demotion sticky).
    // Observe-only (#2953). Production leave belt: #3814 extends
    // ResidualForceHeal age to this face + orch RequireAgentRepromote.
    if (in.force_jit_regions_mask != 0) {
        out.action = ReloadRecoveryPlaybookAction::FallBackJit;
        return out;
    }
    // 7. idle
    out.action = ReloadRecoveryPlaybookAction::Idle;
    return out;
}

// Issue #2953: live playbook fill from existing atomics. Observe-only.
// C linkage — module partitions (evaluator) must not attach this symbol.
extern "C" void
aura_hot_update_reload_recovery_playbook_get(ReloadRecoveryPlaybookResult* out) noexcept {
    if (!out)
        return;
    aura_reload_recovery_snapshot snap{};
    aura_hot_update_reload_recovery_get_snapshot(&snap);
    auto& reg = aura::compiler::hot_update_registry();
    ReloadRecoveryPlaybookInput in{};
    in.storm_level = static_cast<std::uint8_t>(snap.storm_level);
    in.hard_storm_active = snap.hard_storm_active != 0 ? 1 : 0;
    // Deferred: recovery v2 flag OR boundary handshake pending OR has_deferred.
    const bool deferred = snap.deferred_reemit_pending != 0 ||
                          snap.reemit_deferred_pending_boundary != 0 || reg.has_deferred_reemit();
    in.deferred_pending = deferred ? 1 : 0;
    in.deferred_age_ms = reg.deferred_reemit_age_ms();
    in.force_drain_deadline_ms = aura::compiler::HotUpdateRegistry::force_drain_deadline_ms();
    in.attempts_left = static_cast<std::uint32_t>(snap.attempts_left);
    in.last_reason = static_cast<std::uint8_t>(snap.last_reason);
    in.force_jit_regions_mask = static_cast<std::uint64_t>(snap.force_jit_regions_mask);
    in.last_reemit_success_region_mask =
        static_cast<std::uint64_t>(snap.last_reemit_success_region_mask);
    in.pending_dirty_count = static_cast<std::uint64_t>(snap.pending_dirty_count);
    in.cross_ws_reject = aura_last_cross_workspace_reject_reason_v_read();
    in.recovery_active = snap.recovery_active != 0 ? 1 : 0;
    *out = aura_reload_recovery_playbook_decide(in);
}

extern "C" void aura_hot_update_registry_get_snapshot(aura_hot_update_registry_snapshot* out) {
    if (!out)
        return;
    const auto s = aura::compiler::hot_update_registry().snapshot();
    out->schema = s.schema;
    out->issue = s.issue;
    out->active = s.active;
    out->reemit_provider_wired = s.reemit_provider_wired;
    out->define_dirty_provider_wired = s.define_dirty_provider_wired;
    out->aot_emit_provider_wired = s.aot_emit_provider_wired;
    out->emit_region_mask = s.emit_region_mask;
    out->epoch_listeners = s.epoch_listeners;
    out->dirty_listeners = s.dirty_listeners;
    out->register_calls_total = s.register_calls_total;
    out->epoch_notify_total = s.epoch_notify_total;
    out->dirty_notify_total = s.dirty_notify_total;
    out->reemit_pipeline_calls_total = s.reemit_pipeline_calls_total;
    out->reemit_candidates_total = s.reemit_candidates_total;
    out->reemit_success_total = s.reemit_success_total;
    out->stable_id_preserve_total = s.stable_id_preserve_total;
    out->stable_id_assign_total = s.stable_id_assign_total;
    out->stable_func_id_map_size = s.stable_func_id_map_size;
    out->aot_reload_success_total = s.aot_reload_success_total;
    out->aot_reload_rollback_total = s.aot_reload_rollback_total;
    // Issue #2093: per-reason reload failure breakdown (refine #2012).
    out->aot_reload_fail_dlopen_total = s.aot_reload_fail_dlopen_total;
    out->aot_reload_fail_version_total = s.aot_reload_fail_version_total;
    out->aot_reload_fail_region_total = s.aot_reload_fail_region_total;
    out->aot_reload_fail_defuse_total = s.aot_reload_fail_defuse_total;
    out->aot_reload_fail_env_total = s.aot_reload_fail_env_total;
    out->aot_reload_fail_linear_total = s.aot_reload_fail_linear_total;
    out->aot_reload_fail_staging_total = s.aot_reload_fail_staging_total;
    out->aot_reload_fail_other_total = s.aot_reload_fail_other_total;
    out->aot_reload_last_fail_reason = s.aot_reload_last_fail_reason;
    out->live_closure_remap_total = s.live_closure_remap_total;
    out->deopt_storm_detected_total = s.deopt_storm_detected_total;
    out->deopt_observed_total = s.deopt_observed_total;
    out->deopt_window_count = s.deopt_window_count;
    out->deopt_storm_threshold = s.deopt_storm_threshold;
    out->deopt_storm_window_ms = s.deopt_storm_window_ms;
    out->reemit_throttle_active = s.reemit_throttle_active;
    out->reemit_throttle_skips_total = s.reemit_throttle_skips_total;
    // Issue #2132
    out->reemit_throttle_skips_global_total = s.reemit_throttle_skips_global_total;
    out->reemit_throttle_skips_region_total = s.reemit_throttle_skips_region_total;
    out->reemit_throttle_skips_hard_total = s.reemit_throttle_skips_hard_total;
    out->reemit_critical_bypass_total = s.reemit_critical_bypass_total;
    out->hard_storm_active = s.hard_storm_active;
    out->hard_storm_detected_total = s.hard_storm_detected_total;
    out->hard_deopt_storm_threshold = s.hard_deopt_storm_threshold;
    out->critical_region_mask = s.critical_region_mask;
    out->schema_2132 = s.schema_2132;
    out->issue_2132 = s.issue_2132;
    out->storm_listeners = s.storm_listeners;
    out->region_mask_adapt_clears_total = s.region_mask_adapt_clears_total;
    out->region_mask_adapt_restores_total = s.region_mask_adapt_restores_total;
    out->emit_region_mask_preferred = s.emit_region_mask_preferred;
    // Issue #2035
    out->region_mask_from_dirty_total = s.region_mask_from_dirty_total;
    out->cascade_reemit_trigger_total = s.cascade_reemit_trigger_total;
    out->last_region_mask_from_dirty = s.last_region_mask_from_dirty;
    out->schema_2035 = s.schema_2035;
    out->issue_2035 = s.issue_2035;
    // Issue #2094: unified StormLevel facade (uint8_t enum, copied as int64_t).
    out->storm_level = s.storm_level;
    // Issue #2114 / #2205 / #2208
    out->reemit_outside_boundary_total = s.reemit_outside_boundary_total;
    out->reemit_soft_boundary_entered_total = s.reemit_soft_boundary_entered_total;
    out->reemit_deferred_for_boundary_total = s.reemit_deferred_for_boundary_total;
    out->reemit_boundary_policy = s.reemit_boundary_policy;
    out->reemit_deferred_pending = s.reemit_deferred_pending;
    out->reemit_rejected_require_real_total = s.reemit_rejected_require_real_total;
    out->schema_2114 = s.schema_2114;
    out->issue_2114 = s.issue_2114;
    out->schema_2205 = s.schema_2205;
    out->issue_2205 = s.issue_2205;
    out->schema_2208 = s.schema_2208;
    out->issue_2208 = s.issue_2208;
    // Issue #2236: StormIsolation mode + per-region storm trip counters.
    out->storm_isolation_mode = s.storm_isolation_mode;
    // Issue #2274: cap overflow counter in snapshot.
    out->deopt_storm_region_overflow_total = s.deopt_storm_region_overflow_total;
    out->deopt_storm_region_detected_total = s.deopt_storm_region_detected_total;
    out->deopt_storm_region_last_id = s.deopt_storm_region_last_id;
    out->schema_2236 = s.schema_2236;
    out->issue_2236 = s.issue_2236;
    // Issue #2601: exhausted min-dirty retry closed loop.
    out->aot_exhausted_min_dirty_retry_total = s.aot_exhausted_min_dirty_retry_total;
    out->aot_exhausted_min_dirty_retry_success_total =
        s.aot_exhausted_min_dirty_retry_success_total;
    out->aot_exhausted_min_dirty_retry_storm_skip_total =
        s.aot_exhausted_min_dirty_retry_storm_skip_total;
    out->aot_exhausted_min_dirty_retry_cap_hit_total =
        s.aot_exhausted_min_dirty_retry_cap_hit_total;
    out->exhausted_min_dirty_retry_attempts_left = s.exhausted_min_dirty_retry_attempts_left;
    out->exhausted_min_dirty_retry_attempts_cap = s.exhausted_min_dirty_retry_attempts_cap;
    out->exhausted_min_dirty_retry_backoff_ms = s.exhausted_min_dirty_retry_backoff_ms;
    out->exhausted_min_dirty_retry_last_at_ms = s.exhausted_min_dirty_retry_last_at_ms;
    out->exhausted_min_dirty_retry_last_reason = s.exhausted_min_dirty_retry_last_reason;
    out->force_jit_repromote_allow_pending_idle_when_force_jit_covered =
        s.force_jit_repromote_allow_pending_idle_when_force_jit_covered;
    out->schema_2601 = s.schema_2601;
    out->issue_2601 = s.issue_2601;
    // Issue #3636: per-region force watermark + storm attribution.
    out->region_force_max_age_ms = s.region_force_max_age_ms;
    out->reemit_throttle_cause_mask = s.reemit_throttle_cause_mask;
    out->reemit_soft_storm_region_skips_total = s.reemit_soft_storm_region_skips_total;
    out->schema_3636 = s.schema_3636;
    out->issue_3636 = s.issue_3636;
}

extern "C" void aura_hot_update_note_deopt(void) {
    aura::compiler::hot_update_registry().on_stale_deopt();
}

extern "C" int aura_hot_update_should_throttle_reemit(void) {
    return aura::compiler::hot_update_registry().should_throttle_reemit() ? 1 : 0;
}

// Issue #2132: region/priority-aware throttle decision.
extern "C" int aura_hot_update_should_throttle_reemit_for_region(std::uint64_t region_or_priority) {
    return aura::compiler::hot_update_registry().should_throttle_reemit(region_or_priority) ? 1 : 0;
}

extern "C" void aura_hot_update_set_critical_region_mask(std::uint64_t mask) {
    aura::compiler::hot_update_registry().set_critical_region_mask(mask);
}

extern "C" std::uint64_t aura_hot_update_critical_region_mask(void) {
    return aura::compiler::hot_update_registry().critical_region_mask();
}

extern "C" void aura_hot_update_set_hard_deopt_storm_threshold(std::uint64_t deopts_per_window) {
    aura::compiler::hot_update_registry().set_hard_deopt_storm_threshold(deopts_per_window);
}

extern "C" std::uint64_t aura_hot_update_hard_deopt_storm_threshold(void) {
    return aura::compiler::hot_update_registry().hard_deopt_storm_threshold();
}

// Issue #3812: hard ceiling / critical-bypass remount policy C ABI.
extern "C" int aura_hot_update_hard_storm_active(void) {
    return aura::compiler::hot_update_registry().hard_storm_active() ? 1 : 0;
}

extern "C" int aura_hot_update_allow_critical_bypass_sync_covered_remount(void) {
    return aura::compiler::hot_update_registry().allow_critical_bypass_sync_covered_remount() ? 1
                                                                                              : 0;
}

extern "C" void aura_hot_update_set_allow_critical_bypass_sync_covered_remount(int allow) {
    aura::compiler::hot_update_registry().set_allow_critical_bypass_sync_covered_remount(allow !=
                                                                                         0);
}

extern "C" int aura_hot_update_critical_bypass_remount_armed(void) {
    return aura::compiler::hot_update_registry().critical_bypass_remount_armed() ? 1 : 0;
}

extern "C" void aura_hot_update_clear_critical_bypass_remount_armed(void) {
    aura::compiler::hot_update_registry().clear_critical_bypass_remount_armed();
}

// Issue #2094: StormLevel C ABI lives in runtime_ssot.cpp. Register
// the real registry accessors so SSOT forwards after this DSO loads.
namespace {
std::uint8_t storm_level_thunk() {
    return static_cast<std::uint8_t>(aura::compiler::hot_update_registry().current_storm_level());
}
void set_shape_storm_thunk(int active) {
    aura::compiler::hot_update_registry().set_shape_storm_active(active != 0);
}
struct StormCAbiReg {
    StormCAbiReg() noexcept {
        aura_register_storm_c_abi(&storm_level_thunk, &set_shape_storm_thunk);
    }
};
[[maybe_unused]] StormCAbiReg g_storm_c_abi_reg;
} // namespace

// Issue #2236: StormIsolation mode setter / getter (C ABI). Default
// value is Global (=0) — preserves today's process-wide deopt-storm
// behavior. Set PerRegion (=1) to activate per-region sliding windows
// with bounded 64 cap; overflow falls back to global per the issue
// AC2 note. PerEval (=2) is real as of #2370 (TLS storm eval context +
// SpecJIT isolation epoch); PerRegion remains the multi-eval default
// when AURA_STORM_ISOLATION is unset.
extern "C" void aura_set_storm_isolation_mode(int mode) noexcept {
    aura::compiler::hot_update_registry().set_storm_isolation_mode(
        static_cast<aura::compiler::HotUpdateRegistry::StormIsolation>(mode));
}

extern "C" int aura_get_storm_isolation_mode(void) noexcept {
    return static_cast<int>(aura::compiler::hot_update_registry().storm_isolation_mode());
}

// Issue #2274: cap overflow C ABI.
extern "C" void aura_bump_deopt_storm_region_overflow_total(void) {
    aura::compiler::hot_update_registry().bump_deopt_storm_region_overflow_total();
}

extern "C" std::uint64_t aura_get_deopt_storm_region_overflow_total(void) {
    return aura::compiler::hot_update_registry().deopt_storm_region_overflow_total();
}

// Issue #2236: env resolver for AURA_STORM_ISOLATION. Reads at call
// time (no global cache) so runtime hosts can change the env without
// restarting. Accepts: "global" / "" (default), "region" / "per-region",
// "eval" / "per-eval". Invalid values fall back to Global (preserves
// backwards compat with a typo).
extern "C" void aura_apply_storm_isolation_env(void) noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_STORM_ISOLATION);
    auto mode = aura::compiler::HotUpdateRegistry::StormIsolation::Global;
    if (env != nullptr) {
        if (std::strcmp(env, "region") == 0 || std::strcmp(env, "per-region") == 0)
            mode = aura::compiler::HotUpdateRegistry::StormIsolation::PerRegion;
        else if (std::strcmp(env, "eval") == 0 || std::strcmp(env, "per-eval") == 0)
            mode = aura::compiler::HotUpdateRegistry::StormIsolation::PerEval;
    }
    // Issue #2274: production default — if AURA_STORM_ISOLATION is unset
    // AND the host is multi-eval (aot_state_map_size > 1), auto-select
    // PerRegion to prevent cross-eval deopt storm cross-contamination.
    // Single-workspace MVP stays Global. env opt-in overrides this.
    if (env == nullptr && aura_aot_state_map_size() > 1) {
        mode = aura::compiler::HotUpdateRegistry::StormIsolation::PerRegion;
    }
    aura::compiler::hot_update_registry().set_storm_isolation_mode(mode);
}

// Issue #2236: per-region test helpers. Pump bumps a region's window
// count by `n` (skips the threshold-check atomic dance so tests are
// deterministic). Reset clears the region map + last-id (keeps the
// cumulative detected_total as lifetime observability).
extern "C" void aura_hot_update_registry_test_pump_deopt_for_region(std::uint64_t region,
                                                                    std::uint64_t n) noexcept {
    aura::compiler::hot_update_registry().test_pump_deopt_for_region(region, n);
}

extern "C" void aura_hot_update_registry_reset_region_for_test(void) noexcept {
    aura::compiler::hot_update_registry().reset_region_storm_windows_for_test();
}

// aura_hot_update_set_shape_storm_active lives in runtime_ssot.cpp
// and forwards to set_shape_storm_thunk (registered above).

extern "C" void aura_hot_update_on_reemit_throttled(void) {
    aura::compiler::hot_update_registry().on_reemit_throttled();
}

// Issue #2604: outermost MutationBoundary exit auto-drain deferred
// reemit + one region-filtered pass. Bumped from
// evaluator_mutation_boundary.cpp exit_mutation_boundary success path.
// on_boundary_exit_total: outermost exit attempts.
// success_total: aura_reemit_aot_for_dirty returned >0.
// throttled_total: storm throttle / storm-skip blocked (defer re-pending
// per existing policy; no silent drop forever).
//
// Use aura_get_aot_metrics() (cross-TU) — aot_metrics() is static in
// aura_jit_bridge.cpp only and is not visible here (asan-build / gate).
extern "C" void aura_bump_reemit_auto_drain_on_boundary_exit_total(void) {
    if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics()))
        m->reemit_auto_drain_on_boundary_exit_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_bump_reemit_auto_drain_success_total(void) {
    if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics()))
        m->reemit_auto_drain_success_total.fetch_add(1, std::memory_order_relaxed);
}
extern "C" void aura_bump_reemit_auto_drain_throttled_total(void) {
    if (auto* m = static_cast<aura::compiler::CompilerMetrics*>(aura_get_aot_metrics()))
        m->reemit_auto_drain_throttled_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2639: storm-clear edge detection hook (lazy — called from
// on_reemit_pipeline_call amortized path). The C++ method is defined
// above; this is the C-linkage wrapper for other TUs (and to satisfy
// the declaration in hot_update_registry.hh).
extern "C" void aura_hot_update_maybe_storm_clear_health_pass(void) {
    aura::compiler::hot_update_registry().maybe_storm_clear_health_pass();
}

extern "C" void aura_hot_update_set_deopt_storm_threshold(std::uint64_t deopts_per_window,
                                                          std::uint64_t window_ms) {
    aura::compiler::hot_update_registry().set_deopt_storm_threshold(deopts_per_window, window_ms);
}

extern "C" void aura_hot_update_reset_deopt_storm_state_for_test(void) {
    aura::compiler::hot_update_registry().reset_deopt_storm_state_for_test();
}

extern "C" void aura_hot_update_clear_global_throttle_keep_hysteresis_for_test(void) {
    aura::compiler::hot_update_registry().clear_global_throttle_keep_hysteresis_for_test();
}

extern "C" int aura_hot_update_storm_exit_force_full_active(void) {
    return aura::compiler::hot_update_registry().storm_exit_force_full_active() ? 1 : 0;
}

extern "C" int aura_hot_update_storm_exit_suppress_shape_widen(void) {
    return aura::compiler::hot_update_registry().storm_exit_suppress_shape_widen() ? 1 : 0;
}
// Issue #2017: C entry for compact-env-frames / other module-partition callers.
extern "C" void aura_hot_update_notify_epoch_bump(std::uint64_t epoch) {
    aura::compiler::hot_update_registry().notify_epoch_bump(epoch);
}

// Issue #2035: module-safe dirty notify for service_dirty cascade paths.
extern "C" void aura_hot_update_notify_dirty_define(const char* name) {
    aura::compiler::hot_update_registry().notify_dirty_define(name);
}

extern "C" int aura_hot_update_reemit_provider_wired(void) {
    return aura::compiler::hot_update_registry().reemit_provider_wired() ? 1 : 0;
}

// Issue #2114: reemit ↔ MutationBoundary handshake C ABI.
extern "C" int aura_hot_update_in_mutation_boundary_for_reemit(void) {
    return aura::compiler::hot_update_registry().in_mutation_boundary_for_reemit() ? 1 : 0;
}

extern "C" void aura_hot_update_set_reemit_boundary_policy(int policy) {
    using P = aura::compiler::HotUpdateRegistry::ReemitBoundaryPolicy;
    P p = P::Defer; // production default (#2205)
    if (policy == 0)
        p = P::SoftEnter;
    else if (policy == 2)
        p = P::RequireRealBoundary;
    else if (policy == 1)
        p = P::Defer;
    aura::compiler::hot_update_registry().set_reemit_boundary_policy(p);
}

extern "C" int aura_hot_update_get_reemit_boundary_policy(void) {
    return static_cast<int>(aura::compiler::hot_update_registry().reemit_boundary_policy());
}

extern "C" void aura_hot_update_reset_reemit_boundary_handshake_for_test(void) {
    aura::compiler::hot_update_registry().reset_reemit_boundary_handshake_for_test();
}

extern "C" int aura_hot_update_soft_reemit_boundary_active(void) {
    return aura::compiler::hot_update_registry().soft_reemit_boundary_depth() > 0 ? 1 : 0;
}

extern "C" int aura_hot_update_has_deferred_reemit(void) {
    return aura::compiler::hot_update_registry().has_deferred_reemit() ? 1 : 0;
}

// Issue #2748: deferred reemit age observability (C ABI for module TUs).
extern "C" std::uint64_t aura_hot_update_deferred_reemit_age_ms(void) {
    return aura::compiler::hot_update_registry().deferred_reemit_age_ms();
}
extern "C" std::uint64_t aura_hot_update_deferred_reemit_age_max_observed_ms(void) {
    return aura::compiler::hot_update_registry().deferred_reemit_age_max_observed_ms();
}
extern "C" std::uint64_t aura_hot_update_deferred_reemit_deadline_hit_total(void) {
    return aura::compiler::hot_update_registry().deferred_reemit_deadline_hit_total();
}

// Issue #2273: C ABI bumper for steal-path observability.
extern "C" void aura_hot_update_on_deferred_reemit_seen_on_steal(std::int64_t fiber_id) {
    aura::compiler::hot_update_registry().on_deferred_reemit_seen_on_steal(fiber_id);
}

// Issue #2601: exhausted min-dirty retry closed loop C ABI.
extern "C" void aura_set_exhausted_min_dirty_retry_cap(std::uint32_t n) noexcept {
    aura::compiler::hot_update_registry().set_exhausted_min_dirty_retry_cap(n);
}

extern "C" std::uint32_t aura_get_exhausted_min_dirty_retry_cap(void) noexcept {
    return aura::compiler::hot_update_registry().exhausted_min_dirty_retry_cap();
}

extern "C" void aura_set_exhausted_min_dirty_retry_backoff_ms(std::uint64_t ms) noexcept {
    aura::compiler::hot_update_registry().set_exhausted_min_dirty_retry_backoff_ms(ms);
}

extern "C" std::uint64_t aura_get_exhausted_min_dirty_retry_backoff_ms(void) noexcept {
    return aura::compiler::hot_update_registry().exhausted_min_dirty_retry_backoff_ms();
}

extern "C" void
aura_set_force_jit_repromote_allow_pending_idle_when_force_jit_covered(int allow) noexcept {
    aura::compiler::hot_update_registry()
        .set_force_jit_repromote_allow_pending_idle_when_force_jit_covered(allow != 0);
}

extern "C" int
aura_get_force_jit_repromote_allow_pending_idle_when_force_jit_covered(void) noexcept {
    return aura::compiler::hot_update_registry()
                   .force_jit_repromote_allow_pending_idle_when_force_jit_covered()
               ? 1
               : 0;
}

extern "C" void aura_hot_update_reset_exhausted_min_dirty_retry_for_test(void) noexcept {
    aura::compiler::hot_update_registry().reset_exhausted_min_dirty_retry_for_test();
}

// Issue #2690: C ABI hooks for the unified PendingRecovery drain. Tests +
// future Agent/query hook call these; the registry itself uses the
// C++-level drain_pending_recovery(DrainReason) overload above.
extern "C" aura::compiler::HotUpdateRegistry::PendingRecovery
aura_hot_update_exchange_pending_recovery() noexcept {
    return aura::compiler::hot_update_registry().exchange_pending_recovery();
}

extern "C" void aura_hot_update_drain_pending_recovery(std::uint8_t reason) noexcept {
    aura::compiler::hot_update_registry().drain_pending_recovery(static_cast<std::uint8_t>(reason));
}
