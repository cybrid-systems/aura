#include "core/scale_constants.hh"
// castop_density_policy.hh — Issue #2287 / #2319 / #2358 / #2459 CastOp density.
//
// Soft path (default / AURA_SANDBOX=off): dens > budget → over_budget
// counter + annotation hint. No MutateTypeGate reject (AC1 of #2459).
//
// Hard path (AURA_CASTOP_DENSITY_HARD=1): dens > budget → force-JIT via
// HotUpdateRegistry (codegen degrade). Does NOT fail MutationBoundary /
// typed mutate on the first fire (AC3 of #2358 / AC4 of #2459).
//
// Production closed-loop (#2459): production_defaults_active() OR HARD
// env also take the force-JIT path. Consecutive over-budget dirty scopes
// with unannotated Dynamic residual accumulate a streak; at
// AURA_CASTOP_DENSITY_STREAK_GATE (default 2) Soft warns, Hard/production
// bumps castop_density_gate_reject_total (MutateTypeGate-aligned reject
// pressure). Under budget → streak resets (AC3).
//
// Under budget: single early return after enabled store (AC4 zero extra work).

#ifndef AURA_COMPILER_CASTOP_DENSITY_POLICY_HH
#define AURA_COMPILER_CASTOP_DENSITY_POLICY_HH

#include "core/runtime_config.hh"
#include "aura_jit_bridge.h"   // AotReloadFail
#include "castop_typed_meta.h" // Issue #3140 Phase C: castop_typed_meta_phase_c_lags / _wired
#include "hot_update_registry.hh"
#include "mutate_type_gate.hh"
#include "observability_metrics.h"
#include "typed_mutation_audit.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>

namespace aura::compiler::castop_density {

// Process-wide consecutive over-budget unannotated streak (#2459).
inline std::atomic<std::uint64_t>& g_density_streak() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}

// Last gate-reject sticky signal for Agents / boundary consumers.
inline std::atomic<std::uint64_t>& g_gate_reject_total() noexcept {
    static std::atomic<std::uint64_t> s{0};
    return s;
}

// Issue #3699: streak-gate reject is sticky until Guard persist / hard-gate
// consumes it. Soft never stores. Declared here so apply_density_closed_loop
// can arm it.
inline std::atomic<std::uint32_t> g_density_gate_reject_pending{0};

// Issue #5310: finish_mutate_hard_gate sets this once the commit has already
// accepted or rejected on density. A relower / undermark sweep after that
// point must not store a pending reject — the next mutate:rebind would
// consume it and flip invariant-denied / #t for a body that did not itself
// trip, and the undermark arm ignores AURA_CASTOP_DENSITY_STREAK_GATE.
// The next outermost boundary clears it so a pre-decision arm still rejects.
inline thread_local std::uint32_t t_density_decision_closed{0};

[[nodiscard]] inline bool density_decision_already_closed() noexcept {
    return t_density_decision_closed != 0;
}

inline void note_density_decision_closed() noexcept {
    t_density_decision_closed = 1;
}

inline void begin_density_gate_boundary() noexcept {
    t_density_decision_closed = 0;
}

[[nodiscard]] inline bool density_gate_reject_pending() noexcept {
    return g_density_gate_reject_pending.load(std::memory_order_acquire) != 0;
}

inline bool consume_density_gate_reject_pending() noexcept {
    return g_density_gate_reject_pending.exchange(0, std::memory_order_acq_rel) != 0;
}

inline void reset_density_gate_reject_pending_for_test() noexcept {
    g_density_gate_reject_pending.store(0, std::memory_order_relaxed);
    t_density_decision_closed = 0;
}

// hard_override: -1 = read env, 0 = force soft, 1 = force hard (tests).
[[nodiscard]] inline bool hard_env_enabled(int hard_override = -1) noexcept {
    if (hard_override >= 0)
        return hard_override != 0;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_CASTOP_DENSITY_HARD);
    return e != nullptr && (e[0] == '1' || e[0] == 't' || e[0] == 'T');
}

// production_override: -1 = read production_defaults_active(), 0/1 force.
[[nodiscard]] inline bool production_path_enabled(int production_override = -1) noexcept {
    if (production_override >= 0)
        return production_override != 0;
    return aura::compiler::typed_audit::production_defaults_active();
}

