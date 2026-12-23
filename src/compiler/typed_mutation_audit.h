#include "core/scale_constants.hh"
// typed_mutation_audit.h — Issue #1589 / #1216 / #1882: production TypedMutationAuditPass.
// Thread-safe strategy gate, contextual event capture, in-memory ring trail.
// #1882: AOT hot-update + JIT hotpath audit capture.
// Issue #2818: cold-start default is AuditStrategy::Full (every mutation
// audited + invariant hard-gate). Sampled/ratio=4 is opt-in only via
// apply_dev_audit_defaults() (tests / AURA_SANDBOX=off). Deployments that
// never call apply_production_audit_defaults still audit fully.
// Header form so serve/evaluator/tests can include without module churn.
//
// Issue #3452 (I4 compile-time): this header is AuditStrategy / trail /
// commit-readiness / mid-abort SSOT. It does not reject a mutate:*
// registered without Guard. That gate lives in mutate_dispatch.hh
// MutateRegKind + scripts/coverage/modules/mutate_dispatch_sole_guard.py
// (gated by check_domain_compiler.py) (raw
// add("mutate: must be MetadataGuardExempt). Do not add a
// requires_mutation_guard concept here (include-order cascade). A
// Success trail is not a Guard.

#ifndef AURA_COMPILER_TYPED_MUTATION_AUDIT_H
#define AURA_COMPILER_TYPED_MUTATION_AUDIT_H

#include "core/runtime_config.hh"
#include "core/provenance_tracker.hh"
#include "core/atomic_fence_port.h"
#include "core/resource_quota.hh"     // process_resource_quota_manager (#2493 mid resolve)
#include "core/security_event_wal.hh" // #3054 emit_security_event_durable on refuse
#include "security_capabilities.h"    // #3676 aura_fiber_current_id (C ABI) for SE join
#include "core/workspace_epoch.hh"    // current_mutation_epoch (#2493 mid resolve)
// Issue #3375: force_wal block in apply_production_audit_defaults needs the
// sandbox + capability + mutation_audit_wal + wal_slo facades. The same
// headers are already pulled in by security_defaults.hh (which calls
// apply_production_audit_defaults from its step 3). Pulling them here too
// keeps the inline helper self-contained without circular include on
// security_defaults.hh.
#include "core/capability_model.hh"
#include "core/mutation_audit_wal.hh"
#include "core/sandbox.hh"
#include "core/wal_append_fail_slo.h"
#include "core/cpp26_contract_stats.h" // #3490 note_hot_contract_harden_armed
// Issue #2836: resolve-time mid-fallback hard face is absolute zero-tolerance
// (no SLO rate check). Schedule-gate (#2630/#2594) still uses
// audit_mid_fallback_slo.h; include removed from this header after #2836.

// Issue #2758: thin count API (defined in ownership_rebind.cpp) so this
// header does not include ownership_rebind.h (avoid include-order cascade).
namespace aura::compiler {
[[nodiscard]] std::size_t linear_or_dirty_roots_count_for_rebind() noexcept;
} // namespace aura::compiler

// Issue #3361 / #3313: densify-entry revalidate without a complete Evaluator
// type in this header. Strong def: evaluator_mutation_boundary.cpp.
extern "C" void aura_evaluator_enforce_linear_on_densify(void* ev) noexcept;

#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Issue #2899: C bridges for IR fast-path eligibility (file scope — not
// nested inside a function / namespace block). Defined in
// evaluator_fiber_mutation.cpp / typed_mutation_audit_hooks.cpp.
extern "C" std::size_t aura_evaluator_mutation_boundary_depth();
// Issue #4870: soft orch frames are not real mutation boundaries.
extern "C" std::size_t aura_evaluator_soft_boundary_depth();
extern "C" int aura_escape_move_gate_active() noexcept;
extern "C" void aura_escape_move_gate_clear() noexcept;
extern "C" std::uint32_t aura_process_mutation_boundary_held_count() noexcept;
// Issue #3170: TypeChecker-using bodies live in evaluator_mutation_boundary.cpp
// (module TU, C linkage). This header stays TypeChecker-free so
// contract_handler / value_tags / shape_profiler compile.
extern "C" std::uint64_t aura_occurrence_goal_fingerprint_tc(void* tc_handle) noexcept;
extern "C" std::uint64_t aura_clear_occurrence_persist_snapshot_tc(void* tc_handle) noexcept;
// Issue #3482: Evaluator-backed persist clear (strong def in
// evaluator_mutation_boundary.cpp). Steal restamp calls this after the
// face drop so persist log cannot rehydrate pre-steal snapshot.
extern "C" void aura_clear_occurrence_persist_buffer(void* ev_ptr) noexcept;
// Issue #3346: last-look CS fingerprint + live_goal_count vs the values
// about to be stamped. Strong def in evaluator_mutation_boundary.cpp
// (TypeChecker-using). Weak stub in test_concurrent_stubs.cpp returns 1
// (match) so light-link binaries that instantiate the stamp builders
// still link. Soft/Off never calls this (header early-return).
extern "C" int aura_stamp_last_look_cs_matches(void* tc_handle, std::uint64_t expected_goals,
                                               std::uint64_t expected_fp) noexcept;
// Issue #3347: residual CastOp undermark remirror before commit_readiness
// / grant. Strong def in dirty_propagation.ixx. Weak stub in
// test_concurrent_stubs.cpp returns 0 (no persist in light-link).
extern "C" std::size_t aura_force_residual_castop_undermark_into_cone() noexcept;
extern "C" int aura_residual_castop_undermark_pending() noexcept;
extern "C" void aura_reset_residual_castop_persist_for_test() noexcept;
// Issue #3294 CI: production-defaults members arm the one-way process-wide
// GeneralObjectPin required pref (security_defaults.hh step 15, #2597). The
// dev/test face reset must disarm it again, or every later (set-code) in the
// same process fails closed (no workspace -> typecheck/query no-op -> AC4 /
// dirty-cone failures). Strong def in typed_mutation_audit_hooks.cpp; weak
// stub in test_concurrent_stubs.cpp (light-link).
extern "C" void aura_reset_general_object_pin_required_for_test() noexcept;
// Issue #3379: TLS slot for the current commit-readiness Evaluator.
// Caller (boundary enter / outermost Guard) sets it; the fill bridge
// reads it. Forward declarations for the bridges live further down
// near the CommitReadinessInput struct definition (C ABI can't
// forward-declare a struct member pointer cleanly here without
// introducing a duplicate struct decl that gcc 16.1 trips on).
inline thread_local void* g_tls_audit_commit_readiness_evaluator = nullptr;
extern "C" void aura_typed_audit_note_readiness_evaluator(void* ev) noexcept;
extern "C" void aura_typed_audit_clear_readiness_evaluator() noexcept;
// Issue #3233: production arms PCV stale-span exclusive (defined in
// typed_mutation_audit_hooks.cpp). Soft/dev clears it.
extern "C" void aura_pcv_set_stale_span_exclusive(int on) noexcept;
// Issue #3380: recover C ABI at file scope so unqualified test calls
// (`aura_typed_audit_test_*`) resolve. Nested `extern "C"` inside
// namespace typed_audit hid those names from file-scope lookup
// (gcc 16; same rule as #3343). Strong defs in
// evaluator_mutation_boundary.cpp. Tests that used
// typed_audit::aura_typed_audit_test_* now call the unmangled names.
extern "C" void* aura_typed_audit_current_commit_type_checker() noexcept;
extern "C" bool aura_typed_audit_try_occurrence_hard_face_full_solve_recover() noexcept;
// Issue #4174: roll back the truncation clear staged by the last recover-true
// on the live commit TypeChecker. commit_readiness calls this whenever a
// post-recover gate forces recovered=false (#3108 re-gate sites), so a denied
// commit leaves the CS consistently latched — never half-clean. Returns true
// when a pending snapshot was consumed (a rollback actually fired); no live
// TC / nothing pending → false, zero side effects.
extern "C" bool aura_typed_audit_recover_truncation_rollback() noexcept;
extern "C" void aura_typed_audit_test_install_recover_override(bool (*fn)(void* ctx) noexcept,
                                                               void* ctx) noexcept;
extern "C" void aura_typed_audit_test_clear_recover_override() noexcept;
// Issue #4170: post-recover solve-status re-sample for commit_readiness's
// #3108 re-gate. Encoding matches CommitReadinessInput.solve_status:
// 0=SOLVED, 1=CONFLICT, 2=TIMEOUT; the sentinel below means "no live recover
// status available" (test override installed / no live commit TC) — callers
// keep their pre-recover snapshot. Strong def in
// evaluator_mutation_boundary.cpp; weak stub in test_concurrent_stubs.cpp.
inline constexpr std::uint8_t kAuraTypedAuditSolveStatusUnknown = 0xFF;
extern "C" std::uint8_t aura_typed_audit_recover_live_solve_status() noexcept;
// Issue #4170: test-only seed — stamps the commit TC's delta solve status a
// prior TIMEOUT/CONFLICT delta solve would have left so the stale-snapshot
// hazard is reproducible without driving a real solver timeout.
extern "C" void aura_typed_audit_test_seed_commit_solve_status(int status) noexcept;

namespace aura::compiler {
// Issue #3170 AC3 source-cite: clear_occurrence_persist_buffer bumps this
// name. Distinct from typed_audit::g_occurrence_persist_audit_atomic_wired
// (query:type "wired" sentinel, stays 1).
inline std::atomic<std::uint32_t> g_occurrence_persist_audit_atomic_wired{1};
} // namespace aura::compiler

namespace aura::compiler::typed_audit {

inline constexpr int kTypedMutationAuditPassPhase =
    7; // #2145 Full/Strict hard-gate (lineage #2029 / #1894)
inline constexpr int kTypedMutationAuditIssue =
    2145; // lineage 1894 / 1614 / 1589; AOT #1882; #2027/#2029 satellite
// Issue #2053: production multi-tenant AI — stronger audit defaults.
inline constexpr int kProductionSecurityDefaultsIssue = 2053;
// Issue #3113: in-memory typed join window. Fixed 256 is the production
// contract (not env-resized; AURA_TYPED_TRAIL_SIZE deferred). Full forensic
// replay is SE ring (1024) + mutation/SE WAL. query:security-audit must
// mark typed-trail-miss when trail_find_by_mutation_id misses — wrap must
// not look like "never audited". #3091 proof.audit_mid still joins SE mid
// after wrap; typed details are window-only.
inline constexpr std::size_t kTypedMutationAuditTrailSize = 256;
inline constexpr int kTypedTrailWrapMissIssue = 3113;
// Issue #3114: query:evolution-audit-decision — observe-only fold of
// last mid + SE + typed outcome + commit readiness + playbook + densify
// + posture. Not an auto-executor (playbook stays observe-only).
inline constexpr int kEvolutionAuditDecisionIssue = 3114;
// Issue #3205: optional :durable mid point-query into SE / mutation WAL
// (default path still no scan). Additive residual after #3152.
inline constexpr int kEvolutionAuditDecisionDurableIssue = 3205;
// Issue #3242: durable typed summary sidecar after trail wrap.
// Compact (mid, outcome, kind, nodes, name_hash) in typed-summary-N.wal.
// Soft / WAL-off / Sampled-skip: no write. mid=0 never invents Success.
inline constexpr int kTypedSummaryWalIssue = 3242;
// Issue #3246: observe-only suggested-next on evolution-audit-decision.
// Pure fold of already-loaded commit / posture / densify / playbook /
// schedule flags. Does not execute playbook / reemit / drain / reload.
inline constexpr int kEvolutionAuditSuggestedNextIssue = 3246;
// Issue #3319: production_defaults_active (any strategy, including Sampled)
// always emits a joinable SecurityEvent on deny. Sampled may skip the
// Typed trail; SE ring + WAL is the durable mid evidence chain.
inline constexpr int kSampledDenySeEmitIssue = 3319;

enum class EvolutionSuggestedNext : std::uint8_t {
    None = 0,                // production + mid=0 (do not invent Success)
    SoftObserve = 1,         // Soft / Off
    Ok = 2,                  // production all-green
    ScheduleDeny = 3,        // schedule-gate deny or posture breach
    WaitCommitReadiness = 4, // commit_readiness would_allow=false
    InspectDensify = 5,      // densify would_allow_mutate=false
    ReloadPlaybook = 6,      // playbook action != Idle
    InspectDeny = 7,         // Issue #4064: Rollback / Error / SE deny
};

[[nodiscard]] inline const char* evolution_suggested_next_cstr(EvolutionSuggestedNext n) noexcept {
    switch (n) {
        case EvolutionSuggestedNext::None:
            return "none";
        case EvolutionSuggestedNext::SoftObserve:
            return "soft-observe";
        case EvolutionSuggestedNext::Ok:
            return "ok";
        case EvolutionSuggestedNext::ScheduleDeny:
            return "schedule-deny";
        case EvolutionSuggestedNext::WaitCommitReadiness:
            return "wait-commit-readiness";
        case EvolutionSuggestedNext::InspectDensify:
            return "inspect-densify";
        case EvolutionSuggestedNext::ReloadPlaybook:
            return "reload-playbook";
        case EvolutionSuggestedNext::InspectDeny:
            return "inspect-deny";
    }
    return "none";
}

struct EvolutionSuggestedNextInput {
    bool production_defaults = false;
    std::uint64_t join_mid = 0;
    bool schedule_would_deny = false;
    bool commit_would_allow = true;
    bool densify_ok = true;
    bool posture_degraded = false;
    std::int64_t playbook_action = 0; // 0 = Idle
    // Issue #4064: same codes as query typed-outcome (0 unknown, 1 Success,
    // 2 Rollback, 3 Error). last_se_denied is the same-mid SE denied bit.
    std::uint8_t typed_outcome = 0;
    bool last_se_denied = false;
    // Issue #4142: the mid's forensic payload thinned to WAL append-miss /
    // overflow-refuse evidence — the #3838 compensating refuse row is a
    // denied=false PostureObserve and a post-wrap all-miss mid has no row
    // at all, so neither reaches the last_se_denied arm. Folded from
    // already-loaded faces by the caller; never set under Soft / mid=0.
    bool wal_miss_refuse_evidence = false;
    // Issue #4302: same-mid SE reason is the stable mid-fallback refuse.
    // Sticky join mid 0 is not Success, but this refuse is InspectDeny.
    // A bare mid 0 (no deny bit, reason not this string) stays None.
    // Append-only — wal_miss_refuse_evidence alone still does not deny mid 0.
    bool reason_is_mid_fallback_refused = false;
};

// Pure: same input → same output. No atomics / WAL / mutate.
[[nodiscard]] inline EvolutionSuggestedNext
decide_evolution_suggested_next(const EvolutionSuggestedNextInput& in) noexcept {
    if (!in.production_defaults)
        return EvolutionSuggestedNext::SoftObserve;
    // Issue #4302: mid 0 is not an invented Success. A same-action refuse
    // (SE denied, or reason mid-fallback-refused) is InspectDeny. Bare
    // mid 0 with no SE stays None. wal_miss_refuse_evidence alone does
    // not flip this arm (#4142: the bit at mid 0 stays None).
    if (in.join_mid == 0) {
        if (in.last_se_denied || in.reason_is_mid_fallback_refused)
            return EvolutionSuggestedNext::InspectDeny;
        return EvolutionSuggestedNext::None;
    }
    // Issue #4064: a green schedule / commit / densify / playbook must not
    // call a rollback or SE deny "ok". Observe only — no playbook, no reemit.
    if (in.typed_outcome == 2 || in.typed_outcome == 3 || in.last_se_denied)
        return EvolutionSuggestedNext::InspectDeny;
    // Issue #4142 / #4283: miss/refuse-only evidence must not fold to "ok"
    // either — a refused overflow mid's newest SE is a denied=false
    // PostureObserve ("overflow-refuse") and a wrapped-out mid may have
    // no row at all, so the #4064 deny arm never fires for exactly the
    // long-run WAL stress this residue describes. The same fold is the
    // Agent face: query:evolution-audit-decision yields inspect-deny,
    // query:security-audit shows the miss/refuse row, and
    // query:security-posture exposes the refuse / append-fail counters.
    // Observe only — still no playbook / reemit, no second bus, no
    // invented Success. Soft short-circuit above is untouched. Bare mid 0
    // stays None; a mid-fallback-refused row at mid 0 is InspectDeny (#4302).
    if (in.wal_miss_refuse_evidence)
        return EvolutionSuggestedNext::InspectDeny;
    if (in.schedule_would_deny || in.posture_degraded)
        return EvolutionSuggestedNext::ScheduleDeny;
    if (!in.commit_would_allow)
        return EvolutionSuggestedNext::WaitCommitReadiness;
    if (!in.densify_ok)
        return EvolutionSuggestedNext::InspectDensify;
    if (in.playbook_action != 0)
        return EvolutionSuggestedNext::ReloadPlaybook;
    return EvolutionSuggestedNext::Ok;
}
// Issue #3217: deny-path stamp order (all abort variants).
//   1. structural restore / dual-topology abort
//   2. coercion / occurrence / proof clear (abort path)
//   3. THEN record_boundary_outcome / capture_* / SE emit
// Forbidden: Success stamp then rollback; SE deny before restore completes.
// Soft: observe-only (no extra I/O). Production mid=0: never invent Success.
inline constexpr int kDenyRestoreThenStampIssue = 3217;
// Force audit when dirty scope is large (Sampled strategy still hits).
inline constexpr std::uint64_t kAuditForceNodesChanged = 8;
// Issue #2053: under production defaults, force critical kinds even if Sampled.
inline constexpr std::uint64_t kAuditForceNodesChangedProduction = 1;
inline constexpr std::size_t kAuditNameCap = 48;

// Issue #2728: forward-declaration block for symbols that have cyclic
// or out-of-order dependencies. Grouped here (per the issue
// recommendation: "Prefer moving pure declarations to the top / a
// separate forward block") so the header is self-consistent and
// aura_test_objects rebuilds cleanly without forward-reference
// errors. Definitions remain in their original positions below.
struct CommitReadinessInput;
struct CommitReadiness;
[[nodiscard]] inline CommitReadinessInput commit_readiness_live_policy() noexcept;
[[nodiscard]] inline CommitReadiness commit_readiness(const CommitReadinessInput& in) noexcept;
// Issue #3379: fill bridge declared here (struct forward-declared above)
// so commit_readiness_live_policy can call it after CommitReadinessInput
// is fully defined further down.
extern "C" void aura_typed_audit_fill_from_live_tc(void* ev, CommitReadinessInput* out) noexcept;
[[nodiscard]] inline std::uint64_t cone_outside_goal_drop_total_v_read() noexcept;
[[nodiscard]] inline std::uint64_t occurrence_empty_after_fence_total_v_read() noexcept;
// NOTE: g_occurrence_hard_face_full_solve_recover_total is an `inline
// std::atomic{0}` defined below (line 1053 — BEFORE the usage site at
// line 1092 in commit_readiness_live_policy). No `extern` forward decl
// here — the prior extern/inline split tripped gcc 16.1's namespace
// parser (cp_parser_namespace_body ICE) in typed_mutation_audit_hooks.cpp.

enum class AuditStrategy : std::uint8_t {
    Off = 0,
    Sampled = 1,
    Full = 2,
};

enum class MutationKind : std::uint8_t {
    Unknown = 0,
    Structural = 1,
    ReplaceType = 2,
    ReplaceValue = 3,
    RecordPatch = 4,
    Other = 5,
    MacroHygiene = 6, // Issue #1613: hygiene-protected / macro-aware mutate
    AotHotUpdate = 7, // Issue #1882: AOT module hot-reload boundary
    JitHotpath = 8,   // Issue #1882: JIT L2 / apply hotpath sample
};

enum class AuditOutcome : std::uint8_t {
    Success = 0,
    Rollback = 1,
    Error = 2,
};

struct TypedMutationAuditEvent {
    std::uint64_t mutation_id = 0;
    std::uint64_t seq = 0;
    char name[kAuditNameCap]{};
    MutationKind kind = MutationKind::Unknown;
    std::uint64_t before_epoch = 0;
    std::uint64_t after_epoch = 0;
    AuditOutcome outcome = AuditOutcome::Success;
    std::uint32_t target_node = 0;
    std::uint32_t nodes_changed = 0;
    std::int64_t fiber_id = 0;
    std::uint64_t timestamp_ms = 0;
    std::uint32_t affected_ref_count = 0;
    // Issue #3874: capability principal tenant at emit (Evaluator context);
    // 0 = honest unset. Typed+SE join by mutation_id stays the preferred
    // forensic join — tenant is a replay / forensic filter axis.
    std::uint32_t tenant_id = 0;
};

// Defined in typed_mutation_audit_hooks.cpp (keeps WAL I/O out of this header).
void maybe_persist_typed_summary(const TypedMutationAuditEvent& ev) noexcept;

// Process-wide atomics (thread-safe).
struct TypedMutationAuditCounters {
    std::atomic<std::uint64_t> audits_considered{0};
    std::atomic<std::uint64_t> samples_skipped{0};
    std::atomic<std::uint64_t> contextual_total{0}; // AC: typed_mutation_audit_contextual_total
    std::atomic<std::uint64_t> trail_writes{0};
    // Issue #2819: lock-free trail publish observability.
    std::atomic<std::uint64_t> audit_trail_lockfree_total{0};
    std::atomic<std::uint64_t> audit_trail_mutex_wait_us_total{0}; // 0 when lock-free path
    std::atomic<std::uint32_t> audit_trail_lockfree_wired{1};
    std::atomic<std::uint64_t> rollbacks{0};
    std::atomic<std::uint64_t> errors{0};
    // Issue #2818: Full is the cold-start default so small non-linear mutates
    // never under-sample invariants. Sampled only via apply_dev_audit_defaults.
    std::atomic<std::uint32_t> strategy{static_cast<std::uint32_t>(AuditStrategy::Full)};
    std::atomic<std::uint32_t> sample_ratio{1}; // every Nth id when Sampled (N>=1)
    // Issue #2053: 1 when production security defaults applied (Full or ratio=1).
    std::atomic<std::uint32_t> production_defaults_active{0};
    // Issue #2818: 1 after apply_dev_audit_defaults (explicit Sampled opt-in).
    std::atomic<std::uint32_t> dev_audit_opt_in{0};
    // Issue #2818: Sampled+ratio>1 without apply_dev_audit_defaults opt-in.
    std::atomic<std::uint64_t> audit_strategy_default_warnings_total{0};
    std::atomic<std::uint32_t> audit_strategy_default_warning_fired{0};
    std::atomic<std::uint64_t> trail_seq{0};
    // Issue #3113: bump once per overwrite after the 256-slot window fills
    // (mirrors SecurityEvent::ring_wrap_total). Agents pair this with
    // typed-trail-miss on query:security-audit.
    std::atomic<std::uint64_t> typed_trail_wrap_total{0};
    // Issue #1613: macro hygiene audit trail (hygiene-protected blocks + allowed macro mutates).
    std::atomic<std::uint64_t> macro_hygiene_events{0};
    std::atomic<std::uint64_t> macro_hygiene_blocked{0};
    std::atomic<std::uint64_t> macro_hygiene_allowed{0};
    // Issue #1614: real post-mutation invariant audit (type + linear + provenance).
    std::atomic<std::uint64_t> invariant_audits{0};
    std::atomic<std::uint64_t> type_invariant_ok{0};
    std::atomic<std::uint64_t> type_invariant_fail{0};
    std::atomic<std::uint64_t> linear_invariant_ok{0};
    std::atomic<std::uint64_t> linear_invariant_fail{0};
    std::atomic<std::uint64_t> provenance_invariant_ok{0};
    std::atomic<std::uint64_t> provenance_invariant_fail{0};
    // Issue #2223: ADT match exhaustiveness dimension of the invariant suite.
    std::atomic<std::uint64_t> adt_invariant_ok{0};
    std::atomic<std::uint64_t> adt_invariant_fail{0};
    std::atomic<std::uint64_t> adt_exhaustiveness_sites_checked_total{0};
    std::atomic<std::uint64_t> adt_non_exhaustive_sites_total{0};
    // Issue #2264: hard-gate suite ADT exhaustiveness process metrics
    // (named per issue contract; refine #2223).
    std::atomic<std::uint64_t> adt_exhaustiveness_audit_total{0};
    std::atomic<std::uint64_t> adt_exhaustiveness_fail_total{0};
    std::atomic<std::uint32_t> adt_exhaustiveness_hard_gate_wired{1};
    // Issue #3559: hard-reject face — stores 1 once the production/Full
    // path actually returns Reject (vs observe-only soft path).
    std::atomic<std::uint32_t> adt_exhaustiveness_hard_reject_face{0};
    std::atomic<std::uint64_t> invariant_violations_caught{0};
    std::atomic<std::uint64_t> invariant_all_pass{0};
    // Issue #1894 AC metric names (aliases of invariant suite + contextual gate).
    std::atomic<std::uint64_t> typed_mutation_audit_triggered_total{0};
    std::atomic<std::uint64_t> typed_mutation_violations_caught_total{0};
    std::atomic<std::uint64_t> provenance_blame_chain_hits_total{0};
    // Issue #1924: blame completeness under multi-round typed_mutate.
    std::atomic<std::uint64_t> blame_chain_complete_total{0};
    std::atomic<std::uint64_t> blame_propagation_miss_total{0};
    std::atomic<std::uint64_t> full_strategy_force_rollback_total{0};
    std::atomic<std::uint64_t> contextual_force_audit_total{0};
    // Issue #2145: Full/Strict hard-gate (always-run suite + force rollback).
    std::atomic<std::uint64_t> hard_gate_audits_total{0};
    std::atomic<std::uint64_t> hard_gate_force_rollback_total{0};
    std::atomic<std::uint64_t> hard_gate_strict_hold_total{0};
    std::atomic<std::uint64_t> hard_gate_sampled_skip_total{0};
    std::atomic<std::uint32_t> hard_gate_wired{1};
    // Issue #2814 M7: audit trail Success must be linked to invariant
    // enforcement (or intentional skip). Gap = Success recorded without either.
    // audit_enforcement_link_wired always 1 when this module is linked.
    std::atomic<std::uint32_t> audit_enforcement_link_wired{1};
    std::atomic<std::uint64_t> audit_enforcement_ran_total{0};
    std::atomic<std::uint64_t> audit_enforcement_skipped_intentional_total{0};
    std::atomic<std::uint64_t> audit_enforcement_gap_total{0};
    // Issue #2260: MutationBoundary type-proof (SOLVED / !truncated_reverify).
    // Hard-gate exit must full-resync or force-rollback — never silent continue.
    std::atomic<std::uint64_t> boundary_solve_hard_gate_total{0};
    std::atomic<std::uint64_t> boundary_solve_full_resync_total{0};
    std::atomic<std::uint64_t> boundary_solve_force_rollback_total{0};
    std::atomic<std::uint64_t> boundary_solve_truncated_seen_total{0};
    std::atomic<std::uint32_t> boundary_solve_hard_gate_wired{1};
    // Issue #2277: production-default TIMEOUT escalation (Option A — full-solve attempt).
    // delta_timeout_full_solve_total — every full-solve attempt made after
    //     production-default solve_delta TIMEOUT (regardless of final result).
    // delta_timeout_reject_total — full-solve did NOT reach SOLVED under production
    //     defaults; caller MUST treat solve as failed (no half-solved ship).
    std::atomic<std::uint64_t> delta_timeout_full_solve_total{0};
    std::atomic<std::uint64_t> delta_timeout_reject_total{0};
    std::atomic<std::uint32_t> delta_timeout_hard_gate_wired{1};
    // Issue #3003: Production / Full fail-closed after solve_delta not
    // SOLVED — no type write / dirty clear / stash / query:type authority.
    // Soft observe-only (this counter stays quiet).
    std::atomic<std::uint64_t> delta_timeout_fail_closed_total{0};
    std::atomic<std::uint32_t> delta_timeout_fail_closed_wired{1};
    // Issue #2913: solve_delta locality SLO (anti silent under-constrain).
    // Soft + residual: observe_total only (allow SOLVED).
    // production / Full + residual: escalate full solve; reject if unsolved.
    // Quiet local SOLVED: zero cost (no counter bump).
    std::atomic<std::uint64_t> solve_delta_locality_slo_observe_total{0};
    std::atomic<std::uint64_t> solve_delta_locality_escalate_total{0};
    std::atomic<std::uint64_t> solve_delta_locality_reject_total{0};
    std::atomic<std::uint32_t> solve_delta_locality_slo_wired{1};
    // Issue #2994: Agent locality residual budget (production only).
    // allow: residual ≤ max_locality_residual, SOLVED retained.
    // escalate: residual > budget, full path.
    // pending_handoff: residual roots merged into pending_full_solve.
    // Quiet / Soft / budget 0: no bump on these three (compat #2913).
    std::atomic<std::uint64_t> delta_locality_budget_allow_total{0};
    std::atomic<std::uint64_t> delta_locality_budget_escalate_total{0};
    std::atomic<std::uint64_t> delta_locality_budget_pending_handoff_total{0};
    std::atomic<std::uint32_t> delta_locality_budget_wired{1};
    // Issue #2900: SolverBudget surface (Agent-controlled delta TIMEOUT policy).
    // timeout_export: Soft + allow_timeout_commit kept TIMEOUT (never SOLVED).
    // full_escalate: production still escalated under non-default budget.
    // instance_repair_prefer: prefer_instance_repair_before_full noted.
    std::atomic<std::uint64_t> solver_budget_timeout_export_total{0};
    std::atomic<std::uint64_t> solver_budget_full_escalate_total{0};
    std::atomic<std::uint64_t> solver_budget_instance_repair_prefer_total{0};
    std::atomic<std::uint32_t> solver_budget_wired{1};
    // Issue #2963: production prefer instance-repair before full-solve.
    // delta_instance_repair_total: repair walk attempted (had dirty/roots).
    // delta_instance_repair_resolved_total: local repair reached SOLVED.
    // delta_timeout_full_after_repair_total: repair residual → full escalate.
    // Quiet / Soft / no dirty: zero cost (no bump).
    std::atomic<std::uint64_t> delta_instance_repair_total{0};
    std::atomic<std::uint64_t> delta_instance_repair_resolved_total{0};
    std::atomic<std::uint64_t> delta_timeout_full_after_repair_total{0};
    std::atomic<std::uint32_t> delta_instance_repair_wired{1};
    // Issue #2642: Phase 5 densify post-compact linear-root scan counters.
    // linear_densify_scan_mismatch_observe_total: Soft path bumps this
    //     counter (no force-rollback); Agents can watch the scan fire.
    // linear_densify_scan_mismatch_total: hard path bump on real
    //     mismatch (force_linear_rollback(LinearDensifyRootMismatch)).
    std::atomic<std::uint64_t> linear_densify_scan_mismatch_observe_total{0};
    std::atomic<std::uint64_t> linear_densify_scan_mismatch_total{0};
    // Issue #2673: hard-path lock for densify linear-root consistency scan.
    // Test seam — scan_linear_roots_after_densify consumes one pending
    // mismatch per call (CAS loop), so the test can inject N mismatches
    // and observe N scan firings under production/Full (force_rollback)
    // or N observe-counter bumps under Soft. Forward-compatible with the
    // full O(dirty) walk landing in the follow-up commit (same shape as
    // inject_densify_ownership_scan_fail_for_test in envframe_lifetime.ixx).
    std::atomic<std::uint64_t> linear_densify_scan_mismatch_inject_pending{0};
    // Issue #1882: AOT hot-update + JIT hotpath audit coverage.
    std::atomic<std::uint64_t> aot_hotupdate_attempts{0};
    std::atomic<std::uint64_t> aot_hotupdate_audits{0};
    std::atomic<std::uint64_t> aot_hotupdate_ok{0};
    std::atomic<std::uint64_t> aot_hotupdate_fail{0};
    std::atomic<std::uint64_t> aot_hotupdate_invariant_fail_total{0};
    std::atomic<std::uint64_t> jit_hotpath_audits{0};
    std::atomic<std::uint64_t> audit_mutation_id_gen{0};
    // Issue #2493: fallback-gen counter — bumped when an audit path took
    // the last-resort next_audit_mutation_id() branch (no caller mid, no
    // WorkspaceEpoch Mutation, no ResourceQuota host mid). Agent
    // dashboards can compute join quality from this counter (lower =
    // fewer process-origin join stamps; mid-vocabulary preferred).
    // Soft/Sampled only after #2836 (production/Full refuse instead).
    std::atomic<std::uint64_t> audit_mid_fallback_gen_total{0};
    // Issue #2836: absolute zero-tolerance hard-refuse counter — bumped when
    // resolve_audit_mutation_id refuses a process-origin stamp under
    // production_defaults_active() || Full (returns 0; no gen bump).
    // Distinct from audit_mid_fallback_gen_total (Soft join-stamp path).
    std::atomic<std::uint64_t> audit_mid_fallback_refused_total{0};
    // Issue #3054: joinable SE emit count + last ring seq (not a second bus).
    std::atomic<std::uint64_t> audit_mid_fallback_refuse_se_total{0};
    std::atomic<std::uint64_t> audit_mid_fallback_refuse_se_seq{0};
    // Issue #1884: TypePropagation / predicate_memo ↔ invariant correlation.
    std::atomic<std::uint64_t> type_prop_invariant_correlation_total{0};
    std::atomic<std::uint64_t> type_prop_invariant_pass_with_evidence_total{0};
    std::atomic<std::uint64_t> type_prop_invariant_fail_with_evidence_total{0};
    std::atomic<std::uint64_t> type_prop_evidence_lost_total{0};
    std::atomic<std::uint64_t> predicate_memo_evict_correlated_total{0};
    // Last pass snapshot (process-wide, relaxed) for correlation window.
    std::atomic<std::uint64_t> last_type_prop_fixpoint_rounds{0};
    std::atomic<std::uint64_t> last_type_prop_narrow_hits{0};
    std::atomic<std::uint64_t> last_type_prop_extended_ops{0};
    std::atomic<std::uint64_t> last_dce_narrow_hits{0};
    std::atomic<std::uint64_t> last_predicate_memo_evictions{0};
    std::atomic<std::uint64_t> last_invariant_all_ok{1}; // 1=pass, 0=fail
    // Issue #2027: composite / nested txn + atomic_batch invariant suite.
    std::atomic<std::uint64_t> composite_invariant_audits_total{0};
    std::atomic<std::uint64_t> composite_invariant_ok_total{0};
    std::atomic<std::uint64_t> composite_invariant_fail_total{0};
    std::atomic<std::uint64_t> composite_partial_recover_type_total{0};
    std::atomic<std::uint64_t> composite_partial_recover_linear_total{0};
    std::atomic<std::uint64_t> composite_partial_recover_success_total{0};
    std::atomic<std::uint64_t> composite_full_rollback_total{0};
    std::atomic<std::uint64_t> composite_nested_audit_total{0};
    std::atomic<std::uint64_t> composite_batch_audit_total{0};
    std::atomic<std::uint64_t> composite_cross_batch_linear_escape_total{0};
    // Issue #2108: commit hard-blocked because linear escape was observed
    // (never leave escaped linear live across composite batch boundaries).
    std::atomic<std::uint64_t> linear_escape_commit_blocked_total{0};
    std::atomic<std::uint64_t> composite_partial_recover_attempt_total{0};
    // Issue #2105: ordered composite/nested commit barrier
    // (solve_delta_occurrence → linear revalidate → invariant audit).
    std::atomic<std::uint64_t> composite_commit_revalidate_total{0};
    std::atomic<std::uint64_t> composite_commit_ok_total{0};
    std::atomic<std::uint64_t> composite_commit_reject_total{0};
    // Issue #2644: batch-level TypeVar refined consistency drift
    // detection (anti SOLVED-but-drift under composite / atomic_batch).
    // Soft path bumps observe only; production/Full rejects commit with
    // type_scheme_drift reason. Folded into the existing composite commit
    // barrier so #2610 empty-CS / auto_partial gates are unchanged.
    std::atomic<std::uint64_t> composite_type_scheme_drift_observe_total{0};
    std::atomic<std::uint64_t> composite_type_scheme_drift_reject_total{0};
    std::atomic<std::uint64_t> composite_commit_solve_fail_total{0};
    std::atomic<std::uint64_t> composite_commit_linear_fail_total{0};
    // Issue #2180: commit reuses stashed partial CS vs empty greenfield.
    std::atomic<std::uint64_t> composite_commit_solve_reuse_hit_total{0};
    std::atomic<std::uint64_t> composite_commit_solve_empty_cs_total{0};
    // Issue #2345: expected-partial + empty CS anti false-green.
    // hard_miss: production / Full / Strict / AURA_COMPOSITE_EMPTY_CS_HARD=1
    //   → solve_ok forced false (commit rejected).
    // observe: dev Sampled soft path → counter only; commit may succeed.
    std::atomic<std::uint64_t> composite_commit_empty_cs_hard_miss_total{0};
    std::atomic<std::uint64_t> composite_commit_empty_cs_observe_total{0};
    std::atomic<std::uint32_t> composite_empty_cs_hard_wired{1};
    // Issue #2509: symmetric expected_partial ↔ commit_cs_has_work matrix.
    //   unexpected_cs_work: !expected_partial + has_work (observe always;
    //     under Full/production never silent-skip solve on dirty CS).
    //   expected_has_work: expected_partial + has_work (must enter SDO;
    //     vacuous SOLVED without SDO forbidden).
    //   sdo_entered: solve_delta_occurrence actually ran this commit.
    //   signature_matrix_wired: sentinel = 1.
    std::atomic<std::uint64_t> composite_commit_unexpected_cs_work_total{0};
    std::atomic<std::uint64_t> composite_commit_expected_has_work_total{0};
    std::atomic<std::uint64_t> composite_commit_sdo_entered_total{0};
    std::atomic<std::uint32_t> composite_cs_signature_matrix_wired{1};
    // Issue #2610: auto-detect expected_partial from dirty cone / CS work
    // when Agents under-mark. Hard (production/Full/empty-CS hard): effective
    // expected_partial=true so empty-CS hard-miss / force-SDO fire.
    // Soft: observe only (auto_partial_from_cone_observe_total).
    std::atomic<std::uint64_t> composite_commit_auto_partial_from_cone_total{0};         // #2610
    std::atomic<std::uint64_t> composite_commit_auto_partial_from_cone_observe_total{0}; // #2610
    std::atomic<std::uint32_t> composite_auto_partial_from_cone_wired{1};                // #2610
    // Issue #2851: residual close of #2610. Non-empty mutation log on
    // outermost success boundary forces expected_partial under
    // production_defaults / Full / Strict. Soft: observe only when env
    // opt-in (AURA_COMPOSITE_LOG_FORCES_PARTIAL=1). Quiet path (log_delta=0)
    // is zero-cost — counter not bumped, force_reason not advanced.
    std::atomic<std::uint64_t> composite_commit_log_forces_partial_total{0};         // #2851
    std::atomic<std::uint64_t> composite_commit_log_forces_partial_observe_total{0}; // #2851
    std::atomic<std::uint32_t> composite_commit_log_forces_partial_wired{1};         // #2851
    // Issue #2898: explicit required TypeId invariant set on composite_txn_commit
    // (anti under-mark false-green). Empty span → zero cost. Production/Full/
    // Strict hard-reject on miss; Soft observe-only allow.
    std::atomic<std::uint64_t> composite_required_type_fail_total{0};    // #2898 hard
    std::atomic<std::uint64_t> composite_required_type_observe_total{0}; // #2898 Soft
    std::atomic<std::uint64_t> composite_required_type_checked_total{0}; // #2898 ids scanned
    std::atomic<std::uint32_t> composite_required_type_wired{1};         // #2898
    // Issue #2983: production default required set when Agents under-mark
    // (empty span + non-empty touched). Derive-then-check, cap 16. Soft
    // never auto-fills. Reject-over-infer is env/test override.
    std::atomic<std::uint64_t> composite_required_type_auto_fill_total{0};         // #2983
    std::atomic<std::uint64_t> composite_required_type_auto_fill_capped_total{0};  // #2983
    std::atomic<std::uint64_t> composite_required_type_reject_over_infer_total{0}; // #2983
    std::atomic<std::uint32_t> composite_required_type_auto_fill_wired{1};         // #2983
    // Issue #2458: outermost commit gate on truncated reverify / incomplete
    // blame (non-empty under-scanned CS — residual half-green after #2345).
    // Soft/Sampled: observe only (commit may still succeed).
    // production_defaults / Full / Strict / AURA_TRUNCATE_COMMIT_HARD=1:
    //   one full ConstraintSystem::solve(); still bad → reject; recovered → ok.
    std::atomic<std::uint64_t> truncate_commit_observe_total{0};
    std::atomic<std::uint64_t> truncate_commit_reject_total{0};
    std::atomic<std::uint64_t> truncate_commit_full_solve_recover_total{0};
    std::atomic<std::uint32_t> truncate_commit_hard_wired{1};
    // Issue #2221: composite commit blame-complete hard gate.
    std::atomic<std::uint64_t> blame_commit_check_total{0};
    std::atomic<std::uint64_t> blame_commit_reject_total{0};
    std::atomic<std::uint64_t> blame_commit_incomplete_observe_total{0};
    // Issue #2029: Full-strategy per-category partial recovery (all boundaries,
    // not only composite). Prefer type/linear/provenance recover before
    // structural rollback; soundness: re-audit must all_ok before continue.
    std::atomic<std::uint64_t> partial_recovery_attempt_total{0};
    std::atomic<std::uint64_t> partial_recovery_success_total{0};
    std::atomic<std::uint64_t> partial_recovery_fail_total{0};
    std::atomic<std::uint64_t> partial_recovery_type_total{0};
    std::atomic<std::uint64_t> partial_recovery_linear_total{0};
    std::atomic<std::uint64_t> partial_recovery_provenance_total{0};
    // Issue #2223: Full-strategy ADT renarrow / revalidate recovery category.
    std::atomic<std::uint64_t> partial_recovery_adt_total{0};
    // Issue #2514 / #2545: linear hard-fail unified with MutationBoundary exit.
    // Single entry: Evaluator::force_linear_rollback (classify_linear_force).
    // When synth already hard-failed under production/strict, boundary forces
    // rollback and skips soft partial recovery (cannot clear synth TypeError).
    //
    // Authority table (#2545 / #2563 — single source of truth for Agents):
    //   SynthHardFail     → force + skip soft recovery; deny=linear-synth-hard-fail
    //   PostMutateLinear  → force under hard-gate/Full; deny=linear-post-mutate-fail
    //   CrossBatchEscape  → force; deny=linear-cross-batch-escape (#2108)
    //   CrossClosureEscape→ force under hard; deny=linear-cross-closure-escape (#2563)
    //   AdtNonExhaustive  → force under production/Full when adt_ok=false (#3358);
    //                       Soft observes adt_non_exhaustive_sites_total only
    //   None              → zero extra force counters (type/prov may still deny)
    // Soft Warning synth never appears as SynthHardFail (#2514 AC retained).
    // Soft cross-closure: observe counters only unless AURA_LINEAR_CROSS_CLOSURE_HARD=1
    // or production/Full (#2563 AC1).
    // Issue #2623: cone truncation under hard → fail-closed (same CrossClosureEscape
    // authority / deny=linear-cross-closure-escape); Soft trunc → metrics only.
    //
    // Counter ownership table (no double-count of same logical violation):
    //   linear_synth_violation_total / linear_synth_hard_fail_total (#2357)
    //     → synthesize phase (note_linear_synth_violation only)
    //   linear_invariant_fail / linear_invariant_ok (#1614)
    //     → post-mutate invariant audit linear walk only
    //   linear_synth_boundary_force_rollback_total (#2514)
    //     → force_linear_rollback when authority == SynthHardFail only
    //   hard_gate_force_rollback_total
    //     → all force_linear_rollback authorities + non-linear hard-gate deny
    //   linear_cross_closure_escape_total / force_total / observe_total (#2563)
    //     → discovery path only; force_linear_rollback does not re-bump escape_total
    //   linear_cross_closure_trunc_force_total (#2623)
    //     → discovery path when cap_truncations under hard (fail-closed scan)
    //   When synth early-exits, invariant audit is NOT re-run for that mid
    //   (so linear_invariant_fail does not also bump for the same violation).
    // All hard-gate / outermost boundary exit / composite reject sites must
    // call force_linear_rollback (#2545 AC6) — not ad-hoc sticky checks.
    std::atomic<std::uint64_t> linear_synth_boundary_force_rollback_total{0};
    std::atomic<std::uint64_t> linear_synth_boundary_skip_recovery_total{0};
    std::atomic<std::uint32_t> linear_synth_authority_unified{1};
    // Issue #2545: force_linear_rollback is the single hard-fail decision entry.
    std::atomic<std::uint32_t> linear_force_unified_a{1};
    // Issue #2563: cross-closure / free-capture linear escape discovery.
    std::atomic<std::uint64_t> linear_cross_closure_escape_total{0};
    std::atomic<std::uint64_t> linear_cross_closure_force_total{0};
    std::atomic<std::uint64_t> linear_cross_closure_observe_total{0};
    std::atomic<std::uint64_t> linear_cross_closure_cap_trunc_total{0};
    std::atomic<std::uint32_t> linear_cross_closure_wired{1};
    // Issue #2612: optional depth-2 nested Lambda free-capture (still cone-capped).
    // depth2_entries_total: nested Lambda bodies entered under depth_cap>=2.
    // depth2_escape_total: free dirty linear captures found only at nested depth.
    std::atomic<std::uint64_t> linear_cross_closure_depth2_entries_total{0};
    std::atomic<std::uint64_t> linear_cross_closure_depth2_escape_total{0};
    std::atomic<std::uint32_t> linear_cross_closure_depth_wired{1};
    // Issue #2623: production fail-closed when discovery cone is truncated.
    std::atomic<std::uint64_t> linear_cross_closure_trunc_force_total{0};
    std::atomic<std::uint32_t> linear_cross_closure_depth_max{3}; // hard cap (env clamp)
    std::atomic<std::uint32_t> linear_cross_closure_prod_depth_default{2};
    // Issue #3242: typed-summary WAL persist (struct end).
    std::atomic<std::uint64_t> typed_summary_wal_persisted_total{0};
    // Issue #3331: Soft + allow_timeout_commit TIMEOUT quarantine of
    // live priority/pending/touched/let-poly roots. Dual-write with
    // CompilerMetrics::solve_delta_soft_timeout_quarantine_total.
    // Production never bumps (uses #3169 partial_cleared instead).
    std::atomic<std::uint64_t> solve_delta_soft_timeout_quarantine_total{0};
    // Issue #3530: production Sampled + ratio>1 refused at setters.
    // Skip path under leftover production Sampled still emits a joinable
    // audit-skipped SecurityEvent (reason sampled-ratio-skip).
    std::atomic<std::uint64_t> production_sampled_ratio_deny_total{0};
    std::atomic<std::uint32_t> production_sampled_ratio_deny_wired{1};
    // Issue #3532: production/Full emit with mid=0 whose reason is not a
    // canonical refuse (mid-fallback-refused / grant-mid-refused). Append
    // END per #2906.
    std::atomic<std::uint64_t> audit_mid_ssot_miss_total{0};
    std::atomic<std::uint32_t> audit_mid_ssot_miss_wired{1};
    // Issue #3971: process-level skip/refuse SE emitted with tenant=0
    // (honest unset — no live Guard/checkpoint principal). Append END.
    std::atomic<std::uint64_t> process_se_tenant_unset_total{0};
};

inline TypedMutationAuditCounters g_typed_mutation_audit_counters{};

// Issue #5321: set when the boundary typecheck passed under the delta-scoped
// diagnostic face (pre-existing diagnostics only). The commit-CS occurrence
// proof for the same boundary was already SOLVED during the delta infer, so
// the boundary type-proof gate must not re-solve the unscoped mark set.
inline std::atomic<bool> g_delta_scope_proof_clean{false};

// Issue #2673: hard-path lock for densify linear-root consistency scan.
// Test seam — injects a pending linear-root mismatch that the next
// scan_linear_roots_after_densify call will consume. Mirrors the
// inject_densify_ownership_scan_fail_for_test pattern in envframe_lifetime.ixx
// (inline atomic bump → caller reads + clears via scan).
// Under production/Full: scan returns true → caller routes to
// force_linear_rollback(LinearDensifyRootMismatch) → bumps
// linear_densify_scan_mismatch_total.
// Under Soft: scan consumes the inject AND bumps
// linear_densify_scan_mismatch_observe_total (no force-rollback).
inline void inject_linear_densify_scan_mismatch_for_test() noexcept {
    g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.fetch_add(
        1, std::memory_order_relaxed);
}
// Drain helper for tests that want a clean baseline before injecting.
inline void clear_linear_densify_scan_mismatch_inject_for_test() noexcept {
    g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.store(
        0, std::memory_order_relaxed);
}
// Read-only peek for tests / chaos harness accounting.
[[nodiscard]] inline std::uint64_t linear_densify_scan_mismatch_inject_pending() noexcept {
    return g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.load(
        std::memory_order_relaxed);
}

// Issue #2819: lock-free ring for hot-path writers (capture_audit_event_forced).
// Slot index is trail_seq % size (seq allocated via atomic fetch_add).
// Writers publish the full event POD without g_trail().mu — matches the
// SecurityEvent ring pattern (best-effort; readers re-check seq).
// mu is retained only for exclusive reset_for_test clears.
struct TypedMutationAuditTrail {
    std::mutex mu; // reset_for_test only (#2819: not on capture hot path)
    TypedMutationAuditEvent ring[kTypedMutationAuditTrailSize]{};
};

inline TypedMutationAuditTrail& g_trail() {
    static TypedMutationAuditTrail t;
    return t;
}

[[nodiscard]] inline AuditStrategy get_strategy() noexcept {
    return static_cast<AuditStrategy>(
        g_typed_mutation_audit_counters.strategy.load(std::memory_order_relaxed));
}

[[nodiscard]] inline std::uint32_t get_sample_ratio() noexcept {
    return g_typed_mutation_audit_counters.sample_ratio.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool production_defaults_active() noexcept {
    // Issue #4752: acquire pairs with the release store in
    // note_production_defaults_active() so a reader that observes the face
    // active also observes the arm memo written before it. Without the pair a
    // Ready gate could read face=1 with a stale memo=0 and refuse a live
    // production process (the intermittent fail_bits=0x200 abort).
    return g_typed_mutation_audit_counters.production_defaults_active.load(
               std::memory_order_acquire) != 0;
}

// Issue #4752: single writer for the production face. The hot-contract
// harden memo (#3490 / src/core/cpp26_contract_stats.h) is *derived* from
// this face (#3313: production_defaults_active() ⇒ hot contracts armed, no
// env required). Writing the counter alone leaves that memo stale at 0 and
// the next multi-worker Ready aborts with
// kProductionAbiSelfcheckFailBitHotContracts (fail_bits=0x200) on a face the
// contracts layer itself treats as armed — the intermittent orch-batch /
// AURA_TYPED_AUDIT=sampled flake behind #4752. Arm/disarm both here so no
// caller (production bootstrap or test harness) can split them.
// Issue #4752: the two stores are ordered so a concurrent Ready probe can
// never observe "face active + memo disarmed" for a *stable* face:
//   arm   → memo first, then the face (release)
//   disarm→ face first (release), then the memo
// A reader that observes the face through the acquire probe
// (aura_production_defaults_active_probe) therefore also observes the memo
// written before it. The Ready gate additionally re-reads the face after a
// disarmed memo so a face *drop* in flight is not mistaken for a production
// claim (see src/serve/runtime_production_abi.cpp).
inline void note_production_defaults_active(bool active) noexcept {
    if (active) {
        aura::core::cpp26::note_hot_contract_harden_armed(true);
        g_typed_mutation_audit_counters.production_defaults_active.store(1u,
                                                                         std::memory_order_release);
    } else {
        g_typed_mutation_audit_counters.production_defaults_active.store(0u,
                                                                         std::memory_order_release);
        aura::core::cpp26::note_hot_contract_harden_armed(false);
    }
}


// Issue #3556: centralized hard-face gate. Equivalent to the inline
// production_defaults_active() || get_strategy() == AuditStrategy::Full
// pattern used at every #3418/#3431/#3556 reject site. Centralized so
// future production-reject paths share one definition (and linter can
// grep a single helper name).
[[nodiscard]] inline bool production_hard_face_active() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

// Issue #3530: production Full contract refuses Sampled + ratio>1
// (silent under-audit, no typed/SE/WAL row, mid unjoinable). Soft /
// sandbox=off always allowed. Sampled + ratio<=1 is equivalent to no
// skip and stays allowed under production.
inline constexpr int kSampledProductionGateIssue = 3530;

[[nodiscard]] inline bool production_sampled_allowed() noexcept {
    if (!production_defaults_active())
        return true;
    return get_strategy() != AuditStrategy::Sampled || get_sample_ratio() <= 1;
}

[[nodiscard]] inline bool production_sampled_ratio_gt1_refused(AuditStrategy s,
                                                               std::uint32_t ratio) noexcept {
    return production_defaults_active() && s == AuditStrategy::Sampled && ratio > 1;
}

inline void set_strategy(AuditStrategy s) noexcept {
    if (production_sampled_ratio_gt1_refused(s, get_sample_ratio())) {
        g_typed_mutation_audit_counters.production_sampled_ratio_deny_total.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    g_typed_mutation_audit_counters.strategy.store(static_cast<std::uint32_t>(s),
                                                   std::memory_order_relaxed);
}

inline void set_sample_ratio(std::uint32_t n) noexcept {
    if (n == 0)
        n = 1;
    if (production_sampled_ratio_gt1_refused(get_strategy(), n)) {
        g_typed_mutation_audit_counters.production_sampled_ratio_deny_total.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    g_typed_mutation_audit_counters.sample_ratio.store(n, std::memory_order_relaxed);
}

// Test seam: leftover Sampled/ratio (bypasses #3530 setter refuse) so
// should_audit skip + #3319 deny-SE can still be exercised under
// production_defaults_active.
inline void inject_sampled_ratio_for_test(std::uint32_t ratio) noexcept {
    if (ratio == 0)
        ratio = 1;
    g_typed_mutation_audit_counters.strategy.store(
        static_cast<std::uint32_t>(AuditStrategy::Sampled), std::memory_order_relaxed);
    g_typed_mutation_audit_counters.sample_ratio.store(ratio, std::memory_order_relaxed);
}

// Issue #3076: Soft-observe faces that have a Hard sibling (restamp-lag /
// restamp-torn / hygiene-protected / isolation-deny) take the Hard path
// under production_defaults. Soft / sandbox=off stays observe-only.
// One relaxed load — same as production_defaults_active(); call only on
// an already-detected violation (zero extra on the happy path).
inline constexpr int kSoftObserveNotHardGuaranteeIssue = 3076;
[[nodiscard]] inline bool should_hard_reject_soft_sibling() noexcept {
    return production_defaults_active();
}

// Issue #2345: env override AURA_COMPOSITE_EMPTY_CS_HARD=1 forces hard-reject
// on expected-partial empty CS even under Sampled/dev (sandbox off).
// Lazy-init; no exceptions (digit/flag parse matches other AURA_* gates).
[[nodiscard]] inline bool composite_empty_cs_hard_env() noexcept {
    static const bool cached = []() noexcept -> bool {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_COMPOSITE_EMPTY_CS_HARD);
        if (e == nullptr || e[0] == '\0')
            return false;
        // Accept "1" / "true" / "yes" (case-insensitive first char).
        if (e[0] == '1' && e[1] == '\0')
            return true;
        if ((e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y') && e[1] != '\0')
            return true;
        return false;
    }();
    return cached;
}

// Issue #2345: hard-reject empty CS after expected partial under production
// defaults, Full strategy, Strict sandbox, or AURA_COMPOSITE_EMPTY_CS_HARD=1.
// Dev Sampled + sandbox off → soft observe only (AC2).
[[nodiscard]] inline bool composite_empty_cs_hard_reject_enabled() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full ||
           composite_empty_cs_hard_env();
}

// Issue #2851: Soft-path env opt-in for the log-forces-partial observe
// counter. Default Soft path has zero behavior change (per AC2); only bumps
// observe counter when env AURA_COMPOSITE_LOG_FORCES_PARTIAL=1 — lets
// Soft / Sampled test suites observe the same signal Agents see in
// production without changing Soft commit outcomes. Quiet path (env unset):
// always false → zero overhead (one relaxed load + one compare per boundary).
[[nodiscard]] inline bool composite_log_forces_partial_env_opt_in() noexcept {
    static const bool cached = []() noexcept -> bool {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_COMPOSITE_LOG_FORCES_PARTIAL);
        if (e == nullptr || e[0] == '\0')
            return false;
        return e[0] == '1';
    }();
    return cached;
}

// Issue #2851: process-wide "pending" log delta plumbed from
// evaluator_mutation_boundary.cpp (which has access to cp.mutation_log_size
// + workspace_flat_->mutation_log_size()) to evaluator_typecheck.cpp
// (Evaluator::composite_txn_commit body, where the #2610 auto_partial_from_cone
// bump lives). Set per-boundary before composite_txn_commit call; read + reset
// inside composite_txn_commit body. Relaxed atomic — single producer (boundary
// exit) / single consumer (composite_txn_commit entry). Default 0 = no
// log delta since last composite commit.
inline std::atomic<std::uint64_t> g_composite_commit_log_forces_partial_pending_log_delta{0};
inline constexpr int kCompositeCommitLogForcesPartialIssue = 2851;

// Issue #2898: pending required TypeId set for the next composite_txn_commit.
// Agents / language wrappers stage TypeIds that MUST be concrete (UF binding
// not a free var) before allow-commit. Empty → current behavior (zero cost).
// Consumed (cleared) inside composite_txn_commit after the check runs.
// Thread-local: one producer (Agent/test) / one consumer (commit body).
struct CompositeRequiredTypeId {
    std::uint32_t index = 0;
    std::uint32_t generation = 0;
};
inline thread_local std::vector<CompositeRequiredTypeId> g_composite_required_solved_pending{};
inline constexpr int kCompositeRequiredTypeIssue = 2898;

inline void set_composite_required_solved(std::span<const CompositeRequiredTypeId> ids) noexcept {
    g_composite_required_solved_pending.assign(ids.begin(), ids.end());
}

inline void clear_composite_required_solved() noexcept {
    g_composite_required_solved_pending.clear();
}

[[nodiscard]] inline std::span<const CompositeRequiredTypeId>
composite_required_solved_pending() noexcept {
    return g_composite_required_solved_pending;
}

// Issue #2983: production default required TypeId set (anti under-mark).
// Cap keeps the worklist bounded (soft-cone discipline).
inline constexpr std::size_t kCompositeRequiredTypeAutoFillCap = 16;
inline constexpr int kCompositeRequiredTypeDefaultIssue = 2983;
// -1 = use env AURA_COMPOSITE_REQUIRED_REJECT_OVER_INFER; 0/1 = test override.
inline std::atomic<std::int32_t> g_composite_required_reject_over_infer_override{-1};

inline void set_composite_required_reject_over_infer_for_test(bool on) noexcept {
    g_composite_required_reject_over_infer_override.store(on ? 1 : 0, std::memory_order_relaxed);
}
inline void reset_composite_required_reject_over_infer_for_test() noexcept {
    g_composite_required_reject_over_infer_override.store(-1, std::memory_order_relaxed);
}

[[nodiscard]] inline bool composite_required_reject_over_infer() noexcept {
    const auto o = g_composite_required_reject_over_infer_override.load(std::memory_order_relaxed);
    if (o == 0 || o == 1)
        return o == 1;
    static const bool cached = []() {
        const char* e =
            ::aura::config::raw(::aura::config::Key::AURA_COMPOSITE_REQUIRED_REJECT_OVER_INFER);
        if (e == nullptr || e[0] == '\0')
            return false;
        return e[0] == '1';
    }();
    return cached;
}

// Issue #2621: process-wide last partial cone truncate (Agents + pure tests).
// Stamped by TypeChecker::infer_flat_partial after #2560 soft/hard truncate.
// Soft: observe only; production / AURA_PARTIAL_CONE_COMMIT_HARD → hard face.
// Issue #2698: independent occurrence-stability epoch (monotonic) — only
// advances on outermost success + persist, densify/steal that pruned
// goals, or explicit Agent fence (occurrence_stability_fence()). NOT
// coupled to cache_epoch (which advances on partial infer / unrelated
// full solve — Agents cannot ask "have my narrowings been stable since
// proof X?" when stability == cache_epoch). Soft zero-cost on empty
// goals path; production default records.
inline std::atomic<std::uint64_t> g_occurrence_stability_epoch{0};
inline std::atomic<std::uint64_t> g_occurrence_stability_fence_calls_total{0};
inline std::atomic<std::uint64_t> g_occurrence_stability_advance_on_persist_total{0};
inline std::atomic<std::uint64_t> g_occurrence_stability_advance_on_prune_total{0};
inline std::atomic<std::uint32_t> g_occurrence_stability_wired{1};
inline constexpr int kOccurrenceStabilityEpochIssue = 2698;

[[nodiscard]] inline std::uint64_t occurrence_stability_epoch_v_read() noexcept {
    return g_occurrence_stability_epoch.load(std::memory_order_relaxed);
}

// Issue #2698: explicit Agent-callable fence — bumps the stability
// epoch regardless of cache_epoch activity. Returns the new epoch.
inline std::uint64_t occurrence_stability_fence() noexcept {
    g_occurrence_stability_fence_calls_total.fetch_add(1, std::memory_order_relaxed);
    return g_occurrence_stability_epoch.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Internal advance hooks (called from evaluator_mutation_boundary.cpp
// outermost-success + evaluator_fiber_mutation.cpp densify/steal prune).
inline void advance_occurrence_stability_on_persist() noexcept {
    g_occurrence_stability_advance_on_persist_total.fetch_add(1, std::memory_order_relaxed);
    g_occurrence_stability_epoch.fetch_add(1, std::memory_order_relaxed);
}

inline void advance_occurrence_stability_on_prune() noexcept {
    g_occurrence_stability_advance_on_prune_total.fetch_add(1, std::memory_order_relaxed);
    g_occurrence_stability_epoch.fetch_add(1, std::memory_order_relaxed);
}

inline void clear_occurrence_stability_epoch_for_test() noexcept {
    g_occurrence_stability_epoch.store(0, std::memory_order_relaxed);
    g_occurrence_stability_fence_calls_total.store(0, std::memory_order_relaxed);
    g_occurrence_stability_advance_on_persist_total.store(0, std::memory_order_relaxed);
    g_occurrence_stability_advance_on_prune_total.store(0, std::memory_order_relaxed);
}

inline std::atomic<std::uint8_t> g_last_partial_cone_truncated{0};
inline std::atomic<std::uint64_t> g_last_partial_cone_dropped{0};
inline std::atomic<std::uint64_t> g_last_partial_cone_fanout_trunc{0};
inline std::atomic<std::uint64_t> g_partial_cone_commit_observe_total{0};
inline std::atomic<std::uint64_t> g_partial_cone_commit_reject_total{0};
inline std::atomic<std::uint32_t> g_partial_cone_commit_gate_wired{1};
inline constexpr int kPartialConeCommitGateIssue = 2621;
// Issue #2694: Soft truncated cone silent dependency escalate. When Soft +
// cone truncate drops a type_dep / cascade edge that is a silent dependency
// of a live OccurrenceGoal / linear-typed binding (NOT itself a dirty If node
// — those are handled by #2646 outside-cone invalidate), arm this counter
// so commit_readiness can force one Full audit / reject under production_defaults.
// Pairs #2646 (outside-If invalidate) + #2672 (drift-injection soak) — closes
// the silent class. Soft pure-observe path only when no silent-dep edges
// (zero cost happy path). production / Full already hard — unchanged.
inline std::atomic<std::uint64_t> g_soft_truncated_silent_dep_escalate_total{0};
inline std::atomic<std::uint64_t> g_last_soft_truncated_silent_dep_count{0};
inline std::atomic<std::uint32_t> g_soft_truncated_silent_dep_wired{1};
inline constexpr int kSoftTruncatedSilentDepIssue = 2694;

[[nodiscard]] inline bool last_partial_cone_truncated() noexcept {
    return g_last_partial_cone_truncated.load(std::memory_order_relaxed) != 0;
}
[[nodiscard]] inline std::uint64_t last_partial_cone_dropped() noexcept {
    return g_last_partial_cone_dropped.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t last_partial_cone_fanout_trunc() noexcept {
    return g_last_partial_cone_fanout_trunc.load(std::memory_order_relaxed);
}

// Issue #2458: env override AURA_TRUNCATE_COMMIT_HARD=1 forces full-solve /
// reject policy on truncated reverify or incomplete blame even under Soft.
[[nodiscard]] inline bool truncate_commit_hard_env() noexcept {
    static const bool cached = []() noexcept -> bool {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_TRUNCATE_COMMIT_HARD);
        if (e == nullptr || e[0] == '\0')
            return false;
        if (e[0] == '1' && e[1] == '\0')
            return true;
        if ((e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y') && e[1] != '\0')
            return true;
        return false;
    }();
    return cached;
}

// Issue #2458: hard gate for truncated/incomplete-blame commit under
// production defaults, Full strategy, or AURA_TRUNCATE_COMMIT_HARD=1.
// Callers may also OR Strict sandbox (same pattern as empty-CS #2345).
// Soft Sampled + sandbox off → observe only (AC1).
[[nodiscard]] inline bool truncate_commit_hard_enabled() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full ||
           truncate_commit_hard_env();
}

// AURA_PARTIAL_CONE_COMMIT_HARD=1 forces hard cone-truncate commit gate even
// under Soft. Unset → follow truncate_commit_hard_enabled() (prod/Full).
[[nodiscard]] inline bool partial_cone_commit_hard_env() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARTIAL_CONE_COMMIT_HARD);
    return e != nullptr && e[0] == '1';
}
[[nodiscard]] inline bool partial_cone_commit_hard_enabled() noexcept {
    return partial_cone_commit_hard_env() || truncate_commit_hard_enabled();
}

// Publish last cone truncate window (called from type_checker_impl #2560 block).
// silent_dep_count (#2694): number of dropped edges that are silent deps of
// live OccurrenceGoal / linear-typed bindings (NOT dirty If nodes — those are
// handled by #2646 outside-cone invalidate). When > 0, the escalate counter
// bumps so commit_readiness can arm Full audit on the next boundary.
inline void publish_partial_cone_truncate(bool truncated, std::uint64_t dropped,
                                          std::uint64_t fanout_trunc = 0,
                                          std::uint64_t silent_dep_count = 0) noexcept {
    g_last_partial_cone_truncated.store(truncated ? 1 : 0, std::memory_order_relaxed);
    g_last_partial_cone_dropped.store(dropped, std::memory_order_relaxed);
    if (fanout_trunc > 0)
        g_last_partial_cone_fanout_trunc.fetch_add(fanout_trunc, std::memory_order_relaxed);
    g_last_soft_truncated_silent_dep_count.store(silent_dep_count, std::memory_order_relaxed);
    if (silent_dep_count > 0)
        g_soft_truncated_silent_dep_escalate_total.fetch_add(silent_dep_count,
                                                             std::memory_order_relaxed);
    if (!truncated)
        return;
    if (partial_cone_commit_hard_enabled())
        g_partial_cone_commit_reject_total.fetch_add(1, std::memory_order_relaxed);
    else
        g_partial_cone_commit_observe_total.fetch_add(1, std::memory_order_relaxed);
}

inline void clear_partial_cone_truncate_for_test() noexcept {
    g_last_partial_cone_truncated.store(0, std::memory_order_relaxed);
    g_last_partial_cone_dropped.store(0, std::memory_order_relaxed);
    g_last_partial_cone_fanout_trunc.store(0, std::memory_order_relaxed);
    g_last_soft_truncated_silent_dep_count.store(0, std::memory_order_relaxed);
}

// Issue #2694: read-side accessors for the soft-truncated-silent-dep surface.
// Counter bumps via publish_partial_cone_truncate(silent_dep_count>0) or
// directly via publish_soft_truncated_silent_dep_escalate(n) at the cone
// truncate site when the detection heuristic flags a silent dep.
[[nodiscard]] inline std::uint64_t soft_truncated_silent_dep_escalate_total_v_read() noexcept {
    return g_soft_truncated_silent_dep_escalate_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t last_soft_truncated_silent_dep_count() noexcept {
    return g_last_soft_truncated_silent_dep_count.load(std::memory_order_relaxed);
}

// Direct publish (used by post-truncate hook in type_checker_impl.cpp when
// the outside-cone diff reveals non-If silent deps that weren't covered
// by the #2646 invalidate). Test-only call site for AC1 wiring.
inline void publish_soft_truncated_silent_dep_escalate(std::uint64_t n = 1) noexcept {
    if (n == 0)
        return;
    g_soft_truncated_silent_dep_escalate_total.fetch_add(n, std::memory_order_relaxed);
}

inline void clear_soft_truncated_silent_dep_escalate_for_test() noexcept {
    g_soft_truncated_silent_dep_escalate_total.store(0, std::memory_order_relaxed);
    g_last_soft_truncated_silent_dep_count.store(0, std::memory_order_relaxed);
}

// Issue #3054: one joinable SE per boundary on mid-fallback refuse.
// Nested / re-resolve under the same boundary must not double-emit.
inline constexpr int kMidFallbackRefuseSeIssue = 3054;
inline thread_local bool g_tls_mid_fallback_refuse_se_emitted = false;

inline void clear_mid_fallback_refuse_se_tls() noexcept {
    g_tls_mid_fallback_refuse_se_emitted = false;
}

// Issue #2053: production multi-tenant AI — capture every self-modify event.
// Full strategy + production_defaults_active=1. Issue #2818: Full is also
// the cold-start static default; this call additionally arms production
// hard-face flags (production_defaults_active). Dev/test keep Sampled/ratio=4
// via apply_dev_audit_defaults / reset_for_test.
// Issue #3075: production also arms QueryEpoch strict so Agents cannot
// re-query green after mutate/restamp-lag without query-epoch-stale.
// Issue #3375: Restricted/Strict commercial sandbox + production audit
// defaults → force_wal. Same block as apply_production_security_defaults
// step 4 (#2150/#2492); keep in sync. Soft / AURA_SANDBOX=off never
// reaches this block (zero-cost contract per #3302). Embed/serve
// processes that only link typed_audit and never call
// apply_production_security_defaults now get the same durable audit
// trail as the security-defaults path.
// Test-only: undo apply_production_audit_defaults for compiler test
// bundles that run members alphabetically in ONE process — an arming
// member must not leak production posture into later members (observed
// 2026-10-07: test_cache_stamp_restamp_contract armed at its ACs and
// every later member of test_aot_jit_stamp_batch failed Soft-assumed
// evals). Restores the cold-start face: flags drop, strict query epoch
// disarms, hot harden disarms, pcv stale span clears, force_wal posture
// disarms and both WAL side-cars disable. Strategy/ratio keep the #2818
// Full cold-start default. Appends only — no counter/query-key change.
inline void reset_production_audit_defaults_for_test() noexcept {
    using namespace ::aura::core::audit_wal;
    using namespace ::aura::core::security_event_wal;
    using namespace ::aura::core::wal_slo;
    // Issue #4752: the face and its derived harden arm move together.
    note_production_defaults_active(false);
    g_typed_mutation_audit_counters.dev_audit_opt_in.store(0, std::memory_order_relaxed);
    aura::core::set_query_epoch_strict(false);
    aura_pcv_set_stale_span_exclusive(0);
    ::aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
    ::aura::core::wal_slo::disarm_force_wal_enable_fail();
    g_mutation_audit_wal().disable();
    ::aura::core::security_event_wal::g_security_event_wal().disable();
}

inline void apply_production_audit_defaults() noexcept {
    set_strategy(AuditStrategy::Full);
    set_sample_ratio(1);
    // Issue #3490: cache Harden arm so as_int / view_at do not re-enter
    // aura_production_defaults_active_probe() on every HOT_CHECK.
    // Issue #4752: the #3490 memo is derived state — latch face + memo via
    // the single writer so a Ready gate can never see face=1 / memo=0.
    note_production_defaults_active(true);
    g_typed_mutation_audit_counters.dev_audit_opt_in.store(0, std::memory_order_relaxed);
    aura::core::set_query_epoch_strict(true);
    clear_mid_fallback_refuse_se_tls();
    aura_pcv_set_stale_span_exclusive(1);
    // Issue #3375: force_wal when in Restricted/Strict commercial sandbox.
    // Mirrors apply_production_security_defaults step 4 (lines 252-315 of
    // security_defaults.hh). multi_tenant read from AURA_MULTI_TENANT env
    // directly so callers that invoke only this function (without first
    // calling apply_production_security_defaults) still get the correct
    // force_wal decision.
    {
        using namespace ::aura::core::sandbox;
        using namespace ::aura::core::capability;
        using namespace ::aura::core::audit_wal;
        const char* sandbox_e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
        const bool dev_off = sandbox_e && *sandbox_e && std::string_view(sandbox_e) == "off";
        if (!dev_off) {
            const char* mt = ::aura::config::raw(::aura::config::Key::AURA_MULTI_TENANT);
            bool multi_tenant = false;
            if (mt && *mt) {
                std::string_view mv(mt);
                if (mv == "1" || mv == "true" || mv == "yes" || mv == "on")
                    multi_tenant = true;
            }
            const bool strict = g_sandbox_state().mode == SandboxMode::Strict ||
                                g_capability_registry().sandbox_mode == EffectSandboxMode::Strict;
            const bool restricted =
                g_sandbox_state().mode == SandboxMode::Restricted ||
                g_capability_registry().sandbox_mode == EffectSandboxMode::Restricted;
            const bool force_wal = multi_tenant || strict || restricted;
            const char* explicit_wal =
                ::aura::config::raw(::aura::config::Key::AURA_MUTATION_AUDIT_WAL);
            if (!explicit_wal || !*explicit_wal)
                explicit_wal = ::aura::config::raw(::aura::config::Key::AURA_PERSIST_DIR);
            const bool has_explicit = explicit_wal && *explicit_wal;
            if (has_explicit || force_wal) {
                bool used_default = false;
                const auto dir = has_explicit ? std::string(explicit_wal)
                                              : resolve_mutation_audit_wal_dir(&used_default);
                const bool mut_ok =
                    g_mutation_audit_wal().enable(std::string_view(dir), nullptr, 0);
                // Issue #3460: pair the SecurityEvent side-car on the same
                // dir. Issue #3500: replay last ring-size records into the
                // live SE ring (mutation WAL stays empty-replay).
                // Issue #3965: SE enable-fail is fail-closed under force_wal;
                // mutation WAL enable-fail must not disarm fail-closed.
                bool se_ok = false;
                {
                    using ::aura::core::security_event::kSecurityEventRingSize;
                    using ::aura::core::security_event_wal::
                        hydrate_security_event_ring_from_wal_replay;
                    std::vector<::aura::core::security_event_wal::SecurityEventWalRecord> replay;
                    se_ok = ::aura::core::security_event_wal::g_security_event_wal().enable(
                        std::string_view(dir), &replay, kSecurityEventRingSize);
                    if (se_ok)
                        hydrate_security_event_ring_from_wal_replay(replay);
                }
                // Issue #4005: consume both WAL enable results. force_wal
                // + pair miss is a posture breach (`wal-enable-failed`)
                // and schedule-gate deny unless FAIL_OPEN. Soft/dev_off
                // never reaches this block.
                const bool wal_ready = mut_ok && se_ok;
                if (force_wal) {
                    ::aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(true);
                    if (!wal_ready) {
                        g_audit_wal_metrics().force_wal_enable_fail_total.fetch_add(
                            1, std::memory_order_relaxed);
                        ::aura::core::wal_slo::arm_force_wal_enable_fail();
                    } else {
                        ::aura::core::wal_slo::disarm_force_wal_enable_fail();
                    }
                }
                if (mut_ok) {
                    if (force_wal && !has_explicit) {
                        g_audit_wal_metrics().audit_wal_forced_by_multi_tenant_total.fetch_add(
                            1, std::memory_order_relaxed);
                        if (restricted && !multi_tenant && !strict) {
                            g_audit_wal_metrics().audit_wal_forced_by_restricted_total.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                    if (used_default || (force_wal && !has_explicit)) {
                        g_audit_wal_metrics().audit_wal_using_default_dir.store(
                            1, std::memory_order_relaxed);
                    }
                }
            } else {
                ::aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
                ::aura::core::wal_slo::disarm_force_wal_enable_fail();
            }
        } else {
            ::aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
            ::aura::core::wal_slo::disarm_force_wal_enable_fail();
        }
    }
}

// Issue #2053: restore fast-iteration Sampled defaults (tests / AURA_SANDBOX=off).
// Issue #2185: does not flip coercion reject-on-miss — callers that want full
// dev restore should also call reset_coercion_provenance_miss_policy_for_test
// or apply_production_security_defaults with AURA_SANDBOX=off.
// Issue #2818: marks dev_audit_opt_in so Sampled under-sample is intentional.
// Issue #3075: Soft/dev leaves QueryEpoch strict off (zero extra finish load).
inline void apply_dev_audit_defaults() noexcept {
    // Issue #3530: drop production face before Sampled/ratio=4 so the
    // setter refuse does not stick the process on Sampled/1.
    // Issue #4752: face + derived memo drop together (single writer).
    note_production_defaults_active(false);
    set_strategy(AuditStrategy::Sampled);
    set_sample_ratio(4);
    g_typed_mutation_audit_counters.dev_audit_opt_in.store(1, std::memory_order_relaxed);
    // Issue #3490: Soft/dev restores the cached Harden arm (tests flip
    // defaults mid-process). Env AURA_HOT_HARDEN is re-read on next miss
    // only if the cache is reset to -1; the writer above stores 0 so Soft
    // stays unarmed (#4752 keeps that store and the face drop atomic).
    aura::core::set_query_epoch_strict(false);
    clear_mid_fallback_refuse_se_tls();
    aura_pcv_set_stale_span_exclusive(0);
    // Dev face is sandbox=off. A prior Strict leftover would force-linear
    // rollback an admitted mutate:rebind and deny mutate capability before
    // hygiene could stamp.
    ::aura::core::sandbox::set_mode(::aura::core::sandbox::SandboxMode::Off);
    // Issue #3302: Soft / sandbox=off never default-arms fail-closed.
    ::aura::core::wal_slo::set_wal_fail_closed_defaulted_by_force_wal(false);
    // Issue #4005: Soft never carries a leftover enable-fail arm.
    ::aura::core::wal_slo::disarm_force_wal_enable_fail();
    // Leftover Full persist / undermark pending from a prior member
    // must not follow apply_dev into Quiet grant (#3294 / #3347).
    aura_reset_residual_castop_persist_for_test();
    // Issue #3294 CI: a prior member that applied production security
    // defaults leaves GeneralObjectPin required mode armed process-wide
    // (one-way latch). Dev face must restore observe-only (-1) or every
    // later (set-code) create fails closed -> workspace never populated.
    aura_reset_general_object_pin_required_for_test();
}

// Issue #2818: one-shot warn when Sampled under-samples without apply_dev
// opt-in (e.g. set_strategy(Sampled)+ratio>1). Production Sampled/1 and
// apply_dev_audit_defaults paths do not warn.
inline void maybe_warn_sampled_without_opt_in() noexcept {
    if (get_strategy() != AuditStrategy::Sampled)
        return;
    if (g_typed_mutation_audit_counters.dev_audit_opt_in.load(std::memory_order_relaxed) != 0)
        return;
    if (production_defaults_active())
        return;
    if (get_sample_ratio() <= 1)
        return;
    std::uint32_t expected = 0;
    if (!g_typed_mutation_audit_counters.audit_strategy_default_warning_fired
             .compare_exchange_strong(expected, 1, std::memory_order_relaxed))
        return;
    g_typed_mutation_audit_counters.audit_strategy_default_warnings_total.fetch_add(
        1, std::memory_order_relaxed);
    // stderr once so operators see Sampled under-sample without opt-in.
    std::fprintf(stderr,
                 "[aura typed_audit #2818] Sampled ratio=%u without "
                 "apply_dev_audit_defaults —  under-sampling invariants. "
                 "Call apply_production_audit_defaults() (Full) or "
                 "apply_dev_audit_defaults() (explicit Sampled opt-in). "
                 "Metric: audit_strategy_default_warnings_total.\n",
                 static_cast<unsigned>(get_sample_ratio()));
}

// Thread-safe Full / Sampled / Off gate.
// Sampled: audit when mutation_id % sample_ratio == 0.
// Issue #2818: cold-start default is Full (no under-sample).
// Issue #4173: under production_defaults_active a Sampled skip is
// observability-only — the audit-skipped SE (#3530) is still emitted but
// the invariant audit runs for non-hit ids too.
// Issue #3676: SE join context for production skip/refuse rows. Fiber is
// override-aware (#2151) + live TLS fiber; epoch comes from
// ::aura::core::current_mutation_epoch() at each emit site (0 stays 0,
// #3594 vocabulary).
// Issue #3971: tenant is NOT process-wide TLS (that would reopen #3016).
// Prefer the live Guard/checkpoint principal noted beside boundary mid;
// else 0 stays 0. Never mint a phantom tenant.
[[nodiscard]] inline std::int64_t audit_se_join_fiber_id() noexcept {
    return static_cast<std::int64_t>(::aura::core::capability::effect_fiber_id_or(
        static_cast<std::uint32_t>(aura_fiber_current_id())));
}

[[nodiscard]] inline std::uint64_t audit_se_join_tenant_id() noexcept;

[[nodiscard]] inline bool should_audit(std::uint64_t mutation_id) noexcept {
    g_typed_mutation_audit_counters.audits_considered.fetch_add(1, std::memory_order_relaxed);
    const auto s = get_strategy();
    if (s == AuditStrategy::Off)
        return false;
    if (s == AuditStrategy::Full)
        return true;
    maybe_warn_sampled_without_opt_in();
    const auto ratio = get_sample_ratio();
    if (ratio <= 1)
        return true;
    if ((mutation_id % ratio) != 0) {
        g_typed_mutation_audit_counters.samples_skipped.fetch_add(1, std::memory_order_relaxed);
        const bool prod = production_defaults_active();
        // Issue #3530: production leftover Sampled/ratio>1 still mutates
        // but must leave a joinable audit-skipped SE (mid + reason).
        // Soft / !production: zero extra (one relaxed load, no emit).
        if (prod) {
            using ::aura::core::security_event::SecurityEventKind;
            using ::aura::core::security_event_wal::emit_security_event_durable;
            const auto tenant = audit_se_join_tenant_id();
            if (tenant == 0)
                g_typed_mutation_audit_counters.process_se_tenant_unset_total.fetch_add(
                    1, std::memory_order_relaxed);
            emit_security_event_durable(SecurityEventKind::InvariantFail, tenant, mutation_id,
                                        /*epoch=*/::aura::core::current_mutation_epoch(),
                                        /*effect_bits=*/0, "audit-skipped", "sampled-ratio-skip",
                                        /*denied=*/false, /*fiber=*/audit_se_join_fiber_id());
        }
        // Issue #4173: production leftover must not under-sample the
        // Success trail — the audit-skipped SE above stays as joinable
        // observability, but the invariant audit now RUNS for non-hit
        // ids too (should_audit_contextual falls through here for small
        // non-linear non-match dirty scopes, where contextual force does
        // not fire). Soft keeps the zero-cost skip (return false).
        if (prod)
            return true;
        return false;
    }
    return true;
}

// Issue #1894: contextual gate — also force audit when dirty scope is large
// or linear ops are present (self-evo closed-loop must not under-sample
// ownership-sensitive mutations).
// Issue #2053: under production defaults, force any non-zero dirty scope
// so self-modify / hygiene / invariant events are never under-sampled.
// Issue #2223: match_sites_present forces audit under Sampled (mirror linear).
[[nodiscard]] inline bool should_audit_contextual(std::uint64_t mutation_id,
                                                  std::uint64_t nodes_changed,
                                                  bool linear_ops_present = false,
                                                  bool match_sites_present = false) noexcept {
    const auto s = get_strategy();
    if (s == AuditStrategy::Off)
        return false;
    if (s == AuditStrategy::Full) {
        g_typed_mutation_audit_counters.audits_considered.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const auto force_n =
        production_defaults_active() ? kAuditForceNodesChangedProduction : kAuditForceNodesChanged;
    // Sampled: force-hit for large dirty / linear / ADT match sites / prod.
    if (linear_ops_present || match_sites_present || nodes_changed >= force_n) {
        g_typed_mutation_audit_counters.audits_considered.fetch_add(1, std::memory_order_relaxed);
        g_typed_mutation_audit_counters.contextual_force_audit_total.fetch_add(
            1, std::memory_order_relaxed);
        return true;
    }
    return should_audit(mutation_id);
}

// Issue #2145 Phase A — hard-gate policy:
//   Full strategy OR Strict sandbox OR linear_ops OR match_sites OR nodes >= N
// → always run post_mutation_invariant_check + linear_post_mutate_enforce*
//   and force-rollback on fail (after #2029 partial recovery).
// Sampled + small non-linear non-match dirty → soft path (perf; AC3).
// Off sandbox / Off strategy → no hard gate (AC4).
// Issue #2223: match_sites_present mirrors linear_ops_present force.
// Issue #3872: production + live mutate session always hard-gates — self-mod
//   must never ride the observe-only soft path, even at nodes_changed == 0.
[[nodiscard]] inline bool
requires_invariant_hard_gate(std::uint64_t nodes_changed, bool linear_ops_present,
                             bool strict_sandbox, bool match_sites_present = false,
                             bool mutate_session_active = false) noexcept {
    const auto s = get_strategy();
    if (s == AuditStrategy::Off)
        return false;
    if (s == AuditStrategy::Full || strict_sandbox)
        return true;
    // Issue #3872: production + live mutate session → always force. The
    // #2053/#2223 arms only cover nodes >= force_n / linear / match-sites;
    // a zero-node dirty cone under Sampled was still observe-only.
    if (production_defaults_active() && mutate_session_active)
        return true;
    // Sampled: contextual force only.
    const auto force_n =
        production_defaults_active() ? kAuditForceNodesChangedProduction : kAuditForceNodesChanged;
    return linear_ops_present || match_sites_present || nodes_changed >= force_n;
}

// Issue #2281: Agent-visible pure decision primitive. Mirrors
// should_audit_contextual + requires_invariant_hard_gate for any
// hypothetical (mid, nodes, linear, strict, match_sites) tuple so
// Agents can predict force-rollback / under-sample without scraping
// multiple schema counters. PURE: no counter bumps, no side effects.
//
// Decision table (AC5 — aligns with #2222 LinearEnforce decision table):
//   ┌──────────┬─────────┬───────┬────────┬─────────┬────────────────────────┐
//   │ Strategy │ Linear  │ Nodes │ Strict │ Match   │ would_audit / hard_gate │
//   │          │         │       │        │         │ force_reason           │
//   ├──────────┼─────────┼───────┼────────┼─────────┼─────────────────────────┤
//   │ Off      │ -       │ -     │ -      │ -       │ false / false / "off"  │
//   │ Full     │ -       │ -     │ -      │ -       │ true  / true  / "full"  │
//   │ Sampled  │ true    │ -     │ -      │ -       │ true  / true  / "linear"│
//   │ Sampled  │ -       │ >=N   │ -      │ -       │ true  / true  / "nodes" │
//   │ Sampled  │ -       │ -     │ -      │ true    │ true  / true  /         │
//   │          │         │       │        │         │ "match-sites"          │
//   │ Sampled  │ -       │ -     │ -      │ -       │ true  / true  /         │
//   │          │         │       │        │         │ "mutate-session" (prod)│
//   │ Sampled  │ -       │ <N    │ -      │ -       │ true  / false /         │
//   │          │         │       │        │         │ "production-sampled-   │
//   │          │         │       │        │         │  leftover" (prod, r>1, │
//   │          │         │       │        │         │  #4173: audit forced)  │
//   │ Sampled  │ -       │ -     │ true   │ -       │ *hit / true / "strict"  │
//   │ Sampled  │ -       │ <N    │ false  │ false   │ *hit / false /          │
//   │          │         │       │        │         │ "sampled-hit"|"skip"    │
//   └──────────┴─────────┴───────┴────────┴─────────┴──────────────────────────┘
//   N = kAuditForceNodesChanged (8) in dev or
//   kAuditForceNodesChangedProduction (1) under production_defaults.
//   *hit = depends on sample_hit = (ratio <= 1) || (mid % ratio == 0).
//
// The `decide` function is the canonical Agent-visible query.
// `evaluator_primitives_query.cpp` exposes it via
// `query:typed-mutation-audit-decision` keys (schema-2281, issue-2281,
// audit-decision-wired, audit-decision-strategy, audit-decision-sample-ratio,
// audit-decision-production-defaults, audit-decision-would-audit,
// audit-decision-would-hard-gate, audit-decision-force-reason).
struct AuditDecision {
    bool would_audit = false;
    bool would_hard_gate = false;
    std::string_view force_reason = "off";
    int strategy = 0; // 0=Off, 1=Sampled, 2=Full
    int sample_ratio = 1;
    bool production_defaults = false;
};

inline AuditDecision decide(std::uint64_t mutation_id, std::uint64_t nodes_changed,
                            bool linear_ops_present, bool strict_sandbox,
                            bool match_sites_present = false,
                            bool mutate_session_active = false) noexcept {
    AuditDecision d;
    d.strategy = static_cast<int>(get_strategy());
    d.sample_ratio = static_cast<int>(get_sample_ratio());
    d.production_defaults = production_defaults_active();

    // Off: no audit, no hard gate.
    if (d.strategy == static_cast<int>(AuditStrategy::Off)) {
        d.force_reason = "off";
        return d;
    }
    // Full: always audit, always hard gate.
    if (d.strategy == static_cast<int>(AuditStrategy::Full)) {
        d.would_audit = true;
        d.would_hard_gate = true;
        d.force_reason = "full";
        return d;
    }
    // Sampled: contextual decisions.
    const auto force_n =
        d.production_defaults ? kAuditForceNodesChangedProduction : kAuditForceNodesChanged;
    const bool context_force =
        linear_ops_present || match_sites_present || nodes_changed >= force_n;
    const bool sample_hit =
        (d.sample_ratio <= 1) || (mutation_id % static_cast<std::uint64_t>(d.sample_ratio)) == 0;
    // Issue #3872: production + live mutate session always hard-gates.
    const bool mutate_session_force = d.production_defaults && mutate_session_active;
    // Issue #4173: production leftover Sampled/ratio>1 forces the audit
    // (mirror of should_audit's forced skip arm) — under production the
    // sampled skip is observability-only, never an audit skip.
    const bool production_leftover_force = d.production_defaults && d.sample_ratio > 1;

    d.would_audit =
        context_force || sample_hit || mutate_session_force || production_leftover_force;
    d.would_hard_gate = strict_sandbox || context_force || mutate_session_force;

    // force_reason: priority order (most specific first).
    if (strict_sandbox) {
        d.force_reason = "strict";
    } else if (linear_ops_present) {
        d.force_reason = "linear";
    } else if (match_sites_present) {
        d.force_reason = "match-sites";
    } else if (mutate_session_force) {
        d.force_reason = "mutate-session";
    } else if (nodes_changed >= force_n) {
        d.force_reason = d.production_defaults ? "production-nodes" : "nodes";
    } else if (production_leftover_force) {
        d.force_reason = "production-sampled-leftover";
    } else if (d.would_audit) {
        d.force_reason = "sampled-hit";
    } else {
        d.force_reason = "sampled-skip";
    }
    return d;
}

// Issue #2553: single Agent commit-readiness score
// (solve × linear × blame × truncate + empty-CS matrix).
//
// Pure aggregation of existing commit-face signals so orch can self-throttle
// without joining composite / fidelity / audit keys. Does NOT change commit
// barrier order or reject policy (#2105 / #2345 / #2458 / #2221 / #2108) —
// only folds them into readiness_bp + force_reason + would_allow_commit.
//
// force_reason priority (highest first):
//   empty_cs > truncate/cone_truncate > linear > blame > solve > ok
//
// Inputs are pure flags (no atomics). Live callers may fill hard flags from
// composite_empty_cs_hard_reject_enabled() / truncate_commit_hard_enabled() /
// production_defaults_active(). Soft/Sampled: reason still reported; allow
// stays true when the corresponding hard flag is false (AC4).
//
// readiness_bp bands (informative; allow is authoritative for gate):
//   10000 ok | 7500 soft-empty_cs | 7000 soft-truncate | 5000 soft-blame
//   0 hard-empty_cs | 1000 hard-truncate | 500 hard-linear | 1500 hard-blame
//   2000 TIMEOUT solve | 2500 CONFLICT solve
//
// Schema-2553 on query:type-incremental-fidelity-stats (+ dedicated
// query:typed-mutation-commit-readiness via register_stats_impl).
// Issue #2621: partial_cone_truncated is truncate-class (same hard policy).
struct CommitReadinessInput {
    // 0=SOLVED, 1=CONFLICT, 2=TIMEOUT (SolverSnapshot / SolveResult).
    std::uint8_t solve_status = 0;
    bool linear_ok = true;
    bool blame_ok = true; // last_blame_chain.is_complete() or vacuous
    bool truncated_reverify = false;
    // true when #2458 full-solve recovered after truncated_reverify.
    bool truncated_full_solve_recovered = false;
    // Issue #2621: last infer_flat_partial soft/hard cone truncate (stale
    // residual outside truncated cone). Soft observe / production hard.
    bool partial_cone_truncated = false;
    bool expected_partial = false; // Agent / composite expected partial CS
    bool cs_has_work = false;      // commit_cs_has_work / dirty CS
    // Issue #2610: true when effective expected_partial was auto-set from
    // dirty cone / CS work (Agent left expected_partial false).
    bool auto_partial_from_cone = false;
    // Hard-policy flags (production / Full / env overrides). Soft=false.
    bool empty_cs_hard = false;
    bool truncate_hard = false;
    bool linear_hard = false; // production linear escape hardblock
    bool blame_hard = false;  // production blame-complete gate
    // Issue #2716: occurrence hard-faces (active branch). Under
    // production / Full, the active branch in commit_readiness
    // hard-rejects when the face counter has advanced (counter > 0).
    // Soft / baseline=0: counter-only (no reject, no extra atomics
    // beyond the relaxed load of the face counters).
    bool occurrence_face_hard = false;              // true under prod/Full
    bool cone_outside_goal_drop_face = false;       // #2703 face hit
    bool occurrence_empty_after_fence_face = false; // #2704 face hit
    // Issue #2847: region type/occurrence cross-talk face (active under
    // prod/Full when face latch set by note_region_type_cross_talk).
    bool region_type_cross_talk_face = false;
    // Issue #2911: unified refined-consistency hard gate. production/Full
    // + refined drift (explicit latch or multi-face refined signals) →
    // hard reject / recover. Soft: observe only via counters.
    bool refined_consistency_hard = false;
    bool refined_consistency_drift = false;
    // Issue #3031: pending_full_solve / locality residual at commit.
    // production/Full + residual → escalate then hard-reject if still dirty.
    bool pending_full_solve_hard = false;
    bool pending_full_solve_residual = false;
    // Issue #4011: fold #3789 remount-last-zero strip into live policy.
    // Existing latch; documented force_reason 17. Do not stamp Reject.
    bool remount_last_zero_strip = false;
    // Issue #4786: solve_status was forced to TIMEOUT-class by the #3414
    // no-live-commit-TC authority arm, NOT by a live TypeChecker solve.
    // Only the no-TC arm may set this; a live-TC CONFLICT/TIMEOUT solve
    // keeps it false so the admission exemption below cannot admit it.
    bool solve_status_missing_authority = false;
};

struct CommitReadiness {
    std::uint32_t readiness_bp = ::aura::scale::kTenThousand;
    bool would_allow_commit = true;
    // empty_cs | auto_partial | truncate | cone_truncate | linear | blame | solve | ok
    std::string_view force_reason = "ok";
    // Stable int: 0=ok 1=solve 2=blame 3=linear 4=truncate 5=empty_cs
    // 6=auto_partial 9=cone_truncate (#2621; 7–8 reserved by #2613 advisory)
    std::int64_t force_reason_code = 0;
    // Issue #4786: true only when force_reason 1 came from the #3414
    // no-live-commit-TC authority arm (no live TC in TLS). Appended at
    // struct END per #2906 (never insert mid-struct).
    bool solve_from_missing_authority = false;
};

// Issue #4294: re-land #4171 vacuous-empty deny on the commit-audit
// consumer only. mutated = txn_dirty || cs_has_work || occ_nonvacuous.
// blame_hard (production commit-audit): empty frames after a real
// mutate are not vacuous — blame_ok = complete || (!mutated && empty).
// Soft (blame_hard false): today's vacuous empty→ok.
// Do not call this from aura_typed_audit_fill_from_live_tc or from
// build_type_linear_commit_proof_from_live. That deny rode the
// eval-serving license (published would_allow face + #3224/#3130
// IR/JIT gates) and froze test_shape_soa_storm_batch #3583. The
// unscoped fill stays `is_complete() || frames.empty()`.
[[nodiscard]] inline bool commit_audit_blame_ok(bool chain_complete, bool frames_empty,
                                                bool mutated, bool blame_hard) noexcept {
    if (!blame_hard)
        return chain_complete || frames_empty;
    return chain_complete || (!mutated && frames_empty);
}

// Issue #2697: single Agent-holdable proof for composite type×linear
// safety. Lightweight serialisable/hashable struct that
// composite_txn_commit stamps on success or reject. Additive to the
// #2613 type-linear-commit-health query — Agents retrieve the latest
// stamp via `query:last-type-linear-commit-proof`. Pre-remap semantics
// (AC3): Agents re-check after the remap event by comparing
// defuse_or_epoch_stamp against the current live stamp.
struct TypeLinearCommitProof {
    std::uint64_t readiness_bp = ::aura::scale::kTenThousand;
    std::uint32_t force_reason_code = 0;
    bool would_allow_commit = true;
    bool linear_ok = true;
    bool occurrence_consistent = true;
    std::uint64_t defuse_or_epoch_stamp = 0;
    std::uint64_t live_goal_count = 0;
    std::uint64_t linear_root_count = 0;
    // Issue #2842: bounded fingerprint of live OccurrenceGoals at stamp
    // (var.index + refined.index + pred_nid + mid + epoch, up to N). 0 when
    // empty goals; non-zero when goals non-empty so Agents detect content
    // drift without N-key join (densify/steal prune changes fingerprint).
    std::uint64_t goal_fingerprint = 0;
    std::uint64_t schema = 2697;
    // Issue #3091: append-only audit_mid for mid-join with Typed trail /
    // SE / g_last_stamped_audit_mid (refine #2697/#2717/#2897 residual).
    // Stamp writes TLS boundary-noted mid (preferred) or falls back to
    // g_last_stamped_audit_mid. Soft / no boundary note → 0 (AC4).
    // Abort / force-rollback clear (#3030) drops g_last_stamped_audit_mid
    // so the next build returns audit_mid=0 (AC5). Appended at struct END
    // per #2906 (never insert mid-struct: stale module BMIs writing at
    // wrong offsets corrupt neighboring heap).
    std::uint64_t audit_mid = 0;
};

inline constexpr int kTypeLinearCommitProofIssue = 2697;
// Issue #2842: goal truth freeze residual of #2758.
inline constexpr int kTypeLinearCommitProofGoalTruthIssue = 2842;
// Bound fingerprint walk (soft-cone discipline; no heap beyond existing).
inline constexpr std::size_t kProofGoalFingerprintMaxGoals = 16;
// Issue #3418: n>16 prefix mix is not authority — Production/Full refuse
// green stamp / persist (force_reason 16). Soft mixes 16, observe only.
inline constexpr int kProofGoalFingerprintOverflowIssue = 3418;

// File-scope atomics (mirror #2693/#2694/#2695/#2696 pattern).
inline std::atomic<std::uint64_t> g_last_type_linear_commit_proof_stamp{0};
inline std::atomic<std::uint32_t> g_type_linear_commit_proof_wired{1};
// Issue #2899: last proof face bits for IR Move/Drop proven fast-path.
// Quiet default 0 → fast-path disabled (zero cost full check).
inline std::atomic<std::uint8_t> g_last_proof_would_allow_commit{0};
// Issue #3789: remount-last-zero strip latch (declared early so
// publish_last_proof_face can clear it on green rebind). Quiet outcome
// stays warm for depth==0 (#3510/#3578); Agents join this face + would_allow.
inline std::atomic<std::uint8_t> g_remount_last_zero_strip_face{0};
// Issue #2984 / #6093: compact linear-root mismatch latch (retired on fresh green face).
inline std::atomic<std::uint8_t> g_linear_compact_root_mismatch_face{0};
[[nodiscard]] inline std::uint8_t remount_last_zero_strip_face_v_read() noexcept {
    return g_remount_last_zero_strip_face.load(std::memory_order_relaxed);
}
// Issue #4650: the strip latch is a DENY until a live commit_readiness allow
// retires it through commit_deferred_outermost_green_proof (#4011 / #4081).
// While it is set, an explicit-outcome stamp (steal-complete / densify
// Phase-5) must not re-green the stripped face: publish_last_proof_face(true,
// true) clears the latch AND rebinds the green gen, so a later IR/JIT entry
// would ride the stripped face (commit_readiness_live_policy no longer
// observes the latch). Soft / Off never latch the strip (observe only), so
// the predicate is gated on the production hard face.
[[nodiscard]] inline bool remount_last_zero_strip_latched() noexcept {
    return production_hard_face_active() && remount_last_zero_strip_face_v_read() != 0;
}
inline constexpr std::int64_t kRemountLastZeroForceReasonCode = 17;
// Issue #2610: auto_partial-from-cone force reason (the #3347 remirror
// armed the pending latch; cleared only by the next infer_flat_partial).
inline constexpr std::int64_t kAutoPartialFromConeForceReasonCode = 6;
// Issue #4786: "solve" force reason (CONFLICT/TIMEOUT solve, or the #3414
// no-live-commit-TC authority arm — see solve_from_missing_authority).
inline constexpr std::int64_t kSolveForceReasonCode = 1;

// Issue #4786: the ONE exempt set for the *admission* consumer
// (MutationBoundaryGuard::try_acquire / orch mutate admit via
// security_schedule_gate.h::commit_readiness_live_signals). Every entry
// is a self-healing-wedge reason: while it stands, the only path that can
// clear it is a successful mutate, and the admission gate is what refuses
// that mutate. Exempting it here lets the re-prove flow run; the
// commit_readiness surface itself (evolution-snapshot / commit-health
// queries / last-proof stamps) keeps reporting would_allow=false +
// the reason code for Agent visibility, and every other reason (2 blame,
// 3 linear, 4 truncate, 5 empty_cs, 9 cone_truncate, 10-16 faces) still
// refuses admission.
//
//   17 remount-last-zero strip (#4011): retired by the next live proof.
//    6 auto_partial-from-cone (#4540/#2610): retired by the next
//      infer_flat_partial.
//    1 solve from the #3414 no-live-TC arm (#4786): the arm denies when
//      no commit TypeChecker is bound in TLS and the last proof is not a
//      green stamp in the current invalidate gen. An out-of-boundary
//      admit call (Guard acquire before the boundary opens) can never
//      satisfy it: the green rebind only happens inside a boundary
//      commit, which the deny itself refuses — and a bounded wait never
//      converges (verified). A live-TC CONFLICT/TIMEOUT keeps
//      solve_from_missing_authority=false and is NOT exempt.
[[nodiscard]] inline bool commit_readiness_admit_exempted(const CommitReadiness& r) noexcept {
    if (r.force_reason_code == kRemountLastZeroForceReasonCode ||
        r.force_reason_code == kAutoPartialFromConeForceReasonCode)
        return true;
    return r.force_reason_code == kSolveForceReasonCode && r.solve_from_missing_authority;
}
inline std::atomic<std::uint8_t> g_last_proof_linear_ok{0};
// Issue #4534: last stamped proof face scalars for the fidelity stats
// handler (readiness bp / force reason code / occurrence consistency).
// Stored at the builder end alongside the epoch stamp.
inline std::atomic<std::int64_t> g_last_proof_readiness_bp{::aura::scale::kTenThousand};
inline std::atomic<std::int64_t> g_last_proof_force_reason_code{0};
inline std::atomic<std::uint8_t> g_last_proof_occurrence_consistent{1};
[[nodiscard]] inline std::int64_t last_proof_readiness_bp_v_read() noexcept {
    return g_last_proof_readiness_bp.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::int64_t last_proof_force_reason_code_v_read() noexcept {
    return g_last_proof_force_reason_code.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint8_t last_proof_occurrence_consistent_v_read() noexcept {
    return g_last_proof_occurrence_consistent.load(std::memory_order_relaxed);
}
// Issue #3416: last-proof stamper eval identity (TLS Evaluator pointer).
// Production IR/JIT treats the face as unbound unless this matches the
// current TLS eval. Soft/Off does not store or consult (AC4).
inline constexpr int kLastProofEvalIdentityIssue = 3416;
inline std::atomic<std::uintptr_t> g_last_proof_stamper_eval{0};
inline std::atomic<std::uint64_t> g_linear_ir_fastpath_skip_total{0};
inline std::atomic<std::uint64_t> g_linear_ir_fastpath_skip_blocked_total{0};
inline std::atomic<std::uint32_t> g_linear_ir_fastpath_wired{1};
inline constexpr int kLinearIrFastpathIssue = 2899;
inline thread_local std::int32_t g_linear_ir_fastpath_boundary_depth_override{-1};

[[nodiscard]] inline std::uint64_t last_type_linear_commit_proof_stamp_v_read() noexcept {
    return g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t type_linear_commit_proof_wired_v_read() noexcept {
    return g_type_linear_commit_proof_wired.load(std::memory_order_relaxed);
}

inline void stamp_type_linear_commit_proof(std::uint64_t current_epoch_or_defuse) noexcept {
    g_last_type_linear_commit_proof_stamp.store(current_epoch_or_defuse, std::memory_order_relaxed);
}

inline void clear_last_proof_face_for_test() noexcept {
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
}

inline void clear_type_linear_commit_proof_for_test() noexcept {
    g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
    clear_last_proof_face_for_test();
}

// Issue #3032: densify/steal rehydrate-miss must invalidate the in-flight
// linear_fast_path face and force a hot deopt/revalidate so Move/Drop
// cannot keep a pre-miss green stamp. Soft: observe only. Quiet: helper
// not called. Green stamp re-binds gen via publish_last_proof_face.
inline constexpr int kRehydrateMissInvalidateIssue = 3032;
inline std::atomic<std::uint64_t> g_rehydrate_miss_invalidate_gen{0};
inline std::atomic<std::uint64_t> g_rehydrate_miss_green_bind_gen{0};
inline std::atomic<std::uint64_t> g_rehydrate_miss_invalidate_total{0};
inline std::atomic<std::uint64_t> g_rehydrate_miss_invalidate_observe_total{0};
inline std::atomic<std::uint64_t> g_rehydrate_miss_force_deopt_total{0};
inline std::atomic<std::uint64_t> g_rehydrate_success_bind_total{0};
inline std::atomic<std::uint64_t> g_rehydrate_success_bound_goals{0};
inline std::atomic<std::uint64_t> g_rehydrate_success_bound_fp{0};
inline std::atomic<std::uint32_t> g_rehydrate_miss_invalidate_wired{1};
// Issue #3063: steal/densify SUCCESS advances the same invalidate_gen
// before restamp so in-flight IR Move cannot elide on a pre-restamp
// green proof. Reuses g_rehydrate_miss_invalidate_gen (no second model).
inline constexpr int kStealDensifySuccessInvalidateIssue = 3063;
inline std::atomic<std::uint64_t> g_steal_densify_success_invalidate_total{0};
inline std::atomic<std::uint32_t> g_steal_densify_success_invalidate_wired{1};
// Issue #3171: residual of #2964 / #2507 / #3032 / #3063 / #3085.
// Production steal-complete / densify-success / cross-eval restamp must
// BOTH (a) clear keyed escape summaries for the eval identity and
// (b) advance invalidate_gen (reuse this helper — no second predicate)
// so linear_fast_path_ok is false until a fresh outermost green bind.
// Soft / Off: helper already early-outs (zero extra). Additive wired
// only — reuse #2507 steal/densify clear totals + #3063 invalidate total.
inline constexpr int kLinearFastPathStealDensifyClearCompleteIssue = 3171;
inline std::atomic<std::uint32_t> g_linear_fast_path_steal_densify_clear_complete_wired{1};

// Issue #3085: lowering Move elision must honor the rehydrate-miss /
// steal-densify invalidate gen *before* the next IR lower. #3032 /
// #3063 already advance gen; this is the elision-side consult so a
// still-green proof stamp cannot elide between the miss and the next
// outermost restamp. Soft / no densify: inv==0 → one acquire load.
inline constexpr int kLinearFastPathRehydrateGenElisionIssue = 3085;
inline std::atomic<std::uint32_t> g_linear_fast_path_rehydrate_gen_elision_wired{1};

[[nodiscard]] inline bool linear_fast_path_rehydrate_gen_blocks_elision() noexcept {
    const auto inv = g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire);
    if (inv == 0)
        return false; // Soft / no densify: no second load
    return inv != g_rehydrate_miss_green_bind_gen.load(std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t rehydrate_miss_invalidate_gen_v_read() noexcept {
    return g_rehydrate_miss_invalidate_gen.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t rehydrate_miss_invalidate_total_v_read() noexcept {
    return g_rehydrate_miss_invalidate_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t rehydrate_miss_invalidate_observe_total_v_read() noexcept {
    return g_rehydrate_miss_invalidate_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t rehydrate_miss_force_deopt_total_v_read() noexcept {
    return g_rehydrate_miss_force_deopt_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t rehydrate_success_bind_total_v_read() noexcept {
    return g_rehydrate_success_bind_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t steal_densify_success_invalidate_total_v_read() noexcept {
    return g_steal_densify_success_invalidate_total.load(std::memory_order_relaxed);
}
inline void reset_rehydrate_miss_invalidate_for_test() noexcept {
    g_rehydrate_miss_invalidate_gen.store(0, std::memory_order_relaxed);
    g_rehydrate_miss_green_bind_gen.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    g_rehydrate_miss_invalidate_total.store(0, std::memory_order_relaxed);
    g_rehydrate_miss_invalidate_observe_total.store(0, std::memory_order_relaxed);
    g_rehydrate_miss_force_deopt_total.store(0, std::memory_order_relaxed);
    g_rehydrate_success_bind_total.store(0, std::memory_order_relaxed);
    g_rehydrate_success_bound_goals.store(0, std::memory_order_relaxed);
    g_rehydrate_success_bound_fp.store(0, std::memory_order_relaxed);
    g_steal_densify_success_invalidate_total.store(0, std::memory_order_relaxed);
}

// Purpose: drop green linear_fast_path after densify/steal rehydrate miss
// Pre: caller already stamped Reject (or is about to)
// Post: invalidate_gen advanced under production/Full → linear_fast_path_ok
//       false until a later green face bind; Soft observe only
// Safety Class: P0 under production/Full (stale green Move/Drop is residual)
// Issue: #3032
// AI-Native Rationale: Agents join miss → invalidate → deopt → next stamp
[[nodiscard]] inline bool invalidate_fast_path_on_rehydrate_miss() noexcept {
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard) {
        g_rehydrate_miss_invalidate_observe_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_rehydrate_miss_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    g_rehydrate_miss_force_deopt_total.fetch_add(1, std::memory_order_relaxed);
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    return true;
}

// Purpose: drop green linear_fast_path before steal/densify restamp
// Pre: production/Full steal or densify is about to restamp
// Post: invalidate_gen advanced (release) so linear_fast_path_ok is false
//       until a later green face bind; Soft/Off: no extra atomics
// Safety Class: P0 under production/Full (half-green Move/Drop residual)
// Issue: #3063 / #3032
// AI-Native Rationale: Agents join restamp → gen bump → deopt → next stamp
// Issue #3482: drop Occurrence persist side-buffer on steal/densify
// success (defined after g_tls_stamp_last_look_tc). Face drop is here;
// persist clear reuses #3170. Do not restamp green (#2938).
// Issue #4252: steal/densify faces are process-global, but the Occurrence
// persist clear must key off the RESTAMPING eval's own commit TypeChecker.
// The TLS commit TC (or stamp last-look TC) is null or a PEER during fiber
// handoff, so keying only off it left the owner's Occurrence snapshot in
// place after the proof face was already invalidated - a later rehydrate on
// the owner copied the pre-steal narrowing. Pass the eval (opaque
// Evaluator* ABI, no header module dependency). TLS stays a fallback.
inline void clear_occurrence_persist_on_steal_densify_success_(void* ev) noexcept;

// Issue #4252: canonical evaluator-aware entry (declared first so the
// zero-arg form below can forward to it).
[[nodiscard]] inline bool invalidate_fast_path_before_steal_densify_restamp(void* ev) noexcept;

// Zero-arg form (source-cite stable): TLS fallback only.
[[nodiscard]] inline bool invalidate_fast_path_before_steal_densify_restamp() noexcept {
    return invalidate_fast_path_before_steal_densify_restamp(nullptr);
}

[[nodiscard]] inline bool invalidate_fast_path_before_steal_densify_restamp(void* ev) noexcept {
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard)
        return false;
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    g_steal_densify_success_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #3482: face bits are 0; persist log must not keep the
    // pre-steal snapshot for rehydrate. Soft already returned above.
    // Issue #4252: hand the restamping eval to the clear (owner TC);
    // nullptr keeps the TLS fallback for evaluator-less callers.
    clear_occurrence_persist_on_steal_densify_success_(ev);
    return true;
}

// Issue #4153: nested / atomic_batch txn-dirty (lockless mutate, infer
// deferred to the outermost dtor per #3658/#3686) must drop the PRIOR
// outermost TypeLinearCommitProof green face. While depth>0 and the AST
// is already mutated, ir_typed_entry_commit_readiness_ok (#3379 gen arm)
// and linear_move_drop_elision_ok (try_skip #3099 re-sample) still consult
// last_proof_* + a live TC that may report SOLVED (no new constraints
// yet), so mid-boundary IR/JIT / Move-Drop elision rode the stale green
// over half-typed AST. Reuses the #3032 invalidate-gen SSOT (no second
// proof model): the advance flips both consults until the outermost
// SOLVED restamp rebinds green via publish_last_proof_face; an abort
// leaves the face non-green. Coordinates with #4152: the advance between
// a persist defer arm and its Guard commit makes the fence refuse the
// deferred green. Soft/Off: no extra atomics.
inline constexpr int kTxnDirtyGreenInvalidateIssue = 4153;
inline std::atomic<std::uint64_t> g_txn_dirty_green_invalidate_total{0};
[[nodiscard]] inline std::uint64_t txn_dirty_green_invalidate_total_v_read() noexcept {
    return g_txn_dirty_green_invalidate_total.load(std::memory_order_relaxed);
}

// Purpose: drop the prior outermost green proof face at the txn-dirty
//       0→1 transition (nested / atomic_batch enter)
// Pre: production/Full; caller holds the boundary lock (enter path)
// Post: invalidate_gen advanced (release) + face bits cleared →
//       ir_typed_entry_commit_readiness_ok / linear_move_drop_elision_ok
//       refuse until the outermost SOLVED restamp rebinds green
// Safety Class: P0 under production/Full (half-green execute residual)
// Issue: #4153
// AI-Native Rationale: Agents join txn-dirty → gen advance → refuse →
//       outermost restamp re-opens
[[nodiscard]] inline bool invalidate_green_face_on_txn_dirty() noexcept {
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard)
        return false; // Issue #4153: Soft/Off — no extra atomics
    g_txn_dirty_green_invalidate_total.fetch_add(1, std::memory_order_relaxed);
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    return true;
}

inline void note_rehydrate_success_bind(std::uint64_t goals, std::uint64_t fp) noexcept {
    g_rehydrate_success_bound_goals.store(goals, std::memory_order_relaxed);
    g_rehydrate_success_bound_fp.store(fp, std::memory_order_relaxed);
    g_rehydrate_success_bind_total.fetch_add(1, std::memory_order_relaxed);
}

inline void publish_last_proof_face(bool would_allow, bool linear_ok) noexcept {
    // Issue #3346 AC3: release publishes last_proof_* + Occurrence gauges
    // written earlier in this thread (apply_proof_goal_truth / linear_root).
    // IR/JIT fast-path consults with a matching acquire so it cannot see a
    // torn half-green face after densify/steal success or abort restore.
    g_last_proof_would_allow_commit.store(would_allow ? 1 : 0, std::memory_order_release);
    g_last_proof_linear_ok.store(linear_ok ? 1 : 0, std::memory_order_release);
    // Issue #3032: a fresh green face re-binds invalidate gen so Move/Drop
    // may elide again only after the miss generation is acknowledged.
    // Issue #3416: green bind is eval-scoped — stamp the TLS Evaluator so
    // eval A cannot ride eval B's bind. Soft/Off: no extra store (AC4).
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (would_allow && linear_ok) {
        g_rehydrate_miss_green_bind_gen.store(
            g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire),
            std::memory_order_release);
        // Issue #3789: green rebind clears remount-last-zero strip latch.
        g_remount_last_zero_strip_face.store(0, std::memory_order_release);
        // Issue #6093: fresh green proof retires stale #2984 compact-root mismatch latch.
        g_linear_compact_root_mismatch_face.store(0, std::memory_order_release);
        if (hard)
            g_last_proof_stamper_eval.store(
                reinterpret_cast<std::uintptr_t>(::g_tls_audit_commit_readiness_evaluator),
                std::memory_order_release);
    } else if (hard) {
        g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    }
}

// Issue #3416: last-proof is unbound unless the stamper matches TLS eval.
// Soft/Off: true with no extra load (AC4). Production: refuse when
// TLS != stamper (eval A cannot elide on eval B's stamp). stamper==0
// and TLS==0 compare equal so a face with no identity recorded (fresh
// process / test teardown) does not lock out IR; a foreign stamper
// with TLS cleared still refuses.
[[nodiscard]] inline bool last_proof_bound_to_current_eval() noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return true;
    const auto stamper = g_last_proof_stamper_eval.load(std::memory_order_acquire);
    return stamper == reinterpret_cast<std::uintptr_t>(::g_tls_audit_commit_readiness_evaluator);
}

[[nodiscard]] inline std::uint32_t last_proof_stamper_bound_v_read() noexcept {
    return g_last_proof_stamper_eval.load(std::memory_order_relaxed) != 0 ? 1u : 0u;
}

// Issue #2717: active stamp inside boundary + composite commit. The
// low-level stamp_type_linear_commit_proof above only stores the
// epoch — the proof struct itself is built on-the-fly by the query
// path. #2717 fills the proof from live state at the four stamping
// sites (boundary success, boundary reject, composite ok, composite
// reject) so Agents can hold a single TypeLinearCommitProof across
// densify / steal / remap and re-check defuse_or_epoch_stamp without
// re-joining N query surfaces. The struct is returned by value; the
// epoch stamp is stored to g_last_type_linear_commit_proof_stamp so
// the existing query:last-type-linear-commit-proof path stays
// additive. The new counter g_type_linear_commit_proof_stamped_total
// bumps once per call (additive — no regression on #2613 / #2697).
inline std::atomic<std::uint64_t> g_type_linear_commit_proof_stamped_total{0};
[[nodiscard]] inline std::uint64_t type_linear_commit_proof_stamped_total_v_read() noexcept {
    return g_type_linear_commit_proof_stamped_total.load(std::memory_order_relaxed);
}
inline void reset_type_linear_commit_proof_stamped_total_for_test() noexcept {
    g_type_linear_commit_proof_stamped_total.store(0, std::memory_order_relaxed);
}

// Issue #2758: last stamped root/goal counts (Agent drift detect without
// N-key join). Updated every build_type_linear_commit_proof_from_live.
inline std::atomic<std::uint64_t> g_last_proof_live_goal_count{0};
inline std::atomic<std::uint64_t> g_last_proof_linear_root_count{0};
// Issue #2842: last stamped goal fingerprint (content drift detect).
inline std::atomic<std::uint64_t> g_last_proof_goal_fingerprint{0};
// Optional dashboard: how often at least one count was non-zero.
inline std::atomic<std::uint64_t> g_type_linear_commit_proof_counts_filled_total{0};
// Issue #2842: stamp used CS occurrence_goals_size() (+ fingerprint) truth.
inline std::atomic<std::uint64_t> g_type_linear_commit_proof_goal_truth_stamped_total{0};
// Issue #2842: stamped fingerprint was non-zero (goals non-empty).
inline std::atomic<std::uint64_t> g_type_linear_commit_proof_goal_fingerprint_nonzero_total{0};
// Issue #2842: production stamp fell back to gauge (CS pointer unavailable).
inline std::atomic<std::uint64_t> g_type_linear_commit_proof_goal_truth_gauge_fallback_total{0};
// Issue #2938: outermost success is sole authority that freezes Occurrence
// truth into the long-lived persist side buffer. Counters bump only when
// maybe_persist_occurrence_snapshot actually writes entries (production /
// Full + non-empty goals). Soft / empty / reject → zero (AC2/AC3).
inline constexpr int kOccurrenceCommitSnapshotIssue = 2938;
inline std::atomic<std::uint64_t> g_occurrence_commit_snapshot_written_total{0};
inline std::atomic<std::uint64_t> g_occurrence_commit_snapshot_mid{0};
[[nodiscard]] inline std::uint64_t occurrence_commit_snapshot_written_total_v_read() noexcept {
    return g_occurrence_commit_snapshot_written_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_commit_snapshot_mid_v_read() noexcept {
    return g_occurrence_commit_snapshot_mid.load(std::memory_order_relaxed);
}
// Issue #3225: persist side-buffer seqlock. Production write advances
// seq odd→even around the copy; rehydrate that sees odd or mid-copy
// change treats as miss (empty goals, reject proof via existing
// empty-after-fence + invalidate_fast_path). Soft/quiet: unused.
// Reuses miss + empty-after-fence — no new counter / query key.
inline constexpr int kOccurrencePersistSeqIssue = 3225;
// Issue #3431: unstaged expected_fp==0 skips the #3170 fingerprint
// guard under Production (I1 residual of #3170/#3376).
inline constexpr int kOccurrenceUnstagedExpectedFpIssue = 3431;
// Issue #3512: residual of #3431 — expected_fp was never staged so
// production live goals always aborted. Stage after SOLVED infer/SDO;
// production empty-live clears the prior persist log.
inline constexpr int kOccurrenceExpectedFpStageIssue = 3512;
inline std::atomic<std::uint64_t> g_occurrence_persist_seq{0};
[[nodiscard]] inline std::uint64_t occurrence_persist_seq_v_read() noexcept {
    return g_occurrence_persist_seq.load(std::memory_order_relaxed);
}
inline void reset_occurrence_persist_seq_for_test() noexcept {
    g_occurrence_persist_seq.store(0, std::memory_order_relaxed);
}

// Issue #3556: production hard-reject expected_fp==0 unstaged persist
// (residual #G1 — typed-mutation x typed-system). Production/Full path:
// if last_proof_goal_fingerprint was never staged (atomic stays 0) the
// persist buffer cannot be frozen with an empty fingerprint -- Agent
// mutates, fingerprint fails to stage, persist would accept empty, next
// query:type reads pre-mutate empty snapshot. Hard reject: bump counter,
// clear persist buffer, stamp proof with would_allow_commit=false +
// force_reason=16, publish kTypeLinearProofOutcomeReject. Soft/Off path
// skips the precondition -- #3431/#3512 empty-live clear path remains
// for Soft / empty-live cases (separate counter family).
inline constexpr int kOccurrencePersistRejectExpectedFpZeroIssue = 3556;
inline std::atomic<std::uint64_t> g_occurrence_persist_reject_expected_fp_zero_total{0};
[[nodiscard]] inline std::uint64_t
occurrence_persist_reject_expected_fp_zero_total_v_read() noexcept {
    return g_occurrence_persist_reject_expected_fp_zero_total.load(std::memory_order_relaxed);
}
inline void reset_occurrence_persist_reject_expected_fp_zero_total_for_test() noexcept {
    g_occurrence_persist_reject_expected_fp_zero_total.store(0, std::memory_order_relaxed);
}
inline void bump_occurrence_persist_reject_expected_fp_zero_total() noexcept {
    g_occurrence_persist_reject_expected_fp_zero_total.fetch_add(1, std::memory_order_relaxed);
}
[[nodiscard]] inline bool occurrence_persist_seq_hard() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}
inline void occurrence_persist_seq_begin_write() noexcept {
    if (occurrence_persist_seq_hard())
        g_occurrence_persist_seq.fetch_add(1, std::memory_order_release);
}
inline void occurrence_persist_seq_end_write() noexcept {
    if (occurrence_persist_seq_hard())
        g_occurrence_persist_seq.fetch_add(1, std::memory_order_release);
}
inline void bump_occurrence_persist_seq_for_test() noexcept {
    g_occurrence_persist_seq.fetch_add(1, std::memory_order_release);
}

inline void note_occurrence_commit_snapshot_written(std::uint64_t mid,
                                                    std::uint64_t entries_written) noexcept {
    if (entries_written == 0)
        return;
    g_occurrence_commit_snapshot_written_total.fetch_add(1, std::memory_order_relaxed);
    if (mid != 0)
        g_occurrence_commit_snapshot_mid.store(mid, std::memory_order_relaxed);
}

// Issue #3170: occurrence goal fingerprint for outermost-success guard.
// FNV-1a hash of live occurrence goals (bounded by kProofGoalFingerprintMaxGoals,
// same cap as #2842 fingerprint). Returns 0 for empty / no goals. Quiet path
// (no type-checker / empty goals) returns 0. Used by aura_outermost_success_persist
// _occurrence C ABI to detect goals-drifted-between-snapshot-stage-and-freeze
// (mismatch -> treat as abort, clear buffer + bump counter).
[[nodiscard]] inline std::uint64_t occurrence_goal_fingerprint(void* tc_handle) noexcept {
    return aura_occurrence_goal_fingerprint_tc(tc_handle);
}

// Issue #3170: clear the long-lived occurrence persist buffer wrapper.
// Called on abort / nested / force-rollback paths and when the
// outermost-success fingerprint guard rejects the snapshot (mismatch ->
// treat as abort, I4 from 2026-08 type-system review -- 半解不得出厂).
// Quiet path (no type-checker / no buffer entries / Soft) -> 0.
// Production-only: counter only bumps under production_defaults_active().
[[nodiscard]] inline std::uint64_t clear_occurrence_persist_buffer(void* tc_handle) noexcept {
    if (!tc_handle)
        return 0;
    if (!aura::compiler::typed_audit::production_defaults_active())
        return 0;
    const auto dropped = aura_clear_occurrence_persist_snapshot_tc(tc_handle);
    if (dropped > 0) {
        aura::compiler::g_occurrence_persist_audit_atomic_wired.fetch_add(
            dropped, std::memory_order_relaxed);
    }
    return dropped;
}
inline void reset_occurrence_commit_snapshot_for_test() noexcept {
    g_occurrence_commit_snapshot_written_total.store(0, std::memory_order_relaxed);
    g_occurrence_commit_snapshot_mid.store(0, std::memory_order_relaxed);
}

// Issue #3004: persist + Full audit is the sole query:type authority
// moment. Production infer SOLVED is in-flight. Failure discards
// provisional live OccurrenceGoals (restore last durable persist).
inline constexpr int kOccurrencePersistAuditAtomicIssue = 3004;
inline std::atomic<std::uint64_t> g_occurrence_provisional_discard_total{0};
inline std::atomic<std::uint64_t> g_occurrence_provisional_discard_goals_total{0};
inline std::atomic<std::uint32_t> g_occurrence_persist_audit_atomic_wired{1};
[[nodiscard]] inline std::uint64_t occurrence_provisional_discard_total_v_read() noexcept {
    return g_occurrence_provisional_discard_total.load(std::memory_order_relaxed);
}
inline void note_occurrence_provisional_discard(std::uint64_t goals_dropped) noexcept {
    g_occurrence_provisional_discard_total.fetch_add(1, std::memory_order_relaxed);
    if (goals_dropped > 0)
        g_occurrence_provisional_discard_goals_total.fetch_add(goals_dropped,
                                                               std::memory_order_relaxed);
}

// Issue #3158: Occurrence abort restore-or-clear counters. Distinct from
// #3004 provisional discard (which fires on solve-failure mid-delta) —
// this fires on MutationBoundary abort (high-freq mutate fail) and
// truncates live occurrence_goals_ back to the boundary-entry baseline.
// Production path bumps restore_total + restore_goals_total (structural
// write); Soft path bumps observe_total only (no structural write).
inline std::atomic<std::uint64_t> g_occurrence_abort_restore_total{0};
inline std::atomic<std::uint64_t> g_occurrence_abort_restore_goals_total{0};
inline std::atomic<std::uint64_t> g_occurrence_abort_observe_total{0};
inline std::atomic<std::uint32_t> g_occurrence_abort_restore_wired{1};
[[nodiscard]] inline std::uint64_t occurrence_abort_restore_total_v_read() noexcept {
    return g_occurrence_abort_restore_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_abort_observe_total_v_read() noexcept {
    return g_occurrence_abort_observe_total.load(std::memory_order_relaxed);
}
inline void note_occurrence_abort_restore(std::uint64_t goals_dropped) noexcept {
    g_occurrence_abort_restore_total.fetch_add(1, std::memory_order_relaxed);
    if (goals_dropped > 0)
        g_occurrence_abort_restore_goals_total.fetch_add(goals_dropped, std::memory_order_relaxed);
}
inline void note_occurrence_abort_observe() noexcept {
    g_occurrence_abort_observe_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #3440: persist-reject under outermost && success must flip
// success so exit_mutation_boundary's existing !success abort_restore
// (dual topology + coercion rewind + #3158 occurrence restore) stays
// SSOT. TLS flag, not a new metric key / query schema. Production/Full
// only; Soft/Off note is a no-op (quiet SOLVED: one TLS load).
// Issue #3687: the persist helper also runs abort_restore_dual_topology
// in the same note_restore transaction as CoercionMap undo (before
// return / any observer). exit_mutation_boundary then no-ops dual-topology
// if the checkpoint is already restored. No second restore helper / no
// new query key.
inline constexpr int kOutermostPersistRejectRestoreIssue = 3440;
inline thread_local bool g_tls_outermost_persist_reject_needs_restore = false;
inline void note_outermost_persist_reject_needs_restore() noexcept {
    if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
        g_tls_outermost_persist_reject_needs_restore = true;
}
[[nodiscard]] inline bool consume_outermost_persist_reject_needs_restore() noexcept {
    const bool v = g_tls_outermost_persist_reject_needs_restore;
    g_tls_outermost_persist_reject_needs_restore = false;
    return v;
}
inline void reset_outermost_persist_reject_needs_restore_for_test() noexcept {
    g_tls_outermost_persist_reject_needs_restore = false;
}

// Issue #3545: persist-reject undo of apply_coercion_map identity /
// Dynamic elision (mark_eliminated + ast-elided counters + tracker).
// Production/Full; Soft/Off discards the journal (zero extra beyond take).
// No new query key / no new counter (reuses dead_coercion_decision_invalidate).
inline constexpr int kCoercionMapPersistRejectUndoIssue = 3545;
// Issue #3547: dirty-cone DeadCoercion re-verify (stamper_bound + type_id).
// current_narrow_evidence lives next to the deopt-meta ring
// (dce_elided_deopt_meta.h) — this header stays ring-free.
inline constexpr int kDeadCoercionDecisionReverifyIssue = 3547;
extern "C" std::uint32_t aura_tls_workspace_type_id(std::uint32_t node) noexcept;
extern "C" void aura_outermost_success_persist_occurrence(void* ev_ptr,
                                                          std::uint64_t mutation_id) noexcept;
extern "C" void aura_undo_apply_coercion_map_recent(void* ev_ptr, std::uint64_t mid) noexcept;
inline void undo_apply_coercion_map_recent(void* ev_ptr, std::uint64_t mid) noexcept {
    aura_undo_apply_coercion_map_recent(ev_ptr, mid);
}

// Issue #3517: Full/hard-gate force-rollback entered via success-path
// exit_mutation_boundary (persist already granted query:type). Drop
// grant and flip Guard success after exit so the dtor `!success` tail
// runs. Soft/Off: note is a no-op (quiet SOLVED: one TLS load).
inline constexpr int kAuditRollbackDropsGrantIssue = 3517;
inline thread_local bool g_tls_outermost_audit_rollback_needs_fail = false;
inline void note_outermost_audit_rollback_needs_fail() noexcept {
    if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
        g_tls_outermost_audit_rollback_needs_fail = true;
}
[[nodiscard]] inline bool consume_outermost_audit_rollback_needs_fail() noexcept {
    const bool v = g_tls_outermost_audit_rollback_needs_fail;
    g_tls_outermost_audit_rollback_needs_fail = false;
    return v;
}
inline void reset_outermost_audit_rollback_needs_fail_for_test() noexcept {
    g_tls_outermost_audit_rollback_needs_fail = false;
}

inline void reset_occurrence_provisional_discard_for_test() noexcept {
    g_occurrence_provisional_discard_total.store(0, std::memory_order_relaxed);
    g_occurrence_provisional_discard_goals_total.store(0, std::memory_order_relaxed);
}

// Issue #3082: mid/nested MutationBoundary occurrence is provisional.
// Nested success never writes the durable persist log; query:type stays
// in-flight until outermost persist force-grants. Additive wired flag
// only — no new incrementing counters (#3081 no-metrics shape).
inline constexpr int kNestedOccurrenceProvisionalIssue = 3082;
inline std::atomic<std::uint32_t> g_nested_occurrence_provisional_wired{1};

// Issue #2995: last OccurrenceCommitHealth snapshot + ensure counters.
// Soft + empty / no faces: evaluate is pure loads (these stay at reset).
// ensure_* only fetch_adds when production needs_recover.
inline constexpr int kOccurrenceCommitHealthIssue = 2995;
inline std::atomic<std::uint32_t> g_occurrence_commit_health_faces{0};
inline std::atomic<std::uint64_t> g_occurrence_commit_health_goals_live{0};
inline std::atomic<std::uint64_t> g_occurrence_commit_health_persist_size{0};
inline std::atomic<std::uint8_t> g_occurrence_commit_health_needs_recover{0};
inline std::atomic<std::uint8_t> g_occurrence_commit_health_recovered_ok{0};
inline std::atomic<std::uint8_t> g_occurrence_commit_health_fingerprint_ok{1};
inline std::atomic<std::uint32_t> g_occurrence_commit_health_wired{1};
inline std::atomic<std::uint64_t> g_occurrence_commit_health_ensure_total{0};
inline std::atomic<std::uint64_t> g_occurrence_commit_health_recover_ok_total{0};
inline std::atomic<std::uint64_t> g_occurrence_commit_health_recover_fail_total{0};
[[nodiscard]] inline std::uint8_t occurrence_commit_health_recovered_ok_v_read() noexcept {
    return g_occurrence_commit_health_recovered_ok.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_commit_health_ensure_total_v_read() noexcept {
    return g_occurrence_commit_health_ensure_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_commit_health_recover_ok_total_v_read() noexcept {
    return g_occurrence_commit_health_recover_ok_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_commit_health_recover_fail_total_v_read() noexcept {
    return g_occurrence_commit_health_recover_fail_total.load(std::memory_order_relaxed);
}
inline void publish_occurrence_commit_health(std::uint32_t faces, std::uint64_t goals_live,
                                             std::uint64_t persist_size, bool needs_recover,
                                             bool recovered_ok, bool fingerprint_ok) noexcept {
    g_occurrence_commit_health_faces.store(faces, std::memory_order_relaxed);
    g_occurrence_commit_health_goals_live.store(goals_live, std::memory_order_relaxed);
    g_occurrence_commit_health_persist_size.store(persist_size, std::memory_order_relaxed);
    g_occurrence_commit_health_needs_recover.store(needs_recover ? 1 : 0,
                                                   std::memory_order_relaxed);
    g_occurrence_commit_health_recovered_ok.store(recovered_ok ? 1 : 0, std::memory_order_relaxed);
    g_occurrence_commit_health_fingerprint_ok.store(fingerprint_ok ? 1 : 0,
                                                    std::memory_order_relaxed);
}
inline void reset_occurrence_commit_health_for_test() noexcept {
    g_occurrence_commit_health_faces.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_goals_live.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_persist_size.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_needs_recover.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_recovered_ok.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_fingerprint_ok.store(1, std::memory_order_relaxed);
    g_occurrence_commit_health_ensure_total.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_recover_ok_total.store(0, std::memory_order_relaxed);
    g_occurrence_commit_health_recover_fail_total.store(0, std::memory_order_relaxed);
}
// Process gauge published by stamp sites / query when CS goals known.
// Quiet default 0 (no CS / empty goals). Gauge is fallback-only under
// production when CS is unavailable (#2842) — prefer CS size at stamp.
inline std::atomic<std::uint64_t> g_proof_live_goal_count_gauge{0};
inline constexpr std::uint64_t kProofLiveGoalCountHintAuto =
    static_cast<std::uint64_t>(~std::uint64_t{0});
// Sentinel: stamp site could not freeze CS truth (use gauge + note miss).
inline constexpr std::uint64_t kProofGoalTruthFromGauge =
    static_cast<std::uint64_t>(~std::uint64_t{0}) - 1;

// Issue #2854: same-transaction order — proof stamping is gated on the
// rebind + scan outcome so a success proof can never outlive a failed
// rebind on the same exit (#2854 AC2). Two new cumulative counters:
//   - g_type_linear_proof_stamped_after_rebind_total bumps when the
//     proof was stamped AFTER a successful rebind + scan (linear_root_count
//     reflects the post-remap collect). Quiet empty path stays zero-cost
//     (AC4 #2723 — no rebind attempted, no counter bump).
//   - g_type_linear_proof_reject_after_rebind_fail_total bumps when the
//     rebind OR scan failed AND production / Full audit route forced a
//     reject proof (would_allow_commit=false, linear_ok=false). Soft
//     mismatch path under non-prod does NOT bump this counter (Soft
//     observe is per #2673 contract — separate counter lives in the
//     densify scan path). No success proof may outlive a failed rebind.
inline std::atomic<std::uint64_t> g_type_linear_proof_stamped_after_rebind_total{0};
inline std::atomic<std::uint64_t> g_type_linear_proof_reject_after_rebind_fail_total{0};
// Last-stamp outcome sentinel for Agent drift detect (mirrors
// g_last_proof_linear_root_count). 0=Quiet (no rebind attempted),
// 1=Stamped (rebind+scan ok), 2=Reject (rebind fail OR scan mismatch
// under prod). Pairs with type_linear_commit_proof_stamped_total to
// distinguish pre-#2854 success stamps from post-#2854 ordered stamps.
inline std::atomic<std::uint8_t> g_last_type_linear_proof_outcome{0}; // 0/1/2 per above
inline constexpr int kTypeLinearProofSameTransactionOrderIssue = 2854;

[[nodiscard]] inline std::uint64_t type_linear_proof_stamped_after_rebind_total_v_read() noexcept {
    return g_type_linear_proof_stamped_after_rebind_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
type_linear_proof_reject_after_rebind_fail_total_v_read() noexcept {
    return g_type_linear_proof_reject_after_rebind_fail_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint8_t last_type_linear_proof_outcome_v_read() noexcept {
    return g_last_type_linear_proof_outcome.load(std::memory_order_relaxed);
}
inline void clear_type_linear_proof_outcome_for_test() noexcept {
    g_last_type_linear_proof_outcome.store(0, std::memory_order_relaxed);
}
inline void reset_type_linear_proof_same_transaction_counters_for_test() noexcept {
    g_type_linear_proof_stamped_after_rebind_total.store(0, std::memory_order_relaxed);
    g_type_linear_proof_reject_after_rebind_fail_total.store(0, std::memory_order_relaxed);
    g_last_type_linear_proof_outcome.store(0, std::memory_order_relaxed);
}
inline constexpr uint8_t kTypeLinearProofOutcomeQuiet = 0;
inline constexpr uint8_t kTypeLinearProofOutcomeStamped = 1;
inline constexpr uint8_t kTypeLinearProofOutcomeReject = 2;

// Issue #4650: one-shot veto. Set by
// build_type_linear_commit_proof_from_live_with_outcome when the
// remount-last-zero strip latch refused the green publish. The caller reacts
// to the refused proof by publishing a process-global Reject; that Reject is
// background-hygiene residue and must not refuse every later depth==0 warm
// eval in the same batch process (#3510). The next outcome publish on this
// thread consumes the veto and keeps the outcome Quiet - the live
// commit_readiness deny (force_reason 17) carries the denial.
inline thread_local std::uint8_t g_tls_remount_latched_green_veto{0};

inline void publish_type_linear_proof_outcome(uint8_t outcome) noexcept {
    if (g_tls_remount_latched_green_veto != 0) {
        g_tls_remount_latched_green_veto = 0;
        outcome = kTypeLinearProofOutcomeQuiet;
    }
    g_last_type_linear_proof_outcome.store(outcome, std::memory_order_relaxed);
}

// Issue #4650: drop the type-linear green face WITHOUT publishing a
// process-global Reject. A Reject is negative authority for the #3510
// depth==0 gate: it would refuse every later warm eval in the same batch
// process. Advances the invalidate gen so the drop sticks for IR/JIT entry
// (#3379 gen arm) and Move/Drop elision, clears the stamped epoch and quiets
// the outcome. Used by the #3308 join LCP-deny return: a type-linear green
// face written earlier in the same function must not survive the deny.
inline void drop_type_linear_green_face_quiet() noexcept {
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
    g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeQuiet, std::memory_order_relaxed);
}

// Issue #4647: the last stamped proof face as ONE snapshot.
// The observe-only evolution-audit-decision fold (#3114) publishes this
// instead of re-running the live commit mutator (commit_readiness /
// commit_readiness_live_policy): that path remirrors residual CastOps
// into the type-union-IR cone (#3347), can latch the #3031 pending
// full-solve face and drives the occurrence hard-face full-solve recover
// (ConstraintSystem::solve + truncation clear + face consume) - a mutate
// behind an "observe-only=1" facade. The commit already stamped the
// proof face (publish_last_proof_face + the #4534 scalar stamps), so an
// observe-only fold only READS it. Pure loads: no remirror, no full
// solve, no face consume, no counter bump.
struct LastProofFace {
    bool would_allow_commit = false;
    std::int64_t force_reason_code = 0;
    // 0 = Quiet (no proof stamped / hygiene strip), 1 = Stamped,
    // 2 = Reject (abort / force-rollback cleared the green face).
    std::uint8_t outcome = kTypeLinearProofOutcomeQuiet;
};

// Issue #4647: read-only snapshot of the stamped proof face.
[[nodiscard]] inline LastProofFace last_proof_face_v_read() noexcept {
    LastProofFace f;
    // publish_last_proof_face stores the face with release ordering.
    f.would_allow_commit = g_last_proof_would_allow_commit.load(std::memory_order_acquire) != 0;
    f.force_reason_code = last_proof_force_reason_code_v_read();
    f.outcome = last_type_linear_proof_outcome_v_read();
    // A Reject outcome never carries a green face: the abort /
    // force-rollback path cleared it before stamping the reject. Keep the
    // deny explicit so a stale green can never leak out of the fold.
    if (f.outcome == kTypeLinearProofOutcomeReject)
        f.would_allow_commit = false;
    // The explicit-outcome proof builder defaults its force reason to the
    // (uint32)-1 sentinel ("no explicit reason recorded"). Normalize it
    // to 0 so the fold never publishes a 4-billion reason code.
    if (f.force_reason_code < 0 || f.force_reason_code > ::aura::scale::kBits64)
        f.force_reason_code = 0;
    return f;
}

// Issue #2981: same-transaction TypeLinearCommitProof bind. Production/Full
// + #2704 hard face + empty CS goals → proof must not be green (prefer
// CS occurrence_goals_size / fingerprint over gauge). Soft: observe only.
// occurrence_empty_after_fence_total_v_read is forward-declared above.
inline std::atomic<std::uint64_t> g_type_linear_proof_reject_empty_after_fence_total{0};
inline constexpr int kTypeLinearProofEmptyAfterFenceIssue = 2981;

[[nodiscard]] inline bool
occurrence_empty_after_fence_blocks_proof(std::uint64_t live_goal_count) noexcept {
    if (live_goal_count != 0)
        return false; // AC3: CS truth non-empty → fingerprint path
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return false; // AC2: Soft observe only
    return occurrence_empty_after_fence_total_v_read() > 0;
}

[[nodiscard]] inline std::uint64_t
type_linear_proof_reject_empty_after_fence_total_v_read() noexcept {
    return g_type_linear_proof_reject_empty_after_fence_total.load(std::memory_order_relaxed);
}

inline void reset_type_linear_proof_reject_empty_after_fence_for_test() noexcept {
    g_type_linear_proof_reject_empty_after_fence_total.store(0, std::memory_order_relaxed);
}
// kTypeLinearProofOutcomeReject = 2 now declared above (next to the
// sibling outcome constants) — use-before-declaration in
// ir_typed_entry_commit_readiness_ok was tripping -Werror on any TU
// that included this header via cpp26_contract_stats.h.

[[nodiscard]] inline std::uint8_t last_proof_would_allow_commit_v_read() noexcept {
    return g_last_proof_would_allow_commit.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint8_t last_proof_linear_ok_v_read() noexcept {
    return g_last_proof_linear_ok.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_ir_fastpath_skip_total_v_read() noexcept {
    return g_linear_ir_fastpath_skip_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_ir_fastpath_skip_blocked_total_v_read() noexcept {
    return g_linear_ir_fastpath_skip_blocked_total.load(std::memory_order_relaxed);
}

inline void reset_linear_ir_fastpath_counters_for_test() noexcept {
    g_linear_ir_fastpath_skip_total.store(0, std::memory_order_relaxed);
    g_linear_ir_fastpath_skip_blocked_total.store(0, std::memory_order_relaxed);
    g_linear_ir_fastpath_boundary_depth_override = -1;
}

// Issue #2964: unified Linear fast-path eligibility (symmetric to #2899 IR
// Move/Drop elision). Pure preferred — no counter side effects.
//   linear_fast_path_ok =
//     proof.fresh && would_allow && linear_ok
//     && boundary_depth==0 && !escape_gate && !densify_pending
// Any arm false → IR must not elide; outermost MutationBoundary success
// under production/Full must force dirty-root linear revalidate (AC2).
inline constexpr int kLinearFastPathUnifiedIssue = 2964;
inline std::atomic<std::uint64_t> g_linear_fast_path_force_revalidate_total{0};
inline std::atomic<std::uint64_t> g_linear_fast_path_force_revalidate_observe_total{0};
inline std::atomic<std::uint32_t> g_linear_fast_path_unified_wired{1};

[[nodiscard]] inline std::uint64_t linear_fast_path_force_revalidate_total_v_read() noexcept {
    return g_linear_fast_path_force_revalidate_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
linear_fast_path_force_revalidate_observe_total_v_read() noexcept {
    return g_linear_fast_path_force_revalidate_observe_total.load(std::memory_order_relaxed);
}
inline void reset_linear_fast_path_force_revalidate_for_test() noexcept {
    g_linear_fast_path_force_revalidate_total.store(0, std::memory_order_relaxed);
    g_linear_fast_path_force_revalidate_observe_total.store(0, std::memory_order_relaxed);
}

// Issue #3006: residual of #2964 — Production/Full exit with !ok must
// run dirty-root linear revalidate (enforce_linear_boundary_consistency),
// not just EnvFrame sweep. Late re-eval after Phase 1 catches
// escape / densify / depth flips after the initial check. Soft observe.
inline constexpr int kLinearFastPathDirtyRevalidateIssue = 3006;
inline std::atomic<std::uint64_t> g_linear_fast_path_dirty_revalidate_total{0};
inline std::atomic<std::uint64_t> g_linear_fast_path_late_reeval_total{0};
inline std::atomic<std::uint64_t> g_linear_fast_path_elide_blocked_production_total{0};
inline std::atomic<std::uint32_t> g_linear_fast_path_dirty_revalidate_wired{1};

[[nodiscard]] inline std::uint64_t linear_fast_path_dirty_revalidate_total_v_read() noexcept {
    return g_linear_fast_path_dirty_revalidate_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_fast_path_late_reeval_total_v_read() noexcept {
    return g_linear_fast_path_late_reeval_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
linear_fast_path_elide_blocked_production_total_v_read() noexcept {
    return g_linear_fast_path_elide_blocked_production_total.load(std::memory_order_relaxed);
}
inline void reset_linear_fast_path_dirty_revalidate_for_test() noexcept {
    g_linear_fast_path_dirty_revalidate_total.store(0, std::memory_order_relaxed);
    g_linear_fast_path_late_reeval_total.store(0, std::memory_order_relaxed);
    g_linear_fast_path_elide_blocked_production_total.store(0, std::memory_order_relaxed);
}

// Issue #3238: densify_pending / escape / depth!=0 while a mutation is
// live must force !linear_fast_path_ok (reuse invalidate_gen — same
// face as #3227/#3171) and dirty-root revalidate immediately, not wait
// for Guard exit (#3006). Soft observe. Quiet: depth==0 and process
// held==0 → one TLS depth load (override) or depth + held, no extra.
inline constexpr int kLinearFastPathLiveMutationDensifyIssue = 3238;
[[nodiscard]] inline bool linear_fast_path_live_mutation_active() noexcept {
    if (g_linear_ir_fastpath_boundary_depth_override >= 0)
        return g_linear_ir_fastpath_boundary_depth_override > 0;
    if (aura_evaluator_mutation_boundary_depth() > 0)
        return true;
    return aura_process_mutation_boundary_held_count() > 0;
}

// Production densify-entry / steal-densify under live mutation: drop the
// fast-path face AND immediately dirty-root revalidate (reuse existing
// enforce path). Soft: observe if live. Quiet (!live): false, no invalidate.
// Issue #3361: optional Evaluator* (opaque void* ABI — this header must
// not name the module type). Non-null `ev` runs
// Evaluator::enforce_linear_boundary_consistency immediately instead of
// relying on the caller — closes the I6 residual where a mid-boundary IR
// Move could elide on a previously green proof before the Guard-exit
// revalidate (#3006 deferral). Callers that already revalidate after the
// helper can be simplified to just `…(this)`; tests / observe paths can
// pass nullptr to keep the counter-only behavior.
[[nodiscard]] inline bool note_densify_entry_under_live_mutation(void* ev = nullptr) noexcept {
    if (!linear_fast_path_live_mutation_active())
        return false;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard) {
        g_linear_fast_path_force_revalidate_observe_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #4252: forward the evaluator so the owner's Occurrence persist
    // buffer is dropped with the face (TLS commit TC may be null / a peer).
    (void)invalidate_fast_path_before_steal_densify_restamp(ev);
    g_linear_fast_path_dirty_revalidate_total.fetch_add(1, std::memory_order_relaxed);
    if (ev != nullptr) {
        // Opaque Evaluator* (void* ABI) — this header must not name the
        // module type (GMF vs purview conflict). Strong def in
        // evaluator_mutation_boundary.cpp; weak no-op stub in fiber.cpp.
        aura_evaluator_enforce_linear_on_densify(ev);
    }
    return true;
}

// Issue #3295: dirty-only OwnershipEnv re-sim in infer_flat_partial can
// miss cross-function / closure-captured linear flows after a structural
// mutate (callee locals / closure captures outside the dirty set).
// Production/Full forces the full ownership walk when the escape gate or
// densify-pending is present; Soft observes only. Quiet: no escape and no
// densify-pending → one escape-gate load + one densify load, no bump.
inline constexpr int kLinearForceFullValidateIssue = 3295;
inline std::atomic<std::uint64_t> g_linear_force_full_validate_total{0};
inline std::atomic<std::uint64_t> g_linear_force_full_validate_observe_total{0};
inline std::atomic<std::uint32_t> g_linear_force_full_validate_wired{1};

[[nodiscard]] inline std::uint64_t linear_force_full_validate_total_v_read() noexcept {
    return g_linear_force_full_validate_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_force_full_validate_observe_total_v_read() noexcept {
    return g_linear_force_full_validate_observe_total.load(std::memory_order_relaxed);
}
inline void reset_linear_force_full_validate_for_test() noexcept {
    g_linear_force_full_validate_total.store(0, std::memory_order_relaxed);
    g_linear_force_full_validate_observe_total.store(0, std::memory_order_relaxed);
}

// Purpose: decide whether the dirty-only re-sim must be followed by the
// full ownership walk (validate_ownership_full) in infer_flat_partial.
// Pre: none (relaxed loads only)
// Post: true (hard) → caller must run the full walk; false with observe
//       bump under Soft; false quiet (no escape / densify-pending).
[[nodiscard]] inline bool linear_force_full_validate_needed() noexcept {
    const bool escape_or_densify =
        aura_escape_move_gate_active() != 0 ||
        g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.load(
            std::memory_order_relaxed) > 0;
    if (!escape_or_densify)
        return false; // quiet: no escape, no densify-pending → zero extra
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard) {
        g_linear_force_full_validate_total.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    g_linear_force_full_validate_observe_total.fetch_add(1, std::memory_order_relaxed);
    return false; // Soft observe only
}

// Purpose: single pure eligibility for Linear IR fast-path + boundary revalidate
// Pre: none (relaxed loads only)
// Post: true iff proof fresh, linear_ok, outermost, no escape, no densify-pending
// Safety Class: P1 (perf gate; false → full check / force revalidate)
// Issue: #2964 / #2899
// AI-Native Rationale: one predicate Agents can mirror for elision vs revalidate
[[nodiscard]] inline bool linear_fast_path_ok() noexcept {
    // proof.fresh — no stamp → not eligible (quiet full check)
    if (g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed) == 0)
        return false;
    // Reject outcome never eligible
    if (g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) ==
        /*Reject*/ 2)
        return false;
    // proof.linear_ok && would_allow_commit
    // Issue #3346 AC3: acquire pairs with publish_last_proof_face release so
    // last_proof_* gauges + Occurrence live table are consistent before any
    // IR/JIT Move/Drop elision consult. Quiet (face 0): one acquire load.
    if (g_last_proof_would_allow_commit.load(std::memory_order_acquire) == 0 ||
        g_last_proof_linear_ok.load(std::memory_order_acquire) == 0)
        return false;
    // mid MutationBoundary arm (#2964 AC3) — boundary_depth > 0 disables.
    // Issue #3558: OR semantics — either signal alone blocks elision.
    // Bug: max-style `override >= 0 ? override : depth` picked up override=0
    // mid-boundary flip and returned false (allowing elision) while actual
    // `aura_evaluator_mutation_boundary_depth()` was > 0. Soft/Off quiet
    // path: one branch each (override + depth), zero extra work when both
    // signals quiet.
    {
        if (g_linear_ir_fastpath_boundary_depth_override > 0)
            return false;
        if (aura_evaluator_mutation_boundary_depth() > 0)
            return false;
    }
    // escape gate arm (#2964 AC3 / #2263)
    if (aura_escape_move_gate_active() != 0)
        return false;
    // densify-pending arm (#2964 AC3 / densify Phase-5 scan inject)
    if (g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.load(
            std::memory_order_relaxed) > 0)
        return false;
    // Issue #3032 / #3063 / #3171: invalidate gen (steal/densify miss *or*
    // success restamp) must match last green bind. Acquire pairs with
    // release fetch_add so an in-flight IR Move cannot elide after gen
    // advances. #3171 closes remaining densify-success / restamp sites.
    // Issue #3346 AC3: acquire on green_bind_gen as well so a post-stamp
    // IR consult cannot observe last_proof_* behind the bind.
    if (g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) !=
        g_rehydrate_miss_green_bind_gen.load(std::memory_order_acquire))
        return false;
    // Issue #3416: last-proof last-writer — eval A cannot elide on eval B's
    // green bind. Soft: last_proof_bound_to_current_eval early-returns.
    if (!last_proof_bound_to_current_eval())
        return false;
    return true;
}

// Boundary exit action when !linear_fast_path_ok (AC2).
// Quiet when ok; SoftObserve under Soft; ForceRevalidate under production/Full.
enum class LinearFastPathExitAction : std::uint8_t {
    Quiet = 0,
    SoftObserve = 1,
    ForceRevalidate = 2,
};

// Purpose: decide post-mutate revalidate for outermost MutationBoundary success
// Pre: prefer call when depth already 0 (after exit_mutation_boundary pop)
// Post: Quiet → no extra work; SoftObserve → observe counter only;
//       ForceRevalidate → caller must revalidate dirty linear roots
// Safety Class: P0 under ForceRevalidate (no silent skip of revalidate)
// Issue: #2964
// AI-Native Rationale: inverse of IR elision — stale proof forces revalidate
[[nodiscard]] inline LinearFastPathExitAction linear_fast_path_boundary_exit_action() noexcept {
    if (linear_fast_path_ok())
        return LinearFastPathExitAction::Quiet; // AC4 zero extra revalidate
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard)
        return LinearFastPathExitAction::ForceRevalidate;
    return LinearFastPathExitAction::SoftObserve;
}

// Purpose: IR Move/Drop may skip redundant provenance re-sim when proof fresh
// Pre: none (pure relaxed loads + counter bumps)
// Post: true → caller may skip enforce provenance; counter bumped
// Safety Class: P1 (performance; never weakens #2108/#2563 — escape/depth/reject block)
// Issue: #2899 / #2964
// AI-Native Rationale: high-frequency mutate loops skip audit when proof says linear_ok
[[nodiscard]] inline bool linear_ir_fastpath_try_skip() noexcept {
    // AC3 / zero cost: no recent proof stamp → full check, no counter noise.
    if (g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed) == 0)
        return false;
    // Issue #2964: single predicate drives elision (preserve #2899 counters).
    if (!linear_fast_path_ok()) {
        g_linear_ir_fastpath_skip_blocked_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3006: Production / Full never elides under a false predicate.
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        return false;
    }
    // Issue #3238: re-sample densify_pending + depth after ok so a
    // concurrent densify entry cannot elide on a stale true. Quiet skip:
    // two extra loads (depth + pending). Escape stays in linear_fast_path_ok
    // (mutex). Same blocked counters as #3006 — no new query key.
    // Issue #3558: OR semantics — either override or actual depth alone
    // blocks. Mid-boundary override=0 + actual depth>0 must not elide.
    {
        const auto pending =
            g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.load(
                std::memory_order_relaxed);
        if (g_linear_ir_fastpath_boundary_depth_override > 0 ||
            aura_evaluator_mutation_boundary_depth() > 0 || pending > 0) {
            g_linear_ir_fastpath_skip_blocked_total.fetch_add(1, std::memory_order_relaxed);
            if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
                g_linear_fast_path_elide_blocked_production_total.fetch_add(
                    1, std::memory_order_relaxed);
            return false;
        }
    }
    // Issue #3099: residual close — re-sample invalidate_gen after ok
    // returns true. linear_fast_path_ok() already checks gen (acquire pairs
    // with invalidate_fast_path_before_steal_densify_restamp release
    // fetch_add). The re-sample closes the window where a concurrent
    // densify/steal restamp on another fiber advances gen between the ok
    // check and the actual elision — half-green linear state under
    // high-frequency mutate + fiber steal. Acquire pairs with the release
    // fetch_add. Quiet path → one extra acquire load (zero extra work).
    // Mismatch → blocked + production counter (reuse existing surfaces).
    if (g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) !=
        g_rehydrate_miss_green_bind_gen.load(std::memory_order_relaxed)) {
        g_linear_ir_fastpath_skip_blocked_total.fetch_add(1, std::memory_order_relaxed);
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        return false;
    }
    // Issue #3416: re-sample stamper after ok so eval A cannot elide on
    // eval B's post-steal green bind. Soft: helper early-returns true.
    if (!last_proof_bound_to_current_eval()) {
        g_linear_ir_fastpath_skip_blocked_total.fetch_add(1, std::memory_order_relaxed);
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        return false;
    }
    g_linear_ir_fastpath_skip_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Issue #3359: Production/Full refuse identity / Move/Drop / IR-entry
// elision while abort-authority or mid-abort is outstanding (or the
// #3225 persist seqlock is odd). Defined after mid-abort helpers.
// Soft: false (observe-only, no extra bump).
[[nodiscard]] inline bool abort_or_mid_abort_blocks_elision() noexcept;
[[nodiscard]] inline bool pending_full_solve_residual_face_hit() noexcept;
inline constexpr int kCastopAbortElisionInterleaveIssue = 3359;

// Issue #3130: single pure predicate for IR/JIT Move/Drop elision —
// closes the half-green residual by also consulting the live
// commit_readiness face. Wraps the existing linear_ir_fastpath_try_skip
// (preserves its counter semantics for the linear face check + rehydrate
// gen re-sample) and adds the readiness gate + production-only counter
// bump on would_allow_commit=false. Soft: zero extra counter noise
// (relaxed load only, no bump). Production/Full: never ship Move/Drop
// under would_allow_commit=false. Call site replaces
// `linear_ir_fastpath_try_skip()` (or wraps it) per issue #3130 AC1.
// AI-Native Rationale: Agents must treat "commit_readiness=false =>
// no linear elision" as an absolute invariant; the prior half-green
// window broke the self-evo closed loop under concurrent densify/steal.
[[nodiscard]] inline bool linear_move_drop_elision_ok() noexcept {
    // Issue #3359: re-sample mid-abort outstanding / abort-authority
    // in_flight / persist seqlock before any elision grant.
    if (abort_or_mid_abort_blocks_elision()) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!linear_ir_fastpath_try_skip()) {
        return false;
    }
    // Issue #3130: residual close — also consult the live
    // commit_readiness face. Under production/Full + !would_allow_commit,
    // never elide Move/Drop. Soft: zero extra counter noise.
    const auto cr = commit_readiness(commit_readiness_live_policy());
    if (!cr.would_allow_commit) {
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full) {
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
        }
        return false;
    }
    return true;
}

// Issue #3224: production IR/JIT entry under active mutation must refuse
// when commit_readiness.would_allow_commit is false (Borrow/MutBorrow/
// CastOp/Apply half-green after Move/Drop-only #3130/#3186). Soft/Off:
// true with no extra loads beyond production_defaults_active. Quiet
// (depth==0): one depth load, no commit_readiness. Reuses
// g_linear_fast_path_elide_blocked_production_total — no new counter.
inline constexpr int kIrTypedEntryCommitReadinessIssue = 3224;
// Issue #3419: every JIT-emitted function (anonymous included) must
// call aura_jit_ir_typed_entry_commit_readiness_ok under production/Full.
inline constexpr int kJitTypedEntryEveryFunctionIssue = 3419;
// Issue #3414: residual of #3379 — Production/Full + no live commit TC
// must not treat default solve_status=0 as authority. depth==0 IR/JIT
// refuses Quiet / unbound last-proof (not only Reject). Soft/Off
// unchanged. Reuses g_linear_fast_path_elide_blocked_production_total.
inline constexpr int kNoTlsLivePolicyDefaultSolvedIssue = 3414;
// Issue #3416: last-proof last-writer across steal × dual-Evaluator.
// Stamp carries TLS eval identity; IR/JIT refuse unless stamper == TLS.
// Issue #3510: residual of #3439 — depth==0 still computed first (chaos
// warm eval), but Production/Full refuse negative authority (Reject /
// published would_allow==0 with stamp / pending-full-solve residual).
// Quiet (no stamp, not Reject, no pending face) still returns true.
// Issue #3568: real Quiet (override unset) allows leftover Reject /
// stamp+would_allow==0 / leftover pending without a still-green last-proof
// so engine:metrics / hash-ref cannot be poisoned by leftover faces.
// Issue #3579: pending_full_solve residual consume scope — leftover
// pending without a still-green last-proof is not a depth==0 barrier;
// probe (override==0) and depth>0 consume it.
// Issue #3610: path split — a live commit TC bound on the thread consumes
// the pending face (ir_typed_entry_real_quiet_allows).
// Issue #3983: no-TLS real Quiet also refuses when pending residual rides
// a still-green last-proof (between local SOLVED-with-dirty and #3190
// persist drain). Persist remains the green-stamp authority.
inline constexpr int kDepthZeroTypedEntryNegativeAuthorityIssue = 3510;
inline constexpr int kQuietTypedEntryWarmEvalIssue = 3568;
inline constexpr int kPendingFullSolveTypedEntryConsumeIssue = 3579;
// Issue #3610: residual of #3579 — path split inside real Quiet. A live
// commit TC bound on the thread (g_tls_audit_commit_readiness_evaluator)
// still owns the live CS: a latched pending_full_solve_residual face
// refuses depth==0 IR/JIT entry for that face (SOLVED-with-dirty #2994
// before the #3190 drain + green stamp). Leftover pending without a
// still-green last-proof keeps the #3568 allow. Reuses
// g_linear_fast_path_elide_blocked_production_total.
inline constexpr int kRealQuietLiveTcTypedEntryIssue = 3610;
// Issue #3983: residual of #3579/#3610 — real Quiet with no TLS commit
// TC still refuses when pending_full_solve residual rides a still-green
// last-proof. Leftover pending without green stamp / leftover Reject
// stay the #3568 engine:metrics allow. Reuses
// g_linear_fast_path_elide_blocked_production_total — no new counter /
// query key.
inline constexpr int kQuietPendingGreenRideIssue = 3983;
// Issue #3610: real-Quiet (override<0, depth==0) face split — metrics vs
// live commit TC. No TLS commit TC + leftover pending without a still-
// green last-proof → allow (#3568/#3579 leftover-face contract). Live
// commit TC bound on this thread → the eval still owns the live CS: a
// latched pending_full_solve_residual face refuses IR/JIT entry.
// Issue #3983: no-TLS + pending + last-proof still green → refuse
// (riding the previous stamp). Reuses
// g_linear_fast_path_elide_blocked_production_total — no new counter /
// query key. Single helper so the IR interpreter and the JIT prologue
// cannot drift.
[[nodiscard]] inline bool ir_typed_entry_last_proof_still_green() noexcept {
    if (g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed) == 0)
        return false;
    if (g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) ==
        kTypeLinearProofOutcomeReject)
        return false;
    return g_last_proof_would_allow_commit.load(std::memory_order_relaxed) != 0 &&
           g_last_proof_linear_ok.load(std::memory_order_relaxed) != 0;
}

[[nodiscard]] inline bool ir_typed_entry_real_quiet_allows() noexcept {
    if (::g_tls_audit_commit_readiness_evaluator == nullptr) {
        // Issue #3983: riding a previous green stamp with a latched
        // pending residual is not leftover-face poison (#3568).
        if (pending_full_solve_residual_face_hit() && ir_typed_entry_last_proof_still_green()) {
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    if (pending_full_solve_residual_face_hit()) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

[[nodiscard]] inline bool ir_typed_entry_commit_readiness_ok() noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return true;
    // Issue #3439: compute depth first BEFORE any pre-checks consult
    // stale global atomics (chaos test cross-contamination). Issue #3510:
    // inside depth==0, refuse negative type/linear authority; do not
    // consult live_policy / abort-authority (reopens #3439). Reuses
    // g_linear_fast_path_elide_blocked_production_total — no new counter.
    std::size_t depth = 0;
    if (g_linear_ir_fastpath_boundary_depth_override >= 0)
        depth = static_cast<std::size_t>(g_linear_ir_fastpath_boundary_depth_override);
    else
        depth = aura_evaluator_mutation_boundary_depth();
    // Issue #4870: a soft orch frame is not a real mutation boundary.
    if (depth > 0 && depth <= aura_evaluator_soft_boundary_depth())
        depth = 0;
    if (depth == 0) {
        // Real Quiet (override unset): engine:metrics / hash-ref / orch
        // prims compile to IRInterpreter::execute. Leftover Reject /
        // stamp+would_allow==0 / leftover pending without a still-green
        // last-proof from an earlier Full mutate must not refuse the
        // whole eval (href returns -1 for every key — ci/issues #3568).
        // #3510 AC1-AC3 probe this helper with override==0; keep that path.
        // Issue #3579: leftover pending_full_solve residual without a
        // still-green last-proof is not a depth==0 barrier. Probe
        // (override==0, below) and depth>0 (commit_readiness live
        // policy) still consume the face. Do not move the pending check
        // above this return.
        // Issue #3610: a live commit TC bound on this thread still owns
        // the live CS; ir_typed_entry_real_quiet_allows() consumes the
        // pending face for that face (refuse SOLVED-with-dirty until
        // the #3190 drain + green stamp).
        // Issue #3983: no-TLS real Quiet also refuses pending residual
        // when last-proof is still green (riding the previous stamp
        // between local SOLVED-with-dirty and persist drain). Persist
        // #3190 remains the green-stamp authority.
        if (g_linear_ir_fastpath_boundary_depth_override < 0)
            return ir_typed_entry_real_quiet_allows();
        // Issue #3510: negative authority is not "stale chaos leftover".
        // Scope the refusal to authority OWNED by the current eval context:
        // background hygiene (remount-last-zero strip / post-migration
        // rebind) publishes process-global Reject while holding the OLD
        // green-bind stamper (≠ TLS of an unrelated warm eval). Refusing on
        // that residue would kill every later depth==0 warm eval in the same
        // process. Mirror the depth>0 #3416 rule: only refuse when the
        // negative face is bound to the current TLS eval. stamper==0 ==
        // TLS==0 (unit tests / fresh process) still compares equal so
        // #3510 AC1-AC3 keep refusing.
        const bool owned = last_proof_bound_to_current_eval();
        if (owned && g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) ==
                         kTypeLinearProofOutcomeReject) {
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            return false;
        }
        if (owned && g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0 &&
            g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed) != 0) {
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            return false;
        }
        if (pending_full_solve_residual_face_hit()) {
            g_linear_fast_path_elide_blocked_production_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            return false;
        }
        return true; // Quiet warm eval / engine:metrics
    }
    // Issue #4650: the strip latch folds into the live policy (force_reason 17).
    // Issue #3359: re-sample mid-abort outstanding before granting
    // IR/JIT entry at depth > 0 (stale CastOp must not ship).
    if (abort_or_mid_abort_blocks_elision()) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #3379: dual-authority close at depth > 0 - consult
    // last_proof_outcome + invalidate_gen. Resolves the half-green
    // residual where depth > 0 IR/JIT ran after an outermost Reject
    // proof or post-rebind invalidate. Two relaxed loads - no
    // commit_readiness call, no extra CS walk. Soft path stays unchanged
    // (early return at the production/Full guard).
    if (g_last_type_linear_proof_outcome.load(std::memory_order_relaxed) ==
        kTypeLinearProofOutcomeReject) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) !=
        g_rehydrate_miss_green_bind_gen.load(std::memory_order_relaxed)) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #3305: dual-authority close — also consult the last
    // TypeLinearCommitProof face (same SSOT as linear_fast_path_ok /
    // linear_move_drop_elision_ok). commit_readiness_live_policy()
    // fills faces only; solve_status / linear_ok / blame_ok stay at
    // their defaults (solve_status=0, linear_ok=true), so mid-boundary
    // IR entry could return true after a Reject proof was stamped
    // while Move/Drop correctly blocks. Close the gap by consulting
    // the proof atomics directly (pure loads, no CS walk). Reuses the
    // existing g_linear_fast_path_elide_blocked_production_total
    // counter so #3305 ships additive — no new query key.
    if (g_last_proof_would_allow_commit.load(std::memory_order_relaxed) == 0 ||
        g_last_proof_linear_ok.load(std::memory_order_relaxed) == 0) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Issue #3416: mid-boundary IR also requires stamper == TLS eval.
    if (!last_proof_bound_to_current_eval()) {
        g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto cr = commit_readiness(commit_readiness_live_policy());
    if (cr.would_allow_commit)
        return true;
    g_linear_fast_path_elide_blocked_production_total.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// Issue #4667: per-op readiness re-sample for the linear ops the
// Move/Drop face does not cover.
//
// The #3224 grant is ENTRY-ONLY: an IR/JIT function enters with a
// valid readiness grant, but a concurrent densify/steal can flip
// readiness while the same function body still runs. Move/Drop
// re-sample the live commit_readiness face (#3130 / #3186);
// Borrow / MutBorrow / CastOp / Apply did not - they rode the
// entry-era grant into the provenance path.
//
// This helper re-samples the SAME readiness face the entry gate uses
// (ir_typed_entry_commit_readiness_ok) - no second readiness model and
// no new counter: a refusal bumps the existing
// g_linear_fast_path_elide_blocked_production_total inside the shared
// helper, exactly like the Move/Drop face. Production / Full: the op
// is denied via the readiness path (the provenance path is not
// consulted). Soft / Off: zero-cost (one production_defaults load
// inside the shared helper).
inline constexpr int kPerOpTypedEntryReadinessIssue = 4667;
[[nodiscard]] inline bool linear_per_op_typed_entry_readiness_ok() noexcept {
    return ir_typed_entry_commit_readiness_ok();
}

// Issue #3758: execute-catalog consult before ScalarFn (try_jit_execute /
// exec_jit). Same restore-override dance as IRInterpreter::
// ir_typed_entry_blocked_result so a unit-test override==0 cannot refuse
// the rest of the batch. Soft/Off: production_hard_face_active is false —
// no commit_readiness load (AC3). Does not bump
// linear_post_mutate_force_rollback_total; try_jit_execute returns
// nullopt and the interpreter fallback owns the bump (no double-count
// vs execute() / compile-time prologue).
inline constexpr int kJitExecuteCommitReadinessIssue = 3758;
[[nodiscard]] inline bool jit_execute_commit_readiness_blocked() noexcept {
    if (!production_hard_face_active())
        return false;
    const auto saved = g_linear_ir_fastpath_boundary_depth_override;
    g_linear_ir_fastpath_boundary_depth_override = -1;
    const bool ok = ir_typed_entry_commit_readiness_ok();
    g_linear_ir_fastpath_boundary_depth_override = saved;
    return !ok;
}

// Issue #3030: abort / force-rollback must drop the last TypeLinearCommitProof
// + linear_fast_path face so a later IR Move/Drop cannot elide on a
// pre-abort stamp (half-green). Reuses the existing stamp/face/outcome
// atomics — no second proof model. Soft: observe-only counter; face
// still cleared (Soft never relies on stamp for commit). Quiet (no
// face): zero extra stores beyond the four face writes (idempotent).
inline constexpr int kTypeLinearProofClearedOnAbortIssue = 3030;
inline std::atomic<std::uint64_t> g_type_linear_proof_cleared_on_abort_total{0};
inline std::atomic<std::uint64_t> g_type_linear_proof_cleared_on_abort_observe_total{0};
inline std::atomic<std::uint32_t> g_type_linear_proof_cleared_on_abort_wired{1};

[[nodiscard]] inline std::uint64_t type_linear_proof_cleared_on_abort_total_v_read() noexcept {
    return g_type_linear_proof_cleared_on_abort_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
type_linear_proof_cleared_on_abort_observe_total_v_read() noexcept {
    return g_type_linear_proof_cleared_on_abort_observe_total.load(std::memory_order_relaxed);
}
inline void reset_type_linear_proof_cleared_on_abort_for_test() noexcept {
    g_type_linear_proof_cleared_on_abort_total.store(0, std::memory_order_relaxed);
    g_type_linear_proof_cleared_on_abort_observe_total.store(0, std::memory_order_relaxed);
}

// Issue #3102 AC4: coercion commit_readiness clear on abort. Sibling of
// clear_type_linear_commit_proof_on_abort — paired with the proof clear
// so any post-abort commit cannot stamp green on a stale coercion view.
// Soft bumps the observe counter; Production/Full bumps the real counter.
// Quiet (no abort) → zero cost.
inline constexpr int kCoercionCommitReadinessClearedOnAbortIssue = 3102;
inline std::atomic<std::uint64_t> g_coercion_commit_readiness_cleared_on_abort_total{0};
inline std::atomic<std::uint64_t> g_coercion_commit_readiness_cleared_on_abort_observe_total{0};
inline std::atomic<std::uint32_t> g_coercion_commit_readiness_cleared_on_abort_wired{1};

[[nodiscard]] inline std::uint64_t
coercion_commit_readiness_cleared_on_abort_total_v_read() noexcept {
    return g_coercion_commit_readiness_cleared_on_abort_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
coercion_commit_readiness_cleared_on_abort_observe_total_v_read() noexcept {
    return g_coercion_commit_readiness_cleared_on_abort_observe_total.load(
        std::memory_order_relaxed);
}
inline void reset_coercion_commit_readiness_cleared_on_abort_for_test() noexcept {
    g_coercion_commit_readiness_cleared_on_abort_total.store(0, std::memory_order_relaxed);
    g_coercion_commit_readiness_cleared_on_abort_observe_total.store(0, std::memory_order_relaxed);
}

inline void clear_coercion_commit_readiness_on_abort() noexcept {
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard) {
        g_coercion_commit_readiness_cleared_on_abort_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3359: drop the grant face so identity CastOp cannot
        // re-arm would_allow_commit while abort / densify interleave.
        g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    } else
        g_coercion_commit_readiness_cleared_on_abort_observe_total.fetch_add(
            1, std::memory_order_relaxed);
}

// Issue #3091 / #3016: declared before abort-clear / proof-build (those
// inlines sit above the #3016 helper block). noted=true even when mid==0.
inline thread_local std::uint64_t g_tls_boundary_audit_mid = 0;
inline thread_local bool g_tls_boundary_audit_noted = false;
// Issue #3971: same TLS lifetime as g_tls_boundary_audit_mid. 0 stays 0.
inline thread_local std::uint64_t g_tls_boundary_audit_tenant = 0;
inline std::atomic<std::uint64_t> g_last_stamped_audit_mid{0};

inline constexpr int kProcessSeTenantJoinIssue = 3971;

[[nodiscard]] inline std::uint64_t audit_se_join_tenant_id() noexcept {
    return g_tls_boundary_audit_tenant;
}

inline void note_boundary_audit_tenant(std::uint64_t tenant) noexcept {
    g_tls_boundary_audit_tenant = tenant;
}

// Issue #4135: same TLS lifetime as g_tls_boundary_audit_mid. The concrete
// NodeId noted when a NodeId gate (require_effect_for_node_id) allows so
// grant mints stamp EffectProvenance.node_id (join mid+node+tenant+fiber+
// epoch on the grant row). 0 stays 0 — honest unset: paths without a node
// context keep 0 (no compulsory node invent).
inline thread_local std::uint32_t g_tls_boundary_target_node = 0;

[[nodiscard]] inline std::uint32_t current_boundary_target_node() noexcept {
    return g_tls_boundary_target_node;
}

inline void note_boundary_target_node(std::uint32_t node) noexcept {
    g_tls_boundary_target_node = node;
}

// Purpose: drop last TypeLinearCommitProof + densify-pending inject on abort
// Pre: call after abort_restore_dual_topology / hard force-rollback
// Post: stamp=0, would_allow=0, linear_ok=0, outcome=Reject when a face
//       was live; linear_fast_path_ok() == false until a fresh stamp
// Safety Class: P0 under production/Full (missing clear is a hard residual)
// Issue: #3030
// AI-Native Rationale: Agents correlate abort → proof-clear → next boundary
inline void clear_type_linear_commit_proof_on_abort() noexcept {
    const auto stamp = g_last_type_linear_commit_proof_stamp.load(std::memory_order_relaxed);
    const auto would = g_last_proof_would_allow_commit.load(std::memory_order_relaxed);
    const auto lok = g_last_proof_linear_ok.load(std::memory_order_relaxed);
    const bool had_face = stamp != 0 || would != 0 || lok != 0;
    g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    g_last_proof_stamper_eval.store(0, std::memory_order_relaxed);
    // Issue #3091: abort / force-rollback must also clear
    // g_last_stamped_audit_mid so the next build returns audit_mid = 0
    // (AC5). The TLS boundary mid is independently cleared by
    // clear_boundary_audit_mid() at the outermost boundary exit.
    g_last_stamped_audit_mid.store(0, std::memory_order_relaxed);
    if (had_face)
        g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeReject,
                                               std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.store(
        0, std::memory_order_relaxed);
    if (!had_face)
        return;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard)
        g_type_linear_proof_cleared_on_abort_total.fetch_add(1, std::memory_order_relaxed);
    else
        g_type_linear_proof_cleared_on_abort_observe_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #3193: nested abort + concurrent densify/steal authority face.
// Reuses g_rehydrate_miss_invalidate_gen (no second proof model). Hold
// is published BEFORE topology restore / dual_clear / persist clear /
// proof invalidate so observers cannot rehydrate or stamp a mixed
// CoercionMap / Occurrence persist / TypeLinearCommitProof face.
// Soft: observe-only (no in_flight, no gen bump). Quiet (no abort):
// helper not constructed — zero extra.
// Issue #3232: in_flight is a nested count (not 0/1). Inner abort end
// must not drop the face while an outer/concurrent abort is still
// restoring dual topology. Last end publishes 0.
inline constexpr int kNestedAbortAuthorityFaceIssue = 3193;
inline constexpr int kNestedAbortAuthorityFaceResidualIssue = 3232;
inline std::atomic<std::uint32_t> g_abort_authority_in_flight{0};
inline std::atomic<std::uint64_t> g_abort_authority_hold_total{0};
inline std::atomic<std::uint64_t> g_abort_authority_hold_observe_total{0};
inline std::atomic<std::uint32_t> g_abort_authority_hold_wired{1};

[[nodiscard]] inline bool abort_authority_blocks_rehydrate() noexcept {
    return g_abort_authority_in_flight.load(std::memory_order_acquire) != 0;
}
[[nodiscard]] inline std::uint64_t abort_authority_hold_total_v_read() noexcept {
    return g_abort_authority_hold_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t abort_authority_hold_observe_total_v_read() noexcept {
    return g_abort_authority_hold_observe_total.load(std::memory_order_relaxed);
}
inline void reset_abort_authority_hold_for_test() noexcept {
    g_abort_authority_in_flight.store(0, std::memory_order_relaxed);
    g_abort_authority_hold_total.store(0, std::memory_order_relaxed);
    g_abort_authority_hold_observe_total.store(0, std::memory_order_relaxed);
}

// Issue #3281: mid-bound abort authority version. The #3193/#3232 face is
// process-wide (g_abort_authority_in_flight count) — it blocks rehydrate
// for ANY mid during ANY abort. This adds the MID key so a densify/steal
// rehydrate for the SAME mid that had an abort-restore refuses to freeze
// a green proof / leave residual CoercionMap / Occurrence / proof entries
// when the abort restore completed (process face dropped) but the interleave
// with densify/steal rehydrate is still mid-flight (AC1). Bounded 8-slot
// table keyed by mid; version bumps per begin (nested same-mid abort →
// outer detects interleave → force full clear + reject proof). Soft/Off:
// begin no-ops (zero extra), version/outstanding return 0 (AC4).
inline constexpr int kMidBoundAbortAuthorityIssue = 3281;
inline constexpr std::size_t kMidAbortAuthoritySlots = 8;
struct MidAbortAuthoritySlot {
    std::atomic<std::uint64_t> mid{0};
    std::atomic<std::uint64_t> ver{0};
};
inline std::array<MidAbortAuthoritySlot, kMidAbortAuthoritySlots> g_mid_abort_authority{};
inline std::atomic<std::uint64_t> g_mid_abort_authority_mismatch_total{0};
inline std::atomic<std::uint32_t> g_mid_abort_authority_wired{1};

[[nodiscard]] inline bool mid_abort_authority_hard() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

[[nodiscard]] inline std::uint64_t mid_abort_authority_version(std::uint64_t mid) noexcept {
    if (mid == 0 || !mid_abort_authority_hard())
        return 0;
    for (const auto& s : g_mid_abort_authority) {
        if (s.mid.load(std::memory_order_acquire) == mid)
            return s.ver.load(std::memory_order_acquire);
    }
    return 0;
}

// True when an abort-restore for THIS mid is outstanding. Densify/steal
// rehydrate + outermost-success persist consult this to refuse freezing a
// green proof on a mid whose abort clears are still in flight (AC1/AC2).
[[nodiscard]] inline bool mid_abort_authority_outstanding(std::uint64_t mid) noexcept {
    return mid_abort_authority_version(mid) != 0;
}

// Capture the mid-bound authority version at abort enter (production/Full
// only). Returns 0 when not armed (Soft/Off or table full → process-wide
// face still guards). Nested same-mid abort bumps the version so the outer
// abort detects the interleave after its clears.
[[nodiscard]] inline std::uint64_t begin_mid_abort_authority(std::uint64_t mid) noexcept {
    if (mid == 0 || !mid_abort_authority_hard())
        return 0;
    for (auto& s : g_mid_abort_authority) {
        std::uint64_t expected = 0;
        if (s.mid.compare_exchange_strong(expected, mid, std::memory_order_acq_rel,
                                          std::memory_order_relaxed)) {
            s.ver.store(1, std::memory_order_release);
            // Issue #3359: mid-bound abort enter also drops the CoercionMap
            // commit-readiness face (identity CastOp cannot re-grant).
            clear_coercion_commit_readiness_on_abort();
            return 1;
        }
        if (s.mid.load(std::memory_order_acquire) == mid) {
            const auto v = s.ver.load(std::memory_order_relaxed);
            s.ver.store(v + 1, std::memory_order_release);
            clear_coercion_commit_readiness_on_abort();
            return v + 1;
        }
    }
    return 0; // table full → process-wide in_flight face still blocks rehydrate
}

// Release the mid-bound authority slot at abort end. Nested same-mid
// aborts decrement (matching the process-wide nested count semantics:
// last end publishes 0 / clears the slot). A concurrent densify/steal
// rehydrate that observes an outstanding mid version for THIS mid must
// refuse to freeze a green proof (AC1).
inline void end_mid_abort_authority(std::uint64_t mid) noexcept {
    if (mid == 0)
        return;
    for (auto& s : g_mid_abort_authority) {
        if (s.mid.load(std::memory_order_acquire) != mid)
            continue;
        auto v = s.ver.load(std::memory_order_relaxed);
        while (v > 1 && !s.ver.compare_exchange_weak(v, v - 1, std::memory_order_release,
                                                     std::memory_order_relaxed)) {
        }
        if (v <= 1) {
            s.mid.store(0, std::memory_order_release);
            s.ver.store(0, std::memory_order_release);
        }
        return;
    }
}

inline void reset_mid_abort_authority_for_test() noexcept {
    for (auto& s : g_mid_abort_authority) {
        s.mid.store(0, std::memory_order_relaxed);
        s.ver.store(0, std::memory_order_relaxed);
    }
    g_mid_abort_authority_mismatch_total.store(0, std::memory_order_relaxed);
}

// Issue #3359: Production/Full refuse elision while abort × densify
// interleave is live. Soft: false (observe-only). Quiet: no abort →
// four acquire loads that miss (zero extra stores).
[[nodiscard]] inline bool abort_or_mid_abort_blocks_elision() noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return false;
    if (g_abort_authority_in_flight.load(std::memory_order_acquire) != 0)
        return true;
    const auto tls_mid = g_tls_boundary_audit_mid;
    if (tls_mid != 0 && mid_abort_authority_outstanding(tls_mid))
        return true;
    for (const auto& s : g_mid_abort_authority) {
        if (s.mid.load(std::memory_order_acquire) != 0)
            return true;
    }
    // Issue #3225: odd persist seqlock → densify/abort write in flight.
    if ((g_occurrence_persist_seq.load(std::memory_order_acquire) & 1ull) != 0)
        return true;
    return false;
}

// Returns true when production/Full actually armed the hold.
[[nodiscard]] inline bool begin_abort_authority_hold() noexcept {
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard) {
        g_abort_authority_hold_observe_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_abort_authority_in_flight.fetch_add(1, std::memory_order_release);
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_abort_authority_hold_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #3359: clear CoercionMap commit-readiness at abort enter
    // (symmetric to proof clear) so identity elision cannot re-grant
    // while abort × densify is in flight.
    clear_coercion_commit_readiness_on_abort();
    return true;
}
inline void end_abort_authority_hold() noexcept {
    // Issue #3232: nested/concurrent — last end drops the face.
    std::uint32_t cur = g_abort_authority_in_flight.load(std::memory_order_relaxed);
    while (cur > 0 && !g_abort_authority_in_flight.compare_exchange_weak(
                          cur, cur - 1, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

struct AbortAuthorityHold {
    AbortAuthorityHold() noexcept
        : held_(begin_abort_authority_hold()) {}
    ~AbortAuthorityHold() noexcept {
        if (held_)
            end_abort_authority_hold();
    }
    AbortAuthorityHold(const AbortAuthorityHold&) = delete;
    AbortAuthorityHold& operator=(const AbortAuthorityHold&) = delete;
    AbortAuthorityHold(AbortAuthorityHold&&) = delete;
    AbortAuthorityHold& operator=(AbortAuthorityHold&&) = delete;

private:
    bool held_;
};

[[nodiscard]] inline std::uint64_t last_proof_live_goal_count_v_read() noexcept {
    return g_last_proof_live_goal_count.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t last_proof_linear_root_count_v_read() noexcept {
    return g_last_proof_linear_root_count.load(std::memory_order_relaxed);
}

// Issue #2984: arena compact vs last TypeLinearCommitProof.linear_root_count.
// Quiet (last==0): no collect. Soft: observe only. Production/Full mismatch
// latches a reject face so the next Success stamp cannot stay green.
inline constexpr int kLinearCompactRootConsistencyIssue = 2984;
inline std::atomic<std::uint64_t> g_linear_compact_root_check_total{0};
inline std::atomic<std::uint64_t> g_linear_compact_root_mismatch_observe_total{0};
inline std::atomic<std::uint64_t> g_linear_compact_root_mismatch_total{0};
inline std::atomic<std::uint32_t> g_linear_compact_root_mismatch_wired{1};

inline void set_last_proof_linear_root_count_for_test(std::uint64_t n) noexcept {
    g_last_proof_linear_root_count.store(n, std::memory_order_relaxed);
}

inline void reset_linear_compact_root_consistency_for_test() noexcept {
    g_linear_compact_root_mismatch_face.store(0, std::memory_order_relaxed);
    g_linear_compact_root_check_total.store(0, std::memory_order_relaxed);
    g_linear_compact_root_mismatch_observe_total.store(0, std::memory_order_relaxed);
    g_linear_compact_root_mismatch_total.store(0, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t linear_compact_root_check_total_v_read() noexcept {
    return g_linear_compact_root_check_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_compact_root_mismatch_observe_total_v_read() noexcept {
    return g_linear_compact_root_mismatch_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t linear_compact_root_mismatch_total_v_read() noexcept {
    return g_linear_compact_root_mismatch_total.load(std::memory_order_relaxed);
}

[[nodiscard]] inline bool linear_compact_root_mismatch_blocks_proof() noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return false;
    return g_linear_compact_root_mismatch_face.load(std::memory_order_relaxed) != 0;
}
[[nodiscard]] inline std::uint64_t last_proof_goal_fingerprint_v_read() noexcept {
    return g_last_proof_goal_fingerprint.load(std::memory_order_relaxed);
}
// Issue #3556: test reset — force g_last_proof_goal_fingerprint to 0 to
// exercise the expected_fp==0 reject path deterministically.
inline void reset_last_proof_goal_fingerprint_for_test() noexcept {
    g_last_proof_goal_fingerprint.store(0, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t type_linear_commit_proof_counts_filled_total_v_read() noexcept {
    return g_type_linear_commit_proof_counts_filled_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
type_linear_commit_proof_goal_truth_stamped_total_v_read() noexcept {
    return g_type_linear_commit_proof_goal_truth_stamped_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
type_linear_commit_proof_goal_fingerprint_nonzero_total_v_read() noexcept {
    return g_type_linear_commit_proof_goal_fingerprint_nonzero_total.load(
        std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t
type_linear_commit_proof_goal_truth_gauge_fallback_total_v_read() noexcept {
    return g_type_linear_commit_proof_goal_truth_gauge_fallback_total.load(
        std::memory_order_relaxed);
}
inline void publish_proof_live_goal_count(std::uint64_t n) noexcept {
    g_proof_live_goal_count_gauge.store(n, std::memory_order_relaxed);
}
inline void clear_proof_goal_truth_for_test() noexcept {
    g_last_proof_goal_fingerprint.store(0, std::memory_order_relaxed);
    g_type_linear_commit_proof_goal_truth_stamped_total.store(0, std::memory_order_relaxed);
    g_type_linear_commit_proof_goal_fingerprint_nonzero_total.store(0, std::memory_order_relaxed);
    g_type_linear_commit_proof_goal_truth_gauge_fallback_total.store(0, std::memory_order_relaxed);
    g_last_proof_live_goal_count.store(0, std::memory_order_relaxed);
    g_proof_live_goal_count_gauge.store(0, std::memory_order_relaxed);
}

// Issue #2842: mix one OccurrenceGoal into a bounded fingerprint.
// Fields: var.index + refined.index + pred_nid + mid + epoch (issue AC).
// Pure POD — stamp sites iterate CS goals and call this (header cannot
// import TypeChecker / OccurrenceGoal module).
[[nodiscard]] inline std::uint64_t
mix_occurrence_goal_into_fingerprint(std::uint64_t h, std::uint32_t var_index,
                                     std::uint32_t refined_index, std::uint32_t predicate_cond_node,
                                     std::uint64_t source_mutation_id,
                                     std::uint64_t epoch) noexcept {
    // Boost-style hash_combine (stable, no heap).
    auto mix = [](std::uint64_t seed, std::uint64_t v) noexcept -> std::uint64_t {
        seed ^= v + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        return seed;
    };
    h = mix(h, static_cast<std::uint64_t>(var_index));
    h = mix(h, static_cast<std::uint64_t>(refined_index));
    h = mix(h, static_cast<std::uint64_t>(predicate_cond_node));
    h = mix(h, source_mutation_id);
    h = mix(h, epoch);
    return h;
}

// Issue #2842: frozen goal truth at stamp. from_cs=true when caller read
// occurrence_goals_size() + fingerprint from live CS (preferred). from_cs=
// false means gauge fallback (production miss counter bumped by builder).
struct ProofGoalTruth {
    std::uint64_t live_goal_count = 0;
    std::uint64_t goal_fingerprint = 0;
    bool from_cs = false;
    // Issue #3418: live_goal_count exceeded kProofGoalFingerprintMaxGoals.
    // Appended at END. Production/Full treat as occurrence_consistent=false.
    bool fingerprint_overflow = false;
};

// Quiet default (empty goals, zero extra cost).
inline constexpr ProofGoalTruth kQuietProofGoalTruth{};

// Apply goal truth into proof + gauges. from_cs path bumps truth-stamped
// counter; non-empty fingerprint bumps nonzero counter. Gauge fallback
// under production bumps miss counter (AC Soft vs production table).
inline void apply_proof_goal_truth(TypeLinearCommitProof& p, const ProofGoalTruth& truth) noexcept {
    p.live_goal_count = truth.live_goal_count;
    p.goal_fingerprint = truth.goal_fingerprint;
    g_proof_live_goal_count_gauge.store(truth.live_goal_count, std::memory_order_relaxed);
    g_last_proof_live_goal_count.store(p.live_goal_count, std::memory_order_relaxed);
    g_last_proof_goal_fingerprint.store(p.goal_fingerprint, std::memory_order_relaxed);
    if (truth.from_cs) {
        g_type_linear_commit_proof_goal_truth_stamped_total.fetch_add(1, std::memory_order_relaxed);
    } else if (production_defaults_active()) {
        // Gauge-only under production: CS pointer unavailable at stamp.
        g_type_linear_commit_proof_goal_truth_gauge_fallback_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    if (p.goal_fingerprint != 0) {
        g_type_linear_commit_proof_goal_fingerprint_nonzero_total.fetch_add(
            1, std::memory_order_relaxed);
    }
}

// Resolve goal truth from optional CS hint. When live_goal_count_hint is
// kProofLiveGoalCountHintAuto and fingerprint is 0 with !from_cs, use gauge
// (legacy #2758 path). When hint is explicit CS size, from_cs should be true.
[[nodiscard]] inline ProofGoalTruth resolve_proof_goal_truth(std::uint64_t live_goal_count_hint,
                                                             std::uint64_t goal_fingerprint,
                                                             bool goal_truth_from_cs) noexcept {
    ProofGoalTruth t{};
    if (goal_truth_from_cs || live_goal_count_hint != kProofLiveGoalCountHintAuto) {
        t.live_goal_count =
            (live_goal_count_hint == kProofLiveGoalCountHintAuto) ? 0 : live_goal_count_hint;
        t.goal_fingerprint = goal_fingerprint;
        // Non-empty goals with zero fingerprint is invalid under CS truth —
        // force a non-zero sentinel so Agents still see content present.
        if (t.live_goal_count > 0 && t.goal_fingerprint == 0)
            t.goal_fingerprint = 1;
        // Empty goals → fingerprint must be 0 (quiet).
        if (t.live_goal_count == 0)
            t.goal_fingerprint = 0;
        t.from_cs = goal_truth_from_cs || (live_goal_count_hint != kProofLiveGoalCountHintAuto);
        t.fingerprint_overflow = t.live_goal_count > kProofGoalFingerprintMaxGoals;
        return t;
    }
    // Gauge fallback (no CS at stamp).
    t.live_goal_count = g_proof_live_goal_count_gauge.load(std::memory_order_relaxed);
    t.goal_fingerprint = g_last_proof_goal_fingerprint.load(std::memory_order_relaxed);
    if (t.live_goal_count == 0)
        t.goal_fingerprint = 0;
    t.from_cs = false;
    t.fingerprint_overflow = t.live_goal_count > kProofGoalFingerprintMaxGoals;
    return t;
}

// Issue #3346: last-look immediately before TypeLinearCommitProof atomic
// last_proof stores. Production success stamp re-reads live fingerprint +
// live_goal_count (CS, when TLS tc was noted) + linear_root_count and
// refuses green if they drifted vs the freeze/collect, or if
// mid_abort_authority is outstanding for the stamp mid. Soft/Off: one
// production_defaults_active / strategy load, then return (AC4). Reuses
// mid_abort_authority_mismatch_total + invalidate_gen; no new query key.
inline constexpr int kStampLastLookIssue = 3346;
inline thread_local void* g_tls_stamp_last_look_tc = nullptr;
inline thread_local bool g_tls_stamp_last_look_rejected = false;

inline void note_stamp_last_look_tc(void* tc_handle) noexcept {
    g_tls_stamp_last_look_tc = tc_handle;
}
inline void clear_stamp_last_look_tc() noexcept {
    g_tls_stamp_last_look_tc = nullptr;
    g_tls_stamp_last_look_rejected = false;
}

// Issue #3482: steal/densify success must drop the Occurrence persist
// side-buffer with the proof face. Reuse #3170 clear_occurrence_persist_buffer
// (production). Full-without-production still clears the snapshot C ABI.
// Do not restamp green here — outermost persist is sole freeze (#2938).
// Last-proof gauges stay observe-only; face is already 0 so IR refuses.
// Issue #4252: owner-TC-first clear. ev non-null -> the restamping eval's
// own commit TypeChecker (the #3482/#3170 Evaluator ABI) and NOTHING else:
// the TLS / stamp last-look TC is null or a peer during fiber handoff, and
// clearing it would drop a peer's buffer.
inline void clear_occurrence_persist_on_steal_densify_success_(void* ev) noexcept {
    if (ev) {
        aura_clear_occurrence_persist_buffer(ev);
        return;
    }
    void* tc = aura_typed_audit_current_commit_type_checker();
    if (!tc)
        tc = g_tls_stamp_last_look_tc;
    if (!tc)
        return;
    (void)clear_occurrence_persist_buffer(tc);
    if (!production_defaults_active())
        (void)aura_clear_occurrence_persist_snapshot_tc(tc);
}
[[nodiscard]] inline bool stamp_last_look_rejected() noexcept {
    return g_tls_stamp_last_look_rejected;
}

[[nodiscard]] inline bool stamp_last_look_hard() noexcept {
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

[[nodiscard]] inline std::uint64_t stamp_last_look_join_mid(std::uint64_t stamp_mid) noexcept {
    if (stamp_mid != 0)
        return stamp_mid;
    if (g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0)
        return g_tls_boundary_audit_mid;
    return g_last_stamped_audit_mid.load(std::memory_order_relaxed);
}

// Purpose: last-look live fingerprint / live_goal_count / linear_root_count
//          + mid_abort_authority immediately before atomic last_proof stores
// Pre: expected_* already resolved from freeze/collect (not hint sentinels)
// Post: true → stamp may proceed; false → caller must reject (no green)
// Soft/Off: true immediately (zero extra walks / CS consult)
[[nodiscard]] inline bool stamp_last_look_live_matches(std::uint64_t expected_live_goal_count,
                                                       std::uint64_t expected_fingerprint,
                                                       std::uint64_t expected_linear_root_count,
                                                       std::uint64_t stamp_mid) noexcept {
    if (!stamp_last_look_hard())
        return true; // AC4 Soft/Off zero extra
    if (mid_abort_authority_outstanding(stamp_last_look_join_mid(stamp_mid))) {
        g_mid_abort_authority_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto live_roots =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    if (live_roots != expected_linear_root_count)
        return false;
    if (void* tc = g_tls_stamp_last_look_tc) {
        if (aura_stamp_last_look_cs_matches(tc, expected_live_goal_count, expected_fingerprint) ==
            0)
            return false;
    }
    return true;
}

inline void reject_stamp_last_look_mismatch(TypeLinearCommitProof& p,
                                            ProofGoalTruth& truth) noexcept {
    g_tls_stamp_last_look_rejected = true;
    p.would_allow_commit = false;
    p.linear_ok = false;
    p.occurrence_consistent = false;
    p.force_reason_code = ::aura::scale::kBits16;
    // Fail-closed gauges: do not publish the torn freeze as last_proof.
    truth.live_goal_count = 0;
    truth.goal_fingerprint = 0;
    p.linear_root_count = 0;
    if (void* tc = g_tls_stamp_last_look_tc)
        (void)clear_occurrence_persist_buffer(tc);
    (void)invalidate_fast_path_on_rehydrate_miss();
}

// Issue #3416 AC3: live_goal_count vs linear_root_count mismatch on the
// stamper → Reject (force_reason 16), no green face. Soft/Off skip.
// Issue #3418: prefix mix of kProofGoalFingerprintMaxGoals is not
// authority when live_goal_count overflowed. Production/Full refuse
// green (force_reason 16, occurrence_consistent=false). Soft/Off skip.
inline void reject_fingerprint_cap_overflow(TypeLinearCommitProof& p,
                                            const ProofGoalTruth& truth) noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return;
    if (!p.would_allow_commit)
        return;
    if (!truth.fingerprint_overflow && truth.live_goal_count <= kProofGoalFingerprintMaxGoals)
        return;
    p.would_allow_commit = false;
    p.linear_ok = false;
    p.occurrence_consistent = false;
    p.force_reason_code = ::aura::scale::kBits16;
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
    (void)invalidate_fast_path_on_rehydrate_miss();
}

inline void reject_stamper_live_goal_linear_root_mismatch(TypeLinearCommitProof& p) noexcept {
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return;
    if (!p.would_allow_commit)
        return;
    // Occurrence goals and linear dirty-roots are different walks.
    // Last-look (#3346) already validated each against live CS / collect;
    // a non-linear stamp (1 goal, 0 roots) is consistent. Equality is a
    // torn-stamper signal only when last-look could not consult CS.
    if (g_tls_stamp_last_look_tc != nullptr)
        return;
    if (p.live_goal_count == p.linear_root_count)
        return;
    p.would_allow_commit = false;
    p.linear_ok = false;
    p.occurrence_consistent = false;
    p.force_reason_code = ::aura::scale::kBits16;
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
    (void)invalidate_fast_path_on_rehydrate_miss();
}

// Build a TypeLinearCommitProof from live state. Pure read of existing
// surfaces + collect_linear_or_dirty_roots_for_rebind (#2723/#2742) for
// linear_root_count. live_goal_count from optional hint (stamp site with
// TypeChecker CS) or process gauge (default 0). Cheap on quiet path:
// empty collect short-circuit + zero goals → both counts 0 (AC2 #2758).
// Issue #2842: goal_fingerprint frozen with live_goal_count when CS truth
// is passed (from_cs); gauge is fallback only when CS unavailable.
// Fields:
//   - readiness_bp / force_reason_code / would_allow_commit: from
//     commit_readiness_live_policy().
//   - linear_ok / occurrence_consistent: from live readiness input.
//   - defuse_or_epoch_stamp: caller current_epoch_or_defuse.
//   - live_goal_count + linear_root_count: real walks (#2758; was zero
//     hard-code under #2717 / #2708 residual).
//   - goal_fingerprint: #2842 bounded content hash of live goals.
// live_goal_count_hint: UINT64_MAX = use process gauge; else use hint.
// goal_truth_from_cs: true when hint came from occurrence_goals_size().
// Issue #3984: outermost persist must not publish observer-visible green
// would_allow until Guard post-persist deny arms (#3472 linear, density,
// persist-reject) have passed. persist helper stamps epoch/fingerprint
// with publish_green_face=false; Guard commits the face after those arms.
inline constexpr int kOutermostGreenAfterPostPersistDenyIssue = 3984;
// Issue #4030: grant_type_export_authority must align with deferred-green
// commit (not invent a second proof face). Soft/Off never defers.
inline constexpr int kTypeExportGrantAlignDeferredGreenIssue = 4030;
inline thread_local std::uint8_t g_tls_deferred_outermost_green_would_allow{0};
inline thread_local std::uint8_t g_tls_deferred_outermost_green_linear_ok{0};
// Issue #4152: steal/last-look fence inputs frozen at defer arm. The two
// deferred bits alone prove nothing after a concurrent steal/densify
// success — invalidate_fast_path_before_steal_densify_restamp advances
// g_rehydrate_miss_invalidate_gen and drops the green face while the
// persist defer is still pending. commit_deferred_outermost_green_proof
// re-runs the #3346 stamp last-look against the frozen truth AND requires
// invalidate_gen == gen-at-defer-arm before republishing green; mismatch
// → refuse (drop TLS, stamp Reject, no #4030 grant). No second proof
// model: every input below mirrors an existing SSOT at arm time.
inline constexpr int kDeferredGreenStealFenceIssue = 4152;
inline thread_local std::uint64_t g_tls_deferred_outermost_green_invalidate_gen{0};
inline thread_local std::uint64_t g_tls_deferred_outermost_green_live_goals{0};
inline thread_local std::uint64_t g_tls_deferred_outermost_green_fp{0};
inline thread_local std::uint64_t g_tls_deferred_outermost_green_linear_roots{0};
inline thread_local std::uint64_t g_tls_deferred_outermost_green_mid{0};
inline std::atomic<std::uint8_t> g_inject_linear_synth_after_persist_for_test{0};
// Issue #4063: one-shot. The post-persist amend append consumes this by
// arming inject_fail_remaining, so the pre-persist allow row is not the
// injected miss. reset_for_test clears it.
inline std::atomic<std::uint8_t> g_inject_post_persist_amend_append_fail_for_test{0};

inline void drop_deferred_outermost_green_proof() noexcept {
    g_tls_deferred_outermost_green_would_allow = 0;
    g_tls_deferred_outermost_green_linear_ok = 0;
    // Issue #4152: the fence inputs share the deferred TLS lifetime —
    // every drop site (Guard commit/refuse, #3472 belt, persist-reject,
    // reset_for_test) clears them together with the bits.
    g_tls_deferred_outermost_green_invalidate_gen = 0;
    g_tls_deferred_outermost_green_live_goals = 0;
    g_tls_deferred_outermost_green_fp = 0;
    g_tls_deferred_outermost_green_linear_roots = 0;
    g_tls_deferred_outermost_green_mid = 0;
}

[[nodiscard]] inline bool deferred_outermost_green_pending() noexcept {
    return g_tls_deferred_outermost_green_would_allow != 0 &&
           g_tls_deferred_outermost_green_linear_ok != 0;
}

// Returns true when observer-visible green was published (deferred TLS was
// armed). Callers that pair grant_type_export_authority with this commit
// (#4030) must grant only on true.
[[nodiscard]] inline bool commit_deferred_outermost_green_proof() noexcept {
    const bool commit = deferred_outermost_green_pending();
    if (commit) {
        // Issue #4152: steal/last-look fence before republishing green.
        // A concurrent steal/densify success between the persist defer
        // and this commit advanced invalidate_gen and cleared the green
        // face (invalidate_fast_path_before_steal_densify_restamp); the
        // naive publish below would rebind green_bind_gen to the
        // advanced gen (#3032), masking the steal and shipping a
        // half-green proof over a drifted Occurrence fingerprint /
        // linear_root_count. Production/Full: re-run the #3346 stamp
        // last-look against the frozen defer-arm truth (CS consult rides
        // g_tls_stamp_last_look_tc when present; the live linear roots
        // walk + mid abort authority still apply at Guard commit) AND
        // require invalidate_gen == gen-at-defer-arm. Mismatch → drop
        // the deferred TLS, publish the deny face, stamp Reject — no
        // green rebind, no #4030 grant. Soft/Off never defers (the arm
        // is unreachable) and stamp_last_look_live_matches early-outs,
        // so the fence stays zero-cost there.
        if (stamp_last_look_hard() &&
            (g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) !=
                 g_tls_deferred_outermost_green_invalidate_gen ||
             !stamp_last_look_live_matches(g_tls_deferred_outermost_green_live_goals,
                                           g_tls_deferred_outermost_green_fp,
                                           g_tls_deferred_outermost_green_linear_roots,
                                           g_tls_deferred_outermost_green_mid))) {
            drop_deferred_outermost_green_proof();
            publish_last_proof_face(false, false);
            publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
            return false;
        }
        // Issue #4011 / #4081: this green publish is the remount-last-zero
        // retire. publish_last_proof_face clears the latch. The live stamp
        // must not have cleared it already.
        publish_last_proof_face(true, true);
        publish_type_linear_proof_outcome(kTypeLinearProofOutcomeStamped);
    }
    drop_deferred_outermost_green_proof();
    return commit;
}

inline TypeLinearCommitProof build_type_linear_commit_proof_from_live(
    std::uint64_t current_epoch_or_defuse,
    std::uint64_t live_goal_count_hint = kProofLiveGoalCountHintAuto,
    std::uint64_t goal_fingerprint = 0, bool goal_truth_from_cs = false,
    bool publish_green_face = true) noexcept {
    g_tls_stamp_last_look_rejected = false;
    TypeLinearCommitProof p{};
    // Issue #4011: a live outermost stamp is the green rebind that
    // retires remount-last-zero strip. Latch means "do not ride OLD
    // green"; a new live proof is not that ride.
    // Issue #4080: commit_readiness_live_policy must observe the latch.
    // Issue #4081: this builder does not retire the latch. A SOLVED
    // Quiet stamp must not clear it. Persist (publish_green_face=false)
    // may defer green when every other arm would allow;
    // commit_deferred_outermost_green_proof publishes and clears.
    const bool remount_latched =
        g_remount_last_zero_strip_face.load(std::memory_order_relaxed) != 0;
    const auto ready = commit_readiness_live_policy();
    const auto live_r = commit_readiness(ready);
    p.readiness_bp = live_r.readiness_bp;
    p.force_reason_code = static_cast<std::uint32_t>(live_r.force_reason_code);
    p.would_allow_commit = live_r.would_allow_commit;
    p.linear_ok = ready.linear_ok;
    p.occurrence_consistent = ready.cs_has_work || !ready.expected_partial;
    p.defuse_or_epoch_stamp = current_epoch_or_defuse;
    // Issue #2758: real linear_root_count via collect_linear_or_dirty_roots
    // (#2723 nonempty span + #2742 dirty-pin fallback). Quiet path:
    // empty span → 0, no extra alloc beyond existing short-circuit.
    p.linear_root_count =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    // Issue #2842 / #2758: freeze goal truth (CS size + fingerprint preferred).
    auto truth =
        resolve_proof_goal_truth(live_goal_count_hint, goal_fingerprint, goal_truth_from_cs);
    // Issue #3091: stamp audit_mid from TLS boundary-noted mid (preferred)
    // or fall back to g_last_stamped_audit_mid (last successful resolve).
    // Soft / no boundary note → audit_mid = 0 (AC4 zero-cost contract).
    p.audit_mid = g_tls_boundary_audit_noted
                      ? g_tls_boundary_audit_mid
                      : g_last_stamped_audit_mid.load(std::memory_order_relaxed);
    // Issue #3346 AC1/AC2: last-look live fingerprint + live_goal_count +
    // linear_root_count + mid_abort_authority immediately before atomic
    // last_proof stores. Mismatch → reject (clear persist + invalidate_gen
    // + no green). Soft/Off: helper returns true with zero extra walks.
    if (p.would_allow_commit &&
        !stamp_last_look_live_matches(truth.live_goal_count, truth.goal_fingerprint,
                                      p.linear_root_count, p.audit_mid))
        reject_stamp_last_look_mismatch(p, truth);
    apply_proof_goal_truth(p, truth);
    reject_fingerprint_cap_overflow(p, truth);
    reject_stamper_live_goal_linear_root_mismatch(p);
    p.schema = kTypeLinearCommitProofIssue;
    // Last stamped linear_root for query / Agent drift detect (AC3).
    g_last_proof_linear_root_count.store(p.linear_root_count, std::memory_order_relaxed);
    if (p.linear_root_count > 0 || p.live_goal_count > 0) {
        g_type_linear_commit_proof_counts_filled_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Bump the stamped total (additive — surface for Agent
    // dashboards to attribute "active stamp fired" vs "face fired
    // but Soft path observed only").
    g_type_linear_commit_proof_stamped_total.fetch_add(1, std::memory_order_relaxed);
    // Also stamp the epoch (existing low-level helper) so the
    // existing query:last-type-linear-commit-proof path stays
    // additive — query path returns the latest stamp epoch.
    stamp_type_linear_commit_proof(current_epoch_or_defuse);
    // Issue #2899: publish face bits for IR Move/Drop fast-path.
    // Issue #3984: persist helper holds observer-visible green until Guard
    // post-persist deny arms pass (publish_green_face=false).
    // Issue #4081: latch deny still records force 17 on this proof. When
    // the caller is the outermost persist and every other arm would
    // allow, defer that green. The latch stays until commit publishes.
    bool defer_remount_reproof = false;
    if (!publish_green_face && remount_latched && !p.would_allow_commit &&
        (production_defaults_active() || get_strategy() == AuditStrategy::Full)) {
        CommitReadinessInput without_remount = ready;
        without_remount.remount_last_zero_strip = false;
        if (::g_tls_audit_commit_readiness_evaluator == nullptr) {
            const bool faces_clear = !without_remount.pending_full_solve_residual &&
                                     !without_remount.cone_outside_goal_drop_face &&
                                     !without_remount.occurrence_empty_after_fence_face &&
                                     !without_remount.refined_consistency_drift &&
                                     !without_remount.region_type_cross_talk_face;
            const auto outcome = g_last_type_linear_proof_outcome.load(std::memory_order_relaxed);
            const bool stamped = outcome == kTypeLinearProofOutcomeStamped;
            const bool gen_ok = g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) ==
                                g_rehydrate_miss_green_bind_gen.load(std::memory_order_relaxed);
            if (faces_clear && !(stamped && gen_ok) && without_remount.solve_status == 0) {
                without_remount.solve_status = 2;
                // Issue #4786: same provenance as the live_policy arm — the
                // remount-reproof feasibility probe is not a live-TC solve.
                without_remount.solve_status_missing_authority = true;
            }
        }
        const auto without_r = commit_readiness(without_remount);
        defer_remount_reproof = without_r.would_allow_commit && ready.linear_ok;
    }
    if ((!publish_green_face && p.would_allow_commit && p.linear_ok) || defer_remount_reproof) {
        g_tls_deferred_outermost_green_would_allow = 1;
        g_tls_deferred_outermost_green_linear_ok = 1;
        // Issue #4152: freeze the steal/last-look fence inputs at defer
        // arm so the Guard commit can detect a concurrent steal/densify
        // restamp (gen advance) or a drifted live truth and refuse the
        // republish instead of rebinding green over the drift.
        g_tls_deferred_outermost_green_invalidate_gen =
            g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire);
        g_tls_deferred_outermost_green_live_goals = p.live_goal_count;
        g_tls_deferred_outermost_green_fp = p.goal_fingerprint;
        g_tls_deferred_outermost_green_linear_roots = p.linear_root_count;
        g_tls_deferred_outermost_green_mid = p.audit_mid;
        publish_last_proof_face(false, false);
    } else {
        publish_last_proof_face(p.would_allow_commit, p.linear_ok);
    }
    // Issue #4534: stamp the proof face scalars for the fidelity stats
    // handler (readiness bp / force reason code / occurrence consistent).
    g_last_proof_readiness_bp.store(static_cast<std::int64_t>(p.readiness_bp),
                                    std::memory_order_relaxed);
    g_last_proof_force_reason_code.store(static_cast<std::int64_t>(p.force_reason_code),
                                         std::memory_order_relaxed);
    g_last_proof_occurrence_consistent.store(p.occurrence_consistent ? 1 : 0,
                                             std::memory_order_relaxed);
    // Issue #3346: stamp-site TLS is not valid after this builder returns
    // (stack TypeCheckers in tests). Rejected flag stays for outermost.
    g_tls_stamp_last_look_tc = nullptr;
    // Issue #4534: stamp the proof face scalars for the fidelity stats
    // handler (readiness bp / force reason code / occurrence consistent).
    g_last_proof_readiness_bp.store(static_cast<std::int64_t>(p.readiness_bp),
                                    std::memory_order_relaxed);
    g_last_proof_force_reason_code.store(static_cast<std::int64_t>(p.force_reason_code),
                                         std::memory_order_relaxed);
    g_last_proof_occurrence_consistent.store(p.occurrence_consistent ? 1 : 0,
                                             std::memory_order_relaxed);
    return p;
}

// Issue #2854: stamp proof with explicit would_allow_commit + linear_ok
// (set by caller from the rebind + scan outcome). Ensures no success
// proof outlives a failed rebind on the same exit (#2854 AC2). The
// caller MUST bump type_linear_proof_stamped_after_rebind_total (success)
// or type_linear_proof_reject_after_rebind_fail_total (fail) separately
// so dashboards can distinguish ordered stamps from pre-#2854 stamps.
// Mirrors the existing live-stamp path (linear_root_count from post-remap
// collect via linear_or_dirty_roots_count_for_rebind; epoch + last-count
// gauges populated for Agent drift detect). Issue #2842: same goal truth
// freeze as the live path.
inline TypeLinearCommitProof build_type_linear_commit_proof_from_live_with_outcome(
    std::uint64_t current_epoch_or_defuse, bool explicit_would_allow_commit,
    bool explicit_linear_ok, std::uint64_t live_goal_count_hint = kProofLiveGoalCountHintAuto,
    std::uint64_t goal_fingerprint = 0, bool goal_truth_from_cs = false,
    std::uint32_t explicit_force_reason_code = static_cast<std::uint32_t>(-1)) noexcept {
    g_tls_stamp_last_look_rejected = false;
    TypeLinearCommitProof p{};
    p.readiness_bp = 0;
    p.force_reason_code = explicit_force_reason_code;
    // Issue #2854: explicit outcome overrides the live-state defaults.
    // linear_root_count still comes from the post-remap collect so AC1
    // (success proof linear_root_count matches post-remap collect) holds.
    p.would_allow_commit = explicit_would_allow_commit;
    p.linear_ok = explicit_linear_ok;
    p.occurrence_consistent = explicit_linear_ok;
    p.defuse_or_epoch_stamp = current_epoch_or_defuse;
    // Issue #4650: the remount-last-zero strip latch vetoes a green
    // explicit-outcome stamp (steal-complete / densify Phase-5). While the
    // latch is set the stripped face must stay stripped:
    // publish_last_proof_face(true,true) clears the latch AND rebinds the
    // green gen, so a later IR/JIT entry could ride the stripped face
    // (commit_readiness_live_policy no longer observes the latch). Refuse
    // the green BEFORE any stamp side effect - no epoch stamp, no counter,
    // no process-global Reject - and keep the latch set. The only retire is
    // commit_deferred_outermost_green_proof (a live commit_readiness allow,
    // #4011 / #4081).
    if (remount_last_zero_strip_latched() && explicit_would_allow_commit) {
        p.would_allow_commit = false;
        p.linear_ok = false;
        p.occurrence_consistent = false;
        p.force_reason_code = static_cast<std::uint32_t>(kRemountLastZeroForceReasonCode);
        p.schema = kTypeLinearCommitProofIssue;
        // Drop the face (would_allow/linear_ok=0, stamper unbound). A
        // (false,false) publish does NOT clear the latch (only a (true,true)
        // publish does) and does NOT rebind the green bind gen.
        publish_last_proof_face(false, false);
        // No proof was published: leave the stamped epoch at 0 and the outcome
        // Quiet so the depth==0 warm path does not read a leftover
        // "stamp + would_allow==0" as negative authority (#3510).
        g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
        g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeQuiet,
                                               std::memory_order_relaxed);
        // The caller reacts to the refused proof with its own outcome
        // publish; arm the one-shot veto so that publish stays Quiet.
        g_tls_remount_latched_green_veto = 1;
        // The #4534 scalar stamps: force_reason_code 17 is the Agent-visible
        // denial reason for the latched strip.
        g_last_proof_readiness_bp.store(static_cast<std::int64_t>(p.readiness_bp),
                                        std::memory_order_relaxed);
        g_last_proof_force_reason_code.store(static_cast<std::int64_t>(p.force_reason_code),
                                             std::memory_order_relaxed);
        g_last_proof_occurrence_consistent.store(p.occurrence_consistent ? 1 : 0,
                                                 std::memory_order_relaxed);
        g_tls_stamp_last_look_tc = nullptr;
        return p;
    }
    p.linear_root_count =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    auto truth =
        resolve_proof_goal_truth(live_goal_count_hint, goal_fingerprint, goal_truth_from_cs);
    // Issue #3091: stamp audit_mid same as the live-stamp path (TLS
    // boundary-noted mid preferred; fallback to g_last_stamped_audit_mid;
    // Soft / no boundary → 0). Same mid as the Typed trail / SE so Agent
    // joins via single mid across proof ↔ SE ↔ trail.
    p.audit_mid = g_tls_boundary_audit_noted
                      ? g_tls_boundary_audit_mid
                      : g_last_stamped_audit_mid.load(std::memory_order_relaxed);
    // Issue #2981: same-txn safety net — never leave a green proof when
    // #2704 hard face is latched and CS goals are empty (prefer CS
    // truth over gauge). Soft never enters the helper.
    if (p.would_allow_commit && occurrence_empty_after_fence_blocks_proof(truth.live_goal_count)) {
        p.would_allow_commit = false;
        p.linear_ok = false;
        p.occurrence_consistent = false;
        p.force_reason_code = 11; // occurrence_empty_after_fence
        g_type_linear_proof_reject_empty_after_fence_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Issue #2984: compact mismatch latches reject before Success trail.
    if (p.would_allow_commit && linear_compact_root_mismatch_blocks_proof()) {
        p.would_allow_commit = false;
        p.linear_ok = false;
        p.occurrence_consistent = false;
        p.force_reason_code = 3; // linear
    }
    // Issue #3346 AC1/AC2: last-look immediately before atomic last_proof
    // stores (outermost + densify Phase-5 + steal success). Soft/Off skip.
    if (p.would_allow_commit &&
        !stamp_last_look_live_matches(truth.live_goal_count, truth.goal_fingerprint,
                                      p.linear_root_count, p.audit_mid))
        reject_stamp_last_look_mismatch(p, truth);
    apply_proof_goal_truth(p, truth);
    reject_fingerprint_cap_overflow(p, truth);
    reject_stamper_live_goal_linear_root_mismatch(p);
    p.schema = kTypeLinearCommitProofIssue;
    // Last stamped linear_root for query / Agent drift detect (same as live path).
    g_last_proof_linear_root_count.store(p.linear_root_count, std::memory_order_relaxed);
    if (p.linear_root_count > 0 || p.live_goal_count > 0) {
        g_type_linear_commit_proof_counts_filled_total.fetch_add(1, std::memory_order_relaxed);
    }
    g_type_linear_commit_proof_stamped_total.fetch_add(1, std::memory_order_relaxed);
    stamp_type_linear_commit_proof(current_epoch_or_defuse);
    // Issue #2899: publish face bits for IR Move/Drop fast-path.
    publish_last_proof_face(p.would_allow_commit, p.linear_ok);
    // Issue #4534: stamp the proof face scalars (see the live builder).
    g_last_proof_readiness_bp.store(static_cast<std::int64_t>(p.readiness_bp),
                                    std::memory_order_relaxed);
    g_last_proof_force_reason_code.store(static_cast<std::int64_t>(p.force_reason_code),
                                         std::memory_order_relaxed);
    g_last_proof_occurrence_consistent.store(p.occurrence_consistent ? 1 : 0,
                                             std::memory_order_relaxed);
    g_tls_stamp_last_look_tc = nullptr;
    // Issue #4534: stamp the proof face scalars (same face as the live
    // path — explicit outcome overrides included).
    g_last_proof_readiness_bp.store(static_cast<std::int64_t>(p.readiness_bp),
                                    std::memory_order_relaxed);
    g_last_proof_force_reason_code.store(static_cast<std::int64_t>(p.force_reason_code),
                                         std::memory_order_relaxed);
    g_last_proof_occurrence_consistent.store(p.occurrence_consistent ? 1 : 0,
                                             std::memory_order_relaxed);
    return p;
}

// Issue #2984: post-arena-compact linear_root_count vs last proof.
// last==0 → return without collect (AC3). Mismatch: Soft observe;
// production/Full latch face + stamp reject (force_reason linear=3).
// Aligns with #2673 densify scan family (same linear-root consistency).
inline bool note_arena_compact_linear_root_consistency() noexcept {
    const auto last = last_proof_linear_root_count_v_read();
    if (last == 0)
        return false; // AC3: no extra collect
    g_linear_compact_root_check_total.fetch_add(1, std::memory_order_relaxed);
    const auto n =
        static_cast<std::uint64_t>(aura::compiler::linear_or_dirty_roots_count_for_rebind());
    if (n == last)
        return false;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (!hard) {
        g_linear_compact_root_mismatch_observe_total.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g_linear_compact_root_mismatch_total.fetch_add(1, std::memory_order_relaxed);
    g_linear_compact_root_mismatch_face.store(1, std::memory_order_relaxed);
    const auto epoch = last_type_linear_commit_proof_stamp_v_read();
    (void)build_type_linear_commit_proof_from_live_with_outcome(
        epoch == 0 ? 1 : epoch, /*would_allow=*/false, /*linear_ok=*/false,
        kProofLiveGoalCountHintAuto, 0, false, /*force_reason=*/3);
    publish_type_linear_proof_outcome(kTypeLinearProofOutcomeReject);
    return true;
}

// Issue #3227: post-compact / hot-update remount must re-bind linear
// proof before the next IR/JIT Move/Drop elision. Reuses #2984 compact
// consistency + the densify/steal invalidate_gen (#3032/#3063) so
// Agents see one face. Soft: #2984 observe-only. Production/Full: drop
// green face + advance gen until the next outermost
// publish_last_proof_face. Count-matched remaps still reject (root
// identities may have moved). No new query key.
// Issue #3448: last==0 is quiet only when there is no published green
// face. A green stamp with linear_root_count==0 (non-linear stamp, or
// stamp before roots were discovered) must still drop
// g_last_proof_would_allow_commit / g_last_proof_linear_ok under
// Production/Full so remount cannot keep Move/Drop elision green.
// Soft last==0 green does not hard-drop. No second proof model.
inline constexpr int kLinearPostMigrationProofRebindIssue = 3227;
inline constexpr int kLinearZeroRootGreenFaceDropIssue = 3448;
[[nodiscard]] inline bool rebind_linear_proof_after_root_migration() noexcept {
    const auto last = last_proof_linear_root_count_v_read();
    const bool green_face = g_last_proof_would_allow_commit.load(std::memory_order_relaxed) != 0 ||
                            g_last_proof_linear_ok.load(std::memory_order_relaxed) != 0;
    // last==0 && !green: still quiet (no extra collect). Issue #3448.
    if (last == 0 && !green_face)
        return false;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (last == 0) {
        // last==0 + green face. Soft/Off: no hard-drop (AC4). Production:
        // drop face + advance gen even though #2984 count-mismatch does
        // not fire (last==0). One extra live-root count so remount
        // introducing roots is observed; drop regardless of match.
        // Issue #3510-residual: face hygiene (next mutate re-proves via
        // wa==0 + invalidate_gen), NOT a typed-op reject — do not leave a
        // process-global stamped Reject that the depth==0 gate reads as
        // authority for unrelated warm evals. #3448 AC1 asserts the drop +
        // elision block, not outcome==Reject (mirror of the !mismatch
        // branch below).
        if (!hard)
            return false;
        (void)aura::compiler::linear_or_dirty_roots_count_for_rebind();
        g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
        g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
        g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
        g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
        g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeQuiet,
                                               std::memory_order_relaxed);
        // Issue #4080: arm remount-last-zero latch (force_reason 17).
        // Soft returned above. Do not publish Reject.
        g_remount_last_zero_strip_face.store(1, std::memory_order_release);
        return true;
    }
    const bool mismatch = note_arena_compact_linear_root_consistency();
    if (!hard)
        return mismatch;
    g_rehydrate_miss_invalidate_gen.fetch_add(1, std::memory_order_release);
    g_last_proof_would_allow_commit.store(0, std::memory_order_relaxed);
    g_last_proof_linear_ok.store(0, std::memory_order_relaxed);
    if (!mismatch) {
        // Issue #3510-residual: a successful remount with consistent roots
        // (no arena-compact mismatch) only invalidates the stale green face
        // so the NEXT mutate re-proves. It must not publish a process-global
        // stamped Reject: the #3510 depth==0 gate reads outcome==Reject /
        // (wa==0 && stamp!=0) as negative authority and would refuse every
        // later unrelated warm eval in the same batch process. The face drop
        // + invalidate_gen advance above are the actual elision protection
        // (#3227 AC1 asserts wa/lok dropped + gen advanced + elision blocked,
        // NOT outcome==Reject); clear the stale commit-proof stamp + quiet the
        // outcome so depth==0 stays Quiet. A real #2984 count mismatch is
        // still published by note_arena_compact_linear_root_consistency.
        g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
        g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeQuiet,
                                               std::memory_order_relaxed);
    }
    return true;
}

// Issue #3548: remount budget spent, remounted==0 → strip green face so
// a subsequent mutate cannot ride a prior last_proof_stamper_bound=1.
// Reuses reject_stamp_last_look_mismatch + reject_after_rebind_fail
// (no new metric). Soft/Off: observe via rehydrate-miss observe total
// (existing atomic), no reject.
inline constexpr int kRemountLastZeroStripIssue = 3548;
// Issue #4011: live commit_readiness must deny while the strip latch is set.
inline constexpr int kRemountLastZeroLivePolicyIssue = 4011;
inline void note_rebind_fail(std::string_view reason) noexcept {
    (void)reason; // "remount_last_zero"
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full)) {
        g_rehydrate_miss_invalidate_observe_total.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_type_linear_proof_reject_after_rebind_fail_total.fetch_add(1, std::memory_order_relaxed);
}
inline void strip_green_face_on_remount_last_zero() noexcept {
    note_rebind_fail("remount_last_zero");
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return;
    TypeLinearCommitProof p{};
    ProofGoalTruth truth{};
    reject_stamp_last_look_mismatch(p, truth);
    // Issue #3510-residual: this hygiene strip only invalidates a stale
    // green face so the NEXT mutate re-proves. It must not leave a
    // process-global stamped Reject behind: the #3510 depth==0 gate reads
    // outcome==Reject / (wa==0 && stamp!=0) as negative authority and
    // would refuse unrelated warm evals for the rest of the batch process.
    // The face drop + invalidate_gen advance (done above) is the actual
    // elision protection; clear the stamp + quiet the outcome so a later
    // depth==0 typed entry is not poisoned by this background hygiene.
    // #3548 AC1/AC2 only assert stamper_unbound + would_allow==0, so this
    // stays additive to those contracts.
    // Issue #3789: Quiet keeps depth==0 warm (#3510), but latch the strip
    // face so Agents polling evolution-snapshot / commit-health see deny
    // (would_allow=0 + force_reason 17), not Quiet-as-ok.
    g_last_type_linear_commit_proof_stamp.store(0, std::memory_order_relaxed);
    g_last_type_linear_proof_outcome.store(kTypeLinearProofOutcomeQuiet, std::memory_order_relaxed);
    g_remount_last_zero_strip_face.store(1, std::memory_order_release);
}

[[nodiscard]] inline std::int64_t commit_readiness_reason_code(std::string_view r) noexcept {
    if (r == "cone_truncate")
        return 9; // #2621
    if (r == "cone_outside_goal_drop")
        return 10; // #2703
    if (r == "occurrence_empty_after_fence")
        return 11; // #2704
    if (r == "auto_partial")
        return 6; // #2610
    if (r == "log_forces_partial")
        return 12; // #2851
    if (r == "empty_cs")
        return 5;
    if (r == "truncate")
        return 4;
    if (r == "linear")
        return 3;
    if (r == "blame")
        return 2;
    if (r == "solve")
        return 1;
    if (r == "cone_outside_goal_drop")
        return 10; // #2703 / #2716
    if (r == "occurrence_empty_after_fence")
        return 11; // #2704 / #2716
    if (r == "region_type_cross_talk")
        return 13; // #2847
    if (r == "required_type")
        return 14; // #2898
    if (r == "refined_drift")
        return 15; // #2911
    if (r == "pending_full_solve_residual")
        return ::aura::scale::kBits16; // #3031
    if (r == "remount_last_zero")
        return ::aura::scale::kSeventeen; // #3789 / #4011 (documented overlay code)
    return 0;                             // ok
}

// Issue #2716 / #2750: occurrence hard-face recover state (must be declared
// before commit_readiness uses them — inline header ODR-safe).
inline std::atomic<std::uint64_t> g_occurrence_hard_face_full_solve_recover_total{0};
// Issue #2750: true recover success/fail (distinct from #2716 reject-arm bump).
inline std::atomic<std::uint64_t> g_occurrence_hard_face_recover_success_total{0};
inline std::atomic<std::uint64_t> g_occurrence_hard_face_recover_fail_total{0};
// Issue #3108: post-recover re-gate on solve_status==0 (anti half-green after
// occurrence hard-face recover). The existing per-face guards
// (`if (recovered && in.solve_status != 0) recovered = false;`) are local;
// some fall-through paths (line 2406 direct `if` usage, future faces) may
// still allow recovered==true under CONFLICT/TIMEOUT. The
// `g_occurrence_recover_not_solved_total` counter tracks every time the
// re-gate forces a recovered->false flip, so production-soak /
// agent-self-modify gates can observe the half-green residual.
//
// Quiet path (no recover attempted) stays zero extra atomics: the bump
// lives inside the `if (recovered && in.solve_status != 0)` branch which
// is cold (only fires when a recover hook returns true under non-SOLVED).
inline constexpr int kOccurrenceRecoverNotSolvedIssue = 3108;
inline std::atomic<std::uint64_t> g_occurrence_recover_not_solved_total{0};
inline std::atomic<std::uint32_t> g_occurrence_recover_not_solved_wired{1};
// Issue #4174: recover×truncation-clear restore point. try_occurrence_hard_
// face_full_solve_recover() clears the CS truncation stamps BEFORE returning
// true; when commit_readiness then forces recovered=false (#3108 re-gate /
// other post-recover gate) the clear must not survive the reject — the
// rollback ABI restores the staged snapshot on the live commit TC and this
// counter counts every restore that actually fired (soak / Agent-visible
// half-clean residual). Quiet (no forced-false) stays zero extra atomics.
inline constexpr int kOccurrenceRecoverTruncationRollbackIssue = 4174;
inline std::atomic<std::uint64_t> g_occurrence_recover_truncation_rollback_total{0};
// Issue #2909: force-closure counters (must be before commit_readiness).
// Full definitions / accessors also live near #2703 face section.
inline std::atomic<std::uint64_t> g_cone_truncate_force_closure_attempt_total{0};
inline std::atomic<std::uint64_t> g_cone_truncate_force_closure_total{0};
inline std::atomic<std::uint64_t> g_cone_truncate_force_closure_reject_total{0};
inline std::atomic<std::uint32_t> g_cone_truncate_force_closure_wired{1};
// Issue #2962: Agent-facing residual of #2909 — recover must reach SOLVED
// (goals consistent); hard-reject force_reason cone_outside_goal_drop when
// recover fails or returns "success" without SOLVED (half-green close).
// Soft: observe only (no hard path). Quiet: no extra atomics beyond face loads.
inline constexpr int kConeOutsideGoalDropRecoverRejectIssue = 2962;
inline std::atomic<std::uint64_t> g_cone_outside_goal_drop_recover_ok_total{0};
inline std::atomic<std::uint64_t> g_cone_outside_goal_drop_reject_total{0};
inline std::atomic<std::uint32_t> g_cone_outside_goal_drop_recover_reject_wired{1};
// Issue #2911: unified refined-consistency face (must be before commit_readiness).
// Soft vs production decision table (#2911 AC6 — code comments only):
//   Soft + drift        → observe counter; allow
//   production/Full + drift → hard reject or full-solve recover
//   no refined activity → zero cost (face clear; no extra loads beyond faces)
inline constexpr int kRefinedConsistencyGateIssue = 2911;
inline std::atomic<std::uint8_t> g_refined_consistency_drift_face{0};
// Issue #3031: pending_full_solve / locality residual at composite commit.
// Quiet (count=0): no extra atomics beyond the two loads in drain.
// Soft: observe only. Production/Full: escalate then latch face on reject.
inline constexpr int kPendingFullSolveResidualIssue = 3031;
inline std::atomic<std::uint8_t> g_pending_full_solve_residual_face{0};
inline std::atomic<std::uint64_t> g_pending_full_solve_residual_last{0};
inline std::atomic<std::uint64_t> g_pending_full_solve_residual_observe_total{0};
inline std::atomic<std::uint64_t> g_pending_full_solve_residual_escalate_total{0};
inline std::atomic<std::uint64_t> g_pending_full_solve_residual_reject_total{0};
inline std::atomic<std::uint32_t> g_pending_full_solve_residual_wired{1};

[[nodiscard]] inline bool pending_full_solve_residual_face_hit() noexcept {
    // Issue #3316: acquire so a concurrent densify release-latch is visible
    // to grant / query:type (writer is note_pending_full_solve_residual).
    return g_pending_full_solve_residual_face.load(std::memory_order_acquire) != 0;
}
[[nodiscard]] inline std::uint64_t pending_full_solve_residual_last_v_read() noexcept {
    return g_pending_full_solve_residual_last.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t pending_full_solve_residual_observe_total_v_read() noexcept {
    return g_pending_full_solve_residual_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t pending_full_solve_residual_escalate_total_v_read() noexcept {
    return g_pending_full_solve_residual_escalate_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t pending_full_solve_residual_reject_total_v_read() noexcept {
    return g_pending_full_solve_residual_reject_total.load(std::memory_order_relaxed);
}
inline void reset_pending_full_solve_residual_for_test() noexcept {
    g_pending_full_solve_residual_face.store(0, std::memory_order_relaxed);
    g_pending_full_solve_residual_last.store(0, std::memory_order_relaxed);
    g_pending_full_solve_residual_observe_total.store(0, std::memory_order_relaxed);
    g_pending_full_solve_residual_escalate_total.store(0, std::memory_order_relaxed);
    g_pending_full_solve_residual_reject_total.store(0, std::memory_order_relaxed);
}
inline void note_pending_full_solve_residual(std::uint64_t n, bool hard) noexcept {
    g_pending_full_solve_residual_last.store(n, std::memory_order_relaxed);
    if (n == 0) {
        g_pending_full_solve_residual_face.store(0, std::memory_order_release);
        return;
    }
    if (hard)
        g_pending_full_solve_residual_face.store(1, std::memory_order_release);
}


// Issue #3794: Agent-face belt for #3788 partial Occurrence refined drift.
// Production/Full latch refuses grant_type_export_authority / commit_readiness
// until the next SDO with drifted_goals==0 clears it. Soft never latches
// (miss counters only — #3788 AC3). No new query key.
inline constexpr int kOccurrencePartialDriftGrantRefuseIssue = 3794;
inline std::atomic<std::uint8_t> g_occurrence_partial_drift_grant_refuse_face{0};
[[nodiscard]] inline bool occurrence_partial_drift_grant_refuse_face_hit() noexcept {
    return g_occurrence_partial_drift_grant_refuse_face.load(std::memory_order_acquire) != 0;
}
inline void note_occurrence_partial_drift_grant_refuse(bool hard) noexcept {
    if (hard)
        g_occurrence_partial_drift_grant_refuse_face.store(1, std::memory_order_release);
}
inline void clear_occurrence_partial_drift_grant_refuse() noexcept {
    g_occurrence_partial_drift_grant_refuse_face.store(0, std::memory_order_release);
}

// Issue #3237: query:type / type_export_is_authoritative residual gate.
// Production/Full latches pending_full_solve_residual_face; Soft never
// does (#3031). Quiet: one face load of 0. No production_defaults
// load (#3203 AC4). Callers already refused TIMEOUT via last-solve.
// Stamp lives on TypeChecker (kTypeExportFullAuditGateIssue).
[[nodiscard]] inline bool type_export_residual_faces_clear() noexcept {
    // Issue #3794: partial Occurrence drift refuse is the same residual
    // family as pending_full_solve for grant / query:type.
    return !pending_full_solve_residual_face_hit() &&
           !occurrence_partial_drift_grant_refuse_face_hit();
}

// Issue #3316: residual of #3237 under steal / densify interleave.
// grant_type_export_authority / type_export_is_authoritative resample
// the residual face under the same persist seqlock used by
// drain_pending_full_solve_before_commit / densify (#3225). Odd seq
// (write in flight), seq change mid-sample, or either face sample set
// → treat as residual (refuse grant / not-authoritative). Soft: seq
// stays 0 even and face never latches → both samples 0. No new counter
// / query key. Reuses force_reason 16 on the persist residual path.
inline constexpr int kTypeExportAuthorityRaceIssue = 3316;
[[nodiscard]] inline bool type_export_residual_faces_stable() noexcept {
    const auto s0 = g_occurrence_persist_seq.load(std::memory_order_acquire);
    if ((s0 & 1ull) != 0)
        return false;
    const auto f0 = g_pending_full_solve_residual_face.load(std::memory_order_acquire);
    const auto d0 = g_occurrence_partial_drift_grant_refuse_face.load(std::memory_order_acquire);
    aura::util::thread_fence(std::memory_order_acquire);
    const auto f1 = g_pending_full_solve_residual_face.load(std::memory_order_acquire);
    const auto d1 = g_occurrence_partial_drift_grant_refuse_face.load(std::memory_order_acquire);
    const auto s1 = g_occurrence_persist_seq.load(std::memory_order_acquire);
    if (s0 != s1 || (s1 & 1ull) != 0)
        return false;
    // Issue #3794: partial-drift grant-refuse must stay clear across sample.
    return f0 == 0 && f1 == 0 && d0 == 0 && d1 == 0;
}
inline std::atomic<std::uint64_t> g_refined_consistency_observe_total{0};
inline std::atomic<std::uint64_t> g_refined_consistency_reject_total{0};
inline std::atomic<std::uint64_t> g_refined_consistency_recover_total{0};
inline std::atomic<std::uint32_t> g_refined_consistency_wired{1};
// Issue #3294: Soft query:type export refused without an outermost success
// face (residual of #3203/#3237 — Soft TIMEOUT "recovered" by a later local
// SOLVED must still refuse). Soft observe counter only; production/Full
// refuse via existing delta_timeout_reject_total / clear authority. Quiet
// SOLVED outermost: zero extra (one bool load, no bump).
inline std::atomic<std::uint64_t> g_type_export_soft_refuse_observe_total{0};
inline std::atomic<std::uint32_t> g_type_export_soft_refuse_wired{1};
[[nodiscard]] inline std::uint64_t type_export_soft_refuse_observe_v_read() noexcept {
    return g_type_export_soft_refuse_observe_total.load(std::memory_order_relaxed);
}
inline void reset_type_export_soft_refuse_for_test() noexcept {
    g_type_export_soft_refuse_observe_total.store(0, std::memory_order_relaxed);
}
// Issue #3380: occurrence full-solve recover is bound to the commit
// TypeChecker used by persist (no process-global fn/ctx slot — that
// was last-TC-wins: a stack TypeChecker built in
// run_post_mutate_typecheck_no_lock / steal × dual-Evaluator would
// overwrite the slot and a vacuous SOLVED on the wrong CS would clear
// the victim's faces — half-green close of #2962).
//
// Recover call sites in commit_readiness() now invoke a C ABI that
// looks up the live commit TC via the Evaluator TLS handle
// (g_tls_audit_commit_readiness_evaluator — set at outermost
// enter_mutation_boundary, cleared at outermost exit; same shape as
// #3379's live_policy fill bridge). nullptr / no TLS → treat as
// recover fail (AC2: hard-reject face, never silent green).
//
// Header stays TypeChecker-free (C ABI in evaluator_mutation_boundary.cpp
// owns the cast + recover fn call — same separation as #3170/#3379).
// File-scope decls (above the namespace) — tests call the unmangled names.
// Forward decls — defined later with face counter clear helpers (#2703/#2704/#2847).
inline void clear_cone_outside_goal_drop_for_test() noexcept;
inline void clear_partial_cone_truncate_for_test() noexcept;
inline void clear_occurrence_empty_after_fence_for_test() noexcept;
[[nodiscard]] inline bool region_type_cross_talk_face_hit() noexcept;

// Pure decision table (AC5: identical inputs → identical output; no atomics).
// Issue #4170: mutable-by-value body of commit_readiness — the post-recover
// re-sample refreshes solve_status in place ahead of each #3108 re-gate (a
// const-reference parameter gated real recover on the stale pre-recover
// snapshot — false reject). By-value parameter: callers' input is never
// mutated; #2728's pinned commit_readiness signature stays intact below.
[[nodiscard]] inline CommitReadiness commit_readiness_mutable(CommitReadinessInput in) noexcept {
    CommitReadiness r;
    auto set = [&](std::string_view reason, bool allow, std::uint32_t bp) {
        r.force_reason = reason;
        r.force_reason_code = commit_readiness_reason_code(reason);
        r.would_allow_commit = allow;
        r.readiness_bp = bp;
    };

    // 1) empty_cs — expected_partial (or #2610 auto) + empty CS (#2345 / #2509).
    // Auto path uses force_reason "auto_partial" when soft so Agents can
    // distinguish under-marked cone from explicit expected_partial.
    const bool expected_eff = in.expected_partial || in.auto_partial_from_cone;
    if (expected_eff && !in.cs_has_work) {
        if (in.empty_cs_hard)
            return (
                set(in.auto_partial_from_cone && !in.expected_partial ? "auto_partial" : "empty_cs",
                    false, 0),
                r);
        // Soft observe: auto path uses distinct reason; explicit keeps empty_cs.
        if (in.auto_partial_from_cone && !in.expected_partial)
            return (set("auto_partial", true, 7400), r);
        return (set("empty_cs", true, 7500), r); // Soft observe
    }

    // 2) truncate — truncated reverify without full-solve recover (#2458)
    //    OR partial cone truncate (#2621 / #2560 soft|hard overflow).
    //    cone_truncate reason when only cone truncated (not reverify).
    //
    // Issue #2909 / #2962: production/Full + cone truncate + outside-If
    // goal drop must force one full-solve recover (#2750 hook) before hard
    // reject. Recover success allows commit only when SOLVED
    // (solve_status==0) — #2962 residual half-green close (recover that
    // reports true but leaves CONFLICT/TIMEOUT is force-rejected with
    // force_reason cone_outside_goal_drop, Agent-visible code 10).
    // Soft: observe only. Quiet (no outside drop): keep prior cone_truncate
    // hard reject without extra recover cost when truncate_hard.
    //
    // Soft vs production decision table (#2962 AC2 / #2909 AC6):
    //   Soft + truncate + outside drop  → Soft observe (cone_truncate allow)
    //   production/Full + truncate + outside + recover SOLVED → allow (ok path)
    //   production/Full + truncate + outside + recover fail/non-SOLVED
    //       → hard-reject force_reason cone_outside_goal_drop
    //   no truncate / no outside drop → zero extra recover (quiet)
    const bool trunc_face =
        (in.truncated_reverify && !in.truncated_full_solve_recovered) || in.partial_cone_truncated;
    if (trunc_face) {
        const bool cone_only = in.partial_cone_truncated &&
                               !(in.truncated_reverify && !in.truncated_full_solve_recovered);
        const std::string_view reason = cone_only ? "cone_truncate" : "truncate";
        const bool hard = in.truncate_hard || in.occurrence_face_hard;
        const bool outside_drop =
            in.cone_outside_goal_drop_face || (hard && cone_outside_goal_drop_total_v_read() > 0);
        if (hard && outside_drop) {
            // Force-closure recover path (#2909) + SOLVED gate (#2962) +
            // #3380 (live commit TC binding — no process-global fn/ctx).
            g_cone_truncate_force_closure_attempt_total.fetch_add(1, std::memory_order_relaxed);
            // Recover is invoked on the commit TC bound to the current
            // Evaluator TLS handle (set at outermost enter, cleared at
            // outermost exit per #3379). nullptr / no TLS → recover fail
            // (AC2: hard-reject face, never silent green). #2962 SOLVED
            // gate: try_occurrence_hard_face_full_solve_recover() returns
            // true only when its solve() returned SOLVED — no need to
            // re-sample a possibly-stale in.solve_status here.
            bool recovered = aura_typed_audit_try_occurrence_hard_face_full_solve_recover();
            // Issue #4170: recover SOLVED now stamps last_delta_solve_status_ =
            // SOLVED on the live commit TC, so the pre-recover in.solve_status
            // snapshot is stale for the live path — a real full-solve recover
            // after a TIMEOUT/CONFLICT delta solve was hard-rejected here
            // (false reject). Re-sample the live status; hermetic override /
            // no live TC keep the snapshot (0xFF sentinel) so the #3108
            // fail-closed semantics are unchanged. With the stamp, recover
            // true on the live path implies stamped SOLVED — the forced-false
            // branch below can no longer follow the recover-side truncation
            // clear (the issue's half-clean CS asymmetry is closed).
            if (const auto live_status = aura_typed_audit_recover_live_solve_status();
                live_status != kAuraTypedAuditSolveStatusUnknown)
                in.solve_status = live_status;
            // Issue #3108: re-gate recover on solve_status==SOLVED (0).
            // Restored 2026-09-02: dropping this re-gate broke #2962 AC1
            // (override recover "success" under CONFLICT must hard-reject,
            // never silent green) — see CI test_occurrence_coercion_batch.
            if (recovered && in.solve_status != 0) {
                g_occurrence_recover_not_solved_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #4174: recover-true already cleared the CS truncation
                // stamps inside try_occurrence_hard_face_full_solve_recover —
                // a forced-false here must not leave that half-clean state
                // behind the reject. Roll the staged snapshot back so the
                // retry observes a consistently latched CS.
                if (aura_typed_audit_recover_truncation_rollback())
                    g_occurrence_recover_truncation_rollback_total.fetch_add(
                        1, std::memory_order_relaxed);
                recovered = false;
            }
            if (recovered) {
                g_cone_truncate_force_closure_total.fetch_add(1, std::memory_order_relaxed);
                g_occurrence_hard_face_recover_success_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                g_cone_outside_goal_drop_recover_ok_total.fetch_add(1, std::memory_order_relaxed);
                // Consume truncate + outside-drop so re-entry is clean.
                clear_partial_cone_truncate_for_test();
                clear_cone_outside_goal_drop_for_test();
                // Fall through to later faces / ok (recovered SOLVED).
            } else {
                g_cone_truncate_force_closure_reject_total.fetch_add(1, std::memory_order_relaxed);
                g_occurrence_hard_face_recover_fail_total.fetch_add(1, std::memory_order_relaxed);
                g_cone_outside_goal_drop_reject_total.fetch_add(1, std::memory_order_relaxed);
                return (set("cone_outside_goal_drop", false, 800), r);
            }
        } else if (in.truncate_hard) {
            return (set(reason, false, ::aura::scale::kThousand), r);
        } else {
            return (set(reason, true, 7000), r); // Soft observe
        }
    }

    // 3) linear — escape / invariant fail (#2108).
    if (!in.linear_ok) {
        if (in.linear_hard)
            return (set("linear", false, ::aura::scale::kFiveHundred), r);
        return (set("linear", true, 5500), r); // Soft observe
    }

    // 4) blame — incomplete blame chain (#2221).
    if (!in.blame_ok) {
        if (in.blame_hard)
            return (set("blame", false, 1500), r);
        return (set("blame", true, ::aura::scale::kFiveThousand), r); // Soft observe
    }

    // 5) solve — CONFLICT / TIMEOUT (not SOLVED).
    // Issue #4786: carry the provenance of the deny so the admission
    // consumer can tell an unretirable no-TC posture from a real
    // live-TC solve deny (see commit_readiness_admit_exempted).
    if (in.solve_status != 0) {
        const auto bp = in.solve_status == 2 ? 2000u : 2500u;
        set("solve", false, bp);
        r.solve_from_missing_authority = in.solve_status_missing_authority;
        return r;
    }

    // 6) Issue #2716 / #2750: occurrence hard-faces. When production/Full
    // + face counters advanced, try one full ConstraintSystem::solve()
    // recover (hook) before hard-reject. Soft / baseline=0: counter-only
    // (no full solve — preserves #2703/#2704 Soft ergonomics).
    // Issue #2909: re-check live face atomics — step 2 force-closure may
    // already have consumed truncate+outside-drop faces (avoid double solve).
    if (in.occurrence_face_hard) {
        const bool cone_face =
            in.cone_outside_goal_drop_face && cone_outside_goal_drop_total_v_read() > 0;
        const bool empty_face =
            in.occurrence_empty_after_fence_face && occurrence_empty_after_fence_total_v_read() > 0;
        if (cone_face || empty_face) {
            // Issue #2750: Option A recover half — one full solve on the
            // commit TC bound to the current Evaluator TLS (#3380 — no
            // process-global fn/ctx slot; last-TC-wins was a half-green
            // close of #2962 under steal × dual-Evaluator). Quiet path
            // (no face) never reaches here → zero extra solve cost.
            bool recovered = aura_typed_audit_try_occurrence_hard_face_full_solve_recover();
            // Issue #4170: re-sample post-recover live solve status (see step
            // 2); sentinel keeps the #3108 snapshot for override / no-TC paths.
            if (const auto live_status = aura_typed_audit_recover_live_solve_status();
                live_status != kAuraTypedAuditSolveStatusUnknown)
                in.solve_status = live_status;
            // Issue #3108: second re-gate (cone/empty hard-face recover).
            if (recovered && in.solve_status != 0) {
                g_occurrence_recover_not_solved_total.fetch_add(1, std::memory_order_relaxed);
                // Issue #4174: same truncation-clear rollback as step 2 — the
                // cone/empty recover cleared the stamps before returning true.
                if (aura_typed_audit_recover_truncation_rollback())
                    g_occurrence_recover_truncation_rollback_total.fetch_add(
                        1, std::memory_order_relaxed);
                recovered = false;
            }
            if (recovered) {
                g_occurrence_hard_face_recover_success_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                if (cone_face)
                    g_cone_outside_goal_drop_recover_ok_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                // Consume faces so re-entry does not immediately re-reject.
                clear_cone_outside_goal_drop_for_test();
                clear_occurrence_empty_after_fence_for_test();
                // Fall through to step 7 region face / ok (recovered).
            } else {
                g_occurrence_hard_face_recover_fail_total.fetch_add(1, std::memory_order_relaxed);
                if (cone_face) {
                    // Issue #2962: Agent-facing reject total (outside-drop face).
                    g_cone_outside_goal_drop_reject_total.fetch_add(1, std::memory_order_relaxed);
                    return (set("cone_outside_goal_drop", false, 800), r);
                }
                return (set("occurrence_empty_after_fence", false, 850), r);
            }
        }
    }

    // 6b) Issue #2847: region type/occurrence cross-talk under concurrent
    // admit. production/Full + face latch → hard reject. Soft leaves
    // face unset (observe-only via note_region_type_cross_talk(false)).
    if (in.occurrence_face_hard && in.region_type_cross_talk_face) {
        return (set("region_type_cross_talk", false, 900), r);
    }

    // 6c) Issue #2911: unified refined-consistency hard gate.
    // Production/Full + refined drift (explicit latch or multi-face
    // refined signals) → one full-solve recover (#2750 hook) or hard
    // reject with force_reason refined_drift (code 15). Soft: observe
    // only (would_allow_commit stays true when refined_consistency_hard
    // is false). Quiet: face clear → zero cost (no recover attempt).
    if (in.refined_consistency_hard && in.refined_consistency_drift) {
        // #3380: recover is bound to the live commit TC (C ABI looks up
        // the Evaluator TLS handle + commit_type_checker_handle). AC2:
        // nullptr / no TLS → recover fn returns false → hard reject with
        // force_reason refined_drift (code 15).
        bool recovered = aura_typed_audit_try_occurrence_hard_face_full_solve_recover();
        // Issue #4170: re-sample post-recover live solve status (see step 2);
        // sentinel keeps the #3108 snapshot for override / no-TC paths.
        if (const auto live_status = aura_typed_audit_recover_live_solve_status();
            live_status != kAuraTypedAuditSolveStatusUnknown)
            in.solve_status = live_status;
        // Issue #3623: #3108 SOLVED re-gate — same two lines as cone
        // (step 2) and cone/empty (step 6). The refined_drift face
        // recovered in #2911 without the override-recover re-gate, so a
        // CONFLICT/TIMEOUT recover that still reported true could stamp
        // would_allow_commit. Asymmetric fail-closed after #3108.
        if (recovered && in.solve_status != 0) {
            g_occurrence_recover_not_solved_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #4174: same truncation-clear rollback as step 2 / step 6 —
            // the refined_drift recover cleared the stamps before returning
            // true; the forced-false reject must not keep them cleared.
            if (aura_typed_audit_recover_truncation_rollback())
                g_occurrence_recover_truncation_rollback_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
            recovered = false;
        }
        if (recovered) {
            g_refined_consistency_recover_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_hard_face_recover_success_total.fetch_add(1, std::memory_order_relaxed);
            g_refined_consistency_drift_face.store(0, std::memory_order_relaxed);
            // Fall through to ok (recovered refined scheme).
        } else {
            g_refined_consistency_reject_total.fetch_add(1, std::memory_order_relaxed);
            g_occurrence_hard_face_recover_fail_total.fetch_add(1, std::memory_order_relaxed);
            return (set("refined_drift", false, 750), r);
        }
    } else if (!in.refined_consistency_hard && in.refined_consistency_drift) {
        // Soft observe path (hermetic tests may set drift without hard).
        g_refined_consistency_observe_total.fetch_add(1, std::memory_order_relaxed);
        // Allow commit under Soft.
    }

    // Issue #4011: remount-last-zero strip is not Quiet-as-ok.
    // Reuses documented force_reason 17. Do not stamp Reject (#3510).
    if (in.remount_last_zero_strip) {
        if (in.pending_full_solve_hard || in.occurrence_face_hard)
            return (set("remount_last_zero", false, 700), r);
        return (set("remount_last_zero", true, 7200), r);
    }

    // 6d) Issue #3031: pending_full_solve / locality residual.
    // Production/Full + residual face → hard-reject (escalate already
    // attempted at composite drain). Soft: observe allow.
    // Quiet: residual flag false → zero extra.
    if (in.pending_full_solve_residual) {
        if (in.pending_full_solve_hard)
            return (set("pending_full_solve_residual", false, 700), r);
        return (set("pending_full_solve_residual", true, 7200), r);
    }

    // 7) ok — clean SOLVED + linear + blame + !truncated + no face hit.
    return (set("ok", true, ::aura::scale::kTenThousand), r);
}

// Issue #4170: thin by-value delegate — the pinned #2728/#3108/#3623 contract
// surface keeps the original commit_readiness signature and call sites while
// the recover re-sample mutates its own by-value copy (see
// commit_readiness_mutable above).
[[nodiscard]] inline CommitReadiness commit_readiness(const CommitReadinessInput& in) noexcept {
    return commit_readiness_mutable(in);
}

// Fill hard flags from live audit process state (still pure w.r.t. inputs
// once copied; callers that want hermetic tests pass CommitReadinessInput
// directly without this helper).
// Issue #2716 / #2750 recover counters + hook live above commit_readiness.
[[nodiscard]] inline CommitReadinessInput commit_readiness_live_policy() noexcept {
    CommitReadinessInput in;
    // Issue #3347: remirror residual CastOp persist BEFORE auto_partial /
    // empty_cs faces. Single-boundary / lockless readiness skipped the
    // #3228 force (only composite + selective dirty-txn). Soft / empty
    // persist → 0 extra. Pending latch (C ABI n>0, not yet re-inferred)
    // drives auto_partial so empty CS hard-rejects until infer_flat_partial
    // clears it. Last cone staying nonempty after infer must not latch
    // forever — remirror n==0 once nodes are already in cone. Issue #4154:
    // that remirror now also latches the #3031 face itself when the
    // persist span was nonempty, added==0, and no persist site is still
    // durably marked (SOA columnar dirty rebuild / IR-only site) — the
    // pending_full_solve_residual read below denies before remutate
    // commit until a successful remirror or full re-infer.
    (void)aura_force_residual_castop_undermark_into_cone();
    if (aura_residual_castop_undermark_pending())
        in.auto_partial_from_cone = true;
    const bool prod = production_defaults_active();
    const bool full = get_strategy() == AuditStrategy::Full;
    in.empty_cs_hard = composite_empty_cs_hard_reject_enabled();
    // Issue #2621: cone truncate uses same hard family as #2458 truncate +
    // AURA_PARTIAL_CONE_COMMIT_HARD.
    in.truncate_hard = truncate_commit_hard_enabled() || partial_cone_commit_hard_enabled();
    // Linear escape + blame-complete hard under production / Full (lineage).
    in.linear_hard = prod || full;
    in.blame_hard = prod || full;
    // Live last partial cone truncate stamp (#2621 / #2560).
    in.partial_cone_truncated = last_partial_cone_truncated();
    // Issue #2716: occurrence hard-faces (active wiring). Under
    // production / Full, capture the face counter values. The
    // active branch in commit_readiness rejects when the face has
    // fired (counter > 0 — i.e., face has been bumped since the
    // last clear). Soft path leaves occurrence_face_hard=false so
    // the counter-only path stays metric (no reject, no full-solve
    // — preserves the existing Soft ergonomics from #2703 / #2704).
    // Per AC3: quiet path costs 2 atomics on prod/Full when
    // neither face has fired. No extra atomics when not in
    // prod/Full.
    const bool face_hard = prod || full;
    in.occurrence_face_hard = face_hard;
    // Issue #2911: refined-consistency hard under same production/Full face.
    in.refined_consistency_hard = face_hard;
    // Issue #3031: pending_full_solve residual face.
    in.pending_full_solve_hard = face_hard;
    // Issue #3794: fold partial-drift grant-refuse into the existing
    // pending_full_solve residual reject arm (would_allow_commit=false).
    in.pending_full_solve_residual =
        pending_full_solve_residual_face_hit() || occurrence_partial_drift_grant_refuse_face_hit();
    // Issue #4011: remount-last-zero strip is not Quiet-as-ok on live
    // policy. Soft/Off skip (production_hard_face_active false).
    if (production_hard_face_active() && remount_last_zero_strip_face_v_read() != 0)
        in.remount_last_zero_strip = true;
    if (face_hard) {
        in.cone_outside_goal_drop_face = (cone_outside_goal_drop_total_v_read() > 0);
        in.occurrence_empty_after_fence_face = (occurrence_empty_after_fence_total_v_read() > 0);
        // Issue #2847: region type cross-talk face latch.
        in.region_type_cross_talk_face = region_type_cross_talk_face_hit();
        // Issue #2911: unified refined drift — explicit latch OR multi-face
        // refined signals (e.g. occurrence empty after fence + outside drop).
        // Quiet: all clear → refined_consistency_drift stays false (zero cost
        // beyond the face loads already paid above).
        int refined_hits = 0;
        if (g_refined_consistency_drift_face.load(std::memory_order_relaxed) != 0)
            refined_hits = 2; // explicit latch always enough
        else {
            if (in.cone_outside_goal_drop_face)
                ++refined_hits;
            if (in.occurrence_empty_after_fence_face)
                ++refined_hits;
        }
        in.refined_consistency_drift = refined_hits >= 2;
        // Issue #2716: face-hit observe counter (not true recover).
        // #2750 moves true recover success to recover_success_total.
        if (in.cone_outside_goal_drop_face || in.occurrence_empty_after_fence_face) {
            g_occurrence_hard_face_full_solve_recover_total.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Issue #3379: fill from live TypeChecker when a current Evaluator
    // with live commit TC is in TLS. Quiet (no TLS) → keep today's
    // face-only fill (no extra CS walk). Soft path: TLS slot is read
    // here too — production never depends on a hidden field.
    if (g_tls_audit_commit_readiness_evaluator != nullptr) {
        aura_typed_audit_fill_from_live_tc(g_tls_audit_commit_readiness_evaluator, &in);
    } else if (prod || full) {
        // Issue #3414: no live commit TC. Default solve_status=0 (SOLVED)
        // is not authority. Deny via existing "solve" (TIMEOUT-class)
        // unless last proof is Stamped AND invalidate_gen==green_bind_gen
        // AND pending/cone/refined faces are already clear (those faces
        // keep their own force_reason — do not overwrite with "solve").
        // Soft/Off skips this arm (no extra CS walk). Two relaxed loads
        // + two acquire/relaxed gen loads; no ConstraintSystem walk.
        const auto outcome = g_last_type_linear_proof_outcome.load(std::memory_order_relaxed);
        const bool stamped = outcome == kTypeLinearProofOutcomeStamped;
        const bool gen_ok = g_rehydrate_miss_invalidate_gen.load(std::memory_order_acquire) ==
                            g_rehydrate_miss_green_bind_gen.load(std::memory_order_relaxed);
        const bool faces_clear =
            !in.pending_full_solve_residual && !in.cone_outside_goal_drop_face &&
            !in.occurrence_empty_after_fence_face && !in.refined_consistency_drift &&
            !in.region_type_cross_talk_face && !in.remount_last_zero_strip;
        if (faces_clear && !(stamped && gen_ok) && in.solve_status == 0) {
            in.solve_status = 2; // TIMEOUT-class → commit_readiness "solve"
            // Issue #4786: mark the provenance — this deny has no live TC
            // behind it and no caller-side path that can retire it.
            in.solve_status_missing_authority = true;
        }
    }
    return in;
}

[[nodiscard]] inline std::uint64_t occurrence_hard_face_recover_success_total_v_read() noexcept {
    return g_occurrence_hard_face_recover_success_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_hard_face_recover_fail_total_v_read() noexcept {
    return g_occurrence_hard_face_recover_fail_total.load(std::memory_order_relaxed);
}

// Issue #2145: Agent-stable deny reason (mirror #2076 format_deny_reason shape).
// Shape: "invariant-denied: <kind> tenant=<id> op=<op>"
[[nodiscard]] inline std::string
format_invariant_deny_reason(std::string_view kind, std::uint64_t tenant_id, std::string_view op) {
    return std::format("invariant-denied: {} tenant={} op={}", kind, tenant_id, op);
}

[[nodiscard]] inline MutationKind classify_kind(std::string_view op) noexcept {
    if (op.empty())
        return MutationKind::Unknown;
    if (op.find("aot-hotupdate") != std::string_view::npos ||
        op.find("aot_hotupdate") != std::string_view::npos)
        return MutationKind::AotHotUpdate;
    if (op.find("jit-") != std::string_view::npos || op.find("jit_") != std::string_view::npos)
        return MutationKind::JitHotpath;
    if (op.find("hygiene") != std::string_view::npos || op.find("macro") != std::string_view::npos)
        return MutationKind::MacroHygiene;
    if (op.find("replace-type") != std::string_view::npos || op == "replace-type")
        return MutationKind::ReplaceType;
    if (op.find("replace-value") != std::string_view::npos || op == "replace-value")
        return MutationKind::ReplaceValue;
    if (op.find("record-patch") != std::string_view::npos || op == "record-patch")
        return MutationKind::RecordPatch;
    if (op == "structural" || op.find("mutate") != std::string_view::npos)
        return MutationKind::Structural;
    return MutationKind::Other;
}

[[nodiscard]] inline std::uint64_t next_audit_mutation_id() noexcept {
    return g_typed_mutation_audit_counters.audit_mutation_id_gen.fetch_add(
               1, std::memory_order_relaxed) +
           1;
}

// Issue #3964: production outermost session mid must not equal the
// process-global Mutation epoch (two Evaluators in the same epoch would
// revoke each other). Mix epoch × Evaluator* × a process gen. Soft never
// calls this. Mid 0 is still refuse; never mint 1 as a phantom.
inline constexpr int kSessionMidPerEvaluatorIssue = 3964;
inline std::atomic<std::uint64_t> g_session_audit_mid_gen{0};

[[nodiscard]] inline std::uint64_t mint_session_audit_mid(std::uint64_t epoch,
                                                          const void* eval) noexcept {
    const auto n = g_session_audit_mid_gen.fetch_add(1, std::memory_order_relaxed) + 1;
    auto h = epoch;
    h ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(eval));
    h ^= n * 0x9E3779B97F4A7C15ULL;
    if (h == 0 || h == epoch)
        h = epoch ^ ((n << 1) | 1u);
    if (h == 0)
        h = n | 1u;
    return h;
}

// Issue #3066: single join mid for composite / lockless batch so typed
// deny + SE trail share last_stamped_audit_mid. Soft / quiet: no extra.
// #4241: block moved above peek/resolve — peek reads the composite pin
// first, exactly like join_audit_and_se_mid, so a read-style caller
// observes the same mid resolve would return.
inline constexpr int kCompositeAuditSeJoinIssue = 3066;
inline thread_local std::uint64_t g_tls_composite_batch_join_mid = 0;
inline std::atomic<std::uint64_t> g_last_composite_batch_join_mid{0};
inline std::atomic<std::uint64_t> g_composite_batch_join_pin_total{0};
inline std::atomic<std::uint64_t> g_composite_batch_se_join_total{0};
inline std::atomic<std::uint32_t> g_composite_audit_se_join_wired{1};

// Issue #4241: read-style mid resolution — pure join read with ZERO side
// effects on the production/Full refuse face (no ring/WAL row, no refuse
// counters, no TLS flips). Cascade mirrors join_audit_and_se_mid exactly
// (composite pin → caller → boundary noted → Mutation epoch) so a peek
// caller observes the same mid resolve would return; when everything
// upstream is zero peek returns 0 SILENTLY and the caller owns the
// zero-side-effect decide (require_effect fails closed without writing a
// durable mid-fallback-refused row for a probe that never mutated —
// pre-Guard / session-less probes at #3966). Commit/deny faces call
// resolve_audit_mutation_id, which wraps peek and owns the refuse emit
// (#2836/#3054). Soft / Sampled: last-resort process-origin stamp,
// identical to resolve (gen counter + fresh id).
[[nodiscard]] inline std::uint64_t peek_audit_mutation_id(std::uint64_t caller_mid = 0) noexcept {
    if (g_tls_composite_batch_join_mid != 0)
        return g_tls_composite_batch_join_mid;
    if (caller_mid != 0)
        return caller_mid;
    if (g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0)
        return g_tls_boundary_audit_mid;
    // Issue #3296: Mutation epoch beats refuse — the WorkspaceEpoch join key
    // (#2149). Quota mid stays out of this cascade. Same leg resolve used
    // before the #4241 split; peek now owns caller → boundary → epoch.
    const auto ep = ::aura::core::current_mutation_epoch();
    if (ep != 0)
        return ep;
    const bool hard_deny_eligible =
        production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard_deny_eligible)
        return 0; // refuse face (#4241) — peek is silent; the emit belongs to resolve
    g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.fetch_add(
        1, std::memory_order_relaxed);
    return next_audit_mutation_id();
}

// Issue #2493: canonical mid resolution for audit paths that did not
// thread a caller mid. Preference order (mirrors #2384 require_effect
// stamping so SE ↔ TypedMutationAudit ↔ grant epoch stay joined):
//   1. caller mid when non-zero
//   2. current_mutation_epoch() when non-zero  (WorkspaceEpoch Mutation — #2149)
//   3. ResourceQuota host mid when set
//   4. Soft/Sampled only: next_audit_mutation_id() last-resort join stamp
//      (process-origin); bumps audit_mid_fallback_gen_total.
// Issue #2836: under production_defaults_active() || Full, step 4 is
// absolute zero-tolerance — refuse process-origin stamp (return 0) and
// bump audit_mid_fallback_refused_total. Supersedes #2635 rate-based
// resolve-time hard-deny (SLO gate remains on schedule admission #2630).
// Soft / Sampled keep Soft fallback (#2493 AC4, #2635 AC3, #2836 AC2).
// #2636 note: AuditStrategy has {Off, Sampled, Full} only — no Strict enum.
// Issue #4241: the cascade (and the Soft stamp) live in
// peek_audit_mutation_id above — single SSOT, no second model. resolve
// adds ONLY the commit/deny-face refuse emit on top. Read-style faces
// call peek directly and stay silent: mid resolution must not emit a
// durable SE before the caller's zero-side-effect decide (require_effect
// fail-closed probe, #4241 AC1).
[[nodiscard]] inline std::uint64_t
resolve_audit_mutation_id(std::uint64_t caller_mid = 0) noexcept {
    const auto mid = peek_audit_mutation_id(caller_mid);
    if (mid != 0)
        return mid;
    // Issue #2836 / #2635 lineage: production mid-fallback absolute
    // zero-tolerance — peek returned 0, so this is the production/Full
    // face with every upstream mid zero. Absolute refuse: no
    // process-origin join stamp into the trail. Callers treat mid==0 as
    // deny / re-stamp or surface "mid-fallback-refused" (#2836 AC4).
    // Distinct refuse metric — does NOT bump audit_mid_fallback_gen_total
    // (#2836 AC1).
    g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.fetch_add(
        1, std::memory_order_relaxed);
    // Issue #3054: exactly one joinable SE (ring + WAL when enabled).
    // Soft never reaches this branch. TLS suppresses nested re-resolve.
    // Issue #4241: epoch is 0 here by construction (peek already consumed
    // any non-zero epoch), same value the pre-split emit used.
    if (!g_tls_mid_fallback_refuse_se_emitted) {
        g_tls_mid_fallback_refuse_se_emitted = true;
        using ::aura::core::security_event::g_security_event_ring;
        using ::aura::core::security_event::SecurityEventKind;
        using ::aura::core::security_event_wal::emit_security_event_durable;
        const auto tenant = audit_se_join_tenant_id();
        if (tenant == 0)
            g_typed_mutation_audit_counters.process_se_tenant_unset_total.fetch_add(
                1, std::memory_order_relaxed);
        emit_security_event_durable(SecurityEventKind::InvariantFail, tenant,
                                    /*mid=*/0, /*epoch=*/0, /*effect_bits=*/0, "resolve-audit-mid",
                                    "mid-fallback-refused",
                                    /*denied=*/true, /*fiber=*/audit_se_join_fiber_id());
        const auto seq = g_security_event_ring().seq.load(std::memory_order_relaxed);
        g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_seq.store(
            seq == 0 ? 0 : seq - 1, std::memory_order_relaxed);
        g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.fetch_add(
            1, std::memory_order_relaxed);
    }
    return 0;
}

// Issue #2814 M7: TLS link between trail Success and invariant enforcement.
// record_invariant_audit_result → note_ran; Guard intentional skip → note_skipped.
// capture_audit_event_forced(Success, mutate-class kind) without either → gap.
enum class EnforcementLinkKind : std::uint8_t { None = 0, Ran = 1, Skipped = 2 };
inline thread_local std::uint64_t g_tls_enforcement_link_mid = 0;
inline thread_local EnforcementLinkKind g_tls_enforcement_link = EnforcementLinkKind::None;

// Issue #3016: mid resolved at outermost Guard enter. Trail / SE / grant
// / occurrence / proof read this — never Evaluator::total_mutations_
// (volume metric only). noted=true even when mid==0 (production refuse)
// so stamp sites do not re-resolve and double-count refused_total.
inline constexpr int kBoundaryAuditMidIssue = 3016;
// Issue #4098: steal / resume clears a foreign TLS boundary note on the
// source thread and re-notes the fiber's session mid on the destination.
// The type-linear proof stamp is not that mid.
inline constexpr int kBoundaryAuditStealNoteIssue = 4098;
// Issue #3778: Occurrence persist / outermost-pre-persist / densify+steal
// TypeLinear stamps join via cp.audit_mid / join_audit_and_se_mid /
// session_mid — never defuse_version_ under production (defuse is
// EnvFrame freshness only). Soft/Off may keep defuse observe stamps.
inline constexpr int kOccurrenceMidJoinSsotIssue = 3778;

inline void note_boundary_audit_mid(std::uint64_t mid) noexcept {
    g_tls_boundary_audit_mid = mid;
    g_tls_boundary_audit_noted = true;
}

inline void clear_boundary_audit_mid() noexcept {
    g_tls_boundary_audit_mid = 0;
    g_tls_boundary_audit_noted = false;
    g_tls_boundary_audit_tenant = 0;
    g_tls_boundary_target_node = 0;
    g_tls_composite_batch_join_mid = 0;
    clear_mid_fallback_refuse_se_tls();
}

[[nodiscard]] inline std::uint64_t current_boundary_audit_mid() noexcept {
    return g_tls_boundary_audit_mid;
}

// Prefer enter-resolved TLS mid. 0 under production refuse is sticky.
// If no boundary noted yet, resolve (Soft fallback / epoch).
[[nodiscard]] inline std::uint64_t stamp_boundary_audit_mid() noexcept {
    if (g_tls_boundary_audit_noted)
        return g_tls_boundary_audit_mid;
    return resolve_audit_mutation_id();
}

// Issue #3066 / #3546: SE + typed trail join key. Sticky composite TLS
// wins so inner caller mids cannot diverge last_proof_mid / SE join
// (#3546 residual). Else caller mid; else non-zero boundary mid; else
// resolve. Soft/quiet with nothing pinned → resolve (existing Sampled/Off).
[[nodiscard]] inline std::uint64_t join_audit_and_se_mid(std::uint64_t caller_mid = 0) noexcept {
    if (g_tls_composite_batch_join_mid != 0)
        return g_tls_composite_batch_join_mid;
    if (caller_mid != 0)
        return caller_mid;
    if (g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0)
        return g_tls_boundary_audit_mid;
    return resolve_audit_mutation_id(0);
}

// Issue #4432: session audit mid captured before clear_boundary_audit_mid.
// BoundaryExit and phase-4 recovery publish it onto the reemit face.
// aura_reemit_aot_for_dirty stays a one-argument C ABI. 0 means the face
// may use a live boundary note, or store 0. It must not resolve the
// process Mutation epoch after the note is cleared.
inline thread_local std::uint64_t g_tls_reemit_captured_session_mid = 0;

inline void set_reemit_captured_session_mid(std::uint64_t mid) noexcept {
    g_tls_reemit_captured_session_mid = mid;
}

[[nodiscard]] inline std::uint64_t reemit_captured_session_mid() noexcept {
    return g_tls_reemit_captured_session_mid;
}

struct ReemitCapturedSessionMidGuard {
    std::uint64_t prev_;
    explicit ReemitCapturedSessionMidGuard(std::uint64_t mid) noexcept
        : prev_(g_tls_reemit_captured_session_mid) {
        g_tls_reemit_captured_session_mid = mid;
    }
    ~ReemitCapturedSessionMidGuard() noexcept { g_tls_reemit_captured_session_mid = prev_; }
    ReemitCapturedSessionMidGuard(const ReemitCapturedSessionMidGuard&) = delete;
    ReemitCapturedSessionMidGuard& operator=(const ReemitCapturedSessionMidGuard&) = delete;
    ReemitCapturedSessionMidGuard(ReemitCapturedSessionMidGuard&&) = delete;
    ReemitCapturedSessionMidGuard& operator=(ReemitCapturedSessionMidGuard&&) = delete;
};

// Issue #3532: named join for SE emit callers. join_audit_and_se_mid
// remains the mid SSOT — this does not invent a second resolver.
// Production/Full join-0 is the refuse path (mid-fallback-refused SE
// already emitted by resolve). Do NOT emit audit-mid-ssot-miss-not-refuse
// here: that would double-count refuse as caller-misuse. Misuse is
// classified at emit_security_event_durable when mid=0 is paired with a
// non-canonical reason. Soft/Off: join last-resort stamps; zero extra I/O.
inline constexpr int kAuditMidSsotMissIssue = 3532;
inline constexpr std::string_view kAuditMidSsotMissReason = "audit-mid-ssot-miss-not-refuse";

[[nodiscard]] inline std::uint64_t require_audit_mid_for_emit(std::uint64_t caller_mid,
                                                              std::string_view op) noexcept {
    (void)op;
    return join_audit_and_se_mid(caller_mid);
}

// Issue #3280 / #3319: dual-write SecurityEvent(InvariantFail) for
// invariant / boundary / hygiene / hard-gate denies. Production defaults
// (any strategy, including Sampled) OR Full always emit mid + stable
// reason so Agent query:security-audit can join by mid even when
// should_audit() skipped the Typed trail. Soft/Off zero-cost. Sampled
// without production stays zero-cost (dev). Reuses
// format_invariant_deny_reason shape ("invariant-denied: <kind> tenant=<id>
// op=<op>") + join_audit_and_se_mid (#3066 composite/batch pin). One SE
// per deny: TLS mid-keyed guard so record_invariant_audit_result +
// record_boundary_deny_after_restore + hygiene/hard-gate never double-emit
// for the same deny. #3217 order: call AFTER structural restore +
// coercion/occurrence/proof clear. mid=0 under production refuse → no
// invented SE (the mid-fallback-refused SE from resolve_audit_mutation_id
// is the joinable evidence, AC4).
inline thread_local std::uint64_t g_tls_invariant_deny_se_mid = 0;

inline void clear_invariant_deny_se_tls() noexcept {
    g_tls_invariant_deny_se_mid = 0;
}

// Issue #4403: Guard deny belts that never emit their own invariant SE
// (density streak, linear boundary, pending full solve, post-mutate
// typecheck, occurrence SDO, persist-reject, post-persist linear/density)
// leave a first-wins gate token. exit_mutation_boundary(!success) consumes
// it as the record_boundary_deny_after_restore op, so the durable SE, the
// reason's op=, last-se-op, and the newest typed row name the gate.
// Absent token stays "rollback". Soft/Off belts do not call note. Do not
// note on paths that already emit a specific op. Not a metrics field.
inline thread_local const char* g_tls_boundary_deny_op = nullptr;

inline void note_boundary_deny_op(const char* op) noexcept {
    if (op == nullptr || op[0] == '\0')
        return;
    if (g_tls_boundary_deny_op != nullptr)
        return;
    g_tls_boundary_deny_op = op;
}

inline void clear_boundary_deny_op() noexcept {
    g_tls_boundary_deny_op = nullptr;
}

// Issue #5275: the last gate name a boundary actually consumed. The
// mutate:* wrapper (mutate_wrapper_commit) runs AFTER the Guard dtor, so by
// then the first-wins token is gone and every engine-side refusal used to
// surface as the generic "persist-reject: <op> aborted; topology restored".
// That hid the real gate (e.g. the #2349 hold-SLO breaker) from the caller
// and from the game, which then retried an unchanged mutate forever. The
// wrapper reads this copy to name the gate in the returned error text.
inline thread_local const char* g_tls_last_boundary_deny_op = nullptr;

[[nodiscard]] inline const char* take_boundary_deny_op() noexcept {
    const char* op = g_tls_boundary_deny_op;
    g_tls_boundary_deny_op = nullptr;
    if (op == nullptr || op[0] == '\0') {
        g_tls_last_boundary_deny_op = "rollback";
        return "rollback";
    }
    g_tls_last_boundary_deny_op = op;
    return op;
}

// Issue #5275: gate name the most recent boundary exited on ("rollback" when
// the refusal was unnamed). Read-only for the mutate wrapper.
[[nodiscard]] inline const char* last_boundary_deny_op() noexcept {
    const char* op = g_tls_last_boundary_deny_op;
    if (op == nullptr || op[0] == '\0')
        return "rollback";
    return op;
}

// Issue #5275: drop the consumed copy so the next unrelated mutate cannot
// read a gate from an earlier, already-finished boundary.
inline void clear_last_boundary_deny_op() noexcept {
    g_tls_last_boundary_deny_op = nullptr;
}

inline void emit_invariant_deny_se(std::uint64_t mid, std::uint64_t tenant_id,
                                   std::int64_t fiber_id, std::uint64_t epoch, std::string_view op,
                                   std::string_view deny_kind) noexcept {
    if (mid == 0) {
        // Issue #4241: read-style faces resolve via peek (no emit), so a
        // deny face receiving mid=0 no longer implies the refuse SE exists.
        // Guarantee the joinable evidence here: hard face resolves (TLS-
        // guarded, one per cascade) and emits mid-fallback-refused;
        // Soft/Sampled keeps the legacy silent early return (no refuse
        // branch, contract). The mid=0 deny row itself is still never
        // invented (#3054).
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full)
            // Emit-only discard (#4241 split): deny face emits via resolve;
            // return value unused — the mid=0 deny row is never invented (#3054).
            (void)resolve_audit_mutation_id(0);
        return;
    }
    // Issue #3319: production_defaults_active (any strategy) always emits.
    // Soft/Off and Sampled-without-production stay zero-cost.
    if (!(production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return;
    if (g_tls_invariant_deny_se_mid == mid)
        return; // one SE per deny (both helpers may run for the same deny)
    g_tls_invariant_deny_se_mid = mid;
    // Issue #4402: SecurityEvent.epoch is the Mutation epoch at emit.
    // Caller before/after (defuse delta, session mid, hygiene 0) stay on
    // the typed trail. Do not copy them into this column. mutation_id
    // stays the session audit mid.
    epoch = ::aura::core::current_mutation_epoch();
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    emit_security_event_durable(SecurityEventKind::InvariantFail, tenant_id, mid, epoch,
                                /*effect_bits=*/0, op,
                                format_invariant_deny_reason(deny_kind, tenant_id, op),
                                /*denied=*/true, fiber_id);
}

// Issue #3066: pin one join mid for the composite / lockless batch and
// publish to TLS + last_stamped (queryable) before sub-mutates. Soft /
// quiet (no caller, no epoch, not production/Full) → 0 extra, no alloc.
// Production/Full with empty upstream: one batch-join stamp + SE.
inline std::uint64_t pin_composite_batch_join_mid(std::uint64_t caller_mid = 0) noexcept {
    if (g_tls_composite_batch_join_mid != 0)
        return g_tls_composite_batch_join_mid;
    std::uint64_t mid = caller_mid;
    if (mid == 0 && g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0)
        mid = g_tls_boundary_audit_mid;
    if (mid == 0)
        mid = ::aura::core::current_mutation_epoch();
    if (mid == 0) {
        // Issue #3296 AC1: TypedMid SSOT under production; drops
        // the host-quota mid from the cascade (drift / lag under
        // steal × abort). TypedMid is authoritative only while a
        // boundary is live on this thread (TLS-noted); a stale
        // process-global stamp must not pin a fresh composite batch
        // to an old join mid (#3066 AC1/AC3).
        mid = (g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0)
                  ? last_type_linear_commit_proof_stamp_v_read()
                  : 0;
    }
    // Issue #3367: hard 门面与 resolve 同表 — `mid==0` 不发明 process-origin
    // mid (resolve's mid-fallback-refused SE is emitted by the pin caller
    // via TLS suppression; Soft/Sampled quiet — no caller, no epoch, not
    // production/Full — zero extra, no alloc per #3066 AC3). The previous
    // code mints a gen N under hard mode and emitted an EffectAllow SE
    // with tenant=0/epoch=N — bypassing the #2836 refuse contract on
    // the same hard face and binding grant/SE/typed rows to a non-
    // correlating gen mid.
    if (mid == 0)
        return 0;
    g_tls_composite_batch_join_mid = mid;
    note_boundary_audit_mid(mid);
    g_last_composite_batch_join_mid.store(mid, std::memory_order_relaxed);
    g_last_stamped_audit_mid.store(mid, std::memory_order_relaxed);
    return mid;
}

// Issue #3066 AC2: Sampled + force-reason — pin deny mid so later SE
// emits join the same key (no silent fallback divergence).
// Issue #3845: align with pin #3367 — mid==0 must NOT invent via
// next_audit_mutation_id(). Hard face (production_defaults || Full):
// return 0, no sticky. Soft/Sampled quiet: also return 0 (no Soft
// observe invent; same quiet contract as pin #3066 AC3 / #3367).
// Soft invent is intentionally NOT kept. Not a refile of #3837/#3838.
inline std::uint64_t promote_sampled_force_join_mid(std::uint64_t deny_mid = 0) noexcept {
    if (deny_mid == 0) {
        // Issue #3845: quiet — nothing pinned / no epoch / not hard face →
        // 0; Soft invent intentionally NOT kept (#3367, #3066 AC3). Hard
        // face falls through to the #2836 refuse; pinned TLS / epoch!=0
        // observe stamps fall through too.
        const bool pin3845 = g_tls_composite_batch_join_mid != 0 ||
                             (g_tls_boundary_audit_noted && g_tls_boundary_audit_mid != 0);
        const bool hard3845 = production_defaults_active() || get_strategy() == AuditStrategy::Full;
        if (!pin3845 && !hard3845 && ::aura::core::current_mutation_epoch() == 0)
            return 0;
    }
    auto mid = deny_mid != 0 ? deny_mid : join_audit_and_se_mid(0);
    if (mid == 0) {
        return 0; // Soft quiet — no invent, no sticky (#3845)
    }
    g_tls_composite_batch_join_mid = mid;
    note_boundary_audit_mid(mid);
    g_last_composite_batch_join_mid.store(mid, std::memory_order_relaxed);
    g_last_stamped_audit_mid.store(mid, std::memory_order_relaxed);
    return mid;
}

// Issue #3546: sticky composite mid for SE ↔ Typed ↔ last_proof_mid join.
// Reuses g_tls_composite_batch_join_mid (#3066) — no second sticky model.
// enter(0) is a no-op (Soft/Off zero-cost). note_* / capture honor sticky
// via stamp_last_audit_mid so inner mutations do not clobber last_proof_mid.
inline constexpr int kCompositeTxnStickyMidIssue = 3546;

[[nodiscard]] inline std::uint64_t last_stamped_or_composite_audit_mid() noexcept {
    if (g_tls_composite_batch_join_mid != 0)
        return g_tls_composite_batch_join_mid;
    return g_last_stamped_audit_mid.load(std::memory_order_relaxed);
}

inline void stamp_last_audit_mid(std::uint64_t mutation_id) noexcept {
    if (g_tls_composite_batch_join_mid != 0) {
        g_last_stamped_audit_mid.store(g_tls_composite_batch_join_mid, std::memory_order_relaxed);
        return;
    }
    g_last_stamped_audit_mid.store(mutation_id, std::memory_order_relaxed);
}

inline void composite_txn_enter(std::uint64_t composite_mid) noexcept {
    if (composite_mid == 0)
        return;
    (void)pin_composite_batch_join_mid(composite_mid);
}

inline void composite_txn_exit() noexcept {
    if (g_tls_composite_batch_join_mid == 0)
        return;
    g_tls_composite_batch_join_mid = 0;
}

extern "C" inline void aura_composite_txn_enter(std::uint64_t composite_mid) noexcept {
    composite_txn_enter(composite_mid);
}
extern "C" inline void aura_composite_txn_exit(void) noexcept {
    composite_txn_exit();
}

// Issue #2814: mark that post_mutation_invariant suite (or equivalent)
// ran for this mutation_id. Call before/during record_invariant_audit_result.
inline void note_invariant_enforcement_ran(std::uint64_t mutation_id) noexcept {
    if (mutation_id == 0)
        return;
    g_tls_enforcement_link_mid = mutation_id;
    g_tls_enforcement_link = EnforcementLinkKind::Ran;
    g_typed_mutation_audit_counters.audit_enforcement_ran_total.fetch_add(
        1, std::memory_order_relaxed);
}

// Issue #2814: intentional non-enforcement (Sampled skip, RenderFastExit,
// strategy Off quiet path). Prevents false gap on legitimate soft paths.
inline void note_invariant_enforcement_skipped(std::uint64_t mutation_id) noexcept {
    if (mutation_id == 0)
        return;
    g_tls_enforcement_link_mid = mutation_id;
    g_tls_enforcement_link = EnforcementLinkKind::Skipped;
    g_typed_mutation_audit_counters.audit_enforcement_skipped_intentional_total.fetch_add(
        1, std::memory_order_relaxed);
}

[[nodiscard]] inline bool enforcement_linked_for(std::uint64_t mutation_id) noexcept {
    return mutation_id != 0 && g_tls_enforcement_link_mid == mutation_id &&
           g_tls_enforcement_link != EnforcementLinkKind::None;
}

// Mutate-class kinds that should be enforcement-linked on Success trails.
// MacroHygiene / Aot / Jit / security-correlation paths are excluded.
[[nodiscard]] inline bool mutate_class_kind_requires_enforcement_link(MutationKind kind) noexcept {
    switch (kind) {
        case MutationKind::Structural:
        case MutationKind::ReplaceType:
        case MutationKind::ReplaceValue:
        case MutationKind::RecordPatch:
            return true;
        default:
            return false;
    }
}

// Core trail write (no Sampled gate). Used by capture_audit_event and by
// #2054 security-correlated emit (always-on so rings stay joined by
// mutation_id even under Sampled strategy).
//
// Issue #2814 M7: this function is pure observability (trail + counters).
// It does NOT run type/linear/provenance checks. Enforcement lives in
// run_typed_mutation_invariant_audit → record_invariant_audit_result.
// On Success for mutate-class kinds, if neither note_invariant_enforcement_ran
// nor note_invariant_enforcement_skipped was called for this mid, bump
// audit_enforcement_gap_total (silent enforcement degradation signal).
inline void capture_audit_event_forced(std::uint64_t mutation_id, std::string_view name,
                                       MutationKind kind, std::uint64_t before_epoch,
                                       std::uint64_t after_epoch, AuditOutcome outcome,
                                       std::uint32_t target_node = 0,
                                       std::uint32_t nodes_changed = 0, std::int64_t fiber_id = 0,
                                       std::uint32_t affected_ref_count = 0,
                                       std::uint32_t tenant_id = 0) noexcept {
    // Issue #3016 / #2836: never stamp mid=0 into the trail (production
    // refuse / missing resolve). Soft resolve already produced a gen.
    if (mutation_id == 0)
        return;
    TypedMutationAuditEvent ev{};
    ev.mutation_id = mutation_id;
    stamp_last_audit_mid(mutation_id); // #3546 sticky composite wins last_stamped
    const auto seq =
        g_typed_mutation_audit_counters.trail_seq.fetch_add(1, std::memory_order_relaxed);
    ev.seq = seq;
    const auto n = name.size() < (kAuditNameCap - 1) ? name.size() : (kAuditNameCap - 1);
    if (n > 0)
        std::memcpy(ev.name, name.data(), n);
    ev.name[n] = '\0';
    ev.kind = kind;
    ev.before_epoch = before_epoch;
    ev.after_epoch = after_epoch;
    ev.outcome = outcome;
    ev.target_node = target_node;
    ev.nodes_changed = nodes_changed;
    ev.fiber_id = fiber_id;
    ev.tenant_id = tenant_id; // #3874 capability principal (0 = honest unset)
    ev.timestamp_ms =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
    ev.affected_ref_count = affected_ref_count;

    // Issue #2819: lock-free ring publish (no mutex on capture hot path).
    // trail_seq was already claimed via fetch_add; each seq maps to a unique
    // slot until wrap. Concurrent writers hit different slots until size wraps.
    // Readers (trail_at_seq) validate out.seq == expected to drop torn/stale.
    g_trail().ring[seq % kTypedMutationAuditTrailSize] = ev;
    g_typed_mutation_audit_counters.audit_trail_lockfree_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
    // mutex_wait_us stays 0: lock-free path never waits.

    g_typed_mutation_audit_counters.contextual_total.fetch_add(1, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.trail_writes.fetch_add(1, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.typed_mutation_audit_triggered_total.fetch_add(
        1, std::memory_order_relaxed);
    if (outcome == AuditOutcome::Rollback)
        g_typed_mutation_audit_counters.rollbacks.fetch_add(1, std::memory_order_relaxed);
    if (outcome == AuditOutcome::Error)
        g_typed_mutation_audit_counters.errors.fetch_add(1, std::memory_order_relaxed);

    // Issue #2814 M7: enforcement-link gap detection (metric always).
    // Stderr warn is opt-in only: bash regression / agent harnesses capture
    // combined streams and treat any gap banner as polluting stdout/expect
    // (agent:mutate-rebind, edsl-ir-cache:cascade-*). Set AURA_AUDIT_GAP_WARN=1
    // for local diagnosis. Metric audit_enforcement_gap_total remains the
    // Agent-facing signal (query schema-2814).
    if (outcome == AuditOutcome::Success && mutation_id != 0 &&
        mutate_class_kind_requires_enforcement_link(kind) && !enforcement_linked_for(mutation_id)) {
        g_typed_mutation_audit_counters.audit_enforcement_gap_total.fetch_add(
            1, std::memory_order_relaxed);
        static std::atomic<int> s_gap_warned{0};
        const char* warn = ::aura::config::raw(::aura::config::Key::AURA_AUDIT_GAP_WARN);
        if (warn && warn[0] == '1' && warn[1] == '\0' &&
            s_gap_warned.exchange(1, std::memory_order_relaxed) == 0) {
            std::fprintf(stderr,
                         "[#2814 M7 audit] Success trail without invariant enforcement "
                         "link (mid=%llu name=%.*s). Call note_invariant_enforcement_ran "
                         "or note_invariant_enforcement_skipped before trail write. "
                         "Metric: audit_enforcement_gap_total.\n",
                         static_cast<unsigned long long>(mutation_id), static_cast<int>(n),
                         ev.name);
        }
    }
    // Issue #3066 AC2: Error/Rollback pins the deny mid for SE join.
    if (outcome == AuditOutcome::Error || outcome == AuditOutcome::Rollback) {
        if (g_tls_composite_batch_join_mid == 0)
            (void)promote_sampled_force_join_mid(mutation_id);
    }
    // Issue #3113: mirror SecurityEvent ring_wrap_total — bump once per
    // overwrite after the in-memory window fills. After the #2814 window
    // so the enforcement-link linter scan stays intact.
    if (seq >= kTypedMutationAuditTrailSize)
        g_typed_mutation_audit_counters.typed_trail_wrap_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
    // Issue #3242: production + mutation WAL persist (out-of-line).
    maybe_persist_typed_summary(ev);
}

inline void capture_audit_event(std::uint64_t mutation_id, std::string_view name, MutationKind kind,
                                std::uint64_t before_epoch, std::uint64_t after_epoch,
                                AuditOutcome outcome, std::uint32_t target_node = 0,
                                std::uint32_t nodes_changed = 0, std::int64_t fiber_id = 0,
                                std::uint32_t affected_ref_count = 0,
                                std::uint32_t tenant_id = 0) noexcept {
    if (!should_audit(mutation_id))
        return; // Issue #3319: trail Sampled-skip; deny callers emit SE
    // Issue #1589 / #3016: capture_audit_event_forced drops mid=0 (never
    // stamp a refuse-zero into the ring). Callers that passed the
    // Sampled/Full gate still need a trail row — empty-Guard rollback
    // and synthetic captures use mid=0 as "no caller mid". Generate a
    // last-resort id so contextual_total / trail_writes stay honest.
    // Issue #3217 AC4: production / Full refuse mid=0 — never invent a
    // Success row (mid-fallback-refused SE is the joinable evidence).
    // Soft still generates a last-resort id (observe-only, no new I/O).
    if (mutation_id == 0) {
        if (production_defaults_active() || get_strategy() == AuditStrategy::Full) {
            if (outcome == AuditOutcome::Success)
                return;
            capture_audit_event_forced(0, name, kind, before_epoch, after_epoch, outcome,
                                       target_node, nodes_changed, fiber_id, affected_ref_count,
                                       tenant_id);
            return;
        }
        mutation_id = next_audit_mutation_id();
    }
    capture_audit_event_forced(mutation_id, name, kind, before_epoch, after_epoch, outcome,
                               target_node, nodes_changed, fiber_id, affected_ref_count, tenant_id);
}

// Issue #2054: always-on security correlation emit from
// check_and_record_effect (allow + deny). Bypasses Sampled so Agents
// can join SecurityEvent.mutation_id ↔ TypedMutationAuditEvent.mutation_id.
// Issue #2493: caller_mid == 0 falls into the resolve_audit_mutation_id
// preference order (caller_mid → current_mutation_epoch → ResourceQuota →
// last-resort audit gen + fallback counter bump). Epoch field also falls
// back to current_mutation_epoch() when caller passes 0 so SE.epoch stays
// Mutation vocabulary (#2149).
inline void capture_security_correlated_audit(std::uint64_t mutation_id, std::string_view op,
                                              std::uint64_t epoch, bool denied,
                                              std::uint32_t target_node = 0,
                                              std::int64_t fiber_id = 0,
                                              std::uint32_t tenant_id = 0) noexcept {
    g_typed_mutation_audit_counters.audits_considered.fetch_add(1, std::memory_order_relaxed);
    // Issue #3066: prefer pinned composite/batch mid so SE + typed share
    // one join key. Fallback remains resolve_audit_mutation_id(mutation_id).
    const std::uint64_t mid = join_audit_and_se_mid(mutation_id);
    const auto use_epoch = epoch != 0 ? epoch : ::aura::core::current_mutation_epoch();
    capture_audit_event_forced(mid, op, classify_kind(op), use_epoch, use_epoch,
                               denied ? AuditOutcome::Error : AuditOutcome::Success, target_node,
                               /*nodes_changed=*/0, fiber_id, /*affected_ref_count=*/0,
                               /*tenant_id=*/tenant_id); // Issue #3903
}

// Issue #1882: AOT hot-update boundary audit. Sampled on success (should_audit);
// failures always enter the trail (AI self-evolution must not drop reject/rollback).
// Issue #3217: fail stamps Error only after the reload has refused the
// swap (epoch not advanced / staging not committed). Success is the last
// write after commit — never Success-then-rollback.
inline void capture_aot_hotupdate_audit(bool success, std::uint64_t before_epoch,
                                        std::uint64_t after_epoch,
                                        std::string_view reason = "aot-hotupdate") noexcept {
    g_typed_mutation_audit_counters.aot_hotupdate_attempts.fetch_add(1, std::memory_order_relaxed);
    // Issue #2493: prefer Mutation epoch / ResourceQuota host mid over the
    // last-resort audit gen so AOT trail joins the same mid vocabulary as
    // require_effect / grant / isolation SE.
    // Issue #3675: join the composite/batch pin SSOT (#3066/#3546) so a
    // reemit inside a composite/atomic-batch stamps the same mid as the
    // mutate SE / grant.bound_mutation_id — one replay key for
    // "mutate + reemit". Composite-unset falls through caller/boundary to
    // resolve exactly as before (production refuse stays mid == 0).
    const std::uint64_t mid = join_audit_and_se_mid(0);
    if (success) {
        if (!should_audit(mid))
            return;
        g_typed_mutation_audit_counters.aot_hotupdate_audits.fetch_add(1,
                                                                       std::memory_order_relaxed);
        g_typed_mutation_audit_counters.aot_hotupdate_ok.fetch_add(1, std::memory_order_relaxed);
        capture_audit_event(mid, reason, MutationKind::AotHotUpdate, before_epoch, after_epoch,
                            AuditOutcome::Success);
        return;
    }
    // Always-on failure path (mirrors capture_macro_hygiene_audit).
    g_typed_mutation_audit_counters.aot_hotupdate_audits.fetch_add(1, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_fail.fetch_add(1, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_invariant_fail_total.fetch_add(
        1, std::memory_order_relaxed);
    const auto prev = get_strategy();
    set_strategy(AuditStrategy::Full);
    capture_audit_event(mid, reason, MutationKind::AotHotUpdate, before_epoch, after_epoch,
                        AuditOutcome::Error);
    set_strategy(prev);
    // Issue #3319: production/Full always emit joinable SE on AOT deny.
    // Soft/Off: emit_invariant_deny_se no-ops. TLS one-SE-per-mid.
    // Issue #4014: join live Guard/checkpoint tenant (#3971 helper); fiber
    // via effect_fiber_id_or (audit_se_join_fiber_id) — never hardcode 0.
    if (mid != 0) {
        const auto tenant = audit_se_join_tenant_id();
        emit_invariant_deny_se(mid, tenant, audit_se_join_fiber_id(), after_epoch, reason,
                               "aot-hotupdate");
    }
}

// Issue #1882: lightweight JIT L2 / apply hotpath sample (never forces Full).
inline void capture_jit_hotpath_audit(std::string_view tag) noexcept {
    // Issue #4015: join session/composite/batch pin SSOT (#3066/#3675) so
    // Full + live Guard session stamps the same mid as grant/SE effect
    // rows — resolve_audit_mutation_id() alone can fall through to the
    // shared Mutation epoch when TypedMid is empty. Observe-only; never
    // forces Full (Sampled gate unchanged).
    const std::uint64_t mid = join_audit_and_se_mid(0);
    if (!should_audit(mid))
        return;
    g_typed_mutation_audit_counters.jit_hotpath_audits.fetch_add(1, std::memory_order_relaxed);
    capture_audit_event(mid, tag, MutationKind::JitHotpath, /*before_epoch=*/0, /*after_epoch=*/0,
                        AuditOutcome::Success);
}

// Issue #1613: always-on macro hygiene audit (bypasses Sampled gate so
// blocked macro mutates are never lost from the trail).
// Issue #1877: on Error/Rollback also stamp provenance tracker with
// tenant_id so MacroIntroduced hygiene blocks are visible to both audit
// trail and StableNodeRef provenance / truncated blame chains.
inline void capture_macro_hygiene_audit(std::string_view name, AuditOutcome outcome,
                                        std::uint32_t target_node = 0, std::int64_t fiber_id = 0,
                                        std::uint64_t tenant_id = 0,
                                        std::uint64_t mutation_id = 0) noexcept {
    g_typed_mutation_audit_counters.macro_hygiene_events.fetch_add(1, std::memory_order_relaxed);
    // Issue #4043: join before the provenance stamp. The tracker used to
    // record the caller argument (often 0) while the trail and SE used
    // the session mid. Production refuse of 0 stays 0 — do not mint 1.
    const auto join_mid = join_audit_and_se_mid(mutation_id);
    if (outcome == AuditOutcome::Error || outcome == AuditOutcome::Rollback) {
        g_typed_mutation_audit_counters.macro_hygiene_blocked.fetch_add(1,
                                                                        std::memory_order_relaxed);
        // Dual-record: audit trail (below) + provenance tracker (#1877).
        aura::core::provenance::record_macro_hygiene_provenance(
            target_node, tenant_id, join_mid, static_cast<std::uint32_t>(fiber_id));
    } else {
        g_typed_mutation_audit_counters.macro_hygiene_allowed.fetch_add(1,
                                                                        std::memory_order_relaxed);
    }
    // Issue #3319: join mid so trail + SE share one key. Production refuse
    // of mid=0 leaves join_mid=0 (mid-fallback-refused is the evidence).
    const auto trail_mid = join_mid != 0 ? join_mid : mutation_id;
    const auto prev = get_strategy();
    set_strategy(AuditStrategy::Full);
    capture_audit_event(trail_mid, name, MutationKind::MacroHygiene,
                        /*before_epoch=*/0, /*after_epoch=*/0, outcome, target_node,
                        /*nodes_changed=*/0, fiber_id, /*affected_ref_count=*/0);
    set_strategy(prev);
    // Production (any strategy, including Sampled) / Full: always emit SE
    // on hygiene deny. Soft/Off: no-op. TLS one-SE-per-mid.
    if ((outcome == AuditOutcome::Error || outcome == AuditOutcome::Rollback) && join_mid != 0)
        emit_invariant_deny_se(join_mid, tenant_id, fiber_id, /*epoch=*/0, name, "hygiene");
}

// Convenience for mutation boundary integration.
// Issue #2814: Success trails for mutate-class kinds require an enforcement
// link (note_invariant_enforcement_ran or note_invariant_enforcement_skipped)
// before this write, or capture_audit_event_forced bumps gap total.
inline void record_boundary_outcome(std::uint64_t mutation_id, std::string_view op,
                                    std::uint64_t before_epoch, std::uint64_t after_epoch,
                                    bool success, std::uint32_t target_node = 0,
                                    std::uint32_t nodes_changed = 0,
                                    std::int64_t fiber_id = 0) noexcept {
    // Issue #3217 AC4: production refuse mid=0 never stamps fake Success.
    if (success && mutation_id == 0 &&
        (production_defaults_active() || get_strategy() == AuditStrategy::Full))
        return;
    capture_audit_event(mutation_id, op, classify_kind(op), before_epoch, after_epoch,
                        success ? AuditOutcome::Success : AuditOutcome::Rollback, target_node,
                        nodes_changed, fiber_id, nodes_changed > 0 ? 1u : 0u);
}

// Issue #3217: deny stamp after restore+clear. Callers MUST complete
// structural restore and coercion/occurrence/proof clear first.
// Soft: same trail write as record_boundary_outcome(success=false);
// no extra I/O. Production mid=0 drops (SE mid-fallback-refused).
// Issue #3280: dual-write SecurityEvent(InvariantFail) after the trail
// stamp (restore-before-stamp order preserved) so SE-primary surfaces
// (query:security-audit / query:evolution-audit-decision) see boundary
// force-rollbacks. One SE per deny (TLS mid-keyed guard).
inline void record_boundary_deny_after_restore(std::uint64_t mutation_id, std::string_view op,
                                               std::uint64_t before_epoch,
                                               std::uint64_t after_epoch,
                                               std::uint32_t target_node = 0,
                                               std::uint32_t nodes_changed = 0,
                                               std::int64_t fiber_id = 0) noexcept {
    record_boundary_outcome(mutation_id, op, before_epoch, after_epoch, /*success=*/false,
                            target_node, nodes_changed, fiber_id);
    // Issue #3280: SE dual-write for the boundary deny. mid resolved via
    // join_audit_and_se_mid (composite/batch pin #3066); production/Full
    // only; one SE per deny (TLS guard suppresses the second helper run).
    const auto join_mid = join_audit_and_se_mid(mutation_id);
    if (join_mid != 0) {
        // Issue #4014: live tenant via audit_se_join_tenant_id() (#3971);
        // do not hardcode tenant_id=0 on boundary deny SE.
        const auto tenant = audit_se_join_tenant_id();
        emit_invariant_deny_se(join_mid, tenant, fiber_id, after_epoch, op,
                               /*deny_kind=*/"boundary");
    }
}

// Issue #1614: record result of type + linear + provenance invariant suite.
// Issue #2027: composite_mode / cross_batch_linear_escape feed partial recovery.
// Issue #2223: adt_ok = match exhaustiveness in dirty / workspace match sites.
struct InvariantAuditResult {
    bool type_ok = true;
    bool linear_ok = true;
    bool provenance_ok = true;
    bool adt_ok = true; // Issue #2223: non-exhaustive match fails under Full
    bool composite_mode = false;
    bool cross_batch_linear_escape = false;
    // Issue #2563: free-capture of dirty linear into Lambda (one-level).
    bool cross_closure_linear_escape = false;
    // Issue #2223: true when ≥1 match site was exhaustiveness-checked.
    bool adt_match_sites_present = false;
    std::uint32_t notes_count = 0;
    std::uint32_t adt_sites_checked = 0;
    std::uint32_t adt_non_exhaustive = 0;
    [[nodiscard]] bool all_ok() const noexcept {
        return type_ok && linear_ok && provenance_ok && adt_ok && !cross_batch_linear_escape &&
               !cross_closure_linear_escape;
    }
};

// Issue #2563: hard-gate for cross-closure free-capture escape.
// Soft default: observe-only. AURA_LINEAR_CROSS_CLOSURE_HARD=1|on forces;
// 0|off forces soft observe. Unset → production_defaults || Full.
[[nodiscard]] inline bool linear_cross_closure_hard_enabled() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_LINEAR_CROSS_CLOSURE_HARD);
    if (e && *e) {
        if (e[0] == '0' || e[0] == 'f' || e[0] == 'F' || e[0] == 'n' || e[0] == 'N')
            return false;
        if ((e[0] == 'o' || e[0] == 'O') && e[1] != '\0' && (e[1] == 'f' || e[1] == 'F'))
            return false;
        if (e[0] == 's' || e[0] == 'S') // soft
            return false;
        return true;
    }
    return production_defaults_active() || get_strategy() == AuditStrategy::Full;
}

// Issue #2612 / #2623: free-capture discovery depth.
//   Soft/dev unset → 1 (legacy #2563 one-level; no nested walk)
//   production_defaults unset → 2 (nested free-capture; still cone-capped)
//   AURA_LINEAR_CROSS_CLOSURE_DEPTH=0 → disable discovery (zero cost)
//   1..3 → use value; values >3 clamp to hard max 3
// Hard force path still linear_cross_closure_hard_enabled() only
// (depth alone never forces; trunc under hard is fail-closed — #2623).
[[nodiscard]] inline int linear_cross_closure_depth_cap() noexcept {
    constexpr int kMax = 3;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_LINEAR_CROSS_CLOSURE_DEPTH);
    if (!e || !*e) {
        // Issue #2623: production default depth 2; Soft/dev remains 1.
        if (production_defaults_active())
            return 2;
        return 1;
    }
    if (e[0] == '0')
        return 0; // emergency disable (#2623 AC5)
    if (e[0] == '1')
        return 1;
    if (e[0] == '2')
        return 2;
    if (e[0] == '3')
        return 3;
    // Non-numeric or larger digits → clamp to hard max.
    if (e[0] >= '4' && e[0] <= '9')
        return kMax;
    return 1;
}

// Issue #2027: stamp composite audit outcome (nested and/or atomic_batch).
inline void record_composite_invariant_audit(bool nested, bool batch_active,
                                             const InvariantAuditResult& r) noexcept {
    auto& c = g_typed_mutation_audit_counters;
    c.composite_invariant_audits_total.fetch_add(1, std::memory_order_relaxed);
    if (nested)
        c.composite_nested_audit_total.fetch_add(1, std::memory_order_relaxed);
    if (batch_active)
        c.composite_batch_audit_total.fetch_add(1, std::memory_order_relaxed);
    if (r.cross_batch_linear_escape)
        c.composite_cross_batch_linear_escape_total.fetch_add(1, std::memory_order_relaxed);
    if (r.all_ok())
        c.composite_invariant_ok_total.fetch_add(1, std::memory_order_relaxed);
    else
        c.composite_invariant_fail_total.fetch_add(1, std::memory_order_relaxed);
}

// Issue #2105: result of ordered composite_txn_commit barrier.
struct CompositeTxnCommitResult {
    bool committed = false;
    bool solve_ok = true;
    bool linear_ok = true;
    bool audit_ok = true;
    bool partial_recovered = false;
    bool rejected = false;
    // Issue #2221: blame-complete gate result (true when not checked,
    // vacuous empty CS, or last_blame_chain.is_complete()).
    bool blame_ok = true;
    // Issue #2898: required TypeId set all concrete (true when span empty
    // or every required id has a non-var UF binding after solve).
    bool required_type_ok = true;
    std::uint32_t required_type_fail_count = 0;
    InvariantAuditResult audit{};
};

// Issue #1884: stamp last TypePropagationPass / DCE narrow metrics for
// the next invariant audit correlation window.
inline void note_type_propagation_pass(std::uint64_t fixpoint_rounds, std::uint64_t narrow_hits,
                                       std::uint64_t extended_ops) noexcept {
    g_typed_mutation_audit_counters.last_type_prop_fixpoint_rounds.store(fixpoint_rounds,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_type_prop_narrow_hits.store(narrow_hits,
                                                                     std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_type_prop_extended_ops.store(extended_ops,
                                                                      std::memory_order_relaxed);
}

inline void note_dce_narrow_hits(std::uint64_t narrow_hits) noexcept {
    g_typed_mutation_audit_counters.last_dce_narrow_hits.store(narrow_hits,
                                                               std::memory_order_relaxed);
}

inline void note_predicate_memo_eviction(std::uint64_t n) noexcept {
    if (n == 0)
        return;
    g_typed_mutation_audit_counters.last_predicate_memo_evictions.fetch_add(
        n, std::memory_order_relaxed);
    // Correlate with last invariant outcome (self-evo thrash under fail).
    if (g_typed_mutation_audit_counters.last_invariant_all_ok.load(std::memory_order_relaxed) ==
        0) {
        g_typed_mutation_audit_counters.predicate_memo_evict_correlated_total.fetch_add(
            n, std::memory_order_relaxed);
    }
}

// Purpose: correlate last TypeProp/DCE/memo snapshot with one invariant audit
// Pre: note_type_propagation_pass / note_dce_narrow_hits may have stamped last_*
// Post: bumps correlation_total; may bump pass/fail-with-evidence and evidence_lost
// Safety Class: P2 (observability; relaxed atomics; no throw)
// Issue: #1884 / #1886
// AI-Native Rationale: self-evo maps type_invariant_fail to narrow_evidence
//   via query:type-propagation-invariant-stats without replaying the pipeline
inline void correlate_invariant_with_type_system(const InvariantAuditResult& r) noexcept {
    auto& c = g_typed_mutation_audit_counters;
    c.type_prop_invariant_correlation_total.fetch_add(1, std::memory_order_relaxed);
    c.last_invariant_all_ok.store(r.all_ok() ? 1 : 0, std::memory_order_relaxed);
    const auto narrow = c.last_type_prop_narrow_hits.load(std::memory_order_relaxed) +
                        c.last_dce_narrow_hits.load(std::memory_order_relaxed);
    const auto fixpoint = c.last_type_prop_fixpoint_rounds.load(std::memory_order_relaxed);
    const bool had_evidence = narrow > 0 || fixpoint > 0 ||
                              c.last_type_prop_extended_ops.load(std::memory_order_relaxed) > 0;
    if (r.all_ok()) {
        if (had_evidence)
            c.type_prop_invariant_pass_with_evidence_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        if (had_evidence)
            c.type_prop_invariant_fail_with_evidence_total.fetch_add(1, std::memory_order_relaxed);
        // Evidence present but type invariant failed → "lost" for AI debug.
        if (!r.type_ok && narrow > 0)
            c.type_prop_evidence_lost_total.fetch_add(1, std::memory_order_relaxed);
    }
}

inline void record_invariant_audit_result(std::uint64_t mutation_id, std::string_view op,
                                          const InvariantAuditResult& r,
                                          std::uint64_t before_epoch = 0,
                                          std::uint64_t after_epoch = 0,
                                          std::uint32_t target_node = 0, std::int64_t fiber_id = 0,
                                          std::uint64_t tenant_id = 0) noexcept {
    // Issue #2814: link trail Success/Error to real enforcement suite.
    note_invariant_enforcement_ran(mutation_id);
    g_typed_mutation_audit_counters.invariant_audits.fetch_add(1, std::memory_order_relaxed);
    // #1894 AC: exact metric name for audit triggers.
    g_typed_mutation_audit_counters.typed_mutation_audit_triggered_total.fetch_add(
        1, std::memory_order_relaxed);
    if (r.type_ok)
        g_typed_mutation_audit_counters.type_invariant_ok.fetch_add(1, std::memory_order_relaxed);
    else
        g_typed_mutation_audit_counters.type_invariant_fail.fetch_add(1, std::memory_order_relaxed);
    if (r.linear_ok)
        g_typed_mutation_audit_counters.linear_invariant_ok.fetch_add(1, std::memory_order_relaxed);
    else
        g_typed_mutation_audit_counters.linear_invariant_fail.fetch_add(1,
                                                                        std::memory_order_relaxed);
    if (r.provenance_ok)
        g_typed_mutation_audit_counters.provenance_invariant_ok.fetch_add(
            1, std::memory_order_relaxed);
    else
        g_typed_mutation_audit_counters.provenance_invariant_fail.fetch_add(
            1, std::memory_order_relaxed);
    // Issue #2223 / #2264: ADT exhaustiveness dimension.
    if (r.adt_ok)
        g_typed_mutation_audit_counters.adt_invariant_ok.fetch_add(1, std::memory_order_relaxed);
    else
        g_typed_mutation_audit_counters.adt_invariant_fail.fetch_add(1, std::memory_order_relaxed);
    // Issue #2264: one audit sample that exercised ADT exhaustiveness (or inject).
    if (r.adt_sites_checked > 0 || r.adt_match_sites_present || !r.adt_ok)
        g_typed_mutation_audit_counters.adt_exhaustiveness_audit_total.fetch_add(
            1, std::memory_order_relaxed);
    if (r.adt_sites_checked > 0)
        g_typed_mutation_audit_counters.adt_exhaustiveness_sites_checked_total.fetch_add(
            r.adt_sites_checked, std::memory_order_relaxed);
    if (r.adt_non_exhaustive > 0)
        g_typed_mutation_audit_counters.adt_non_exhaustive_sites_total.fetch_add(
            r.adt_non_exhaustive, std::memory_order_relaxed);
    // Issue #2264: fail total once per audit when adt_ok is false.
    if (!r.adt_ok)
        g_typed_mutation_audit_counters.adt_exhaustiveness_fail_total.fetch_add(
            1, std::memory_order_relaxed);
    // Issue #1884: correlate with last TypePropagation / DCE / memo snapshot.
    correlate_invariant_with_type_system(r);
    if (r.all_ok()) {
        g_typed_mutation_audit_counters.invariant_all_pass.fetch_add(1, std::memory_order_relaxed);
        // Issue #1924: successful invariant suite with mutation_id ⇒
        // blame chain considered complete for this audit sample.
        if (mutation_id != 0) {
            g_typed_mutation_audit_counters.blame_chain_complete_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        capture_audit_event(mutation_id, op, classify_kind(op), before_epoch, after_epoch,
                            AuditOutcome::Success, target_node, r.notes_count, fiber_id,
                            r.notes_count);
    } else {
        g_typed_mutation_audit_counters.invariant_violations_caught.fetch_add(
            1, std::memory_order_relaxed);
        g_typed_mutation_audit_counters.typed_mutation_violations_caught_total.fetch_add(
            1, std::memory_order_relaxed);
        // #1894: dual-record blame for forensic self-evo rollback trails.
        g_typed_mutation_audit_counters.provenance_blame_chain_hits_total.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #1924: invariant fail under mutation ⇒ potential blame miss.
        if (mutation_id != 0) {
            g_typed_mutation_audit_counters.blame_propagation_miss_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        aura::core::provenance::record_macro_hygiene_provenance(
            target_node, tenant_id, mutation_id, static_cast<std::uint32_t>(fiber_id));
        capture_audit_event(mutation_id, "invariant-fail", MutationKind::Other, before_epoch,
                            after_epoch, AuditOutcome::Error, target_node, r.notes_count, fiber_id,
                            r.notes_count);
        // Issue #3280: dual-write SecurityEvent(InvariantFail) after the
        // trail Error stamp so SE-primary surfaces (query:security-audit /
        // query:evolution-audit-decision) see type/linear/ADT
        // force-rollbacks — the most common self-evo reject class. mid
        // resolved via join_audit_and_se_mid (#3066 composite/batch pin);
        // production/Full only; one SE per deny (TLS mid-keyed guard
        // suppresses the boundary-deny second emit). #3217 order: callers
        // restore + clear before this function runs (SE after restore).
        const auto join_mid = join_audit_and_se_mid(mutation_id);
        if (join_mid != 0) {
            std::string_view deny_kind = "invariant";
            if (!r.type_ok)
                deny_kind = "type";
            else if (!r.linear_ok)
                deny_kind = "linear";
            else if (!r.provenance_ok)
                deny_kind = "provenance";
            else if (!r.adt_ok)
                deny_kind = "adt";
            else if (r.cross_batch_linear_escape)
                deny_kind = "linear-cross-batch";
            else if (r.cross_closure_linear_escape)
                deny_kind = "linear-cross-closure";
            emit_invariant_deny_se(join_mid, tenant_id, fiber_id, after_epoch, op, deny_kind);
        }
    }
}

[[nodiscard]] inline std::uint64_t trail_size() noexcept {
    const auto writes =
        g_typed_mutation_audit_counters.trail_writes.load(std::memory_order_relaxed);
    return writes < kTypedMutationAuditTrailSize ? writes : kTypedMutationAuditTrailSize;
}

[[nodiscard]] inline std::uint64_t trail_seq() noexcept {
    return g_typed_mutation_audit_counters.trail_seq.load(std::memory_order_relaxed);
}

// Copy latest event (seq-1) or empty if none.
// Issue #2819: lock-free read (no mu); best-effort under concurrent wrap.
[[nodiscard]] inline bool trail_latest(TypedMutationAuditEvent& out) noexcept {
    const auto head = trail_seq();
    if (head == 0)
        return false;
    out = g_trail().ring[(head - 1) % kTypedMutationAuditTrailSize];
    return true;
}

// Copy event by absolute seq if still in ring window.
// Issue #2819: lock-free read; require out.seq == seq (drop torn/overwritten).
[[nodiscard]] inline bool trail_at_seq(std::uint64_t seq, TypedMutationAuditEvent& out) noexcept {
    const auto head = trail_seq();
    if (head == 0 || seq >= head)
        return false;
    if (head > kTypedMutationAuditTrailSize && seq < head - kTypedMutationAuditTrailSize)
        return false;
    out = g_trail().ring[seq % kTypedMutationAuditTrailSize];
    return out.seq == seq;
}

// Issue #2054: newest-first scan for mutation_id correlation join.
// Returns true and copies the most recent matching event still in ring.
// Issue #2819: lock-free scan (best-effort under concurrent wrap).
// Issue #3113: window is only the last kTypedMutationAuditTrailSize
// events. A miss is not "no audit" — the mid may still live in the
// SecurityEvent ring (1024) or WAL. Callers must surface typed-trail-miss.
[[nodiscard]] inline bool trail_find_by_mutation_id(std::uint64_t mutation_id,
                                                    TypedMutationAuditEvent& out) noexcept {
    if (mutation_id == 0)
        return false;
    const auto head = trail_seq();
    if (head == 0)
        return false;
    const std::size_t window = head < kTypedMutationAuditTrailSize ? static_cast<std::size_t>(head)
                                                                   : kTypedMutationAuditTrailSize;
    for (std::size_t i = 0; i < window; ++i) {
        const auto e = g_trail().ring[(head - 1 - i) % kTypedMutationAuditTrailSize];
        if (e.mutation_id == mutation_id) {
            out = e;
            return true;
        }
    }
    return false;
}

inline void snapshot_global(std::uint64_t& considered, std::uint64_t& skipped,
                            std::uint64_t& contextual, std::uint64_t& trail_sz,
                            std::uint64_t& rollbacks, std::uint64_t& errors,
                            std::uint32_t& strategy, std::uint32_t& sample_ratio) noexcept {
    considered = g_typed_mutation_audit_counters.audits_considered.load(std::memory_order_relaxed);
    skipped = g_typed_mutation_audit_counters.samples_skipped.load(std::memory_order_relaxed);
    contextual = g_typed_mutation_audit_counters.contextual_total.load(std::memory_order_relaxed);
    trail_sz = trail_size();
    rollbacks = g_typed_mutation_audit_counters.rollbacks.load(std::memory_order_relaxed);
    errors = g_typed_mutation_audit_counters.errors.load(std::memory_order_relaxed);
    strategy = g_typed_mutation_audit_counters.strategy.load(std::memory_order_relaxed);
    sample_ratio = g_typed_mutation_audit_counters.sample_ratio.load(std::memory_order_relaxed);
}

// Test helper: reset counters + trail (not for production hot path).
// Ends with apply_dev_audit_defaults() (Sampled/4 + dev_audit_opt_in) so
// unit tests keep the fast-iteration path; cold-start process default is
// Full (#2818) until this or apply_dev is called.
inline void reset_for_test() noexcept {
    clear_boundary_deny_op();
    clear_last_boundary_deny_op();
    drop_deferred_outermost_green_proof();
    // Issue #4650: drop a pending remount-last-zero green veto.
    g_tls_remount_latched_green_veto = 0;
    g_inject_linear_synth_after_persist_for_test.store(0, std::memory_order_relaxed);
    g_inject_post_persist_amend_append_fail_for_test.store(0, std::memory_order_relaxed);
    reset_outermost_persist_reject_needs_restore_for_test();
    g_last_stamped_audit_mid.store(0, std::memory_order_relaxed);
    g_last_composite_batch_join_mid.store(0, std::memory_order_relaxed);
    g_composite_batch_join_pin_total.store(0, std::memory_order_relaxed);
    g_composite_batch_se_join_total.store(0, std::memory_order_relaxed);
    clear_boundary_audit_mid();
    g_typed_mutation_audit_counters.audits_considered.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.samples_skipped.store(0, std::memory_order_relaxed);
    // Issue #3530
    g_typed_mutation_audit_counters.production_sampled_ratio_deny_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.production_sampled_ratio_deny_wired.store(
        1, std::memory_order_relaxed);
    // Issue #3532
    g_typed_mutation_audit_counters.audit_mid_ssot_miss_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_mid_ssot_miss_wired.store(1, std::memory_order_relaxed);
    // Issue #3971
    g_typed_mutation_audit_counters.process_se_tenant_unset_total.store(0,
                                                                        std::memory_order_relaxed);
    // Issue #2818
    g_typed_mutation_audit_counters.audit_strategy_default_warnings_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_strategy_default_warning_fired.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.contextual_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.trail_writes.store(0, std::memory_order_relaxed);
    // Issue #2819
    g_typed_mutation_audit_counters.audit_trail_lockfree_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_trail_mutex_wait_us_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_trail_lockfree_wired.store(1, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.rollbacks.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.errors.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.trail_seq.store(0, std::memory_order_relaxed);
    // Issue #3113
    g_typed_mutation_audit_counters.typed_trail_wrap_total.store(0, std::memory_order_relaxed);
    // Issue #3242
    g_typed_mutation_audit_counters.typed_summary_wal_persisted_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.macro_hygiene_events.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.macro_hygiene_blocked.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.macro_hygiene_allowed.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.invariant_audits.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_invariant_ok.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_invariant_fail.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_invariant_ok.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_invariant_fail.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.provenance_invariant_ok.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.provenance_invariant_fail.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_invariant_ok.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_invariant_fail.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_exhaustiveness_sites_checked_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_non_exhaustive_sites_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_exhaustiveness_audit_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.adt_exhaustiveness_fail_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.invariant_violations_caught.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.invariant_all_pass.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.typed_mutation_audit_triggered_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.typed_mutation_violations_caught_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.provenance_blame_chain_hits_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.blame_chain_complete_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.blame_propagation_miss_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.full_strategy_force_rollback_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.contextual_force_audit_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.hard_gate_audits_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.hard_gate_force_rollback_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.hard_gate_strict_hold_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.hard_gate_sampled_skip_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.hard_gate_wired.store(1, std::memory_order_relaxed);
    // Issue #2814 M7 enforcement-link counters.
    g_typed_mutation_audit_counters.audit_enforcement_link_wired.store(1,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_enforcement_ran_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_enforcement_skipped_intentional_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_enforcement_gap_total.store(0, std::memory_order_relaxed);
    g_tls_enforcement_link_mid = 0;
    g_tls_enforcement_link = EnforcementLinkKind::None;
    g_typed_mutation_audit_counters.boundary_solve_hard_gate_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.boundary_solve_full_resync_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.boundary_solve_force_rollback_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.boundary_solve_truncated_seen_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.boundary_solve_hard_gate_wired.store(1,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_attempts.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_audits.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_ok.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_fail.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.aot_hotupdate_invariant_fail_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.jit_hotpath_audits.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_mutation_id_gen.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_mid_fallback_gen_total.store(0,
                                                                       std::memory_order_relaxed);
    // Issue #2836
    g_typed_mutation_audit_counters.audit_mid_fallback_refused_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.audit_mid_fallback_refuse_se_seq.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_prop_invariant_correlation_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_prop_invariant_pass_with_evidence_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_prop_invariant_fail_with_evidence_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.type_prop_evidence_lost_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.predicate_memo_evict_correlated_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_type_prop_fixpoint_rounds.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_type_prop_narrow_hits.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_type_prop_extended_ops.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_dce_narrow_hits.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_predicate_memo_evictions.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.last_invariant_all_ok.store(1, std::memory_order_relaxed);
    // Issue #2027 composite counters
    g_typed_mutation_audit_counters.composite_invariant_audits_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_invariant_ok_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_invariant_fail_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_partial_recover_type_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_partial_recover_linear_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_partial_recover_success_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_full_rollback_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_nested_audit_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_batch_audit_total.store(0, std::memory_order_relaxed);
    // Issue #2105 composite commit barrier
    g_typed_mutation_audit_counters.composite_commit_revalidate_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_ok_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_reject_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_solve_fail_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_linear_fail_total.store(
        0, std::memory_order_relaxed);
    // Issue #2180
    g_typed_mutation_audit_counters.composite_commit_solve_reuse_hit_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_solve_empty_cs_total.store(
        0, std::memory_order_relaxed);
    // Issue #2345
    g_typed_mutation_audit_counters.composite_commit_empty_cs_hard_miss_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_empty_cs_observe_total.store(
        0, std::memory_order_relaxed);
    // Issue #2509
    g_typed_mutation_audit_counters.composite_commit_unexpected_cs_work_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_expected_has_work_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_sdo_entered_total.store(
        0, std::memory_order_relaxed);
    // Issue #2610
    g_typed_mutation_audit_counters.composite_commit_auto_partial_from_cone_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_auto_partial_from_cone_observe_total.store(
        0, std::memory_order_relaxed);
    // Issue #2851
    g_typed_mutation_audit_counters.composite_commit_log_forces_partial_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_commit_log_forces_partial_observe_total.store(
        0, std::memory_order_relaxed);
    // Issue #2898
    g_typed_mutation_audit_counters.composite_required_type_fail_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_required_type_observe_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_required_type_checked_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_required_type_auto_fill_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_required_type_auto_fill_capped_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_required_type_reject_over_infer_total.store(
        0, std::memory_order_relaxed);
    clear_composite_required_solved();
    reset_composite_required_reject_over_infer_for_test();
    // Issue #2458
    g_typed_mutation_audit_counters.truncate_commit_observe_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.truncate_commit_reject_total.store(0,
                                                                       std::memory_order_relaxed);
    g_typed_mutation_audit_counters.truncate_commit_full_solve_recover_total.store(
        0, std::memory_order_relaxed);
    // Issue #2221
    g_typed_mutation_audit_counters.blame_commit_check_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.blame_commit_reject_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.blame_commit_incomplete_observe_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_cross_batch_linear_escape_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_escape_commit_blocked_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.composite_partial_recover_attempt_total.store(
        0, std::memory_order_relaxed);
    // Issue #2029 Full per-category partial recovery
    g_typed_mutation_audit_counters.partial_recovery_attempt_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_success_total.store(0,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_fail_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_type_total.store(0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_linear_total.store(0,
                                                                        std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_provenance_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.partial_recovery_adt_total.store(0, std::memory_order_relaxed);
    // Issue #2514 / #2545
    g_typed_mutation_audit_counters.linear_synth_boundary_force_rollback_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_synth_boundary_skip_recovery_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_synth_authority_unified.store(1,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_force_unified_a.store(1, std::memory_order_relaxed);
    // Issue #2563
    g_typed_mutation_audit_counters.linear_cross_closure_escape_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_force_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_observe_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_cap_trunc_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_wired.store(1, std::memory_order_relaxed);
    // Issue #2612
    g_typed_mutation_audit_counters.linear_cross_closure_depth2_entries_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_depth2_escape_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_depth_wired.store(
        1, std::memory_order_relaxed);
    // Issue #2623
    g_typed_mutation_audit_counters.linear_cross_closure_trunc_force_total.store(
        0, std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_depth_max.store(3,
                                                                         std::memory_order_relaxed);
    g_typed_mutation_audit_counters.linear_cross_closure_prod_depth_default.store(
        2, std::memory_order_relaxed);
    reset_linear_compact_root_consistency_for_test();
    set_last_proof_linear_root_count_for_test(0);
    reset_linear_ir_fastpath_counters_for_test();
    clear_type_linear_proof_outcome_for_test();
    clear_cone_outside_goal_drop_for_test();
    clear_occurrence_empty_after_fence_for_test();
    reset_abort_authority_hold_for_test();
    g_typed_mutation_audit_counters.linear_densify_scan_mismatch_inject_pending.store(
        0, std::memory_order_relaxed);
    aura_escape_move_gate_clear();
    reset_pending_full_solve_residual_for_test();
    reset_occurrence_persist_seq_for_test();
    apply_dev_audit_defaults(); // Sampled/4 + dev_audit_opt_in; clears production
    std::scoped_lock lock(g_trail().mu);
    for (auto& e : g_trail().ring)
        e = TypedMutationAuditEvent{};
}

// Issue #2703 / #2909: production hard-face when partial cone truncates
// outside-If OccurrenceGoals. Under infer_flat_partial soft/hard cone
// overflow (#2560), goals whose predicate If sits outside the truncated
// cone are dropped. Issue #2703 surfaces force_reason
// "cone_outside_goal_drop" (code 10). Issue #2909: production/Full +
// truncate + outside drop MUST force full-solve recover (or hard reject)
// before green commit — no silent half-green. Soft: counter-only.
// Quiet (no truncate / empty outside set): zero cost.
//
// Soft vs production decision table (#2909 AC6 — code comments only):
//   Soft + truncate + outside drop  → soft counter; allow (observe)
//   production/Full + truncate + outside drop → force recover OR reject
//   no truncate / empty outside set → zero cost (no counter / no solve)
inline std::atomic<std::uint64_t> g_cone_outside_goal_drop_total{0};
inline std::atomic<std::uint64_t> g_cone_outside_goal_drop_soft_total{0};
inline std::atomic<std::uint32_t> g_cone_outside_goal_drop_wired{1};
inline constexpr int kConeOutsideGoalDropIssue = 2703;
// Issue #2909: force-closure recover after cone truncate + outside drop.
// Counters declared earlier (before commit_readiness); accessors here.
inline constexpr int kConeTruncateForceClosureIssue = 2909;

[[nodiscard]] inline std::uint64_t cone_outside_goal_drop_total_v_read() noexcept {
    return g_cone_outside_goal_drop_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_outside_goal_drop_soft_total_v_read() noexcept {
    return g_cone_outside_goal_drop_soft_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t cone_outside_goal_drop_wired_v_read() noexcept {
    return g_cone_outside_goal_drop_wired.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_truncate_force_closure_attempt_total_v_read() noexcept {
    return g_cone_truncate_force_closure_attempt_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_truncate_force_closure_total_v_read() noexcept {
    return g_cone_truncate_force_closure_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_truncate_force_closure_reject_total_v_read() noexcept {
    return g_cone_truncate_force_closure_reject_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t cone_truncate_force_closure_wired_v_read() noexcept {
    return g_cone_truncate_force_closure_wired.load(std::memory_order_relaxed);
}

// Publish outside-If goal drop from infer_flat_partial (#2703 / #2909).
// Soft → soft_total only; production/Full → face total (commit hard path).
inline void publish_cone_outside_goal_drop(std::uint64_t n = 1) noexcept {
    if (n == 0)
        return;
    const bool hard = production_defaults_active() || get_strategy() == AuditStrategy::Full;
    if (hard)
        g_cone_outside_goal_drop_total.fetch_add(n, std::memory_order_relaxed);
    else
        g_cone_outside_goal_drop_soft_total.fetch_add(n, std::memory_order_relaxed);
}

// Issue #2911: publish unified refined-consistency drift face.
// Soft → observe only; production/Full → face latch for commit_readiness.
// Counters declared earlier (before commit_readiness); accessors here.
inline void note_refined_consistency_drift(bool production_hard) noexcept {
    if (production_hard) {
        g_refined_consistency_drift_face.store(1, std::memory_order_relaxed);
    } else {
        g_refined_consistency_observe_total.fetch_add(1, std::memory_order_relaxed);
    }
}
[[nodiscard]] inline bool refined_consistency_drift_face_hit() noexcept {
    return g_refined_consistency_drift_face.load(std::memory_order_relaxed) != 0;
}
[[nodiscard]] inline std::uint64_t refined_consistency_observe_total_v_read() noexcept {
    return g_refined_consistency_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t refined_consistency_reject_total_v_read() noexcept {
    return g_refined_consistency_reject_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t refined_consistency_recover_total_v_read() noexcept {
    return g_refined_consistency_recover_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t refined_consistency_wired_v_read() noexcept {
    return g_refined_consistency_wired.load(std::memory_order_relaxed);
}
inline void clear_refined_consistency_drift_for_test() noexcept {
    g_refined_consistency_drift_face.store(0, std::memory_order_relaxed);
    g_refined_consistency_observe_total.store(0, std::memory_order_relaxed);
    g_refined_consistency_reject_total.store(0, std::memory_order_relaxed);
    g_refined_consistency_recover_total.store(0, std::memory_order_relaxed);
}

// Test / recover reset.
inline void clear_cone_outside_goal_drop_for_test() noexcept {
    g_cone_outside_goal_drop_total.store(0, std::memory_order_relaxed);
    g_cone_outside_goal_drop_soft_total.store(0, std::memory_order_relaxed);
}
inline void clear_cone_truncate_force_closure_for_test() noexcept {
    g_cone_truncate_force_closure_attempt_total.store(0, std::memory_order_relaxed);
    g_cone_truncate_force_closure_total.store(0, std::memory_order_relaxed);
    g_cone_truncate_force_closure_reject_total.store(0, std::memory_order_relaxed);
    // Issue #2962: Agent-facing residual counters (same test reset surface).
    g_cone_outside_goal_drop_recover_ok_total.store(0, std::memory_order_relaxed);
    g_cone_outside_goal_drop_reject_total.store(0, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_outside_goal_drop_recover_ok_total_v_read() noexcept {
    return g_cone_outside_goal_drop_recover_ok_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t cone_outside_goal_drop_reject_total_v_read() noexcept {
    return g_cone_outside_goal_drop_reject_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t cone_outside_goal_drop_recover_reject_wired_v_read() noexcept {
    return g_cone_outside_goal_drop_recover_reject_wired.load(std::memory_order_relaxed);
}

// ── Issue #2847: region type/occurrence commit bind ────────────────────
// Residual of #2724/#2760/#2761: region concurrent admit isolates AST
// topology mutation but type/occurrence state is still per-Evaluator
// shared (solve_delta_cs_ / occurrence_goals_ / type_dep). Two fibers on
// "disjoint" regions can cross-talk via shared CS. This face rejects
// commit when any touched OccurrenceGoal predicate node bit falls
// outside the admitted cone/ImpactScope mask.
//
// Soft: metric only (region_type_cross_talk_observe_total).
// production / Full: reject (region_type_cross_talk_reject_total) + face
// for commit_readiness force_reason "region_type_cross_talk" (code 13).
// mask==0 / GlobalExclusive: zero cost (region_type_commit_ok short-circuit).
inline constexpr int kRegionTypeCrossTalkIssue = 2847;
inline std::atomic<std::uint64_t> g_region_type_cross_talk_observe_total{0};
inline std::atomic<std::uint64_t> g_region_type_cross_talk_reject_total{0};
// Face latch for commit_readiness (1 = hit; cleared for tests / recover).
inline std::atomic<std::uint8_t> g_region_type_cross_talk_face{0};
inline std::atomic<std::uint32_t> g_region_type_cross_talk_wired{1};

[[nodiscard]] inline std::uint64_t region_type_cross_talk_observe_total_v_read() noexcept {
    return g_region_type_cross_talk_observe_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t region_type_cross_talk_reject_total_v_read() noexcept {
    return g_region_type_cross_talk_reject_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t region_type_cross_talk_wired_v_read() noexcept {
    return g_region_type_cross_talk_wired.load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool region_type_cross_talk_face_hit() noexcept {
    return g_region_type_cross_talk_face.load(std::memory_order_relaxed) != 0;
}
inline void clear_region_type_cross_talk_for_test() noexcept {
    g_region_type_cross_talk_observe_total.store(0, std::memory_order_relaxed);
    g_region_type_cross_talk_reject_total.store(0, std::memory_order_relaxed);
    g_region_type_cross_talk_face.store(0, std::memory_order_relaxed);
}

// Map OccurrenceGoal predicate NodeId → one bit of a 64-bit cone mask
// (same 63-bit packing as impact_block_to_region_mask_bit / region_key
// — no tree walk). Hot path remains pure arithmetic.
[[nodiscard]] inline std::uint64_t node_id_to_region_mask_bit(std::uint32_t node_id) noexcept {
    if (node_id == 0)
        return 0;
    return 1ULL << (static_cast<std::uint64_t>(node_id) % 63ull);
}

// Pure gate: admitted_mask==0 → ok (global exclusive / quiet).
// touched==0 → ok (no type/occurrence work this boundary).
// Else: every touched bit must sit inside admitted_mask.
[[nodiscard]] inline bool region_type_commit_ok(std::uint64_t admitted_mask,
                                                std::uint64_t touched_type_mask) noexcept {
    if (admitted_mask == 0)
        return true;
    if (touched_type_mask == 0)
        return true;
    return (touched_type_mask & ~admitted_mask) == 0;
}

// Note cross-talk. production_hard → reject counter + face latch;
// Soft → observe counter only (commit may still succeed).
inline void note_region_type_cross_talk(bool production_hard) noexcept {
    if (production_hard) {
        g_region_type_cross_talk_reject_total.fetch_add(1, std::memory_order_relaxed);
        g_region_type_cross_talk_face.store(1, std::memory_order_release);
    } else {
        g_region_type_cross_talk_observe_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #2704: production hard-face on OccurrenceGoal rehydrate miss after
// steal / densify fence. TypeChecker::note_steal_or_densify_epoch_fence
// advances cache epoch + prunes stale OccurrenceGoals + attempts
// rehydrate_occurrence_from_persist. When rehydrate returns 0 under
// production (persist enabled but buffer empty / wrong mid / no prior
// snapshot), the code only bumps occurrence_persist_rehydrate_miss_total
// and continues. After steal / Moving densify, live occurrence priority
// roots can be empty while Agents still see a green commit path.
// This issue surfaces the distinct force_reason
// "occurrence_empty_after_fence" (code 11) and bumps
// g_occurrence_empty_after_fence_total. Soft path bumps counter only;
// production path hard-rejects commit (no silent allow).
inline std::atomic<std::uint64_t> g_occurrence_empty_after_fence_total{0};
inline std::atomic<std::uint64_t> g_occurrence_empty_after_fence_soft_total{0};
inline std::atomic<std::uint32_t> g_occurrence_empty_after_fence_wired{1};
inline constexpr int kOccurrenceEmptyAfterFenceIssue = 2704;

[[nodiscard]] inline std::uint64_t occurrence_empty_after_fence_total_v_read() noexcept {
    return g_occurrence_empty_after_fence_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint64_t occurrence_empty_after_fence_soft_total_v_read() noexcept {
    return g_occurrence_empty_after_fence_soft_total.load(std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t occurrence_empty_after_fence_wired_v_read() noexcept {
    return g_occurrence_empty_after_fence_wired.load(std::memory_order_relaxed);
}

// Test reset.
inline void clear_occurrence_empty_after_fence_for_test() noexcept {
    g_occurrence_empty_after_fence_total.store(0, std::memory_order_relaxed);
    g_occurrence_empty_after_fence_soft_total.store(0, std::memory_order_relaxed);
}

// Issue #2896: fence rehydrate miss → latch #2704 face so
// commit_readiness_live_policy hard-rejects under production/Full.
// Soft (hard=false) bumps soft_total only (observe). Call from
// TypeChecker::note_steal_or_densify_epoch_fence after rehydrate
// returns 0 while persist is enabled.
inline void note_occurrence_empty_after_fence(bool production_hard) noexcept {
    if (production_hard) {
        g_occurrence_empty_after_fence_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_occurrence_empty_after_fence_soft_total.fetch_add(1, std::memory_order_relaxed);
    }
}

// Issue #2716: counter for the occurrence hard-face active branch
// (production / Full + face hit). Bumped when commit_readiness_live_policy
// detects a face hit under prod/Full — surface for Agent dashboards
// to attribute "active face wired in" vs "face fired but Soft path
// observed only". Additive — no regression on #2703 / #2704 /
// #2621 / #2458 / #2608 query keys. NOTE: the inline std::atomic
// definition was hoisted to before commit_readiness_live_policy
// (search #2728 ship co-traveler); the v_read accessor below references
// it by name.
[[nodiscard]] inline std::uint64_t occurrence_hard_face_full_solve_recover_total_v_read() noexcept {
    return g_occurrence_hard_face_full_solve_recover_total.load(std::memory_order_relaxed);
}
inline void reset_occurrence_hard_face_full_solve_recover_total_for_test() noexcept {
    g_occurrence_hard_face_full_solve_recover_total.store(0, std::memory_order_relaxed);
}

} // namespace aura::compiler::typed_audit

#endif // AURA_COMPILER_TYPED_MUTATION_AUDIT_H
