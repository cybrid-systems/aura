// provenance_tracker.hh — Issues #1180/#1500/#1564/#1630/#1877/#2037:
// full StableNodeRef provenance enforcement surface (header form for
// evaluator + tests). Complements FlatAST::StableNodeRef; does not replace it.
//
// Issue #1877 / #2037 contract (mutate hotpaths):
//   MacroIntroduced hygiene → provenance stamp + FailOnStale under sandbox
//   Strict (no silent restamp in multi-tenant AI self-modify).
//   Structural mutates that can touch MacroIntroduced nodes
//   (mutate :replace-pattern, mutate:query-and-replace, replace-subtree, …)
//   MUST either:
//     (a) fail closed under hygiene-protected (default; no :allow-macro?), OR
//     (b) when allowed, stamp provenance via record_macro_hygiene_provenance
//         and under Strict apply FailOnStale (validate; refuse silent restamp).
//   Replacement roots of MacroIntroduced matches propagate the marker so
//   hygiene survives query → mutate → re-query closed loops.

#ifndef AURA_CORE_PROVENANCE_TRACKER_HH
#define AURA_CORE_PROVENANCE_TRACKER_HH

#if !defined(AURA_HAVE_STD_MODULE)
#include "core/runtime_config.hh"
#include <atomic>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <cstdint>
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <cstdlib> // getenv — Issue #2404 AURA_STABLE_REF_EXPORT_HARD_REJECT
#endif
#if !defined(AURA_HAVE_STD_MODULE)
#include <string_view> // Issue #2705 AURA_HARD_CAPTURE_TENANT env parse
#endif
#include "compiler/basis_points.h"  // Issue #905: basis-point rate helpers
#include "core/atomic_fence_port.h" // Issue #6349: seqlock fences (TSan port)
#if !defined(AURA_HAVE_STD_MODULE)
#include <contracts>
#endif