// Force-JIT path: HARD env OR production defaults (#2459 AC4 first response).
[[nodiscard]] inline bool force_jit_path_enabled(int hard_override = -1,
                                                 int production_override = -1) noexcept {
    return hard_env_enabled(hard_override) || production_path_enabled(production_override);
}

// Streak threshold for second-order MutateTypeGate pressure (default 2).
[[nodiscard]] inline std::uint64_t streak_gate_threshold() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_CASTOP_DENSITY_STREAK_GATE);
    if (!e || !*e)
        return 2;
    char* end = nullptr;
    const unsigned long v = std::strtoul(e, &end, 10);
    if (end == e || v == 0)
        return 2;
    return static_cast<std::uint64_t>(v);
}

// Unannotated Dynamic residual heuristic (#2319 lineage).
[[nodiscard]] inline bool unannotated_dynamic_residual(const CompilerMetrics& m) noexcept {
    const auto dead_elim = m.dead_coercion_elim_total.load(std::memory_order_relaxed);
    const auto castop_em = m.coercion_castop_emitted_total.load(std::memory_order_relaxed);
    return castop_em > dead_elim + ::aura::scale::kBits16;
}

struct ClosedLoopResult {
    bool force_jit = false;
    bool gate_reject = false;
    bool soft_warn = false;
    std::uint64_t streak = 0;
};

// Issue #2459: production closed-loop density policy.
// dens/budget already known; under budget resets streak and returns early.
inline ClosedLoopResult apply_density_closed_loop(CompilerMetrics& m, std::uint64_t dens,
                                                  std::uint64_t budget, bool unannotated_dynamic,
                                                  int hard_override = -1,
                                                  int production_override = -1) noexcept {
    ClosedLoopResult r;
    const bool hard_env = hard_env_enabled(hard_override);
    const bool prod = production_path_enabled(production_override);
    const bool force_path = hard_env || prod;
    m.castop_density_hard_enabled.store(force_path ? 1 : 0, std::memory_order_relaxed);
    m.castop_density_production_default_wired.store(1, std::memory_order_relaxed);

    // Under budget → reset streak (AC3); no force-JIT / gate.
    if (dens <= budget) {
        g_density_streak().store(0, std::memory_order_relaxed);
        m.castop_density_streak.store(0, std::memory_order_relaxed);
        r.streak = 0;
        return r;
    }

    // Soft-only path (#2287 / AC1): no force-JIT, no streak, no gate reject.
    if (!force_path) {
        r.streak = g_density_streak().load(std::memory_order_relaxed);
        m.castop_density_streak.store(r.streak, std::memory_order_relaxed);
        return r;
    }

    // Issue #2358 / #2459 step 1: force-JIT (codegen degrade; mutate may continue).
    m.castop_density_hard_action_total.fetch_add(1, std::memory_order_relaxed);
    m.castop_density_hard_wired.store(1, std::memory_order_relaxed);
    hot_update_registry().on_force_jit_for_reason(AotReloadFail::Other);
    r.force_jit = true;

    // #2319 lineage residual metric when unannotated Dynamic remains heavy.
    if (unannotated_dynamic) {
        m.castop_density_hard_reject_total.fetch_add(1, std::memory_order_relaxed);
    }

    // Issue #2459 step 2: streak only for unannotated over-budget dirty scopes.
    if (unannotated_dynamic) {
        const auto streak = g_density_streak().fetch_add(1, std::memory_order_relaxed) + 1;
        r.streak = streak;
        m.castop_density_streak.store(streak, std::memory_order_relaxed);
        const auto thr = streak_gate_threshold();
        if (streak >= thr) {
            // Soft MutateTypeGate mode → warning pressure (annotation-hint path).
            // Hard / production-locked → gate reject counters (closed-loop).
            const bool hard_gate = mutate_type_gate::is_hard() || prod || hard_env;
            if (hard_gate) {
                m.castop_density_gate_reject_total.fetch_add(1, std::memory_order_relaxed);
                g_gate_reject_total().fetch_add(1, std::memory_order_relaxed);
                mutate_type_gate::g_hard_type_error_reject_total.fetch_add(
                    1, std::memory_order_relaxed);
                r.gate_reject = true;
                // Issue #3699: streak gate must fail the mutate commit,
                // not only bump reject pressure / force-JIT.
                // Issue #5310: not after this commit already decided.
                if (!density_decision_already_closed())
                    g_density_gate_reject_pending.store(1, std::memory_order_release);
            } else {
                m.castop_density_soft_warn_total.fetch_add(1, std::memory_order_relaxed);
                r.soft_warn = true;
            }
        }
    } else {
        // Over budget but annotated/narrowed residual: keep force-JIT, no streak.
        r.streak = g_density_streak().load(std::memory_order_relaxed);
        m.castop_density_streak.store(r.streak, std::memory_order_relaxed);
    }
    return r;
}

// Apply HARD / production force-JIT policy after dens/budget are known.
// Returns true if a force-JIT action fired. First fire does not reject mutate
// (AC3 of #2358). Streak gate may set gate_reject on subsequent fires (#2459).
inline bool apply_hard_policy(CompilerMetrics& m, std::uint64_t dens, std::uint64_t budget,
                              int hard_override = -1) noexcept {
    const bool unann = unannotated_dynamic_residual(m);
    auto r = apply_density_closed_loop(m, dens, budget, unann, hard_override, /*production=*/-1);
    return r.force_jit;
}

// Test helper: reset process-wide streak between cases.
// Also reopens the #5310 decision latch so a direct policy call is not
// suppressed by an earlier finish_mutate_hard_gate in this process.
inline void reset_streak_for_test() noexcept {
    g_density_streak().store(0, std::memory_order_relaxed);
    t_density_decision_closed = 0;
}

[[nodiscard]] inline std::uint64_t density_streak() noexcept {
    return g_density_streak().load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t gate_reject_total() noexcept {
    return g_gate_reject_total().load(std::memory_order_relaxed);
}

// Issue #3046: residual non-identity CastOp after DeadCoercion. Production
// never silently JITs a leftover CastOp on a hot function — density-policy
// keep + force-JIT/relower (metric). Soft observes leftover count.
// Issue #3084: Soft leftover>0 also marks MustDeopt / force-deopt so the
// next execution does not run leftover CastOp. No Soft relower (cost).
// Quiet leftover==0.
inline constexpr int kCastOpHotResidualNonidentityIssue = 3046;
inline constexpr int kCastOpHotResidualSoftMustDeoptIssue = 3084;
inline std::atomic<std::uint64_t> g_hot_residual_nonidentity_total{0};
inline std::atomic<std::uint64_t> g_hot_residual_density_keep_total{0};
inline std::atomic<std::uint64_t> g_hot_residual_relower_total{0};
inline std::atomic<std::uint32_t> g_hot_residual_nonidentity_wired{1};
inline std::atomic<std::uint64_t> g_hot_residual_soft_must_deopt_total{0};
inline std::atomic<std::uint32_t> g_hot_residual_soft_must_deopt_pending{0};
inline std::atomic<std::uint32_t> g_hot_residual_soft_must_deopt_wired{1};
// Issue #3107: Soft residual on a function with fn_name (caller has
// identified a specific hot function) → force-relower before next call
// (via aura_jit_batch_deopt_for which triggers a deopt batch and forces
// re-enter on next call). Closes the "Soft MustDeopt-only" window where
// leftover CastOp could still execute before the deopt barrier fires
// under AI multi-round mutate (canary / AURA_SANDBOX=off). Additive
// counter only (AC4); leftover==0 path unchanged (AC3).
inline constexpr int kCastOpHotResidualSoftRelowerIssue = 3107;
inline std::atomic<std::uint64_t> g_hot_residual_soft_relower_total{0};
inline std::atomic<std::uint32_t> g_hot_residual_soft_relower_wired{1};
// Issue #3699: Production leftover identity CastOp after DCE MustDeopt /
// refuse native (not only reject_total). Leftover non-identity at
// density streak gate sets pending MutateTypeGate reject so Guard
// persist fail-closes the mutate (not only force-JIT). Soft: observe.
// No new query key.
inline constexpr int kCastOpHotResidualFailCloseIssue = 3699;
inline std::atomic<std::uint64_t> g_hot_residual_identity_must_deopt_total{0};

inline void note_identity_residual_must_deopt(const char* fn_name) noexcept {
    g_hot_residual_identity_must_deopt_total.fetch_add(1, std::memory_order_relaxed);
    if (fn_name && fn_name[0] != '\0')
        (void)aura_jit_batch_deopt_for(fn_name, 0);
    else
        hot_update_registry().on_stale_deopt();
}

// Production leftover non-identity: increment density streak; at gate,
// pending MutateTypeGate reject (Guard persist consumes). Annotated
// leftover (narrow_evidence / joinable blame) skips streak (AC4).
inline void note_hot_residual_fail_close(std::size_t leftover_non_id, bool unannotated,
                                         int production_override = -1) noexcept {
    if (leftover_non_id == 0)
        return;
    if (!production_path_enabled(production_override))
        return;
    if (!unannotated)
        return;
    const auto streak = g_density_streak().fetch_add(1, std::memory_order_relaxed) + 1;
    if (streak < streak_gate_threshold())
        return;
    // Issue #5310: the sweep that crosses the threshold often runs after
    // the commit already returned. Do not leave a pending reject for the
    // next body. The threshold above is still AURA_CASTOP_DENSITY_STREAK_GATE.
    if (density_decision_already_closed())
        return;
    g_gate_reject_total().fetch_add(1, std::memory_order_relaxed);
    mutate_type_gate::g_hard_type_error_reject_total.fetch_add(1, std::memory_order_relaxed);
    g_density_gate_reject_pending.store(1, std::memory_order_release);
}

// Issue #4172: residual-undermark post-peel hard reject. After the
// pre-JIT-lower verification re-run still leaves unannotated CastOps in
// the relowered body while the #3347 undermark latch is pending under
// the production hard face, arm the EXISTING density gate reject
// (#3699 pending + #2459/#3699 counters) so typecheck-after-mutate /
// boundary persist fail closed. No streak hop: the undermark latch
// already proves the cone missed the persisted sites. Annotated
// (narrow_evidence) leftover keeps the #3699 AC4 density-keep path.
// Soft / Off: the caller never reaches the arm (production-gated
// verification face); counters stay observe-only.
inline constexpr int kResidualUndermarkRejectIssue = 4172;
inline std::atomic<std::uint64_t> g_residual_undermark_reelide_attempts_total{0};
inline std::atomic<std::uint64_t> g_residual_undermark_reelide_elided_total{0};
inline std::atomic<std::uint64_t> g_residual_undermark_reject_total{0};

[[nodiscard]] inline std::uint64_t residual_undermark_reelide_attempts_total() noexcept {
    return g_residual_undermark_reelide_attempts_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_undermark_reelide_elided_total() noexcept {
    return g_residual_undermark_reelide_elided_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t residual_undermark_reject_total() noexcept {
    return g_residual_undermark_reject_total.load(std::memory_order_relaxed);
}

// Verification attempt bookkeeping (Quiet: elided==0 no-op).
inline void note_residual_undermark_reelide(std::size_t elided) noexcept {
    if (elided == 0)
        return;
    g_residual_undermark_reelide_elided_total.fetch_add(elided, std::memory_order_relaxed);
}

// Reuse the existing #3699 density gate reject plumbing — the three
// commit consumers (typecheck-after-mutate, outermost persist, mid
// boundary) reject without any new query key.
inline void note_residual_undermark_hard_reject(std::size_t unannotated_leftover) noexcept {
    if (unannotated_leftover == 0)
        return;
    // Issue #5310: no streak hop (#4172 — the latch already proves the
    // miss) when this commit has not decided yet. After the decision,
    // storing pending fails the next rebind and ignores
    // AURA_CASTOP_DENSITY_STREAK_GATE. Skip that late arm.
    if (density_decision_already_closed())
        return;
    g_residual_undermark_reject_total.fetch_add(1, std::memory_order_relaxed);
    g_gate_reject_total().fetch_add(1, std::memory_order_relaxed);
    mutate_type_gate::g_hard_type_error_reject_total.fetch_add(1, std::memory_order_relaxed);
    g_density_gate_reject_pending.store(1, std::memory_order_release);
}

inline void reset_residual_undermark_reject_for_test() noexcept {
    g_residual_undermark_reelide_attempts_total.store(0, std::memory_order_relaxed);
    g_residual_undermark_reelide_elided_total.store(0, std::memory_order_relaxed);
    g_residual_undermark_reject_total.store(0, std::memory_order_relaxed);
}

[[nodiscard]] inline bool hot_residual_soft_must_deopt_pending() noexcept {
    return g_hot_residual_soft_must_deopt_pending.load(std::memory_order_acquire) != 0;
}

// Issue #3140 Phase C: per-site JIT hot entry gate. Production only —
// Soft observe (missing_total++ via Soft path) stays untouched (AC2).
// Returns true iff Phase C deopt / force-relower fired for this site.
// Quiet (meta present + epoch >= current_stamp OR current_stamp == 0):
// zero extra atomic RMW (no counter bump, no deopt branch, AC3/AC4).
// CastOp sites without a Phase C-wired entry take the existing
// #3046/#3084/#3107 residual path unchanged.
inline bool castop_typed_meta_phase_c_hot_entry_deopt(std::uint64_t site_key,
                                                      std::uint64_t current_stamp,
                                                      const char* fn_name,
                                                      int production_override = -1) noexcept {
    if (!production_path_enabled(production_override))
        return false; // AC2: Soft / unit → zero cost
    if (castop_meta::castop_typed_meta_phase_c_wired.load(std::memory_order_relaxed) == 0)
        return false;
    if (!castop_meta::castop_typed_meta_phase_c_lags(site_key, current_stamp))
        return false; // AC3 Quiet: meta present + epoch matches
    // AC1: missing meta or epoch lag → bump + force-relower.
    castop_meta::castop_typed_meta_phase_c_deopt_total.fetch_add(1, std::memory_order_relaxed);
    if (fn_name && fn_name[0] != '\0')
        (void)aura_jit_batch_deopt_for(fn_name, current_stamp);
    return true;
}

inline std::size_t note_hot_residual_nonidentity_castops(std::size_t leftover,
                                                         CompilerMetrics* m = nullptr,
                                                         int production_override = -1,
                                                         const char* fn_name = nullptr) noexcept {
    if (leftover == 0)
        return 0; // Quiet: identity path / no residual → zero extra
    g_hot_residual_nonidentity_total.fetch_add(leftover, std::memory_order_relaxed);
    const bool prod = production_path_enabled(production_override);
    if (!prod) {
        // Soft: observe + MustDeopt. Do not density-keep / relower.
        g_hot_residual_soft_must_deopt_total.fetch_add(1, std::memory_order_relaxed);
        g_hot_residual_soft_must_deopt_pending.store(1, std::memory_order_release);
        if (fn_name && fn_name[0] != '\0') {
            // Issue #3107 AC2: Soft residual on a function identified by
            // name → force-relower before the next call. The caller has
            // narrowed the residual to a specific hot function; under AI
            // multi-round mutate (canary / AURA_SANDBOX=off) the leftover
            // CastOp cannot be allowed to execute before MustDeopt fires.
            // aura_jit_batch_deopt_for schedules a deopt batch that
            // forces re-enter + re-lower on the next call to fn_name
            // (existing mechanism, just now tracked separately from the
            // global on_stale_deopt path). Additive counter only — no
            // new dirty bits on Quiet path (leftover==0, AC3/AC4).
            g_hot_residual_soft_relower_total.fetch_add(1, std::memory_order_relaxed);
            (void)aura_jit_batch_deopt_for(fn_name, 0);
        } else
            hot_update_registry().on_stale_deopt();
        return leftover;
    }
    g_hot_residual_density_keep_total.fetch_add(1, std::memory_order_relaxed);
    g_hot_residual_relower_total.fetch_add(1, std::memory_order_relaxed);
    if (m) {
        m->castop_density_hard_action_total.fetch_add(1, std::memory_order_relaxed);
        m->castop_density_hard_wired.store(1, std::memory_order_relaxed);
    }
    hot_update_registry().on_force_jit_for_reason(AotReloadFail::Other);
    return leftover;
}

} // namespace aura::compiler::castop_density

#endif // AURA_COMPILER_CASTOP_DENSITY_POLICY_HH