namespace aura::core::provenance {

inline constexpr int kProvenanceTrackerPhase = 3; // #1630 mandate full provenance
inline constexpr int kProvenanceTrackerIssue = 1630;
// Issue #2056: mandate tenant_id + provenance stamp on StableNodeRef create/rebind.
inline constexpr int kStableRefTenantMandateIssue = 2056;
// Issue #2125: stamp isolation principal on all FlatAST capture factories
// (make_ref / make_safe_ref / capture_for_fiber / make_ref_in_layer /
// make_ref_from_gen) so non-batch paths carry tenant provenance.
inline constexpr int kStableRefTenantCaptureIssue = 2125;
// Issue #2186: force all EDSL StableNodeRef / node-handle consumption
// through validate_or_refresh / ensure_valid_or_refresh (silent-stale
// zero-tolerance on query/mutate hot paths).
inline constexpr int kEdslValidateOrRefreshIssue = 2186;
// Issue #2404: Agent-facing StableNodeRef *export* must validate_or_refresh
// before handoff (mailbox / checkpoint / cross-fiber). Soft: metric-only
// when already valid; AURA_STABLE_REF_EXPORT_HARD_REJECT=1 fails closed
// with null ref on unrefreshable.
inline constexpr int kStableRefExportValidateIssue = 2404;
// Issue #3204: production defaults arm the #2404 hard-reject without
// requiring AURA_STABLE_REF_EXPORT_HARD_REJECT=1. Soft/Off stay getenv-only.
inline constexpr int kStableRefExportProductionHardRejectIssue = 3204;

// Policy for ensure_valid_or_refresh (AC).
enum class AutoRefreshPolicy : std::uint8_t {
    Off = 0,
    AutoRefreshOnBoundary = 1, // default production: refresh when stale
    FailOnStale = 2,           // validate only; no restamp
};

// Process-wide enforcement counters (#1564 AC3).
struct ProvenanceEnforcementMetrics {
    std::atomic<std::uint64_t> stable_ref_auto_refresh_total{0};
    std::atomic<std::uint64_t> stable_ref_epoch_fence_hit_total{0};
    std::atomic<std::uint64_t> cross_layer_provenance_mismatch_total{0};
    std::atomic<std::uint64_t> ensure_valid_calls_total{0};
    std::atomic<std::uint64_t> ensure_valid_success_total{0};
    std::atomic<std::uint64_t> ensure_valid_fail_total{0};
    std::atomic<std::uint64_t> fiber_id_mismatch_total{0};
    std::atomic<std::uint64_t> policy_enforced_total{0};
    std::atomic<std::uint64_t> hot_path_auto_refresh_total{0};
    // Issue #1630 AC counters (aliases for Agent dashboards).
    std::atomic<std::uint64_t> boundary_pinned_auto_restamp_total{0};
    std::atomic<std::uint64_t> cross_cow_provenance_enforced_total{0};
    // Issue #1877: hygiene-protected / MacroIntroduced gates stamped into
    // provenance tracker (audit log + StableNodeRef-style record).
    std::atomic<std::uint64_t> macro_hygiene_provenance_hits_total{0};
    // Issue #1877: Strict sandbox engaged FailOnStale provenance policy.
    std::atomic<std::uint64_t> fail_on_stale_strict_sandbox_total{0};
    // Issue #2056: tenant stamp mandate + cross-tenant ref use denials.
    std::atomic<std::uint64_t> stable_ref_tenant_stamp_total{0};
    std::atomic<std::uint64_t> stable_ref_cross_tenant_deny_total{0};
    std::atomic<std::uint64_t> stable_ref_tenant_preserved_on_refresh_total{0};
    // Issue #2125: stamps applied by FlatAST capture factories under an
    // active isolation principal (make_ref family / children_stable).
    std::atomic<std::uint64_t> stable_ref_tenant_stamp_capture_total{0};
    // Optional: isolation enabled + principal set but ref.tenant_id still 0
    // at a use-site check (soft counter; no default deny — AC5 permissive).
    std::atomic<std::uint64_t> stable_ref_tenant_stamp_zero_rejected_total{0};
    // Issue #2404: Agent export path (export_ref / export_held_ref /
    // query:ensure-ref / query:stable-ref). export_refresh = restamp was
    // needed; export_valid = already-valid soft path (no restamp beyond
    // lock-free validate); export_stale_reject = unrefreshable fail-closed.
    std::atomic<std::uint64_t> stable_ref_export_refresh_total{0};
    std::atomic<std::uint64_t> stable_ref_export_valid_total{0};
    std::atomic<std::uint64_t> stable_ref_export_stale_reject_total{0};
    // Issue #2960: query:*-stable / children_stable Agent export stamp path.
    // stamped = every Evaluator stamp on a query stable return; unstamped_prevented
    // = residual brace-init / layout-missing remade before stamp (target 0 under
    // production when all primary paths use make_ref_layout + stamp).
    std::atomic<std::uint64_t> query_stable_ref_stamped_total{0};
    std::atomic<std::uint64_t> query_stable_ref_unstamped_prevented_total{0};
    // Issue #3000: restamp-budget exceeded + node not eagerly restamped.
    // prevented = production export reject (typed restamp-lag; no stamped-green
    // pre-mutate gen). soft_observe = Soft / sandbox=off metric-only (stamp
    // proceeds as #2960). Happy path (budget unlimited / not exceeded): neither
    // counter moves (one relaxed load of last-exceeded).
    std::atomic<std::uint64_t> query_stable_ref_restamp_lag_prevented_total{0};
    std::atomic<std::uint64_t> query_stable_ref_restamp_lag_soft_observe_total{0};
    std::atomic<std::uint32_t> query_stable_ref_restamp_lag_last_reason{0};
    // Issue #3037: over-budget restamp generation-torn export face.
    // reject = production query:*-stable deny (never stale gen). Soft
    // observe only. Distinct from #3000 lag counters (additive).
    // Issue #3076: Soft observe is NOT a Hard guarantee — Agents must
    // filter via schema-3076 / soft-observe-not-hard-guarantee.
    std::atomic<std::uint64_t> query_stable_ref_restamp_torn_reject_total{0};
    std::atomic<std::uint64_t> query_stable_ref_restamp_torn_soft_observe_total{0};
    std::atomic<std::uint32_t> query_stable_ref_restamp_torn_wired{1};
    // Issue #2026: linear ownership × provenance consistency closed-loop.
    std::atomic<std::uint64_t> linear_provenance_checks_total{0};
    std::atomic<std::uint64_t> linear_provenance_ok_total{0};
    std::atomic<std::uint64_t> linear_provenance_mismatch_total{0};
    std::atomic<std::uint64_t> linear_provenance_moved_live_total{0};
    std::atomic<std::uint64_t> linear_provenance_incomplete_total{0};
    std::atomic<std::uint64_t> linear_provenance_deopt_total{0};
    std::atomic<std::uint64_t> linear_provenance_steal_checks_total{0};
    std::atomic<std::uint64_t> linear_provenance_gc_checks_total{0};
};

inline ProvenanceEnforcementMetrics& g_provenance_enforcement() noexcept {
    static ProvenanceEnforcementMetrics m;
    return m;
}

inline void record_auto_refresh(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_auto_refresh_total.fetch_add(n,
                                                                       std::memory_order_relaxed);
}
inline void record_epoch_fence_hit(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_epoch_fence_hit_total.fetch_add(
        n, std::memory_order_relaxed);
}
// Issue #2393 / #715: fail-closed indicator for StableNodeRef that
// crossed a workspace COW boundary without pin_for_cow(). Bumped by
// refresh_if_stale when cow_epoch_at_capture != workspace_cow_epoch
// (and capture epoch != 0, not boundary_pinned); the refresh returns
// false — no restamp. Not a soft-warn counter: each hit means the
// caller must re-pin or re-resolve. Also exposed via
// cross_layer_provenance_mismatch_total / (query:stable-ref-*)
// surfaces.
inline void record_cross_layer_mismatch(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().cross_layer_provenance_mismatch_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_ensure_valid_call() noexcept {
    g_provenance_enforcement().ensure_valid_calls_total.fetch_add(1, std::memory_order_relaxed);
}
inline void record_ensure_valid_success() noexcept {
    g_provenance_enforcement().ensure_valid_success_total.fetch_add(1, std::memory_order_relaxed);
}
inline void record_ensure_valid_fail() noexcept {
    g_provenance_enforcement().ensure_valid_fail_total.fetch_add(1, std::memory_order_relaxed);
}
inline void record_fiber_id_mismatch() noexcept {
    g_provenance_enforcement().fiber_id_mismatch_total.fetch_add(1, std::memory_order_relaxed);
}
inline void record_policy_enforced() noexcept {
    g_provenance_enforcement().policy_enforced_total.fetch_add(1, std::memory_order_relaxed);
}
inline void record_hot_path_auto_refresh(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().hot_path_auto_refresh_total.fetch_add(n, std::memory_order_relaxed);
}
inline void record_boundary_pinned_auto_restamp(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().boundary_pinned_auto_restamp_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_cross_cow_provenance_enforced(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().cross_cow_provenance_enforced_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_macro_hygiene_provenance_hit(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().macro_hygiene_provenance_hits_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_fail_on_stale_strict_sandbox(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().fail_on_stale_strict_sandbox_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_stable_ref_tenant_stamp(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_tenant_stamp_total.fetch_add(n,
                                                                       std::memory_order_relaxed);
}
inline void record_stable_ref_cross_tenant_deny(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_cross_tenant_deny_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_stable_ref_tenant_preserved_on_refresh(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_tenant_preserved_on_refresh_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_stable_ref_tenant_stamp_capture(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_tenant_stamp_capture_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_stable_ref_tenant_stamp_zero_rejected(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_tenant_stamp_zero_rejected_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_stable_ref_export_refresh(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_export_refresh_total.fetch_add(n,
                                                                         std::memory_order_relaxed);
}
inline void record_stable_ref_export_valid(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_export_valid_total.fetch_add(n,
                                                                       std::memory_order_relaxed);
}
inline void record_stable_ref_export_stale_reject(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().stable_ref_export_stale_reject_total.fetch_add(
        n, std::memory_order_relaxed);
}
// Issue #2960: query stable-return stamp accounting (Agent export paths).
inline constexpr int kQueryStableRefStampIssue = 2960;
inline void record_query_stable_ref_stamped(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_stamped_total.fetch_add(n,
                                                                        std::memory_order_relaxed);
}
inline void record_query_stable_ref_unstamped_prevented(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_unstamped_prevented_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline std::atomic<std::uint64_t>& g_query_stable_ref_stamped_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_stamped_total;
}
inline std::atomic<std::uint64_t>& g_query_stable_ref_unstamped_prevented_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_unstamped_prevented_total;
}
// Issue #3000: query:*-stable restamp-lag export gate (schema-2934/2960 lineage).
inline constexpr int kQueryStableRefRestampLagIssue = 3000;
inline void record_query_stable_ref_restamp_lag_prevented(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_restamp_lag_prevented_total.fetch_add(
        n, std::memory_order_relaxed);
    g_provenance_enforcement().query_stable_ref_restamp_lag_last_reason.store(
        1, std::memory_order_relaxed);
}
inline void record_query_stable_ref_restamp_lag_soft_observe(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_restamp_lag_soft_observe_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline std::atomic<std::uint64_t>&
g_query_stable_ref_restamp_lag_prevented_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_lag_prevented_total;
}
inline std::atomic<std::uint64_t>&
g_query_stable_ref_restamp_lag_soft_observe_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_lag_soft_observe_total;
}
inline std::atomic<std::uint32_t>& g_query_stable_ref_restamp_lag_last_reason_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_lag_last_reason;
}
// Issue #3037: over-budget restamp torn export (schema-3037).
inline constexpr int kQueryStableRefRestampTornIssue = 3037;
inline void record_query_stable_ref_restamp_torn_reject(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_restamp_torn_reject_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline void record_query_stable_ref_restamp_torn_soft_observe(std::uint64_t n = 1) noexcept {
    g_provenance_enforcement().query_stable_ref_restamp_torn_soft_observe_total.fetch_add(
        n, std::memory_order_relaxed);
}
inline std::atomic<std::uint64_t>& g_query_stable_ref_restamp_torn_reject_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_torn_reject_total;
}
inline std::atomic<std::uint64_t>&
g_query_stable_ref_restamp_torn_soft_observe_total_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_torn_soft_observe_total;
}
inline std::atomic<std::uint32_t>& g_query_stable_ref_restamp_torn_wired_atomic() noexcept {
    return g_provenance_enforcement().query_stable_ref_restamp_torn_wired;
}

// Issue #2404 / #3204: production hard-reject of unrefreshable Agent
// exports (and tenant_id==0 while isolation is active). Env
// AURA_STABLE_REF_EXPORT_HARD_REJECT always wins when set.
// Unset: pref armed by apply_production_security_defaults (!sandbox=off).
// Soft/Off: pref false — zero extra beyond one acquire load.
inline std::atomic<bool>& g_stable_ref_export_hard_reject_pref() noexcept {
    static std::atomic<bool> v{false};
    return v;
}
inline void set_stable_ref_export_hard_reject(bool on) noexcept {
    g_stable_ref_export_hard_reject_pref().store(on, std::memory_order_release);
}
[[nodiscard]] inline bool stable_ref_export_hard_reject() noexcept {
    if (const char* e =
            ::aura::config::raw(::aura::config::Key::AURA_STABLE_REF_EXPORT_HARD_REJECT);
        e && *e) {
        const std::string_view v(e);
        if (v == "0" || v == "false" || v == "off" || v == "no")
            return false;
        if (v == "1" || v == "true" || v == "on" || v == "yes")
            return true;
        return e[0] == '1' || e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y';
    }
    return g_stable_ref_export_hard_reject_pref().load(std::memory_order_acquire);
}

// Issue #2125: process-wide isolation capture principal for FlatAST
// make_ref family. Written by WorkspaceIsolationPolicy::set_current_tenant
// (and clear_for_test). Zero = isolation off / unset principal → capture
// leaves tenant_id 0 (permissive). Hot-path atomic; no mutex.
//
// Issue #2687 / #2705 / #2759: production multi-tenant authority is
// Evaluator::stamp_stable_ref (capability_tenant_id_). The global is a
// Soft / single-tenant / harness best-effort mirror only. Under hard-close
// (#2705 + #2759) non-zero writes are suppressed so multi-eval hosts never
// race a foreign principal into process-global capture.
inline std::atomic<std::uint64_t>& g_isolation_capture_tenant() noexcept {
    static std::atomic<std::uint64_t> t{0};
    return t;
}

// Issue #2687: per-Evaluator capture tenant accounting. Counters let Agent
// dashboards distinguish the paths:
//   - local:        Evaluator::stamp_stable_ref (per-Evaluator, authority)
//   - global_fallback: maybe_stamp_stable_ref_isolation_tenant used global
//                      (Soft / single-tenant / harness only)
//   - evaluator_miss:   Issue #2705 — maybe_stamp refused under hard-close
//   - global_write_suppressed: Issue #2759 — set_isolation_capture_tenant
//                      refused a non-zero write under hard-close
inline std::atomic<std::uint64_t>& g_isolation_capture_stamp_local_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>&
g_isolation_capture_stamp_global_fallback_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>&
g_isolation_capture_stamp_evaluator_miss_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>&
g_isolation_capture_global_write_suppressed_total_atomic() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline constexpr int kEvaluatorCaptureTenantIssue = 2687;
// Issue #2705: production hard-close of FlatAST global capture fallback.
// Armed by apply_production_security_defaults under multi-tenant / Strict
// (or AURA_HARD_CAPTURE_TENANT=1). Soft / AURA_SANDBOX=off / tenant=0 stay
// permissive (#2687 AC4 / #2705 AC2).
inline constexpr int kHardCaptureTenantIssue = 2705;
// Issue #2759: Evaluator::stamp_stable_ref is sole production StableNodeRef
// isolation authority (refine #2705 residual).
inline constexpr int kEvaluatorStampSoleAuthorityIssue = 2759;
inline std::atomic<bool>& g_hard_capture_tenant_pref() noexcept {
    static std::atomic<bool> v{false};
    return v;
}
inline void set_hard_capture_tenant(bool on) noexcept {
    g_hard_capture_tenant_pref().store(on, std::memory_order_release);
}
// Env AURA_HARD_CAPTURE_TENANT always wins when set:
//   1|true|yes|on  → hard-close on
//   0|false|off|no → hard-close off (canary / Soft override)
// Unset → armed preference from production defaults.
[[nodiscard]] inline bool hard_capture_tenant_active() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_HARD_CAPTURE_TENANT);
        e && *e) {
        const std::string_view v(e);
        if (v == "0" || v == "false" || v == "off" || v == "no")
            return false;
        if (v == "1" || v == "true" || v == "on" || v == "yes")
            return true;
    }
    return g_hard_capture_tenant_pref().load(std::memory_order_acquire);
}
// Issue #3365: env-based multi-tenant flag (AURA_MULTI_TENANT=1|true|yes
// captured at startup in apply_production_security_defaults, security_defaults.hh).
// Combined with hard_capture_tenant_active() in check_boundary_ex to extend
// the unstamped-ref (ref.tenant_id == 0) deny from Strict-only to
// Restricted + multi-tenant — closes the I6 isolation residual where
// layout-only refs (make_ref_layout default tenant=0) cross tenant
// boundaries under production multi-tenant default (#2835).
inline constexpr int kMultiTenantEnvIssue = 3365;
// One process-wide flag (same pattern as g_hard_capture_tenant_pref).
// Function-local statics in the getter / setter / reset were three
// distinct atoms — set_multi_tenant_env_active() never armed
// multi_tenant_env_active(), so Restricted+MT spawn / isolation
// conjuncts stayed dark (#3494).
inline std::atomic<std::uint32_t>& g_multi_tenant_env_flag() noexcept {
    static std::atomic<std::uint32_t> f{0};
    return f;
}
[[nodiscard]] inline bool multi_tenant_env_active() noexcept {
    return g_multi_tenant_env_flag().load(std::memory_order_acquire) != 0;
}
inline void set_multi_tenant_env_active(bool on) noexcept {
    g_multi_tenant_env_flag().store(on ? 1u : 0u, std::memory_order_release);
}
inline void reset_multi_tenant_env_for_test() noexcept {
    g_multi_tenant_env_flag().store(0u, std::memory_order_relaxed);
}
// Issue #3630: undeclared multi-tenant autodetect. Per-Evaluator principal
// authority (set_tenant_principal) reports non-zero principals; a SECOND
// distinct principal under Restricted/Strict without AURA_MULTI_TENANT
// means the deployment is multi-tenant-undeclared — record it and arm the
// dark fences idempotently (capture -> fiber -> env flag, monotonic, never
// un-armed mid-process; test resets still clear). AURA_MT_AUTODETECT=0
// opts out (dark but observable via query:security-posture). Read per-call:
// only reached in the undeclared window (pre-arm) — post-arm the env flag
// short-circuits the getenv away entirely.
inline constexpr int kUndeclaredMtAutodetectIssue = 3630;
inline std::atomic<std::uint64_t>& g_last_seen_nonzero_principal() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
// Process-lifetime once-guard for the arm SecurityEvent (no SE storm).
inline std::atomic<std::uint32_t>& g_undeclared_mt_se_emitted() noexcept {
    static std::atomic<std::uint32_t> v{0};
    return v;
}
inline std::atomic<std::uint32_t>& g_undeclared_mt_armed_flag() noexcept {
    static std::atomic<std::uint32_t> v{0};
    return v;
}
[[nodiscard]] inline bool undeclared_mt_autodetect_armed() noexcept {
    return g_undeclared_mt_armed_flag().load(std::memory_order_acquire) != 0;
}
[[nodiscard]] inline bool mt_autodetect_disabled() noexcept {
    if (const char* e = ::aura::config::raw(::aura::config::Key::AURA_MT_AUTODETECT); e && *e) {
        const std::string_view v(e);
        return v == "0" || v == "false" || v == "off" || v == "no";
    }
    return false;
}
inline void reset_undeclared_mt_autodetect_for_test() noexcept {
    g_last_seen_nonzero_principal().store(0, std::memory_order_relaxed);
    g_undeclared_mt_se_emitted().store(0, std::memory_order_relaxed);
    g_undeclared_mt_armed_flag().store(0, std::memory_order_relaxed);
}
// Issue #2759: under hard-close, refuse non-zero process-global capture
// writes (multi-eval race). Clear-to-zero always allowed (test reset /
// isolation off). Soft keeps full write for unit ergonomics.
inline void set_isolation_capture_tenant(std::uint64_t tid) noexcept {
    if (tid != 0 && hard_capture_tenant_active()) {
        g_isolation_capture_global_write_suppressed_total_atomic().fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    g_isolation_capture_tenant().store(tid, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t isolation_capture_tenant() noexcept {
    return g_isolation_capture_tenant().load(std::memory_order_relaxed);
}

// Issue #2037: process-wide mutate hotpath hygiene restamp / fail counters
// (mirrored into CompilerMetrics when available).
inline std::atomic<std::uint64_t>& g_hygiene_mutate_restamp_total() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline std::atomic<std::uint64_t>& g_hygiene_mutate_fail_on_stale_total() noexcept {
    static std::atomic<std::uint64_t> v{0};
    return v;
}
inline void record_hygiene_mutate_restamp(std::uint64_t n = 1) noexcept {
    g_hygiene_mutate_restamp_total().fetch_add(n, std::memory_order_relaxed);
}
inline void record_hygiene_mutate_fail_on_stale(std::uint64_t n = 1) noexcept {
    g_hygiene_mutate_fail_on_stale_total().fetch_add(n, std::memory_order_relaxed);
    record_fail_on_stale_strict_sandbox(n);
}

// Issue #2026: linear ownership state codes (mirror linear_rt without
// depending on the evaluator module).
inline constexpr std::uint8_t kLinearUntracked = 0;
inline constexpr std::uint8_t kLinearOwned = 1;
inline constexpr std::uint8_t kLinearBorrowed = 2;
inline constexpr std::uint8_t kLinearMutBorrowed = 3;
inline constexpr std::uint8_t kLinearMoved = 4;

// Result of validate_linear_provenance (shared by steal / GC / IR / boundary).
struct LinearProvenanceResult {
    bool ok = true;
    bool force_deopt = false; // mismatch severe enough to drop/deopt
    const char* reason = nullptr;
};

// Issue #2103 / #2182 / #2207 / #2222: process-wide linear enforce mode
// for IR hot path + shared validate_linear_provenance callers.
//
// ── Decision table (Issue #2222; Agent closed-loop policy) ─────────────
//   production_defaults (Restricted/Strict sandbox)  → process Strict
//   AURA_SANDBOX=off / set_linear_enforce_mode(Soft)  → process Soft
//   inside MutationBoundary (fiber-local depth > 0)   → effective Strict
//     (when g_force_strict_on_mutation_boundary, default on)
//   AURA_LINEAR_ENFORCE=strict|soft                  → process override
//   #2108 composite escape hard-block                → always on (belt)
//
// Production default is Strict (#2207): incomplete forensic trail on
// Move/Borrow/MutBorrow/Drop or dual-path materialize hard-fails (no
// silent half-state continue). Soft is an explicit opt-in for
// experiments / unit Soft-path tests via set_linear_enforce_mode(Soft)
// or AURA_LINEAR_ENFORCE=soft / AURA_SANDBOX=off (security_defaults).
// Steal/GC may still pass require_complete=true regardless of Soft for
// live-root safety.
//
// Issue #2222: MutationBoundary forces *effective* Strict for the
// calling fiber without flipping the process-wide Soft mode (multi-
// fiber safe). Composite #2108 escape hard-block remains independent.
enum class LinearEnforceMode : std::uint8_t {
    Soft = 0,
    Strict = 1,
};

// Issue #2207 AC1: process-wide default Strict (was Soft under #2103).
inline std::atomic<std::uint32_t> g_linear_enforce_mode{
    static_cast<std::uint32_t>(LinearEnforceMode::Strict)};
// Strict hard-fail samples (incomplete trail or other require_complete fail).
// Issue #2207 AC4: also exposed as linear_provenance_hard_fail_total.
inline std::atomic<std::uint64_t> g_linear_strict_hard_fail_total{0};
// Soft incomplete samples that continued (require_complete=false path).
inline std::atomic<std::uint64_t> g_linear_soft_incomplete_continue_total{0};

// Issue #2222: force effective Strict while MutationBoundary holds
// (fiber-local depth). Default on so Soft process mode still early-
// detects incomplete linear×provenance under Agent mutate.
inline std::atomic<std::uint32_t> g_force_strict_on_mutation_boundary{1};
// Outermost boundary enter that forced Soft process → effective Strict.
inline std::atomic<std::uint64_t> g_linear_enforce_mode_forced_boundary_total{0};
// Fiber-local nesting depth for boundary Strict hold.
inline thread_local int s_linear_enforce_boundary_strict_depth = 0;

// Issue #2222 stamp for query surfaces / Agent discovery.
inline constexpr int kLinearEnforceBoundaryAlignIssue = 2222;

// Issue #2207: AC4 public alias for Strict hard-fail counter.
[[nodiscard]] inline std::atomic<std::uint64_t>&
linear_provenance_hard_fail_total_atomic() noexcept {
    return g_linear_strict_hard_fail_total;
}

[[nodiscard]] inline LinearEnforceMode linear_enforce_mode() noexcept {
    return static_cast<LinearEnforceMode>(g_linear_enforce_mode.load(std::memory_order_relaxed));
}

// Issue #2675: single pure API for effective linear enforce. Full
// definition lives here (after `linear_enforce_mode()` getter, before
// the state-mode setters) so the enumerators (`Strict` / `Soft`) are
// visible at the use sites in `linear_enforce_effective_mode()` (line
// ~350) + `linear_enforce_require_complete_effective()` (line ~390).
// The original #2675 ship put the definition at the bottom of the file,
// causing a chicken-and-egg ordering bug. This #2676 fix moves the
// definition to the top (single source of truth, eliminates the
// per-call-site split checks that lived in the legacy #2222 state
// reader).
enum class LinearEnforceEffective : uint8_t {
    Soft = 0,
    Strict = 1,
};
[[nodiscard]] inline LinearEnforceEffective
effective_linear_enforce(bool production_defaults, bool fiber_boundary_hold,
                         bool env_force_strict) noexcept {
    // Decision table (single source of truth — replaces #2222 split):
    //   env_force_strict                          → Strict
    //   production_defaults || fiber_boundary_hold → Strict
    //   else                                      → Soft
    // #2108 cross-batch escape hard-block remains an independent authority
    // (returns its own deny_kind, not through this table).
    if (env_force_strict)
        return LinearEnforceEffective::Strict;
    if (production_defaults)
        return LinearEnforceEffective::Strict;
    if (fiber_boundary_hold)
        return LinearEnforceEffective::Strict;
    return LinearEnforceEffective::Soft;
}

inline void set_linear_enforce_mode(LinearEnforceMode m) noexcept {
    g_linear_enforce_mode.store(static_cast<std::uint32_t>(m), std::memory_order_relaxed);
}

inline void set_force_strict_on_mutation_boundary(bool on) noexcept {
    g_force_strict_on_mutation_boundary.store(on ? 1u : 0u, std::memory_order_relaxed);
}
[[nodiscard]] inline bool force_strict_on_mutation_boundary() noexcept {
    return g_force_strict_on_mutation_boundary.load(std::memory_order_relaxed) != 0;
}

// Issue #2222: MutationBoundaryGuard enter — arm fiber-local Strict hold.
// Returns true when this call armed a new Soft→Strict force (outermost
// under process Soft). Nested enters only bump depth.
inline bool mutation_boundary_push_linear_enforce_strict() noexcept {
    if (!force_strict_on_mutation_boundary())
        return false;
    bool forced = false;
    if (s_linear_enforce_boundary_strict_depth == 0 &&
        linear_enforce_mode() != LinearEnforceMode::Strict) {
        g_linear_enforce_mode_forced_boundary_total.fetch_add(1, std::memory_order_relaxed);
        forced = true;
    }
    ++s_linear_enforce_boundary_strict_depth;
    return forced;
}

// Issue #2222: MutationBoundaryGuard exit — drop one Strict-hold level.
inline void mutation_boundary_pop_linear_enforce_strict() noexcept {
    if (s_linear_enforce_boundary_strict_depth <= 0)
        return;
    --s_linear_enforce_boundary_strict_depth;
}

[[nodiscard]] inline bool linear_enforce_boundary_strict_active() noexcept {
    return s_linear_enforce_boundary_strict_depth > 0;
}

// Effective mode: boundary hold wins over process Soft (#2222).
// Issue #2675: refactored to route through the single pure API
// `effective_linear_enforce()` so AST audit, IR executor, post-mutate, and
// cross-closure all share one decision table (no per-callsite duplication).
[[nodiscard]] inline LinearEnforceMode linear_enforce_effective_mode() noexcept {
    const bool fiber_hold = linear_enforce_boundary_strict_active();
    const bool prod_defaults = (linear_enforce_mode() == LinearEnforceMode::Strict) &&
                               !fiber_hold; // caller already chose Strict via process mode
    // Note: prod_defaults here is the process-mode-Strict signal, not the
    // sandbox production flag (matches the body’s “production_defaults”
    // semantics for effective-mode resolution). The sandbox flag is
    // threaded separately at the IR executor / boundary call sites.
    if (effective_linear_enforce(/*production_defaults=*/prod_defaults,
                                 /*fiber_boundary_hold=*/fiber_hold,
                                 /*env_force_strict=*/false) == LinearEnforceEffective::Strict) {
        return LinearEnforceMode::Strict;
    }
    return LinearEnforceMode::Soft;
}

// IR hot path / dual-path apply: true when Strict mode is active OR
// fiber is under MutationBoundary Strict hold (#2222).
// Steal/GC enforce paths that always require complete pass true explicitly.
// Issue #2675: routes through `effective_linear_enforce()` as single
// source of truth; existing callers continue to get the bool return.
[[nodiscard]] inline bool linear_enforce_require_complete() noexcept {
    return linear_enforce_effective_mode() == LinearEnforceMode::Strict;
}

// Issue #2675: pure overload for caller-supplied state (cross-closure
// secondary gate + IR executor / post-mutate wire-up). Returns true when
// the caller’s snapshot of state maps to Strict under the single decision
// table. Use this at call sites where production_defaults /
// fiber_boundary_hold / env_force_strict are already in scope.
[[nodiscard]] inline bool
linear_enforce_require_complete_effective(bool production_defaults, bool fiber_boundary_hold,
                                          bool env_force_strict) noexcept {
    return effective_linear_enforce(production_defaults, fiber_boundary_hold, env_force_strict) ==
           LinearEnforceEffective::Strict;
}

// Test harness Soft opt-in: Soft-mode unit tests force Soft explicitly
// (AC3). Does NOT change the production process default (Strict).
inline void reset_linear_enforce_mode_for_test() noexcept {
    g_linear_enforce_mode.store(static_cast<std::uint32_t>(LinearEnforceMode::Soft),
                                std::memory_order_relaxed);
    g_linear_strict_hard_fail_total.store(0, std::memory_order_relaxed);
    g_linear_soft_incomplete_continue_total.store(0, std::memory_order_relaxed);
    g_force_strict_on_mutation_boundary.store(1, std::memory_order_relaxed);
    g_linear_enforce_mode_forced_boundary_total.store(0, std::memory_order_relaxed);
    s_linear_enforce_boundary_strict_depth = 0;
}

// Restore production default Strict after Soft unit suites (AC1).
inline void restore_linear_enforce_production_default_for_test() noexcept {
    g_linear_enforce_mode.store(static_cast<std::uint32_t>(LinearEnforceMode::Strict),
                                std::memory_order_relaxed);
    g_force_strict_on_mutation_boundary.store(1, std::memory_order_relaxed);
    s_linear_enforce_boundary_strict_depth = 0;
}

// Issue #2026: unified linear ownership + provenance consistency check.
//
// Policy (shared across fiber-steal, GC safepoint, MutationBoundary failure,
// and IR executor linear ops):
//   - Untracked: always ok (no linear root)
//   - Moved as a live root: mismatch + force_deopt (use-after-move)
//   - Owned/Borrowed/MutBorrowed with stale frame_version: mismatch + deopt
//   - bridge_epoch != 0 and != current: mismatch + deopt (steal/GC domain)
//   - Tracked linear with both provenance_id==0 and mutation_id==0:
//     incomplete forensic trail → bump incomplete; force_deopt when
//     require_complete=true (steal/GC enforce paths pass true; IR
//     Move/Borrow/Drop + dual-path apply use linear_enforce_require_complete()
//     — production Strict #2207 / #2103, Soft only explicit opt-in)
//
// node_id is for audit/forensics (env_id or AST node); 0 when unavailable.
[[nodiscard]] inline LinearProvenanceResult
validate_linear_provenance(std::uint8_t linear_state, std::uint32_t node_id = 0,
                           std::uint32_t provenance_id = 0, std::uint64_t mutation_id = 0,
                           std::uint64_t frame_version = 0, std::uint64_t current_version = 0,
                           std::uint64_t bridge_epoch = 0, std::uint64_t current_bridge_epoch = 0,
                           bool require_complete = false) noexcept {
    (void)node_id;
    auto& m = g_provenance_enforcement();
    m.linear_provenance_checks_total.fetch_add(1, std::memory_order_relaxed);
    LinearProvenanceResult r;

    if (linear_state == kLinearUntracked) {
        m.linear_provenance_ok_total.fetch_add(1, std::memory_order_relaxed);
        return r;
    }

    // Moved must never remain a live GC/steal root.
    if (linear_state == kLinearMoved) {
        r.ok = false;
        r.force_deopt = true;
        r.reason = "Moved linear live root";
        m.linear_provenance_mismatch_total.fetch_add(1, std::memory_order_release);
        m.linear_provenance_moved_live_total.fetch_add(1, std::memory_order_release);
        m.linear_provenance_deopt_total.fetch_add(1, std::memory_order_release);
        m.cross_layer_provenance_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        return r;
    }

    // EnvFrame version drift (steal / mutate concurrent with GC).
    if (current_version != 0 && frame_version != 0 && frame_version < current_version) {
        r.ok = false;
        r.force_deopt = true;
        r.reason = "linear EnvFrame version stale";
        m.linear_provenance_mismatch_total.fetch_add(1, std::memory_order_release);
        m.linear_provenance_deopt_total.fetch_add(1, std::memory_order_release);
        return r;
    }

    // Bridge epoch drift across COW / compact / steal.
    if (bridge_epoch != 0 && current_bridge_epoch != 0 && bridge_epoch != current_bridge_epoch) {
        r.ok = false;
        r.force_deopt = true;
        r.reason = "linear bridge_epoch mismatch";
        m.linear_provenance_mismatch_total.fetch_add(1, std::memory_order_release);
        m.linear_provenance_deopt_total.fetch_add(1, std::memory_order_release);
        return r;
    }

    // Tracked linear without forensic provenance (incomplete chain).
    if (provenance_id == 0 && mutation_id == 0) {
        m.linear_provenance_incomplete_total.fetch_add(1, std::memory_order_relaxed);
        if (require_complete) {
            r.ok = false;
            r.force_deopt = true;
            r.reason = "linear provenance incomplete";
            m.linear_provenance_mismatch_total.fetch_add(1, std::memory_order_release);
            m.linear_provenance_deopt_total.fetch_add(1, std::memory_order_release);
            // Issue #2103: Strict / require_complete hard-fail sample.
            g_linear_strict_hard_fail_total.fetch_add(1, std::memory_order_relaxed);
            return r;
        }
        // Soft (#2103): incomplete forensic trail — metric only, continue.
        g_linear_soft_incomplete_continue_total.fetch_add(1, std::memory_order_relaxed);
    }

    m.linear_provenance_ok_total.fetch_add(1, std::memory_order_relaxed);
    return r;
}

// Completeness ratio in basis points (0–10000): ok / checks.
[[nodiscard]] inline std::uint64_t linear_provenance_consistency_bp() noexcept {
    auto& m = g_provenance_enforcement();
    const auto c = m.linear_provenance_checks_total.load(std::memory_order_relaxed);
    const auto ok = m.linear_provenance_ok_total.load(std::memory_order_relaxed);
    // Completeness is vacuously true when no checks ran; this is the one
    // metric that deliberately reports 100% rather than "no data".
    return static_cast<std::uint64_t>(::aura::compiler::basis_points_vacuous_full(ok, c));
}

// Issue #1877: last MacroIntroduced hygiene → provenance stamp so truncated
// blame chains can append a hygiene frame (traceable under AI self-modify).
struct HygieneProvenanceStamp {
    std::atomic<std::uint32_t> node_id{0};
    std::atomic<std::uint64_t> tenant_id{0};
    std::atomic<std::uint64_t> source_mutation_id{0};
    std::atomic<std::uint32_t> fiber_id{0};
    std::atomic<std::uint64_t> seq{0};

    void reset() noexcept {
        node_id.store(0, std::memory_order_relaxed);
        tenant_id.store(0, std::memory_order_relaxed);
        source_mutation_id.store(0, std::memory_order_relaxed);
        fiber_id.store(0, std::memory_order_relaxed);
        seq.store(0, std::memory_order_relaxed);
    }
};

// Validate tenant_id against current principal (hot-path helper for #1877).
// Zero on either side is treated as "unset" (compatible with legacy refs).
[[nodiscard]] inline bool tenant_ids_compatible(std::uint64_t ref_tenant,
                                                std::uint64_t current_tenant) noexcept {
    if (ref_tenant == 0 || current_tenant == 0)
        return true;
    return ref_tenant == current_tenant;
}

// Issue #2056: central StableNodeRef tenant + fiber stamp (layout fields only).
// Called from Evaluator::stamp_stable_ref / create helpers. Does not touch
// gen/wrap/cow — those stay FlatAST capture responsibilities.
// `tenant_id` may be 0 (unset / single-tenant). Always writes tenant_id so
// create paths never leave a stale foreign stamp when principal is 0.
template <typename StableRefT>
inline void stamp_stable_ref_fields(StableRefT& ref, std::uint64_t tenant_id,
                                    std::uint32_t fiber_id = 0) noexcept {
    ref.tenant_id = tenant_id;
    if (fiber_id != 0 && ref.fiber_id == 0)
        ref.fiber_id = fiber_id;
    record_stable_ref_tenant_stamp();
}

// Issue #2125: stamp from isolation capture principal when active.
// No-op when principal is 0 (isolation off / unset) so raw make_ref
// stays unstamped for single-tenant and #2056 "capability-only" paths.
// Shares stamp_stable_ref_fields with Evaluator::stamp_stable_ref /
// pin_node_for_atomic_batch (defense-in-depth on the batch path).
//
// Issue #2705 / #2759: under production multi-tenant / Strict /
// AURA_HARD_CAPTURE_TENANT the global path is hard-closed — refuse stamp,
// leave tenant_id unchanged, bump evaluator_miss. Soft / sandbox=off /
// tenant=0 stay zero-cost permissive (#2687 AC4). Production multi-eval
// authority is Evaluator::stamp_stable_ref (capability_tenant_id_).
// Prefer make_ref_layout + Evaluator::stamp_stable_ref for authority paths
// so hard-close does not false-count evaluator_miss (#2759).
template <typename StableRefT>
inline bool maybe_stamp_stable_ref_isolation_tenant(StableRefT& ref,
                                                    std::uint32_t fiber_id = 0) noexcept {
    // Issue #2687: track the global-fallback path so production multi-eval
    // dashboards can detect FlatAST factories that should be calling
    // Evaluator::stamp_stable_ref instead. The global stays as best-effort
    // mirror for non-Evaluator call sites (single-tenant / test harness).
    const auto tid = isolation_capture_tenant();
    if (tid == 0)
        return false;
    // Issue #2705: production hard-close — no stamp from process-global under
    // multi-tenant / Strict (prevents cross-tenant provenance pollution when
    // FlatAST make_ref races a foreign g_isolation_capture_tenant).
    if (hard_capture_tenant_active()) {
        g_isolation_capture_stamp_evaluator_miss_total_atomic().fetch_add(
            1, std::memory_order_relaxed);
        return false;
    }
    g_isolation_capture_stamp_global_fallback_total_atomic().fetch_add(1,
                                                                       std::memory_order_relaxed);
    stamp_stable_ref_fields(ref, tid, fiber_id);
    record_stable_ref_tenant_stamp_capture();
    return true;
}

// Forward decl so reset can clear last_hygiene on the process-wide tracker.
struct ProvenanceTracker;
inline ProvenanceTracker& g_provenance_tracker() noexcept;

struct ProvenanceStatsSnapshot {
    std::uint64_t auto_refresh = 0;
    std::uint64_t epoch_fence_hit = 0;
    std::uint64_t cross_layer_mismatch = 0;
    std::uint64_t ensure_calls = 0;
    std::uint64_t ensure_success = 0;
    std::uint64_t ensure_fail = 0;
    std::uint64_t fiber_mismatch = 0;
    std::uint64_t policy_enforced = 0;
    std::uint64_t hot_path_refresh = 0;
    std::uint64_t boundary_pinned_auto_restamp = 0;
    std::uint64_t cross_cow_provenance_enforced = 0;
    std::uint64_t macro_hygiene_provenance_hits = 0;
    std::uint64_t fail_on_stale_strict_sandbox = 0;
    // Issue #2056
    std::uint64_t tenant_stamps = 0;
    std::uint64_t cross_tenant_denies = 0;
    std::uint64_t tenant_preserved_on_refresh = 0;
    // Issue #2125
    std::uint64_t tenant_stamp_capture = 0;
    std::uint64_t tenant_stamp_zero_rejected = 0;
    // Issue #2404
    std::uint64_t export_refresh = 0;
    std::uint64_t export_valid = 0;
    std::uint64_t export_stale_reject = 0;
    int phase = kProvenanceTrackerPhase;
    int issue = kProvenanceTrackerIssue;
};

[[nodiscard]] inline ProvenanceStatsSnapshot snapshot_provenance_enforcement() noexcept {
    auto& m = g_provenance_enforcement();
    return ProvenanceStatsSnapshot{
        m.stable_ref_auto_refresh_total.load(std::memory_order_relaxed),
        m.stable_ref_epoch_fence_hit_total.load(std::memory_order_relaxed),
        m.cross_layer_provenance_mismatch_total.load(std::memory_order_relaxed),
        m.ensure_valid_calls_total.load(std::memory_order_relaxed),
        m.ensure_valid_success_total.load(std::memory_order_relaxed),
        m.ensure_valid_fail_total.load(std::memory_order_relaxed),
        m.fiber_id_mismatch_total.load(std::memory_order_relaxed),
        m.policy_enforced_total.load(std::memory_order_relaxed),
        m.hot_path_auto_refresh_total.load(std::memory_order_relaxed),
        m.boundary_pinned_auto_restamp_total.load(std::memory_order_relaxed),
        m.cross_cow_provenance_enforced_total.load(std::memory_order_relaxed),
        m.macro_hygiene_provenance_hits_total.load(std::memory_order_relaxed),
        m.fail_on_stale_strict_sandbox_total.load(std::memory_order_relaxed),
        m.stable_ref_tenant_stamp_total.load(std::memory_order_relaxed),
        m.stable_ref_cross_tenant_deny_total.load(std::memory_order_relaxed),
        m.stable_ref_tenant_preserved_on_refresh_total.load(std::memory_order_relaxed),
        m.stable_ref_tenant_stamp_capture_total.load(std::memory_order_relaxed),
        m.stable_ref_tenant_stamp_zero_rejected_total.load(std::memory_order_relaxed),
        m.stable_ref_export_refresh_total.load(std::memory_order_relaxed),
        m.stable_ref_export_valid_total.load(std::memory_order_relaxed),
        m.stable_ref_export_stale_reject_total.load(std::memory_order_relaxed),
        kProvenanceTrackerPhase,
        kProvenanceTrackerIssue,
    };
}

// Issue #3629: direct-mapped occupancy ring backing the #3415 NodeId
// stamp store. One seqlock-protected slot per node_id & (kRing - 1);
// a stamp on another node never evicts a foreign owner — a same-slot
// collision refuses the overwrite (#3641: collision is fail-closed,
// first stainer keeps the slot; the consult borrows the occupant's
// tenant for the foreign deny). The per-slot
// seqlock (odd = writing, even = stable, release/acquire fences) also
// closes the cross-thread plain-field race the single slot had by
// design (stamp_stable_ref is const noexcept — no mutex on this path).
struct NodeOccupancySlot {
    std::atomic<std::uint32_t> seq{0};       // even = stable, odd = writing
    std::atomic<std::uint32_t> node_id{0};   // guarded by seq
    std::atomic<std::uint64_t> tenant_id{0}; // guarded by seq
};
inline constexpr std::size_t kNodeOccupancyRingSlots = 256; // power of two
inline constexpr int kNodeOccupancyRingIssue = 3629;

// Lightweight tracker (Phase 2): mutation_id + epoch fence bookkeeping.
// FlatAST::StableNodeRef remains the production handle; this tracks policy metrics.
struct ProvenanceTracker {
    std::atomic<std::uint64_t> records{0};
    mutable std::atomic<std::uint64_t> validations{0};
    std::atomic<std::uint64_t> dirty_propagations{0};
    AutoRefreshPolicy policy = AutoRefreshPolicy::AutoRefreshOnBoundary;
    // Issue #1877: last hygiene stamp lives on the process-wide tracker so
    // module TUs (type_checker) and non-module TUs (tests/audit) share it.
    HygieneProvenanceStamp last_hygiene{};
    // Issue #3415: Evaluator stamps of workspace NodeIds. Occupancy
    // `require_effect_for_node_id` consults this so Restricted+MT cannot
    // restamp a foreign owner as the caller. Soft/Off does not write.
    // Issue #3629: store is the direct-mapped occupancy ring (see
    // NodeOccupancySlot above) — replaces the evictable single slot.
    NodeOccupancySlot node_occupancy_ring[kNodeOccupancyRingSlots]{};

    void record_mutation() noexcept { records.fetch_add(1, std::memory_order_relaxed); }
    void set_policy(AutoRefreshPolicy p) noexcept { policy = p; }
    [[nodiscard]] AutoRefreshPolicy get_policy() const noexcept { return policy; }

    // mutation_id check (legacy scaffold API, still used by demos).
    [[nodiscard]] bool validate_mutation_id(std::uint64_t captured,
                                            std::uint64_t current_source) const noexcept {
        validations.fetch_add(1, std::memory_order_relaxed);
        return captured == 0 || captured == current_source;
    }

    // Epoch fence: true if still fresh (captured == current or captured==0 legacy).
    [[nodiscard]] bool epoch_fence_ok(std::uint64_t captured_epoch,
                                      std::uint64_t current_epoch) const noexcept {
        if (captured_epoch == 0)
            return true; // unstamped / legacy
        return captured_epoch == current_epoch;
    }
};

// Namespace-scope inline (not function-local static) so module TUs that
// include this header in the global module fragment share one instance
// with non-module TUs (tests / typed_mutation_audit). Issue #1877.
inline ProvenanceTracker g_provenance_tracker_storage{};

inline ProvenanceTracker& g_provenance_tracker() noexcept {
    return g_provenance_tracker_storage;
}

// Alias onto process-wide tracker (module-safe shared state).
inline HygieneProvenanceStamp& g_last_hygiene_provenance_stamp() noexcept {
    return g_provenance_tracker().last_hygiene;
}

// Issue #3415: stamp-slot for occupancy NodeId isolation. Write only from
// Evaluator::stamp_stable_ref under Restricted/Strict (Soft/Off skip).
// Issue #3629: backing store is the direct-mapped occupancy ring —
// per-slot seqlock, no mutex (stamp_stable_ref stays const noexcept).
inline constexpr int kBareNodeIdIsolationIssue = 3415;
inline constexpr int kNodeOccupancyCollisionIssue = 3641;
inline void note_stamped_node(std::uint32_t node_id, std::uint64_t tenant_id,
                              bool refuse_foreign_owner = false) noexcept {
    if (node_id == 0)
        return;
    auto& t = g_provenance_tracker();
    auto& slot = t.node_occupancy_ring[node_id & (kNodeOccupancyRingSlots - 1)];
    // Issue #6349: multi-writer CAS claim even→odd (acq_rel) serializes
    // stampers on a shared slot; the release fence orders payload stores
    // after the odd marker on weak memory.
    std::uint32_t s = slot.seq.load(std::memory_order_relaxed);
    for (;;) {
        if ((s & 1u) != 0u) {
            s = slot.seq.load(std::memory_order_relaxed);
            continue;
        }
        if (slot.seq.compare_exchange_weak(s, s + 1u, std::memory_order_acq_rel,
                                           std::memory_order_relaxed))
            break;
    }
#if !defined(__clang__)
    contract_assert((s & 1u) == 0u);
#endif
    aura::util::thread_fence(std::memory_order_release);
    // Issue #3641: under the consult regime (Strict, or Restricted+MT) a
    // stamp must not evict a foreign node's occupancy nor flip a foreign
    // owner's tenant to the caller — same-slot collision is fail-closed,
    // not evict. The occupied payload is stable while we own the odd claim.
    if (refuse_foreign_owner) {
        const auto n = slot.node_id.load(std::memory_order_relaxed);
        const auto tn = slot.tenant_id.load(std::memory_order_relaxed);
        if (n != 0 && n != node_id) {
            // foreign node owns this slot — do not evict
            slot.seq.store(s, std::memory_order_release); // rollback: keep occupant
            return;
        }
        if (n == node_id && tn != 0 && tn != tenant_id) {
            // same node, foreign owner — do not flip owner
            slot.seq.store(s, std::memory_order_release); // rollback: keep occupant
            return;
        }
    }
    slot.node_id.store(node_id, std::memory_order_relaxed);
    slot.tenant_id.store(tenant_id, std::memory_order_relaxed);
    slot.seq.store(s + 2u, std::memory_order_release); // even: stable
}

struct NodeOccupancySnapshot {
    std::uint32_t node_id = 0;
    std::uint64_t tenant_id = 0;
    bool stable = false;
};

// Issue #6349: seqlock read — payload loads stay before the acquire fence
// and the closing sequence load; an odd or changed sequence is fail-closed.
[[nodiscard]] inline NodeOccupancySnapshot
read_node_occupancy_slot(const NodeOccupancySlot& slot) noexcept {
    const auto s1 = slot.seq.load(std::memory_order_acquire);
    if ((s1 & 1u) != 0u)
        return {};
    const auto n = slot.node_id.load(std::memory_order_relaxed);
    const auto tn = slot.tenant_id.load(std::memory_order_relaxed);
    aura::util::thread_fence(std::memory_order_acquire);
    const auto s2 = slot.seq.load(std::memory_order_relaxed);
    if (s2 != s1)
        return {};
#if !defined(__clang__)
    contract_assert((s1 & 1u) == 0u);
#endif
    return NodeOccupancySnapshot{n, tn, true};
}

[[nodiscard]] inline std::uint64_t existing_stamp_for_node(std::uint32_t node_id) noexcept {
    if (node_id == 0)
        return 0;
    const auto& t = g_provenance_tracker();
    const auto& slot = t.node_occupancy_ring[node_id & (kNodeOccupancyRingSlots - 1)];
    const auto snap = read_node_occupancy_slot(slot);
    if (!snap.stable)
        return 0; // torn read — treat as miss (caller-stamp fallback)
    return snap.node_id == node_id ? snap.tenant_id : 0;
}
struct NodeOccupancyView {
    std::uint32_t node_id;
    std::uint64_t tenant_id;
};
// Issue #3641: slot-level view — which stamp occupies the ring slot for
// node_id, regardless of node match. The occupancy consult uses it to
// fail-closed same-slot collisions (slot held by another node's stamp →
// caller-stamp would false-allow a foreign-occupied NodeId). Torn /
// writer-in-flight reads report unoccupied — the same bounded transient
// residual existing_stamp_for_node already documents.
[[nodiscard]] inline NodeOccupancyView occupying_stamp_for_node(std::uint32_t node_id) noexcept {
    if (node_id == 0)
        return {};
    const auto& t = g_provenance_tracker();
    const auto& slot = t.node_occupancy_ring[node_id & (kNodeOccupancyRingSlots - 1)];
    const auto snap = read_node_occupancy_slot(slot);
    if (!snap.stable)
        return {};
    return {snap.node_id, snap.tenant_id};
}

// Issue #4051: third read state for the occupancy ring. The seqlock window
// (odd seq = writer in flight) and a torn read (seq changed across the two
// acquire loads) are NOT an empty slot — they are Uncertain. Both
// existing_stamp_for_node() and occupying_stamp_for_node() collapse that
// window to "no stamp" (0 / {}), which is correct for their read-path
// callers but must never be read as "nobody owns this NodeId" by the write
// path: the read path restamp_read_ref already denies the same window.
// require_effect_for_node_id consults this predicate under the consult
// regime and fail-closes through the existing IsolationDeny face rather
// than caller-stamping a possibly foreign-owned NodeId mid-write.
enum class NodeOccupancyRead {
    Stable,    // even seq, unchanged across the load pair
    Uncertain, // odd seq (writer in flight) or torn (seq moved between loads)
};

[[nodiscard]] inline NodeOccupancyRead
occupancy_read_state_for_node(std::uint32_t node_id) noexcept {
    if (node_id == 0)
        return NodeOccupancyRead::Stable;
    const auto& t = g_provenance_tracker();
    const auto& slot = t.node_occupancy_ring[node_id & (kNodeOccupancyRingSlots - 1)];
    const auto snap = read_node_occupancy_slot(slot);
    if (!snap.stable)
        return NodeOccupancyRead::Uncertain; // torn read — not an empty slot
    return NodeOccupancyRead::Stable;
}

inline void clear_last_stamped_node_for_test() noexcept {
    auto& t = g_provenance_tracker();
    for (auto& slot : t.node_occupancy_ring) {
        slot.seq.store(0, std::memory_order_relaxed);
        slot.node_id.store(0, std::memory_order_relaxed);
        slot.tenant_id.store(0, std::memory_order_relaxed);
    }
}

// Stamp hygiene violation into process-wide provenance tracker + last stamp.
// tenant_id from workspace_isolation / CapabilityGrant principal.
// Issue #1877: called from TypedMutationAudit hygiene gate so both audit
// trail and provenance tracker see MacroIntroduced blocks.
inline void record_macro_hygiene_provenance(std::uint32_t node_id, std::uint64_t tenant_id = 0,
                                            std::uint64_t mutation_id = 0,
                                            std::uint32_t fiber_id = 0) noexcept {
    auto& tr = g_provenance_tracker();
    tr.record_mutation();
    record_macro_hygiene_provenance_hit();
    auto& s = tr.last_hygiene;
    s.node_id.store(node_id, std::memory_order_relaxed);
    s.tenant_id.store(tenant_id, std::memory_order_relaxed);
    s.source_mutation_id.store(mutation_id, std::memory_order_relaxed);
    s.fiber_id.store(fiber_id, std::memory_order_relaxed);
    s.seq.fetch_add(1, std::memory_order_relaxed);
}

inline void reset_provenance_enforcement_for_test() noexcept {
    auto& m = g_provenance_enforcement();
    m.stable_ref_auto_refresh_total.store(0, std::memory_order_relaxed);
    m.stable_ref_epoch_fence_hit_total.store(0, std::memory_order_relaxed);
    m.cross_layer_provenance_mismatch_total.store(0, std::memory_order_relaxed);
    m.ensure_valid_calls_total.store(0, std::memory_order_relaxed);
    m.ensure_valid_success_total.store(0, std::memory_order_relaxed);
    m.ensure_valid_fail_total.store(0, std::memory_order_relaxed);
    m.fiber_id_mismatch_total.store(0, std::memory_order_relaxed);
    m.policy_enforced_total.store(0, std::memory_order_relaxed);
    m.hot_path_auto_refresh_total.store(0, std::memory_order_relaxed);
    m.boundary_pinned_auto_restamp_total.store(0, std::memory_order_relaxed);
    m.cross_cow_provenance_enforced_total.store(0, std::memory_order_relaxed);
    m.macro_hygiene_provenance_hits_total.store(0, std::memory_order_relaxed);
    m.fail_on_stale_strict_sandbox_total.store(0, std::memory_order_relaxed);
    m.stable_ref_tenant_stamp_total.store(0, std::memory_order_relaxed);
    m.stable_ref_cross_tenant_deny_total.store(0, std::memory_order_relaxed);
    m.stable_ref_tenant_preserved_on_refresh_total.store(0, std::memory_order_relaxed);
    m.stable_ref_tenant_stamp_capture_total.store(0, std::memory_order_relaxed);
    m.stable_ref_tenant_stamp_zero_rejected_total.store(0, std::memory_order_relaxed);
    m.stable_ref_export_refresh_total.store(0, std::memory_order_relaxed);
    m.stable_ref_export_valid_total.store(0, std::memory_order_relaxed);
    m.stable_ref_export_stale_reject_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_stamped_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_unstamped_prevented_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_restamp_lag_prevented_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_restamp_lag_soft_observe_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_restamp_lag_last_reason.store(0, std::memory_order_relaxed);
    m.query_stable_ref_restamp_torn_reject_total.store(0, std::memory_order_relaxed);
    m.query_stable_ref_restamp_torn_soft_observe_total.store(0, std::memory_order_relaxed);
    set_isolation_capture_tenant(0);
    m.linear_provenance_checks_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_ok_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_mismatch_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_moved_live_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_incomplete_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_deopt_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_steal_checks_total.store(0, std::memory_order_relaxed);
    m.linear_provenance_gc_checks_total.store(0, std::memory_order_relaxed);
    g_provenance_tracker().last_hygiene.reset();
    clear_last_stamped_node_for_test(); // Issue #3629: reset the occupancy ring.
}

// Soft-mode + last_hygiene isolation for Strict incomplete walks.
inline void reset_linear_enforce_and_hygiene_for_test() noexcept {
    reset_linear_enforce_mode_for_test();
    g_provenance_tracker().last_hygiene.reset();
}

} // namespace aura::core::provenance

#endif // AURA_CORE_PROVENANCE_TRACKER_HH
