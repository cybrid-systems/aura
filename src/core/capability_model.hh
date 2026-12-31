#include "core/scale_constants.hh"
// capability_model.hh — Issues #1180/#1187/#1192/#1565: Capability Effects SSOT.
// Module consumers: `import aura.core.capability_model;` re-exports this
// header. Non-module TUs: #include. Do not reintroduce a stub Effect enum
// in capability_model.ixx.

#ifndef AURA_CORE_CAPABILITY_MODEL_HH
#define AURA_CORE_CAPABILITY_MODEL_HH

#include "core/workspace_epoch.hh"
#include "core/security_event.hh"     // #2388 dual-write kinds
#include "core/security_event_wal.hh" // #2388 emit_security_event_durable
#include "core/provenance_tracker.hh" // #4692: rearm re-checks the mint posture

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Issue #3801 / #3837: IsolationDeny + string write-fence deny SE mid joins
// TypedMid-then-epoch (strong def in evaluator_security.cpp). Weak so
// core-only / light-link TUs still link; null → Mutation epoch.
extern "C" std::uint64_t aura_isolation_deny_se_mid() noexcept __attribute__((weak));

// Issue #3844: hard face = production_defaults || Full (strong def in
// typed_mutation_audit_hooks.cpp via production_hard_face_active). Weak so
// core-only links still compile; null → treat as hard (never invent epoch).
extern "C" int aura_production_hard_face_active_probe() noexcept __attribute__((weak));

// Issue #4440: write-fence fiber join. Same declaration as workspace_isolation.
extern "C" std::uint64_t aura_fiber_current_id();

namespace aura::core::capability {

inline constexpr int kCapabilityModelPhase = 2; // #1565 enforcement
inline constexpr int kCapabilityModelIssue = 1565;
// Issue #3542: mutate MacroIntroduced opt-out requires MacroSelfEvo.
inline constexpr int kMacroMutateCapabilityFenceIssue = 3542;
// Issue #2055: grant/revoke bound to WorkspaceEpoch Mutation + fiber.
inline constexpr int kGrantEpochFiberBindIssue = 2055;
// Issue #2154: sliding grant_min_valid_epoch window on Mutation epoch bump.
inline constexpr int kGrantEpochRetainWindowIssue = 2154;
// Production multi-tenant / Strict default retain window (last K epochs).
inline constexpr std::uint64_t kDefaultGrantEpochRetainWindowMultiTenant = 64;
// Issue #2529: Restricted single-tenant production default (smaller than
// multi-tenant K=64) so privilege-sticky grants still slide off under long
// Mutation epoch advance. AURA_GRANT_EPOCH_RETAIN always overrides.
inline constexpr std::uint64_t kDefaultGrantEpochRetainWindowRestricted = 16;
// Issue #2529 stamp.
inline constexpr int kGrantEpochRetainRestrictedIssue = 2529;
// Issue #3876: Agent/posture bits after grant-epoch retain. effects_for
// ORs !revoked&&!stolen; retain lives in provenance_ok. effects_effective_for
// skips retain-expired grants so has_capability matches require_effect.
inline constexpr int kEffectsEffectiveRetainIssue = 3876;
// Issue #4440: TenantAdmin write fences use the two-arg locked view
// (retain, epoch-0 hard face, session mid, hard fiber). effects_for_locked
// stays the retain-blind OR for require_effect and lost-TA notify.
inline constexpr int kTenantAdminWriteFenceRetainIssue = 4440;
// Issue #3207: dual-Evaluator cascade + consume linearizability on the
// process-global CapabilityRegistry (no per-Evaluator shard).
inline constexpr int kCapabilityDualEvaluatorCascadeIssue = 3207;
// Issue #3209: steal × nested abort × resume session-grant quiesce
// (mark_stolen → revoke_for_mid; mid clear is commutative no-op after).
inline constexpr int kCapabilitySessionQuiesceIssue = 3209;
// Issue #3241: concurrent outermost sharing process Mutation epoch as
// session_mid — revoke key is (mid, fiber); fiber=0 is legacy mid-only.
inline constexpr int kCapabilitySessionPeerFiberIssue = 3241;
// Issue #3799: production Restricted/Strict + hard_fiber_isolation (MT)
// must never mid-only revoke (fiber_id=0) — peer outermost session grants
// sharing WorkspaceEpoch::Mutation mid would become collateral. Fail-closed
// (observe via session_bound_orphan_detected_total); Soft/Off + soft-share
// Restricted retain legacy mid-only (#3241 AC3).
inline constexpr int kCapabilitySessionRevokeFiberZeroIssue = 3799;
// Issue #4038: fiber_id=0 under production+hard_fiber is the fiberless
// outermost (host/REPL/compiler thread, g_current_fiber==nullptr). Its
// Guard exit revokes the HOST cohort — live session rows with
// bound_mutation_id==mid AND grant_fiber_id==0 (the same key the mint
// used) — and only orphan-observes peer rows (grant_fiber_id!=0,
// #3799 preserved). provenance/effects skip stale session rows so a
// leaked row can neither authorize nor brick later checks.
inline constexpr int kCapabilitySessionRevokeHostCohortIssue = 4038;
// Issue #3992: mid-revoke grant-row stamp is hard-face invent only
// (Soft keeps revoke_epoch 0 when Mutation epoch is unset).
inline constexpr int kCapabilityMidRevokeEpochHonestIssue = 3992;
// Issue #3995: sandbox-downgrade / allow_cross policy gates take mtx +
// effects_for_locked (TOCTOU vs concurrent TA/wildcard revoke).
inline constexpr int kPolicyGateLockedCapabilityIssue = 3995;
// Issue #4012: sandbox downgrade SE reason is distinct from grant-effect;
// explicit TenantAdmin required (wildcard-only stripped per #3144/#3362).
inline constexpr int kSandboxDowngradeExplicitTenantAdminIssue = 4012;
// Issue #3996: session high-bits mint is token-based (caller_principal==0
// = dedicated grant_session / fixture), not shape-based session_bound.
// Evaluator paths pass capability_tenant_id_ so same-tenant Mutate still
// needs TenantAdmin at grant_locked SSOT.
inline constexpr int kSessionHighBitsGrantFenceIssue = 3996;
// Issue #3844: grant/SE epoch invent residual — Epoch = WorkspaceEpoch
// Mutation only (never phantom 1 under hard face).
inline constexpr int kGrantEpochNoPhantomIssue = 3844;

// Issue #3844: Mutation-epoch stamp for grant/SE provenance.
// Hard (production_defaults || Full, or probe absent): 0 stays 0.
// Soft: optional observe stamp 1 when Mutation epoch is unset (#2493 AC4).
[[nodiscard]] inline bool capability_epoch_hard_face() noexcept {
    if (aura_production_hard_face_active_probe)
        return aura_production_hard_face_active_probe() != 0;
    return true; // Vocabulary-true default when probe unlinked
}

[[nodiscard]] inline std::uint64_t stamp_grant_mutation_epoch() noexcept {
    const auto me = ::aura::core::current_mutation_epoch();
    if (capability_epoch_hard_face())
        return me;                                       // 0 stays 0 — WorkspaceEpoch Mutation only
    return me != 0 ? me : static_cast<std::uint64_t>(1); // Soft observe
}


// First-class effects (layout-stable uint16_t bitflags).
enum class Effect : std::uint16_t {
    None = 0,
    Read = 1 << 0,
    Write = 1 << 1,
    Exec = 1 << 2,
    Mutate = 1 << 3,
    Network = 1 << 4,
    Ffi = 1 << 5,
    Render = 1 << 6,
    // Issue #2023: Agent / multi-tenant macro self-evolution policy gate.
    // Distinct from Mutate — expand can run without mutate, but still needs
    // MacroSelfEvo when sandbox is Strict / Restricted+active.
    MacroSelfEvo = 1 << 7,
    // Issue #2387: previously string-only sensitive caps promoted into the
    // Effect matrix so has_capability / grant_epoch / fiber bind share one
    // authority with Mutate/FFI. Non-security compile-stats / fiber / query
    // display names stay string-list only (staged).
    TenantAdmin = 1 << 8, // tenant-admin
    Syscall = 1 << 9,     // syscall (high-risk arbitrary syscall)
};

// Issue #4575: Soft launcher token. Not an env var and not a new Effect bit.
// Opt-in extras are only Read/Write/Exec/Network/Ffi. Mutate|Read is the
// default mask; TenantAdmin, Syscall, and MacroSelfEvo never ride along.
inline constexpr char kSoftAutoGrantName[] = "soft-auto-grant";
inline constexpr char kSoftAutoGrantReason[] = "soft-auto-grant";
inline constexpr std::uint16_t kSoftSessionOptInMask =
    static_cast<std::uint16_t>(Effect::Read) | static_cast<std::uint16_t>(Effect::Write) |
    static_cast<std::uint16_t>(Effect::Exec) | static_cast<std::uint16_t>(Effect::Network) |
    static_cast<std::uint16_t>(Effect::Ffi);

// Issue #5885: `--grant mutate:rebind` is not Effect::Mutate. It admits
// only the op "mutate:rebind" (hot-swap one top-level define). set-code,
// every other mutate:* op, and write stay on the Mutate / Write bits.
// An allow is audited with reason kRebindGrantReason. Armed once at
// startup; clear_for_test disarms it. Not a package capability bit.
inline constexpr char kRebindGrantOp[] = "mutate:rebind";
inline constexpr char kRebindGrantReason[] = "mutate:rebind";

inline std::atomic<bool>& rebind_grant_armed() noexcept {
    static std::atomic<bool> armed{false};
    return armed;
}

inline void arm_rebind_grant() noexcept {
    rebind_grant_armed().store(true, std::memory_order_release);
}

inline void disarm_rebind_grant() noexcept {
    rebind_grant_armed().store(false, std::memory_order_release);
}

[[nodiscard]] inline bool rebind_grant_is_armed() noexcept {
    return rebind_grant_armed().load(std::memory_order_acquire);
}

// Issue #2023: policy limits for macro expansion (capability layer).
// Internal hard depth (MAX_HYGIENE_DEPTH=1024) remains last-resort safety;
// these bounds are the supervisor-tunable policy. Zero max_depth or
// max_expansion_passes means "deny" when the capability check is active.
struct MacroSelfEvoPolicy {
    std::uint32_t max_expansion_passes = ::aura::scale::kBits32;
    std::uint32_t max_depth =
        ::aura::scale::kTwoHundredFiftySix; // tighter than internal hard limit 1024
    bool allow_rest_hygiene = true;
    bool allow_concurrent_fiber = true;
    // Issue #2243: enforce strict-mode hygiene defaults under multi-tenant.
    // Default-ON for granted policies; Off-mode policy overrides to false below.
    bool force_hygienic = true;
    // 0 = unlimited. Hard ceiling on name_map size during expand; prevents
    // memory amplification from adversarial macros.
    std::uint32_t max_gensym_map_size = 0;
    // 0 = unlimited. Maps into the C-linkage per-fiber violation budget
    // helper at expand entry, complementing #2241's #2097 violation counter.
    std::uint32_t max_violations_per_fiber = 0;
};

// Result of check_macro_self_evo (expand entry gate).
struct MacroSelfEvoCheck {
    bool allowed = true;
    MacroSelfEvoPolicy effective{};
    const char* deny_reason = nullptr; // stable string literal when !allowed
};

// Issue #3304: parallel capability-deny reason family (analogous to
// kHygieneLimitReason* but for capability denials — MacroSelfEvo sits
// outside the hygiene taxonomy because it is a capability gate, not a
// hygiene ceiling/depth/pass. Agent tooling keys on these codes via
// capability_deny_last_reason_string() to distinguish "capability not
// granted" from "provenance fence" from "policy missing" from "limits
// are zero". Each code also stamps kHygieneLimitReasonCapabilityDeny (7)
// into the unified g_macro_hygiene_last_limit_reason atomic so the
// agent's existing last_limit_reason query routes correctly (the 7
// sentinel switches the agent into capability-replay mode).
//
// Order is stable — agents rely on the numeric code (do NOT renumber).
inline constexpr std::uint8_t kCapabilityDenyReasonNone = 0;
inline constexpr std::uint8_t kCapabilityDenyReasonNotGranted = 1;      // !has_bit && !wildcard_ok
inline constexpr std::uint8_t kCapabilityDenyReasonProvenanceFence = 2; // epoch/fiber/mid mismatch
inline constexpr std::uint8_t kCapabilityDenyReasonPolicyMissing = 3; // !has_policy && !wildcard_ok
inline constexpr std::uint8_t kCapabilityDenyReasonLimitsZero =
    4; // pol.max_depth==0 || pol.max_expansion_passes==0

// Issue #3304: per-fibre global atomic for the last capability-deny
// reason (parallel to g_macro_hygiene_last_limit_reason). Set on every
// deny site in check_macro_self_evo (and any future capability gate).
inline std::atomic<std::uint8_t> g_capability_deny_last_reason{0};

// Issue #3304 CI build fix: cannot extern-declare
// aura::compiler::macro_exp::g_macro_hygiene_last_limit_reason here —
// this header is #included inside the aura.compiler.macro_expansion module
// purview, where a non-module extern declaration conflicts with the module's
// export. Instead, route through an extern "C" bridge hook (defined in the
// macro_expansion.cpp global module fragment, alongside the existing
// aura_macro_* weak bridges) that performs the sentinel store.
extern "C" void aura_macro_hygiene_capability_deny_sentinel(void) noexcept;

// Issue #3304: public API mirroring note_hygiene_last_limit_reason.
// Stamps both g_capability_deny_last_reason (capability-side atomic)
// and g_macro_hygiene_last_limit_reason (with the kHygieneLimitReason
// CapabilityDeny=7 sentinel). The unified last_limit_reason API surface
// routes the agent to capability_deny_last_reason_string() when it
// sees the 7 sentinel.
inline void note_capability_deny_last_reason(std::uint8_t code) noexcept {
    g_capability_deny_last_reason.store(code, std::memory_order_relaxed);
    // Also bump the unified hygiene atomic so the agent's existing
    // last_limit_reason_string() reads "capability-deny" (case 7 in
    // macro_expansion.cpp). One unified surface; two parallel families.
    aura_macro_hygiene_capability_deny_sentinel();
}

// Issue #3304: stable string for the last capability-deny reason code.
// Order matches the kCapabilityDenyReason* constants above.
[[nodiscard]] inline const char* capability_deny_last_reason_string() noexcept {
    switch (g_capability_deny_last_reason.load(std::memory_order_relaxed)) {
        case 1:
            return "capability-not-granted";
        case 2:
            return "capability-provenance-fence";
        case 3:
            return "capability-policy-missing";
        case 4:
            return "capability-limits-zero";
        default:
            return "";
    }
}

[[nodiscard]] constexpr Effect operator|(Effect a, Effect b) noexcept {
    return static_cast<Effect>(static_cast<std::uint16_t>(a) | static_cast<std::uint16_t>(b));
}
[[nodiscard]] constexpr Effect operator&(Effect a, Effect b) noexcept {
    return static_cast<Effect>(static_cast<std::uint16_t>(a) & static_cast<std::uint16_t>(b));
}
[[nodiscard]] constexpr bool has_effect(Effect set, Effect bit) noexcept {
    return (static_cast<std::uint16_t>(set) & static_cast<std::uint16_t>(bit)) != 0;
}

using TenantId = std::uint64_t;

// Provenance snapshot for audit (does not change StableNodeRef layout).
// Issue #2149: `epoch` is WorkspaceEpoch **Mutation** only (same counter
// as make_grant_provenance / CapabilityGrant::grant_epoch). Bridge is
// AOT/JIT/closure freshness — not a security fence key.
struct EffectProvenance {
    std::uint32_t node_id = 0;
    std::uint16_t gen = 0;
    std::uint64_t mutation_id = 0;
    std::uint32_t workspace_id = 0;
    std::uint32_t fiber_id = 0;
    std::uint64_t epoch = 0; // Mutation epoch (never Bridge as primary)
};

// CapabilityGrant — keep field set stable (name, effects, tenant_id).
// Optional provenance binding lives alongside, not inside layout-critical core.
struct CapabilityGrant {
    std::string name; // owned for registry
    Effect effects = Effect::None;
    TenantId tenant_id = 0;
    // #1565: provenance binding + delegation audit (additive fields ok)
    std::uint64_t bound_mutation_id = 0;
    std::uint32_t bound_node_id = 0;
    std::uint64_t grant_epoch = 0; // WorkspaceEpoch Mutation at grant (#2055)
    // Issue #2055: fiber that issued the grant (audit / cross-fiber blame).
    std::uint32_t grant_fiber_id = 0;
    // Issue #2055: mutation epoch at revoke time (0 = never revoked / legacy).
    std::uint64_t revoke_epoch = 0;
    bool revoked = false;
    // Issue #2586: single-use / mutation-bound grant — auto-revoke after
    // first successful check_and_record_effect that this grant contributed
    // required bits to. Layout-additive at end of struct so existing
    // serialized / stable-layout consumers keep binary compat.
    // Deny path does NOT consume (retryable).
    bool single_use = false;
    // Issue #2944: mutation-session grant — valid only while call mid
    // equals bound_mutation_id under Restricted/Strict; auto-revoked on
    // outermost MutationBoundary exit for that mid (success or fail).
    // Complements single_use (first-success consume) for multi-step
    // self-evo under one mid without durable sticky grants. Soft/Off
    // ignores session_bound for enforcement (zero cost, AC3).
    bool session_bound = false;
    // Issue #3142: stolen flag — set by fiber steal path so caller-side
    // check_and_record_effect fails on a stolen SessionBound entry (no
    // double-consume). Layout-additive at END of struct per #2906.
    bool stolen = false;
    // Issue #4575: Soft launcher session. Layout-additive at END.
    // Not single-use and not swept by session-mid-exit / orphan sweep.
    // Re-armed to the live check mid. A non-soft re-grant of the same
    // name clears these (apply) so a TenantAdmin grant cannot inherit
    // the lifetime. source is empty on ordinary rows.
    bool soft_session = false;
    std::uint32_t workspace_id = 0;
    char source[32]{};
};

// Sandbox mode mirror for effect checks (written only via sandbox::set_mode).
enum class EffectSandboxMode : std::uint8_t {
    Off = 0,
    Restricted = 1, // sandbox_mode_ style: need grant when active
    Strict = 2,     // always require grant for side effects
};

struct EffectAuditEntry {
    std::uint64_t seq = 0;
    std::uint64_t timestamp_ms = 0;
    Effect required = Effect::None;
    Effect actual = Effect::None;
    TenantId tenant_id = 0;
    EffectProvenance prov{};
    bool denied = false;
    // Issue #2427 AC4: sandbox_mode observed at record time (policy flip audit).
    EffectSandboxMode sandbox_mode = EffectSandboxMode::Off;
    char op[40]{};
};

// Issue #2425: per-slot atomic publish so readers never observe a torn
// multi-field EffectAuditEntry. Writer fills `data` then stores
// publish_seq = entry.seq + 1 with release. Reader acquire-loads
// publish_seq, copies data under audit_ring_mtx_, re-checks publish_seq
// (double-check). 0 = never published / cleared.
struct PublishedAuditSlot {
    std::atomic<std::uint64_t> publish_seq{0};
    EffectAuditEntry data{};
};

struct CapabilityEffectMetrics {
    std::atomic<std::uint64_t> capability_effect_enforced_total{0};
    std::atomic<std::uint64_t> capability_effect_denied_total{0};
    std::atomic<std::uint64_t> capability_provenance_mismatch_total{0};
    // Issue #2707: zero mid on either grant.bound_mutation_id or
    // prov.mutation_id under Restricted/Strict (fail-closed join deny).
    // Subset of provenance_mismatch; Agents can chart zero-join holes
    // separately from strict-equality mismatches (mid N vs N+1).
    std::atomic<std::uint64_t> capability_mid_join_zero_deny_total{0};
    std::atomic<std::uint64_t> capability_grant_total{0};
    std::atomic<std::uint64_t> capability_revoke_total{0};
    std::atomic<std::uint64_t> capability_check_total{0};
    std::atomic<std::uint64_t> capability_audit_total{0};
    // Issue #2023: MacroSelfEvo expand gate
    std::atomic<std::uint64_t> macro_self_evo_check_total{0};
    std::atomic<std::uint64_t> macro_self_evo_allowed_total{0};
    std::atomic<std::uint64_t> macro_self_evo_denied_total{0};
    std::atomic<std::uint64_t> macro_self_evo_depth_clamp_total{0};
    std::atomic<std::uint64_t> macro_self_evo_pass_clamp_total{0};
    // Issue #2055: WorkspaceEpoch + fiber bind observability
    std::atomic<std::uint64_t> capability_grant_epoch_bound_total{0};
    std::atomic<std::uint64_t> capability_revoke_epoch_bound_total{0};
    std::atomic<std::uint64_t> capability_grant_fiber_bound_total{0};
    std::atomic<std::uint64_t> capability_fiber_mismatch_total{0};
    std::atomic<std::uint64_t> capability_epoch_fence_hit_total{0};
    // Issue #2149: Mutation vs Bridge diverge on effect-check path
    // (observability only; Bridge is never the security fence key).
    std::atomic<std::uint64_t> capability_mutation_bridge_split_total{0};
    // Issue #2151: hard-deny on grant_fiber_id mismatch (when policy on).
    std::atomic<std::uint64_t> capability_fiber_hard_deny_total{0};
    // Issue #2883: side-effect entry-point hard deny when the current
    // fiber resume had a hard principal mismatch under production.
    // Distinct from capability_fiber_hard_deny_total (which fires on
    // grant_fiber_id mismatch in provenance_ok) and from
    // tenant_scope_mismatch_hard_total (which fires on detection).
    // This counter fires only on actual side-effect denial at
    // require_effect* / check_and_record_effect / grant_effect_*.
    std::atomic<std::uint64_t> capability_fiber_principal_mismatch_hard_deny_total{0};
    // Issue #2154: sliding grant_min_valid window advanced on epoch bump.
    std::atomic<std::uint64_t> capability_grant_epoch_window_advance_total{0};
    // Issue #2688 / #2943: production-default hard_fiber_isolation + grant
    // epoch retain window. Wired in apply_production_security_defaults
    // (multi-tenant OR Strict → hard=true + K=64; pure Restricted → K=16
    // hard=false; Soft → K=0 hard=false). #2943 closes residual soft share
    // under pure Strict (was multi-tenant-only after #2835). Env overrides
    // AURA_HARD_FIBER_ISOLATION / AURA_GRANT_EPOCH_RETAIN in
    // security_defaults.hh. kCapabilityProductionDefaultIssue stays 2688
    // for lineage; schema-2943 is additive on posture / effect-stats.
    inline static constexpr int kCapabilityProductionDefaultIssue = 2688;
    // Issue #2943: production multi-tenant/Strict default hard fiber.
    inline static constexpr int kProductionHardFiberDefaultIssue = 2943;
    // Issue #2586: single-use grant consumption counter (parity
    // capability_revoke_total for histogram breakdown of revoke reasons —
    // auto-revoke vs operator-revoke).
    std::atomic<std::uint64_t> capability_single_use_consumed_total{0};
    // Issue #2882: production default single-use overrides for high-risk
    // (Mutate / MacroSelfEvo / TenantAdmin / Syscall) under Restricted/Strict.
    // Counts (a) forced single_use on the default `grant_effect_capability`
    // surface and (b) explicit `grant_effect_durable` admin overrides —
    // Agent dashboards chart privilege-sticky risk separately from the
    // common-case auto-revoke path (#2586).
    std::atomic<std::uint64_t> capability_high_risk_forced_single_use_total{0};
    std::atomic<std::uint64_t> capability_durable_high_risk_grant_total{0};
    // Issue #2944: mutation-session grant lifecycle.
    // session_grant_total: grants stamped session_bound=true.
    // session_revoke_total: auto-revokes on outermost boundary exit.
    // live_session_grants: residual live session-bound grants (zero-cost
    // early-out for Soft / no-session happy path, AC3).
    std::atomic<std::uint64_t> capability_session_grant_total{0};
    std::atomic<std::uint64_t> capability_session_revoke_total{0};
    std::atomic<std::uint64_t> capability_live_session_grants{0};
    // Issue #2967: durable high-risk grant denied at the call site — caller
    // lacks TenantAdmin (or equivalent meta-privilege) or the mandatory
    // agent-stable audit reason is empty. Appended at struct END (never
    // insert mid-struct: stale module BMIs writing at wrong offsets corrupt
    // neighboring heap — see #2906).
    std::atomic<std::uint64_t> capability_durable_grant_deny_total{0};
    // Issue #2969: registry write-fence deny — grant/revoke targeting a
    // foreign tenant id (tenant_id != 0 && tenant_id != capability_tenant_id_)
    // under production (Restricted/Strict) without TenantAdmin. Appended at
    // struct END (never insert mid-struct: stale module BMIs writing at wrong
    // offsets corrupt neighboring heap — see #2906).
    std::atomic<std::uint64_t> capability_grant_foreign_tenant_deny_total{0};
    // Issue #3029: grant_macro_self_evo denied under Restricted/Strict
    // without TenantAdmin. Appended at struct END (never insert mid-struct).
    std::atomic<std::uint64_t> capability_macro_self_evo_grant_deny_total{0};
    // Issue #3048: session-grant revoke via steal-complete vs force-cancel /
    // mark_outermost_failed (distinct from #2944 session-mid-exit). Appended
    // at struct END (never insert mid-struct: stale module BMIs writing at
    // wrong offsets corrupt neighboring heap — see #2906).
    std::atomic<std::uint64_t> capability_session_revoke_steal_total{0};
    // Issue #3141: kCapWildcard write-fence deny — production caller holds
    // kCapWildcard but NOT explicit TenantAdmin attempts privilege-bearing
    // string-path grant_capability("self-evo"|"tenant-admin"|...). Closes
    // privilege escalation via wildcard → full Effect mask → check passes →
    // grant succeeds. Appended at struct END (never insert mid-struct).
    std::atomic<std::uint64_t> capability_wildcard_write_fence_deny_total{0};
    // Issue #3144: kCapWildcard持卡但不显式 TenantAdmin → effects_for() 查询 path
    // strip TenantAdmin + MacroSelfEvo bits (caller cannot pass
    // require_effect(TenantAdmin) check; independent of #3141 grant_capability
    // string path). Soft/Off zero-cost (no strip; wildcard contract preserved).
    // Appended at struct END per #2906.
    std::atomic<std::uint64_t> wildcard_strip_tenant_admin_effect_total{0};
    // Issue #3142: SessionBound revoke cascade counters (additive; appended at
    // struct END per #2906). dtor_total: cascade revoke on nested TenantScope
    // dtor / abort. steal_total: stolen flag set on fiber steal path.
    // orphan_total: orphan grant caught at audit (live_session_grants > 0 but
    // no caller is tracked; defense-in-depth metric for long-run chaos).
    std::atomic<std::uint64_t> session_bound_revoked_on_scope_dtor_total{0};
    std::atomic<std::uint64_t> session_bound_revoked_on_steal_total{0};
    std::atomic<std::uint64_t> session_bound_orphan_detected_total{0};
    std::atomic<std::uint64_t> capability_session_revoke_abort_total{0};
    // Issue #3090: production (Restricted/Strict) grant refused when
    // prov.mutation_id == 0 — same refuse semantics as
    // resolve_audit_mutation_id (#2836). Grants no longer synthesize
    // bound_mid = epoch ?: 1 (which produced phantom mid=1 entries that
    // could not be joined with Typed trail / SE mid=0 refuse events).
    // Distinct from capability_mid_join_zero_deny_total (which fires at
    // provenance_ok check side, #2707): this counter fires at grant write
    // side. Appended at struct END (never insert mid-struct: #2906).
    std::atomic<std::uint64_t> capability_grant_mid_refused_total{0};
    // Issue #3177: production (Restricted/Strict) durable high-risk grants
    // (Mutate / MacroSelfEvo / TenantAdmin / Syscall) now stamp
    // session_bound=true by default so outermost MutationBoundaryGuard exit
    // / TenantScope dtor / steal-abort revokes them (#2944/#3048/#3142
    // path). The original single_use=false (privilege-sticky) is closed.
    // Appended at struct END per #2906 — never insert mid-struct (stale
    // module BMIs writing at wrong offsets corrupt neighboring heap).
    std::atomic<std::uint64_t> capability_durable_session_bound_total{0};
    // Issue #3542: mutate of MacroIntroduced with :allow-macro? / global
    // opt-out but no MacroSelfEvo (wildcard strip #3144). Append END.
    std::atomic<std::uint64_t> macro_mutate_capability_deny_total{0};
};

// Issue #2149: security provenance vocabulary — Mutation only.
inline constexpr int kEffectEpochUnifyIssue = 2149;
// Issue #3335: mutation audit ring.epoch uses Mutation (not Bridge).
inline constexpr int kMutationAuditEpochUnifyIssue = 3335;
// Issue #2151: optional hard-deny on grant_fiber_id mismatch.
inline constexpr int kHardFiberIsolationIssue = 2151;
// Issue #3333: provenance_ok mid/epoch/fiber join is per contributing grant
// (has_effect ∩ required), not every live grant on the tenant.
inline constexpr int kProvenanceContributingMidIssue = 3333;

// Test/production optional override for EffectProvenance fiber stamping.
// Non-zero → use this id instead of aura_fiber_current_id() (0 = use TLS fiber).
// Production always leaves at 0; tests simulate fiber A vs B without a scheduler.
[[nodiscard]] inline std::atomic<std::uint32_t>& g_effect_fiber_id_override() noexcept {
    static std::atomic<std::uint32_t> o{0};
    return o;
}
inline void set_effect_fiber_id_override(std::uint32_t id) noexcept {
    g_effect_fiber_id_override().store(id, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint32_t effect_fiber_id_or(std::uint32_t live_fiber_id) noexcept {
    const auto o = g_effect_fiber_id_override().load(std::memory_order_relaxed);
    return o != 0 ? o : live_fiber_id;
}

inline CapabilityEffectMetrics& g_capability_effect_metrics() noexcept {
    static CapabilityEffectMetrics m;
    return m;
}

// Issue #2426 / #2427: atomic-backed fields with assignment + conversion so
// existing `reg.sandbox_mode = M` / `reg.sandbox_mode == M` keep working
// (AC3 signature preservation) while lock-free readers use acquire loads.
// #2427 F3: sandbox_mode was plain EffectSandboxMode (uint8) — policy flip race.
// #2427 F4: default_tenant was plain TenantId — same pattern; fixed together.
static_assert(std::atomic<std::uint8_t>::is_always_lock_free,
              "Issue #2427: uint8 atomic for sandbox_mode must be lock-free");
static_assert(std::atomic<TenantId>::is_always_lock_free,
              "Issue #2427: TenantId atomic for default_tenant must be lock-free");
struct AtomicEffectSandboxMode {
    std::atomic<std::uint8_t> v{static_cast<std::uint8_t>(EffectSandboxMode::Off)};
    AtomicEffectSandboxMode() noexcept = default;
    AtomicEffectSandboxMode(EffectSandboxMode m) noexcept {
        v.store(static_cast<std::uint8_t>(m), std::memory_order_relaxed);
    }
    AtomicEffectSandboxMode(const AtomicEffectSandboxMode&) = delete;
    AtomicEffectSandboxMode& operator=(const AtomicEffectSandboxMode&) = delete;
    AtomicEffectSandboxMode(AtomicEffectSandboxMode&&) = delete;
    AtomicEffectSandboxMode& operator=(AtomicEffectSandboxMode&&) = delete;
    ~AtomicEffectSandboxMode() = default;
    // Writers: release store (Issue #2427 AC1/AC3).
    AtomicEffectSandboxMode& operator=(EffectSandboxMode m) noexcept {
        v.store(static_cast<std::uint8_t>(m), std::memory_order_release);
        return *this;
    }
    // Readers: acquire load.
    [[nodiscard]] operator EffectSandboxMode() const noexcept {
        return static_cast<EffectSandboxMode>(v.load(std::memory_order_acquire));
    }
    [[nodiscard]] EffectSandboxMode
    load(std::memory_order o = std::memory_order_acquire) const noexcept {
        return static_cast<EffectSandboxMode>(v.load(o));
    }
    void store(EffectSandboxMode m, std::memory_order o = std::memory_order_release) noexcept {
        v.store(static_cast<std::uint8_t>(m), o);
    }
};

struct AtomicTenantId {
    std::atomic<TenantId> v{0};
    AtomicTenantId() noexcept = default;
    explicit AtomicTenantId(TenantId t) noexcept { v.store(t, std::memory_order_relaxed); }
    AtomicTenantId(const AtomicTenantId&) = delete;
    AtomicTenantId& operator=(const AtomicTenantId&) = delete;
    AtomicTenantId(AtomicTenantId&&) = delete;
    AtomicTenantId& operator=(AtomicTenantId&&) = delete;
    ~AtomicTenantId() = default;
    AtomicTenantId& operator=(TenantId t) noexcept {
        v.store(t, std::memory_order_release);
        return *this;
    }
    [[nodiscard]] operator TenantId() const noexcept { return v.load(std::memory_order_acquire); }
    [[nodiscard]] TenantId load(std::memory_order o = std::memory_order_acquire) const noexcept {
        return v.load(o);
    }
    void store(TenantId t, std::memory_order o = std::memory_order_release) noexcept {
        v.store(t, o);
    }
};

// Issue #2426: consistent multi-field view (#1840 snapshot_verify_dirty_totals).
struct RegistryStateSnapshot {
    EffectSandboxMode sandbox_mode = EffectSandboxMode::Off;
    TenantId default_tenant = 0;
    std::uint64_t grant_min_valid_epoch = 0;
    std::uint64_t grant_epoch_retain_window = 0;
    bool hard_fiber_isolation = false;
    std::uint64_t audit_seq = 0;
};

// Process-wide grant registry + audit ring.

// Issue #3797: when a tenant loses TenantAdmin, matching cross_grants minted
// under that principal must be invalidated. workspace_isolation installs the
// hook (avoids capability_model → workspace_isolation include cycle; same
// shape as #2154 mutation-epoch bump hook). Soft/Off: revoke still fires the
// hook, but Soft grants store mint_principal=0 so the wipe is a no-op on
// Soft-only rows; production check_boundary_ex also re-validates TA.
using TenantAdminLostHook = void (*)(TenantId tenant) noexcept;
inline std::atomic<TenantAdminLostHook>& g_tenant_admin_lost_hook() noexcept {
    static std::atomic<TenantAdminLostHook> h{nullptr};
    return h;
}
inline void set_tenant_admin_lost_hook(TenantAdminLostHook fn) noexcept {
    g_tenant_admin_lost_hook().store(fn, std::memory_order_release);
}
inline void maybe_notify_tenant_admin_lost(TenantId tenant) noexcept {
    if (auto* fn = g_tenant_admin_lost_hook().load(std::memory_order_acquire))
        fn(tenant);
}

struct CapabilityRegistry {
    mutable std::mutex mtx;
    // tenant_id → grants (multiple named grants OR'd for checks)
    std::unordered_map<TenantId, std::vector<CapabilityGrant>> by_tenant;
    // Issue #2023: per-tenant MacroSelfEvo policy limits (paired with
    // Effect::MacroSelfEvo grant bit). Absent entry → no grant.
    std::unordered_map<TenantId, MacroSelfEvoPolicy> macro_self_evo_by_tenant;
    // Issue #2426 / #2427: atomic (was plain enum / TenantId — policy flip race).
    // Issue #2657: Process-wide authority is `aura::core::sandbox::set_mode`
    // (sandbox.hh SSOT). The field remains public for reads
    // (acquire-load via `reg.sandbox_mode.load()` or `==` comparison
    // are unchanged). Direct writes from outside the authority are
    // gated by the coverage linter
    // `scripts/coverage_sandbox_mode_authority.py` — the existing
    // #2427 AC3 assignment+compare signature is preserved for
    // backwards compatibility with the 14 existing test files.
    AtomicEffectSandboxMode sandbox_mode{};
    AtomicTenantId default_tenant{};
    // Issue #2530: aligned with the SecurityEvent ring (#2225), single SSOT.
    // so deny-storm Agent in-memory query retains a full SE-scale window
    // (earlier events remain on WAL). Was 128.
    static constexpr std::size_t kAuditRing = 1024;
    static_assert(kAuditRing == ::aura::core::security_event::kSecurityEventRingSize,
                  "audit ring must stay aligned with the SecurityEvent ring (#2225/#2530)");
    // Issue #2425: published slots (data + atomic publish_seq).
    // audit_ring_mtx_: exclusive for slot write / clear; shared for
    // try_load_* so concurrent readers are TSAN-clean with writers.
    // Global audit_seq is independent (fetch_add only); slot body uses
    // the mutex + publish_seq release/acquire pair.
    mutable std::shared_mutex audit_ring_mtx_;
    PublishedAuditSlot audit_ring[kAuditRing]{};
    std::atomic<std::uint64_t> audit_seq{0};
    // Issue #2074: anti privilege-sticky — min mutation epoch a grant
    // must have been issued at to be considered valid. Grants with
    // grant_epoch < grant_min_valid_epoch_ are denied in provenance_ok().
    // 0 = disabled (legacy behavior). Set via set_grant_min_valid_epoch.
    std::atomic<std::uint64_t> grant_min_valid_epoch_{0};
    // Issue #2154: retain last K mutation epochs of grants (0 = no auto
    // advance; default 0 for compat). On Mutation epoch bump to new_ep,
    // when K>0 && new_ep>K, min_valid advances to new_ep-K (forward only).
    std::atomic<std::uint64_t> grant_epoch_retain_window_{0};
    // Issue #2151: when true, grant_fiber_id mismatch is a hard deny
    // (not observability-only). Default false preserves #2055 soft share.
    std::atomic<bool> hard_fiber_isolation_{false};
    // Issue #4575: process Soft session. Only begin_soft_session writes
    // active. Explicit revoke clears it. Session-exit and orphan sweep
    // must not, or the next boundary cannot re-arm.
    bool soft_session_active_ = false;
    TenantId soft_session_tenant_ = 0;
    std::uint32_t soft_session_workspace_ = 0;
    Effect soft_session_effects_ = Effect::None;
    std::uint64_t soft_session_mint_mid_ = 0;
    // One-shot workspace scope for the next effects_for_locked call.
    // #4038 cites that exact two-argument signature and the
    // effects_for_locked(tenant, prov.mutation_id) call, so the
    // workspace is armed under the same lock instead of a new parameter.
    bool soft_workspace_filter_ = false;
    std::uint32_t soft_workspace_filter_id_ = 0;

    // Issue #2074: anti privilege-sticky accessors.
    void set_grant_min_valid_epoch(std::uint64_t epoch) noexcept {
        grant_min_valid_epoch_.store(epoch, std::memory_order_release);
    }
    [[nodiscard]] std::uint64_t grant_min_valid_epoch() const noexcept {
        return grant_min_valid_epoch_.load(std::memory_order_acquire);
    }

    // Issue #2154: sliding retain-window policy (0 disables auto fence).
    void set_grant_epoch_retain_window(std::uint64_t k) noexcept {
        grant_epoch_retain_window_.store(k, std::memory_order_release);
        // Apply immediately against the current Mutation epoch so operators
        // enabling K mid-process get a fence without waiting for a bump.
        if (k > 0)
            on_mutation_epoch_bump(::aura::core::current_mutation_epoch());
    }
    [[nodiscard]] std::uint64_t grant_epoch_retain_window() const noexcept {
        return grant_epoch_retain_window_.load(std::memory_order_acquire);
    }

    // Issue #2154: called from bump_mutation_epoch via process hook.
    // When retain window K is set and new_ep > K, raise min_valid to
    // new_ep - K (never lowers an existing higher manual fence).
    void on_mutation_epoch_bump(std::uint64_t new_ep) noexcept {
        const auto k = grant_epoch_retain_window_.load(std::memory_order_acquire);
        if (k == 0 || new_ep <= k)
            return;
        const auto next_min = new_ep - k;
        auto cur = grant_min_valid_epoch_.load(std::memory_order_acquire);
        while (next_min > cur) {
            if (grant_min_valid_epoch_.compare_exchange_weak(
                    cur, next_min, std::memory_order_acq_rel, std::memory_order_acquire)) {
                g_capability_effect_metrics().capability_grant_epoch_window_advance_total.fetch_add(
                    1, std::memory_order_relaxed);
                break;
            }
        }
    }

    // Issue #2151: hard fiber isolation policy.
    void set_hard_fiber_isolation(bool on) noexcept {
        hard_fiber_isolation_.store(on, std::memory_order_release);
    }
    [[nodiscard]] bool hard_fiber_isolation() const noexcept {
        return hard_fiber_isolation_.load(std::memory_order_acquire);
    }

    // Issue #2426: multi-field consistent snapshot (#1840 pattern).
    // Double-check acquire on all atomic policy fields so concurrent
    // set_hard_fiber / set_grant_min_valid / sandbox_mode writes cannot
    // yield a torn mix (e.g. new min_valid with old hard_fiber flag).
    [[nodiscard]] RegistryStateSnapshot snapshot_registry_state() const noexcept {
        RegistryStateSnapshot s;
        for (int attempt = 0; attempt < ::aura::scale::kBits16; ++attempt) {
            s.sandbox_mode = sandbox_mode.load(std::memory_order_acquire);
            s.default_tenant = default_tenant.load(std::memory_order_acquire);
            s.grant_min_valid_epoch = grant_min_valid_epoch_.load(std::memory_order_acquire);
            s.grant_epoch_retain_window =
                grant_epoch_retain_window_.load(std::memory_order_acquire);
            s.hard_fiber_isolation = hard_fiber_isolation_.load(std::memory_order_acquire);
            s.audit_seq = audit_seq.load(std::memory_order_acquire);
            if (sandbox_mode.load(std::memory_order_acquire) == s.sandbox_mode &&
                default_tenant.load(std::memory_order_acquire) == s.default_tenant &&
                grant_min_valid_epoch_.load(std::memory_order_acquire) == s.grant_min_valid_epoch &&
                grant_epoch_retain_window_.load(std::memory_order_acquire) ==
                    s.grant_epoch_retain_window &&
                hard_fiber_isolation_.load(std::memory_order_acquire) == s.hard_fiber_isolation &&
                audit_seq.load(std::memory_order_acquire) == s.audit_seq) {
                return s;
            }
        }
        return s; // best-effort after retries
    }

    // Grant effects to a tenant (OR into named grant).
    // Issue #2055: stamps grant_epoch (WorkspaceEpoch Mutation) + grant_fiber_id
    // from EffectProvenance so long-running multi-tenant blame stays consistent.
    // Issue #2586: single_use=true marks this grant for auto-revoke after
    // first successful check_and_record_effect that uses its bits; re-grant
    // resets the flag (fresh grant semantics).
    // Issue #2944: session_bound=true marks a mutation-session grant —
    // mid-bound under Restricted/Strict; auto-revoked on outermost
    // MutationBoundary exit for bound_mutation_id (session-mid-exit).
    // Issue #3090: production (Restricted/Strict) refuses grants when
    // prov.mutation_id == 0 — same refuse semantics as
    // resolve_audit_mutation_id (#2836). Refuse is checked pre-lock so the
    // grant is rejected entirely (no effects OR, no bound_mid update).
    // Bumps capability_grant_mid_refused_total + emits SE
    // reason="grant-mid-refused" with mid=0 so Agent joins via reason +
    // mid=0 across grant ↔ trail ↔ effect-check surfaces. Soft/Off keeps
    // the legacy synthesis (zero-cost contract, AC5) for session_bound.
    bool grant(TenantId tenant, std::string_view name, Effect effects,
               const EffectProvenance& prov = {}, bool single_use = false,
               bool session_bound = false, TenantId caller_principal = 0, bool soft_session = false,
               std::uint32_t soft_workspace = 0, const char* soft_source = nullptr) {
        // Pre-lock refuse (Issue #3090). Reads only sandbox_mode atomic +
        // prov.mutation_id (caller-owned); no registry state needed.
        {
            const auto mode_refuse = sandbox_mode.load(std::memory_order_acquire);
            const bool fail_closed = (mode_refuse == EffectSandboxMode::Restricted ||
                                      mode_refuse == EffectSandboxMode::Strict);
            if (fail_closed && prov.mutation_id == 0) {
                auto& met_refuse = g_capability_effect_metrics();
                met_refuse.capability_grant_mid_refused_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                emit_security_event_durable(
                    SecurityEventKind::EffectDeny, tenant,
                    /*mid=*/0, /*epoch=*/prov.epoch, static_cast<std::uint16_t>(effects), name,
                    "grant-mid-refused", /*denied=*/true, static_cast<std::int64_t>(prov.fiber_id));
                return false;
            }
        }
        std::scoped_lock<std::mutex> lock(mtx);
        return grant_locked(tenant, name, effects, prov, single_use, session_bound,
                            caller_principal, soft_session, soft_workspace, soft_source);
    }

    // Issue #3126: caller MUST hold `mtx`. Body is the post-refuse
    // mutation logic of `grant()` (insert into by_tenant[name] + OR
    // effects, re-grant semantics). Used by security fence paths in
    // evaluator_security.cpp (grant_effect_* foreign-tenant +
    // TenantAdmin) so the admin re-check + act are atomic w.r.t.
    // concurrent revoke from another Evaluator / fiber. Pre-lock refuse
    // (Issue #3090) is the caller's responsibility (atomic only, OK to
    // run without the lock).
    bool grant_locked(TenantId tenant, std::string_view name, Effect effects,
                      const EffectProvenance& prov = {}, bool single_use = false,
                      bool session_bound = false, TenantId caller_principal = 0,
                      bool soft_session = false, std::uint32_t soft_workspace = 0,
                      const char* soft_source = nullptr) {
        // Issue #3409: push the #3086/#3029 TenantAdmin fence shape into
        // grant_locked SSOT. Production Restricted/Strict requires TA on
        // the caller when (tenant is foreign) OR (effects contain high
        // bits {TA, MSE, Mutate, Syscall}). Soft/Off: zero-cost (no
        // fence). Evaluator path passes capability_tenant_id_ as
        // caller_principal; legacy direct callers default to caller=0
        // → default_tenant. Caller holds mtx so effects_for_locked is
        // TOCTOU-safe (same fence shape as grant_cross_tenant /
        // grant_macro_self_evo). Reuse existing deny counter
        // (capability_macro_self_evo_grant_deny_total — no new metrics
        // fields per issue AC4). New stable SE reason
        // `grant-ssot-needs-tenant-admin` (does not change old reason
        // strings).
        {
            const auto mode = sandbox_mode.load(std::memory_order_acquire);
            if (mode != EffectSandboxMode::Off) {
                // Session-bound Mutate is the Restricted mutation-session
                // path (#2944). Foreign tenant still needs TA. caller=0
                // + session_bound uses the grant tenant as self-principal
                // and is the #3996 authorized mint token (grant_session /
                // fixture). Evaluator paths pass a non-zero principal.
                const auto caller = caller_principal != 0
                                        ? caller_principal
                                        : (session_bound && tenant != 0
                                               ? tenant
                                               : default_tenant.load(std::memory_order_acquire));
                constexpr std::uint16_t kHighBits =
                    static_cast<std::uint16_t>(Effect::TenantAdmin) |
                    static_cast<std::uint16_t>(Effect::MacroSelfEvo) |
                    static_cast<std::uint16_t>(Effect::Mutate) |
                    static_cast<std::uint16_t>(Effect::Syscall);
                const bool foreign_tenant = (tenant != 0 && tenant != caller);
                const bool high_bits = (static_cast<std::uint16_t>(effects) & kHighBits) != 0;
                // Issue #3996: keep the #2944 same-tenant session path, but
                // the exemption is token-based (caller_principal==0, the
                // dedicated grant_session / fixture mint), not shape-based
                // session_bound. Evaluator grant_effect_session /
                // grant_capability pass capability_tenant_id_ so a
                // same-tenant high-bits session row still needs TA.
                const bool authorized_session_mint = session_bound && caller_principal == 0;
                if (foreign_tenant || (high_bits && !authorized_session_mint)) {
                    // Issue #4440: prov.mutation_id is the caller session mid
                    // when the grant was joined; 0 leaves the session filter off.
                    if (!has_effect(effects_effective_for_locked(caller, prov.mutation_id),
                                    Effect::TenantAdmin)) {
                        auto& met = g_capability_effect_metrics();
                        met.capability_macro_self_evo_grant_deny_total.fetch_add(
                            1, std::memory_order_relaxed);
                        using ::aura::core::security_event::SecurityEventKind;
                        using ::aura::core::security_event_wal::emit_security_event_durable;
                        emit_security_event_durable(
                            SecurityEventKind::EffectDeny, tenant, prov.mutation_id, prov.epoch,
                            static_cast<std::uint16_t>(effects), name,
                            "grant-ssot-needs-tenant-admin", /*denied=*/true,
                            static_cast<std::int64_t>(prov.fiber_id));
                        return false;
                    }
                }
            }
        }
        auto& vec = by_tenant[tenant];
        auto apply = [&](CapabilityGrant& g) {
            // Issue #4575: a soft re-arm replaces the mask so a widened
            // re-grant cannot stick. Ordinary grants still OR. A non-soft
            // re-grant clears the soft lifetime on this name.
            if (soft_session) {
                g.effects = effects;
                g.stolen = false;
            } else {
                g.effects = g.effects | effects;
            }
            // Issue #2586: re-grant resets single_use flag (fresh grant).
            const bool was_session = g.session_bound && !g.revoked;
            g.single_use = single_use;
            g.session_bound = session_bound; // #2944
            g.revoked = false;
            g.soft_session = soft_session;
            if (soft_session) {
                g.workspace_id = soft_workspace;
                std::memset(g.source, 0, sizeof(g.source));
                if (soft_source != nullptr && soft_source[0] != '\0') {
                    const auto n = std::min(std::strlen(soft_source), sizeof(g.source) - 1);
                    std::memcpy(g.source, soft_source, n);
                }
            } else {
                g.workspace_id = 0;
                std::memset(g.source, 0, sizeof(g.source));
            }
            g.bound_mutation_id = prov.mutation_id;
            g.bound_node_id = prov.node_id;
            g.grant_epoch = prov.epoch;
            g.grant_fiber_id = prov.fiber_id;
            // Issue #2531 / #2944: Soft/Off (sandbox_mode==Off) keeps legacy
            // optional mid; session_bound always needs non-zero mid stamp.
            // Issue #3599: production never binds a phantom mid — the pre-lock
            // refuse (#3090) already covers Restricted/Strict, so this tail is
            // structurally Soft/Off + session_bound only (#2493 AC4 observe);
            // no `: 1` fallback is reachable from a production face.
            if (sandbox_mode.load(std::memory_order_acquire) == EffectSandboxMode::Off &&
                session_bound && g.bound_mutation_id == 0) {
                g.bound_mutation_id = g.grant_epoch != 0 ? g.grant_epoch : 1;
            }
            g.revoke_epoch = 0;
            auto& met = g_capability_effect_metrics();
            met.capability_grant_total.fetch_add(1, std::memory_order_relaxed);
            if (prov.epoch != 0)
                met.capability_grant_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
            if (prov.fiber_id != 0)
                met.capability_grant_fiber_bound_total.fetch_add(1, std::memory_order_relaxed);
            // Live session residual: new session grant that was not already live.
            if (session_bound && !was_session) {
                met.capability_session_grant_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_live_session_grants.fetch_add(1, std::memory_order_relaxed);
            } else if (!session_bound && was_session) {
                // Re-grant cleared session_bound — drop live residual.
                auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
                if (cur > 0)
                    met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
            }
        };
        for (auto& g : vec) {
            if (g.name == name) {
                apply(g);
                return true;
            }
        }
        CapabilityGrant g;
        g.name = std::string(name);
        g.effects = effects;
        g.tenant_id = tenant;
        // single_use / session_bound left default false so apply() sees
        // was_session=false and correctly bumps live residual (#2944).
        apply(g);
        vec.push_back(std::move(g));
        return true;
    }

    // Issue #2586: single-use grant sugar — auto-revoke after first successful
    // check_and_record_effect that uses its bits. Equivalent to
    // grant(name, effects, prov, /*single_use=*/true).
    void grant_once(TenantId tenant, std::string_view name, Effect effects,
                    const EffectProvenance& prov = {}, TenantId caller_principal = 0) {
        grant(tenant, name, effects, prov, /*single_use=*/true, /*session_bound=*/false,
              caller_principal);
    }

    // Issue #2944: mutation-session grant sugar — mid-bound + session_bound.
    // Equivalent to grant(..., single_use, /*session_bound=*/true).
    // Issue #3996: this is the authorized session mint (caller_principal
    // default 0). Evaluator::grant_effect_session is the TA-fenced surface.
    void grant_session(TenantId tenant, std::string_view name, Effect effects,
                       const EffectProvenance& prov = {}, bool single_use = false,
                       TenantId caller_principal = 0) {
        grant(tenant, name, effects, prov, single_use, /*session_bound=*/true, caller_principal);
    }

    // Issue #3207: caller MUST hold `mtx`. Walk/revoke body of
    // `revoke_session_grants_for_mid` without the live==0 short-circuit
    // or lock_guard. Steal/abort paths that already hold mtx
    // (mark_outermost_mutation_failed) use this so stolen-mark + revoke
    // stay one critical section w.r.t. concurrent check_and_record_effect.
    std::size_t revoke_session_grants_for_mid_locked(std::uint64_t mid,
                                                     const char* reason = "session-mid-exit",
                                                     std::uint32_t fiber_id = 0) {
        if (mid == 0)
            return 0;
        if (!reason || reason[0] == '\0')
            reason = "session-mid-exit";
        auto& met = g_capability_effect_metrics();
        // Issue #3799: Restricted/Strict + hard_fiber_isolation (MT profile)
        // must never mid-only sweep PEER rows. Issue #4038: fiber_id=0 here
        // is the fiberless outermost (host/REPL/compiler thread) — rows
        // minted by that same face carry grant_fiber_id==0, so a blanket
        // refuse strands them forever: the stale bound mid fails every
        // later production check and the epoch-0 row never cycles the
        // retain window. The arm splits the cohort: host rows
        // (grant_fiber_id==0) revoke like the legacy mid-only path; peer
        // rows (grant_fiber_id!=0) keep the #3799 fail-closed orphan
        // observe. Soft/Off and soft-share Restricted (hard_fiber=false)
        // keep legacy mid-only (#3241 AC3).
        {
            const auto mode = sandbox_mode.load(std::memory_order_acquire);
            const bool production =
                (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
            if (fiber_id == 0 && production &&
                hard_fiber_isolation_.load(std::memory_order_acquire)) {
                auto ep0 = ::aura::core::current_mutation_epoch();
                // Same hard-face invent vocabulary as the legacy path below
                // (#3992/#3902): Soft keeps 0 honest unset.
                if (ep0 == 0 && capability_epoch_hard_face())
                    ep0 = 1;
                EffectProvenance audit_prov{};
                audit_prov.mutation_id = mid;
                audit_prov.epoch =
                    capability_epoch_hard_face() ? ::aura::core::current_mutation_epoch() : ep0;
                audit_prov.fiber_id = fiber_id;
                std::size_t host_revoked = 0;
                for (auto& [tenant, vec] : by_tenant) {
                    for (auto& g : vec) {
                        if (g.revoked || !g.session_bound)
                            continue;
                        // Issue #4575: the Soft launcher row outlives the
                        // session mid. Exit/steal must not clear it.
                        if (g.soft_session)
                            continue;
                        if (g.bound_mutation_id != mid)
                            continue;
                        if (g.grant_fiber_id != 0) {
                            // #3799 peer: real-fiber row must not be swept
                            // mid-only — orphan observe only.
                            met.session_bound_orphan_detected_total.fetch_add(
                                1, std::memory_order_relaxed);
                            continue;
                        }
                        g.revoked = true;
                        g.effects = Effect::None;
                        g.revoke_epoch = ep0;
                        g.session_bound = false; // no longer live
                        ++host_revoked;
                        met.capability_session_revoke_total.fetch_add(1, std::memory_order_relaxed);
                        met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                        met.capability_revoke_epoch_bound_total.fetch_add(
                            1, std::memory_order_relaxed);
                        auto cur =
                            met.capability_live_session_grants.load(std::memory_order_relaxed);
                        if (cur > 0)
                            met.capability_live_session_grants.fetch_sub(1,
                                                                         std::memory_order_relaxed);
                        record_audit(Effect::None, Effect::None, tenant, audit_prov,
                                     /*denied=*/false, reason, reason);
                    }
                }
                return host_revoked;
            }
        }
        std::size_t n = 0;
        auto ep = ::aura::core::current_mutation_epoch();
        // Issue #3992 / #3902: hard-face invent only — Soft keeps 0 honest
        // unset (same vocabulary as #3875 named-revoke / consume). Grants
        // still revoke. audit_prov.epoch stays hard-honest (#3854).
        if (ep == 0 && capability_epoch_hard_face())
            ep = 1;
        EffectProvenance audit_prov{};
        audit_prov.mutation_id = mid;
        // Issue #3854: hard face keeps the #3844 contract — Mutation epoch
        // 0 stays 0 (no phantom 1 in revoke SE/audit provenance).
        audit_prov.epoch =
            capability_epoch_hard_face() ? ::aura::core::current_mutation_epoch() : ep;
        // Issue #3854: stamp the caller fiber on revoke SE/audit rows —
        // #3241/#3799 filter grants by (mid, fiber); the evidence side
        // must join the same tuple or revoke blame reads fiber 0.
        audit_prov.fiber_id = fiber_id;
        for (auto& [tenant, vec] : by_tenant) {
            for (auto& g : vec) {
                if (g.revoked || !g.session_bound)
                    continue;
                // Issue #4575: keep the Soft launcher row across mid exit.
                if (g.soft_session)
                    continue;
                if (g.bound_mutation_id != mid)
                    continue;
                // Issue #3241: concurrent outermost sharing epoch mid.
                // Skip peer fiber when both ids are known and differ.
                // fiber_id=0 → legacy mid-only (unknown / single-fiber)
                // unless #3799 fail-closed above already returned.
                // grant_fiber_id=0 is legacy and still matches.
                if (fiber_id != 0 && g.grant_fiber_id != 0 && g.grant_fiber_id != fiber_id)
                    continue;
                g.revoked = true;
                g.effects = Effect::None;
                g.revoke_epoch = ep;
                g.session_bound = false; // no longer live
                ++n;
                met.capability_session_revoke_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_revoke_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
                auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
                if (cur > 0)
                    met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
                record_audit(Effect::None, Effect::None, tenant, audit_prov,
                             /*denied=*/false, reason, reason);
            }
        }
        return n;
    }

    // Issue #2944: revoke live session_bound grants whose
    // bound_mutation_id matches mid. Called from outermost
    // MutationBoundaryGuard dtor (success or fail). Zero cost when
    // capability_live_session_grants == 0 (AC3 Soft happy path).
    // Returns number of grants revoked. Dual-writes audit reason
    // (default "session-mid-exit"). Issue #3048: steal/abort hooks
    // pass "session-mid-steal-exit" / "session-mid-abort-exit";
    // second call after first is a no-op (already revoked / not live).
    // Issue #3207: Soft/Off keeps the live==0 short-circuit (no lock).
    // Restricted/Strict always take mtx so a concurrent grant_session
    // cannot sneak a residual past this cascade (TOCTOU on the atomic).
    // Issue #3241: optional fiber_id narrows the sweep to (mid, fiber).
    // fiber_id=0 is the legacy mid-only key (unknown / single-fiber).
    // Issue #3799: under Restricted/Strict + hard_fiber_isolation, fiber_id=0
    // is fail-closed (no mid-only sweep); Soft/Off / soft-share unchanged.
    std::size_t revoke_session_grants_for_mid(std::uint64_t mid,
                                              const char* reason = "session-mid-exit",
                                              std::uint32_t fiber_id = 0) {
        if (mid == 0)
            return 0;
        auto& met = g_capability_effect_metrics();
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool production =
            (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
        if (!production && met.capability_live_session_grants.load(std::memory_order_relaxed) == 0)
            return 0; // AC3 / #3048 AC4: zero extra work when no session grants
        std::scoped_lock<std::mutex> lock(mtx);
        return revoke_session_grants_for_mid_locked(mid, reason, fiber_id);
    }

    // Issue #3207: caller MUST hold `mtx`. Walk/revoke body of
    // `revoke_session_grants_for` without the live==0 short-circuit or
    // lock_guard. TenantScope::release holds mtx across this + principal
    // restore so a concurrent Evaluator cannot consume after restore.
    std::size_t revoke_session_grants_for_locked(TenantId tenant, std::uint64_t mid,
                                                 std::uint32_t fiber_id,
                                                 const char* reason = "scope-dtor-cascade") {
        if (mid == 0 || tenant == 0)
            return 0;
        if (!reason || reason[0] == '\0')
            reason = "scope-dtor-cascade";
        auto& met = g_capability_effect_metrics();
        std::size_t n = 0;
        auto ep = ::aura::core::current_mutation_epoch();
        // Issue #3902: hard-face invent only — Soft keeps 0 honest unset
        // (same vocabulary as the #3875 named-revoke stamp).
        if (ep == 0 && capability_epoch_hard_face())
            ep = 1;
        EffectProvenance audit_prov{};
        audit_prov.mutation_id = mid;
        audit_prov.epoch = ep;
        // Issue #3854: same evidence-face join as the mid-revoke sweep —
        // the scope cascade is fiber-filtered, stamp the caller fiber.
        audit_prov.fiber_id = fiber_id;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return 0;
        for (auto& g : it->second) {
            if (g.revoked || !g.session_bound)
                continue;
            // Issue #4575: scope dtor must not drop the host Soft grant.
            if (g.soft_session)
                continue;
            if (g.bound_mutation_id != mid)
                continue;
            if (fiber_id != 0 && g.grant_fiber_id != 0 && g.grant_fiber_id != fiber_id)
                continue;
            g.revoked = true;
            g.effects = Effect::None;
            g.revoke_epoch = ep;
            g.session_bound = false; // no longer live
            ++n;
            met.session_bound_revoked_on_scope_dtor_total.fetch_add(1, std::memory_order_relaxed);
            met.capability_session_revoke_total.fetch_add(1, std::memory_order_relaxed);
            met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
            met.capability_revoke_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
            auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
            if (cur > 0)
                met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
            record_audit(Effect::None, Effect::None, tenant, audit_prov,
                         /*denied=*/false, reason, reason);
        }
        return n;
    }

    // Issue #3142: revoke all live session_bound grants matching
    // (tenant, mid, fiber_id) tuple. Used by TenantScope::release() to
    // cascade-revoke inner SessionBound grants on nested scope abort /
    // early-return. Public wrapper takes mtx (do not call while holding
    // mtx — use revoke_session_grants_for_locked). Zero-cost short-circuit
    // when capability_live_session_grants == 0 under Soft/Off (AC3).
    // Issue #3207: Restricted/Strict always take mtx (closes live==0
    // TOCTOU vs concurrent grant_session from another Evaluator).
    std::size_t revoke_session_grants_for(TenantId tenant, std::uint64_t mid,
                                          std::uint32_t fiber_id,
                                          const char* reason = "scope-dtor-cascade") {
        if (mid == 0 || tenant == 0)
            return 0;
        auto& met = g_capability_effect_metrics();
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool production =
            (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
        if (!production && met.capability_live_session_grants.load(std::memory_order_relaxed) == 0)
            return 0; // AC3: zero extra work when no session grants
        std::scoped_lock<std::mutex> lock(mtx);
        return revoke_session_grants_for_locked(tenant, mid, fiber_id, reason);
    }

    // Issue #3142: count live SessionBound entries for given tenant
    // (AC3 long-run chaos test: must == 0 after 1000 nested aborts).
    [[nodiscard]] std::size_t session_bound_entries_alive(TenantId tenant) const noexcept {
        std::scoped_lock<std::mutex> lock(mtx);
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return 0;
        std::size_t n = 0;
        for (const auto& g : it->second) {
            if (!g.revoked && g.session_bound)
                ++n;
        }
        return n;
    }

    // Issue #3279: SSOT orphan detection — caller MUST hold `mtx`.
    // Walks by_tenant and counts session_bound && !revoked rows whose
    // bound_mutation_id is not in live_mids (the live mid set: current
    // fiber session mid, process hold mid, any live outermost Guard mid
    // set). Bumps session_bound_orphan_detected_total (existing counter,
    // #3142) per detected orphan — observe-only, no revoke here. Soft/Off
    // may call this freely (never revokes / denies solely due to sweep).
    // Issue #3241: fiber_id != 0 skips peer-fiber grants (both ids known
    // and differ → live on the peer, not an orphan); fiber_id=0 is legacy
    // mid-only (unknown / single-fiber). grant_fiber_id=0 is legacy and
    // still matches (same rule as revoke_session_grants_for_mid_locked).
    std::size_t count_session_bound_orphans_locked(const std::vector<std::uint64_t>& live_mids,
                                                   std::uint32_t fiber_id = 0) noexcept {
        std::size_t orphans = 0;
        for (const auto& [tenant, vec] : by_tenant) {
            (void)tenant;
            for (const auto& g : vec) {
                if (g.revoked || !g.session_bound)
                    continue;
                // Issue #4575: the Soft row is not an orphan of its bound mid.
                if (g.soft_session)
                    continue;
                if (fiber_id != 0 && g.grant_fiber_id != 0 && g.grant_fiber_id != fiber_id)
                    continue; // peer-fiber grant — live elsewhere (#3241)
                bool live = false;
                for (const auto lm : live_mids) {
                    if (lm != 0 && lm == g.bound_mutation_id) {
                        live = true;
                        break;
                    }
                }
                if (!live) {
                    ++orphans;
                    g_capability_effect_metrics().session_bound_orphan_detected_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
        return orphans;
    }

    // Issue #3279: production fail-closed orphan sweep (Option A).
    // When live_session_grants diverge from the tracked live mids (lost
    // Guard, abort without mid clear, dual-Evaluator race edge, sticky
    // escape misuse), the long-run grant table accumulates session_bound
    // rows whose mid is no longer live — privilege sticky relative to the
    // epoch model. Restricted/Strict: revoke orphaned rows with reason
    // "session-orphan-sweep" (SE + audit dual-write joinable by mid via
    // record_audit), clear the live counter. Soft/Off: observe-only —
    // detection may run (counter bumps) but never revokes/denies solely
    // due to the sweep (contract). fiber_id: current fiber (peer-fiber
    // grants skipped, #3241 — concurrent guards on other fibers stay live).
    std::size_t sweep_session_bound_orphans(const std::vector<std::uint64_t>& live_mids,
                                            std::uint32_t fiber_id = 0) {
        auto& met = g_capability_effect_metrics();
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool production =
            (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
        std::scoped_lock<std::mutex> lock(mtx);
        const auto orphans = count_session_bound_orphans_locked(live_mids, fiber_id);
        if (!production || orphans == 0)
            return orphans; // Soft/Off observe-only; production no-op on clean state
        std::size_t revoked = 0;
        auto ep = ::aura::core::current_mutation_epoch();
        // Issue #3902: hard-face invent only — Soft keeps 0 honest unset
        // (same vocabulary as the #3875 named-revoke stamp).
        if (ep == 0 && capability_epoch_hard_face())
            ep = 1;
        for (auto& [tenant, vec] : by_tenant) {
            for (auto& g : vec) {
                if (g.revoked || !g.session_bound)
                    continue;
                // Issue #4575: orphan sweep must not revoke the Soft row.
                if (g.soft_session)
                    continue;
                if (fiber_id != 0 && g.grant_fiber_id != 0 && g.grant_fiber_id != fiber_id)
                    continue; // peer-fiber grant — live elsewhere (#3241)
                bool live = false;
                for (const auto lm : live_mids) {
                    if (lm != 0 && lm == g.bound_mutation_id) {
                        live = true;
                        break;
                    }
                }
                if (live)
                    continue;
                g.revoked = true;
                g.effects = Effect::None;
                g.revoke_epoch = ep;
                g.session_bound = false; // no longer live
                ++revoked;
                met.capability_session_revoke_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_revoke_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
                auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
                if (cur > 0)
                    met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
                EffectProvenance audit_prov{};
                audit_prov.mutation_id = g.bound_mutation_id;
                // Issue #3854: orphan sweep is fiber-filtered — stamp the
                // caller fiber so the SE/audit row joins (mid, fiber).
                audit_prov.fiber_id = fiber_id;
                audit_prov.epoch = ep;
                record_audit(Effect::None, Effect::None, tenant, audit_prov,
                             /*denied=*/false, "session-orphan-sweep", "session-orphan-sweep");
            }
        }
        return revoked;
    }

    // Issue #3207: caller MUST hold `mtx`. Body of mark_session_bound_stolen
    // without the lock_guard — steal paths that already hold mtx must use
    // this (std::mutex is non-recursive).
    bool mark_session_bound_stolen_locked(TenantId tenant, std::uint64_t mid,
                                          std::uint32_t fiber_id) noexcept {
        if (mid == 0 || tenant == 0)
            return false;
        // Issue #3799: refuse fiber_id=0 mid-only stolen mark under
        // Restricted/Strict + hard_fiber_isolation (peer collateral).
        // Observability (orphan bump) lives in revoke_session_grants_for_mid_locked
        // so steal/abort mark+revoke does not double-count.
        {
            const auto mode = sandbox_mode.load(std::memory_order_acquire);
            const bool production =
                (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
            if (fiber_id == 0 && production &&
                hard_fiber_isolation_.load(std::memory_order_acquire)) {
                return false;
            }
        }
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        bool found = false;
        for (auto& g : it->second) {
            if (g.revoked || !g.session_bound || g.stolen)
                continue;
            // Issue #4575: a steal must not kill the host Soft grant.
            if (g.soft_session)
                continue;
            if (g.bound_mutation_id != mid)
                continue;
            if (fiber_id != 0 && g.grant_fiber_id != fiber_id)
                continue;
            g.stolen = true;
            found = true;
            g_capability_effect_metrics().session_bound_revoked_on_steal_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        return found;
    }

    // Issue #3142: mark SessionBound entry as stolen on fiber steal.
    // Public wrapper takes mtx (do not call while holding mtx — use
    // mark_session_bound_stolen_locked). Idempotent — second call on
    // same (tenant, mid, fiber_id) is no-op. Returns true if a matching
    // entry was found and marked stolen.
    bool mark_session_bound_stolen(TenantId tenant, std::uint64_t mid,
                                   std::uint32_t fiber_id) noexcept {
        if (mid == 0 || tenant == 0)
            return false;
        std::scoped_lock<std::mutex> lock(mtx);
        return mark_session_bound_stolen_locked(tenant, mid, fiber_id);
    }

    // Issue #3209: mark stolen for every live session_bound grant bound
    // to mid (all tenants). Used by steal/abort when the caller has no
    // tenant (force-degrade tenant=0 was a no-op). Caller MUST hold mtx.
    bool mark_session_bound_stolen_for_mid_locked(std::uint64_t mid,
                                                  std::uint32_t fiber_id = 0) noexcept {
        if (mid == 0)
            return false;
        // Issue #3799: align with mid-revoke — under Restricted/Strict +
        // hard_fiber_isolation, fiber_id=0 must not mark every peer grant
        // stolen (collateral). Soft/Off / soft-share retain mid-only.
        // Orphan observe is sole in revoke_session_grants_for_mid_locked.
        {
            const auto mode = sandbox_mode.load(std::memory_order_acquire);
            const bool production =
                (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
            if (fiber_id == 0 && production &&
                hard_fiber_isolation_.load(std::memory_order_acquire)) {
                return false;
            }
        }
        bool found = false;
        for (auto& [tenant, vec] : by_tenant) {
            (void)tenant;
            for (auto& g : vec) {
                if (g.revoked || !g.session_bound || g.stolen)
                    continue;
                // Issue #4575: a steal must not kill the host Soft grant.
                if (g.soft_session)
                    continue;
                if (g.bound_mutation_id != mid)
                    continue;
                if (fiber_id != 0 && g.grant_fiber_id != 0 && g.grant_fiber_id != fiber_id)
                    continue;
                g.stolen = true;
                found = true;
                g_capability_effect_metrics().session_bound_revoked_on_steal_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        return found;
    }

    // Issue #2055: revoke stamps revoke_epoch (WorkspaceEpoch Mutation) for audit.
    // If revoke_at_epoch == 0, callers should pass current_mutation_epoch() (or
    // the make_grant_provenance helper) so blame trails stay non-zero.
    // Issue #3797: after unlocking, if this revoke dropped the last
    // TenantAdmin bit on `tenant`, notify workspace_isolation so matching
    // cross_grants (mint_principal == tenant) are erased via the installed
    // hook (revoke_cross_grants_minted_by / revoke_cross_tenant SSOT).
    // Lock order: registry mtx must be released before isolation mtx
    // (isolation → registry is the only nested pair — #3597). Soft/Off:
    // Soft rows carry mint_principal=0 so the wipe is vacuous for them.
    void revoke(TenantId tenant, std::string_view name, std::uint64_t revoke_at_epoch = 0) {
        bool lost_ta = false;
        {
            std::scoped_lock<std::mutex> lock(mtx);
            const bool had_ta = has_effect(effects_for_locked(tenant), Effect::TenantAdmin);
            revoke_locked(tenant, name, revoke_at_epoch);
            if (had_ta && !has_effect(effects_for_locked(tenant), Effect::TenantAdmin))
                lost_ta = true;
        }
        if (lost_ta)
            maybe_notify_tenant_admin_lost(tenant);
    }

    // Issue #3126: caller MUST hold `mtx`. Body is the by_tenant
    // mutation logic of `revoke()` without the internal lock_guard.
    // Used by security fence paths in evaluator_security.cpp
    // (revoke_effect_capability foreign-tenant fence) so the admin
    // re-check + revoke are atomic w.r.t. concurrent grant / revoke
    // from another Evaluator / fiber.
    void revoke_locked(TenantId tenant, std::string_view name, std::uint64_t revoke_at_epoch = 0) {
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return;
        for (auto& g : it->second) {
            if (g.name == name) {
                // Issue #3774: named revoke of session_bound rows clears the
                // flag and decrements live residual (saturate at 0) so Soft
                // AC3 does not ratchet forever / orphan sweep stays armed
                // only while real residuals remain.
                // Issue #4575: an explicit revoke of the Soft row clears the
                // process flag so the next check cannot re-arm. Sweep and
                // session-mid exit never reach this named path.
                const bool was_soft = g.soft_session && !g.revoked && soft_session_active_;
                const auto soft_mid = g.bound_mutation_id;
                const bool was_session = g.session_bound;
                g.revoked = true;
                g.effects = Effect::None;
                g.session_bound = false;
                // Prefer explicit epoch; else stamp current Mutation epoch.
                auto ep = revoke_at_epoch;
                if (ep == 0)
                    ep = ::aura::core::current_mutation_epoch();
                // Issue #3875: the process-origin stamp is hard-only. Soft is
                // observe-only — a phantom 1 leaks into mutation-order stats
                // via the commit_health readiness clamp; Soft rows keep
                // revoke_epoch = 0 (honest unset; #3844/#3854 vocabulary).
                if (ep == 0 && capability_epoch_hard_face())
                    ep = 1; // non-zero audit stamp at process origin (hard-only)
                g.revoke_epoch = ep;
                auto& met = g_capability_effect_metrics();
                met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_revoke_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
                if (was_session) {
                    auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
                    if (cur > 0)
                        met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
                }
                if (was_soft) {
                    soft_session_active_ = false;
                    emit_soft_posture(tenant, soft_mid, ep,
                                      static_cast<std::uint16_t>(soft_session_effects_), "revoke",
                                      /*denied=*/false);
                }
            }
        }
    }

    // OR all non-revoked grants for tenant.
    //
    // Issue #3126: Soft/observational only — unlocked read of `by_tenant`.
    // DO NOT use for security decisions under concurrent mutation: the
    // read can race with grant/revoke (data race UB on std::unordered_map,
    // and the result is stale w.r.t. concurrent admin revoke). Security
    // fence paths (grant_effect_* foreign-tenant + TenantAdmin fence)
    // must take the registry mtx and call `effects_for_locked` instead.
    [[nodiscard]] Effect effects_for(TenantId tenant) const {
        Effect acc = Effect::None;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return acc;
        // Issue #3144 AC1: detect wildcard-only holder (kCapWildcard "*"
        // string grant but no explicit TenantAdmin) under production mode
        // (Restricted/Strict). If so, strip TenantAdmin + MacroSelfEvo
        // bits from the returned Effect (caller cannot pass
        // require_effect(TenantAdmin)). Soft/Off: zero-cost (no strip).
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        bool has_wildcard = false;
        bool has_explicit_TenantAdmin = false;
        for (const auto& g : it->second) {
            // Issue #3142: stolen entries do NOT contribute effects.
            if (!g.revoked && !g.stolen)
                acc = acc | g.effects;
            // Wildcard-only detection (production only).
            if (mode != EffectSandboxMode::Off && !g.revoked) {
                if (g.name == "*")
                    has_wildcard = true;
                else if ((static_cast<std::uint16_t>(g.effects) &
                          static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0)
                    has_explicit_TenantAdmin = true;
            }
        }
        if (mode != EffectSandboxMode::Off && has_wildcard && !has_explicit_TenantAdmin) {
            constexpr std::uint16_t kStrip = static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                             static_cast<std::uint16_t>(Effect::MacroSelfEvo);
            acc = static_cast<Effect>(static_cast<std::uint16_t>(acc) & ~kStrip);
            g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        return acc;
    }

    // Issue #3126: locked variant — caller MUST hold `mtx`. Body matches
    // `effects_for` but takes the registry lock so the read is atomic w.r.t.
    // concurrent grant/revoke. Used by `check_and_record_effect` (which
    // already holds `mtx`) and by security fence paths in
    // evaluator_security.cpp (grant_effect_* / revoke_effect_*) that take
    // the lock themselves to fold the admin re-check + act into one
    // critical section.
    [[nodiscard]] Effect effects_for_locked(TenantId tenant, std::uint64_t join_mid = 0) const {
        Effect acc = Effect::None;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return acc;
        // Issue #3144: same wildcard-only strip as effects_for above. Caller
        // MUST hold mtx (per the existing contract). Production fence strips
        // TenantAdmin + MacroSelfEvo from wildcard-only holders.
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        // Issue #4038: production posture join — when a caller mid is
        // provided under Restricted/Strict, a session row bound to a
        // different (exited) mid contributes nothing (no bit OR, no
        // wildcard bookkeeping). provenance_ok_locked skips the same rows,
        // so a stale row can neither authorize nor brick the check.
        const bool production_join = join_mid != 0 && (mode == EffectSandboxMode::Restricted ||
                                                       mode == EffectSandboxMode::Strict);
        bool has_wildcard = false;
        bool has_explicit_TenantAdmin = false;
        for (const auto& g : it->second) {
            // Issue #4038: stale session row (bound mid of an exited
            // outermost) is not a contributor under the production join.
            // Issue #4575: the Soft row is session_bound too. Rearm binds
            // it to the check mid before this OR, so the same skip admits
            // the live row and rejects a stale one. A different workspace
            // is not a contributor when the one-shot filter is armed.
            if (production_join && g.session_bound && g.bound_mutation_id != join_mid)
                continue;
            if (soft_workspace_filter_ && g.soft_session &&
                g.workspace_id != soft_workspace_filter_id_)
                continue;
            // Issue #3142: stolen entries excluded (see effects_for above).
            if (!g.revoked && !g.stolen)
                acc = acc | g.effects;
            if (mode != EffectSandboxMode::Off && !g.revoked) {
                if (g.name == "*")
                    has_wildcard = true;
                else if ((static_cast<std::uint16_t>(g.effects) &
                          static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0)
                    has_explicit_TenantAdmin = true;
            }
        }
        if (mode != EffectSandboxMode::Off && has_wildcard && !has_explicit_TenantAdmin) {
            constexpr std::uint16_t kStrip = static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                             static_cast<std::uint16_t>(Effect::MacroSelfEvo);
            acc = static_cast<Effect>(static_cast<std::uint16_t>(acc) & ~kStrip);
            g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        return acc;
    }

    // Issue #3876: Agent-readable bits after grant-epoch retain. Same OR as
    // effects_for but skips grants with grant_epoch < grant_min_valid_epoch
    // (the retain fence that provenance_ok already applies). Soft/Off:
    // min_valid==0 and sandbox Off → identical to effects_for (no extra
    // retain load). require_effect stays effects_for + provenance_ok.
    // Issue #5289: the live soft-auto-grant is the session posture
    // (--preset dev). Child-workspace rebind advances Mutation epoch
    // without rearming that row, and this fence used to drop io-read
    // after three evo:trial cycles. Explicit revoke still clears it.
    [[nodiscard]] Effect effects_effective_for(TenantId tenant) const {
        Effect acc = Effect::None;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return acc;
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const auto min_valid = (mode == EffectSandboxMode::Off)
                                   ? std::uint64_t{0}
                                   : grant_min_valid_epoch_.load(std::memory_order_acquire);
        bool has_wildcard = false;
        bool has_explicit_TenantAdmin = false;
        for (const auto& g : it->second) {
            if (g.revoked || g.stolen)
                continue;
            // Issue #3876: retain-expired grants do not contribute posture bits.
            // Issue #5289: the live soft session is not a one-shot grant.
            if (g.grant_epoch != 0 && min_valid != 0 && g.grant_epoch < min_valid &&
                !(g.soft_session && soft_session_active_))
                continue;
            acc = acc | g.effects;
            if (mode != EffectSandboxMode::Off) {
                if (g.name == "*")
                    has_wildcard = true;
                else if ((static_cast<std::uint16_t>(g.effects) &
                          static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0)
                    has_explicit_TenantAdmin = true;
            }
        }
        if (mode != EffectSandboxMode::Off && has_wildcard && !has_explicit_TenantAdmin) {
            constexpr std::uint16_t kStrip = static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                             static_cast<std::uint16_t>(Effect::MacroSelfEvo);
            acc = static_cast<Effect>(static_cast<std::uint16_t>(acc) & ~kStrip);
        }
        return acc;
    }

    // Issue #3876: locked variant — caller MUST hold `mtx`.
    // Non-zero-epoch retain only. Write fences use the two-arg overload.
    [[nodiscard]] Effect effects_effective_for_locked(TenantId tenant) const {
        return effects_effective_for(tenant);
    }

    // Issue #4440: TenantAdmin write-fence view. Caller MUST hold `mtx`.
    // Restricted/Strict skips a row that must not contribute: revoked,
    // stolen, retain-expired (`grant_epoch < min_valid`), epoch-0 on the
    // hard face, a session row whose bound mid is not `caller_mid`, or a
    // hard-fiber mismatch. `caller_mid == 0` leaves the session join off
    // and does not fail the read. A skipped row does not poison a fresh
    // sibling. Soft/Off delegates to `effects_for_locked` (zero extra).
    // Provenance counters stay on provenance_ok; the fence deny counter
    // is the write-path signal. Wildcard-only strip matches the locked OR.
    [[nodiscard]] Effect effects_effective_for_locked(TenantId tenant,
                                                      std::uint64_t caller_mid) const {
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool production =
            mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict;
        if (!production)
            return effects_for_locked(tenant, caller_mid);

        Effect acc = Effect::None;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return acc;
        const auto min_valid = grant_min_valid_epoch_.load(std::memory_order_acquire);
        const bool hard_fiber = hard_fiber_isolation_.load(std::memory_order_acquire);
        const auto live_fiber =
            effect_fiber_id_or(static_cast<std::uint32_t>(aura_fiber_current_id()));
        bool has_wildcard = false;
        bool has_explicit_TenantAdmin = false;
        for (const auto& g : it->second) {
            if (g.revoked || g.stolen)
                continue;
            // Issue #5289: same soft-session exemption as effects_effective_for.
            if (g.grant_epoch != 0 && min_valid != 0 && g.grant_epoch < min_valid &&
                !(g.soft_session && soft_session_active_))
                continue;
            // Issue #4038: epoch-0 cannot cycle the retain window on the hard face.
            if (min_valid != 0 && hard_fiber && g.grant_epoch == 0)
                continue;
            if (caller_mid != 0 && g.session_bound && g.bound_mutation_id != caller_mid)
                continue;
            if (hard_fiber && g.grant_fiber_id != 0 && live_fiber != 0 &&
                g.grant_fiber_id != live_fiber)
                continue;
            acc = acc | g.effects;
            if (g.name == "*")
                has_wildcard = true;
            else if ((static_cast<std::uint16_t>(g.effects) &
                      static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0)
                has_explicit_TenantAdmin = true;
        }
        if (has_wildcard && !has_explicit_TenantAdmin) {
            constexpr std::uint16_t kStrip = static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                             static_cast<std::uint16_t>(Effect::MacroSelfEvo);
            acc = static_cast<Effect>(static_cast<std::uint16_t>(acc) & ~kStrip);
            g_capability_effect_metrics().wildcard_strip_tenant_admin_effect_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        return acc;
    }

    // Issue #4277: live `"*"` under the same skip rules as
    // effects_effective_for (revoked, stolen, grant_epoch < min_valid).
    // Soft/Off min_valid is 0, matching that predicate. Unlocked read —
    // same race contract as effects_effective_for; has_capability calls
    // this only after its Soft/Off short-circuit.
    [[nodiscard]] bool holds_live_wildcard(TenantId tenant) const {
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const auto min_valid = (mode == EffectSandboxMode::Off)
                                   ? std::uint64_t{0}
                                   : grant_min_valid_epoch_.load(std::memory_order_acquire);
        for (const auto& g : it->second) {
            if (g.name != "*")
                continue;
            if (g.revoked || g.stolen)
                continue;
            if (g.grant_epoch != 0 && min_valid != 0 && g.grant_epoch < min_valid)
                continue;
            return true;
        }
        return false;
    }

    // Issue #3141: wildcard-only detection. Returns true if tenant holds
    // kCapWildcard ("*") string grant AND no non-wildcard grant contributing
    // Effect::TenantAdmin. Caller MUST hold `mtx`. Distinguishes "TenantAdmin
    // via wildcard" from "explicit TenantAdmin via string grant" — the
    // former does NOT pass the production write fence.
    [[nodiscard]] bool holds_wildcard_only_locked(TenantId tenant) const noexcept {
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        bool has_wildcard = false;
        bool has_explicit_TenantAdmin = false;
        for (const auto& g : it->second) {
            if (g.revoked)
                continue;
            if (g.name == "*")
                has_wildcard = true;
            else if ((static_cast<std::uint16_t>(g.effects) &
                      static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0)
                has_explicit_TenantAdmin = true;
        }
        return has_wildcard && !has_explicit_TenantAdmin;
    }

    // Optional provenance binding check: if grant has bound_mutation_id != 0
    // and caller's prov.mutation_id is non-zero and differs → mismatch.
    //
    // Issue #2707: under production sandbox (Restricted or Strict) the mid
    // join is **fail-closed**:
    //   - prov.mutation_id == 0 → deny (+ mid_join_zero_deny)
    //   - any non-revoked grant with bound_mutation_id == 0 → deny
    //   - else require bound_mutation_id == prov.mutation_id (strict eq)
    // Soft / Off keeps legacy skip-when-zero (zero-cost happy path, AC4).
    // Deny does not consume single-use (#2586) — caller only consumes on allow.
    //
    // Issue #2074: anti privilege-sticky — if grant has grant_epoch != 0
    // AND the registry's min_valid_epoch is set AND grant_epoch < min_valid_epoch,
    // the grant is expired (issued at a stale mutation epoch) → deny.
    // Issue #2055 / #2151 / #2536: grant_fiber_id mismatch policy:
    //   hard_fiber_isolation=false (Restricted default, #2536) → metric only,
    //     allow same-tenant multi-fiber share; TenantScope (#2491) is the
    //     principal boundary — fiber-level grant isolation is optional.
    //   hard_fiber_isolation=true → deny + capability_fiber_hard_deny_total
    //     (multi-tenant+Strict default, or AURA_HARD_FIBER_ISOLATION=1 even
    //     under pure Restricted — env never blocked by default branch).
    //
    // Issue #3126: Soft/observational only — unlocked read of `by_tenant`.
    // DO NOT use for security decisions under concurrent mutation: the
    // read can race with grant/revoke (data race UB on std::unordered_map,
    // and the result is stale w.r.t. concurrent admin revoke). Security
    // fence paths must take the registry mtx and call `provenance_ok_locked`
    // instead. `check_and_record_effect` (free function) already holds mtx
    // and uses `provenance_ok_locked`.
    [[nodiscard]] bool provenance_ok(TenantId tenant, const EffectProvenance& prov,
                                     Effect required = Effect::None) const {
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return true; // no grants → not a mismatch (denied separately)
        const bool hard_fiber = hard_fiber_isolation_.load(std::memory_order_acquire);
        // Issue #2707: fail-closed mid join under Restricted/Strict.
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool fail_closed_mid =
            (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
        if (fail_closed_mid && prov.mutation_id == 0) {
            g_capability_effect_metrics().capability_mid_join_zero_deny_total.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
        for (const auto& g : it->second) {
            if (g.revoked || g.stolen)
                continue;
            // Issue #3333: only grants that contribute `required` bits join
            // mid / epoch / fiber. Unrelated live grants must not poison the
            // tenant. required==None → check all live grants (query path).
            if (required != Effect::None && !has_effect(g.effects, required))
                continue;
            // Issue #4575: a Soft row for another workspace is not a
            // contributor and must not fail the whole check.
            if (g.soft_session && g.workspace_id != prov.workspace_id)
                continue;
            if (fail_closed_mid) {
                // Production: zero bound mid is not a silent skip — refuse.
                if (g.bound_mutation_id == 0) {
                    g_capability_effect_metrics().capability_mid_join_zero_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                    return false;
                }
                // Issue #4038: a session row bound to a DIFFERENT (exited)
                // mid is not a contributor under the production face — skip
                // it instead of failing the whole check on the first
                // mismatch. It cannot authorize (mid differs); a matching
                // fresh grant still allows. Non-session mismatches keep the
                // hard deny.
                if (g.session_bound && g.bound_mutation_id != prov.mutation_id)
                    continue;
                if (g.bound_mutation_id != prov.mutation_id)
                    return false;
            } else {
                // Soft / Off: legacy skip-when-zero (AC4).
                if (g.bound_mutation_id != 0 && prov.mutation_id != 0 &&
                    g.bound_mutation_id != prov.mutation_id) {
                    return false;
                }
            }
            // Issue #2074 / #2055 / #2154: expired grant — grant_epoch behind
            // min_valid (manual set or sliding retain window).
            // Issue #4038: hard face (production + hard fiber) — an epoch-0
            // row can never cycle the retain window (#3844 keeps grant
            // stamps honest at 0; the K window never passes it), so once
            // min_valid > 0 it is retain-expired exactly like
            // grant_epoch < min_valid. Soft/Off keep the epoch-0 skip.
            const auto min_valid = grant_min_valid_epoch_.load(std::memory_order_acquire);
            if (min_valid != 0 && hard_fiber && fail_closed_mid && g.grant_epoch == 0) {
                g_capability_effect_metrics().capability_epoch_fence_hit_total.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            // Issue #5289: a live soft session stays inside the window.
            if (g.grant_epoch != 0 && min_valid != 0 && g.grant_epoch < min_valid &&
                !(g.soft_session && soft_session_active_)) {
                g_capability_effect_metrics().capability_epoch_fence_hit_total.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            // Fiber mismatch: soft (metric) or hard deny (#2151).
            // Issue #3076: capability_fiber_mismatch_total is Soft-observe
            // (not a Hard guarantee). Hard sibling is fiber_hard_deny
            // under hard_fiber_isolation (#2536 Restricted share stays Soft).
            if (g.grant_fiber_id != 0 && prov.fiber_id != 0 && g.grant_fiber_id != prov.fiber_id) {
                g_capability_effect_metrics().capability_fiber_mismatch_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (hard_fiber) {
                    g_capability_effect_metrics().capability_fiber_hard_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                    return false;
                }
            }
        }
        return true;
    }

    // Issue #3126: locked variant — caller MUST hold `mtx`. Body matches
    // `provenance_ok` but takes the registry lock so the mid-join / epoch-
    // fence / fiber-mismatch checks are atomic w.r.t. concurrent
    // grant/revoke. Used by `check_and_record_effect` (which already holds
    // `mtx`) and by security fence paths.
    [[nodiscard]] bool provenance_ok_locked(TenantId tenant, const EffectProvenance& prov,
                                            Effect required = Effect::None) const {
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return true; // no grants → not a mismatch (denied separately)
        const bool hard_fiber = hard_fiber_isolation_.load(std::memory_order_acquire);
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        const bool fail_closed_mid =
            (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
        if (fail_closed_mid && prov.mutation_id == 0) {
            g_capability_effect_metrics().capability_mid_join_zero_deny_total.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
        for (const auto& g : it->second) {
            if (g.revoked || g.stolen)
                continue;
            // Issue #3333: contributing-grant mid join (see provenance_ok).
            if (required != Effect::None && !has_effect(g.effects, required))
                continue;
            // Issue #4575: Soft workspace mismatch is a skip, not a deny.
            if (g.soft_session && g.workspace_id != prov.workspace_id)
                continue;
            if (fail_closed_mid) {
                if (g.bound_mutation_id == 0) {
                    g_capability_effect_metrics().capability_mid_join_zero_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                    return false;
                }
                // Issue #4038: stale session row (bound mid of an exited
                // outermost) is not a contributor — skip, never fail the
                // whole check (locked twin of the provenance_ok rule).
                if (g.session_bound && g.bound_mutation_id != prov.mutation_id)
                    continue;
                if (g.bound_mutation_id != prov.mutation_id)
                    return false;
            } else {
                if (g.bound_mutation_id != 0 && prov.mutation_id != 0 &&
                    g.bound_mutation_id != prov.mutation_id) {
                    return false;
                }
            }
            // Issue #4038: hard-face epoch-0 retain fence — locked twin of
            // the provenance_ok rule (see the unlock commentary there).
            const auto min_valid = grant_min_valid_epoch_.load(std::memory_order_acquire);
            if (min_valid != 0 && hard_fiber && fail_closed_mid && g.grant_epoch == 0) {
                g_capability_effect_metrics().capability_epoch_fence_hit_total.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            // Issue #5289: locked twin — live soft session is not retain-fenced.
            if (g.grant_epoch != 0 && min_valid != 0 && g.grant_epoch < min_valid &&
                !(g.soft_session && soft_session_active_)) {
                g_capability_effect_metrics().capability_epoch_fence_hit_total.fetch_add(
                    1, std::memory_order_relaxed);
                return false;
            }
            if (g.grant_fiber_id != 0 && prov.fiber_id != 0 && g.grant_fiber_id != prov.fiber_id) {
                g_capability_effect_metrics().capability_fiber_mismatch_total.fetch_add(
                    1, std::memory_order_relaxed);
                if (hard_fiber) {
                    g_capability_effect_metrics().capability_fiber_hard_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                    return false;
                }
            }
        }
        return true;
    }

    // Issue #2055: lookup a grant for tests / audit (newest name match).
    [[nodiscard]] bool find_grant(TenantId tenant, std::string_view name, CapabilityGrant& out) {
        std::scoped_lock<std::mutex> lock(mtx);
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        for (const auto& g : it->second) {
            if (g.name == name) {
                out = g;
                return true;
            }
        }
        return false;
    }

    // Issue #2388 / #2530: private kAuditRing (1024) + dual-write SecurityEvent/WAL
    // so wrap under deny storms remains forensically recoverable (ring + WAL).
    // Earlier than ring-window events rely on WAL (documented: AC3).
    // reason_hint: optional Agent-stable reason (e.g. fiber-grant-mismatch).
    //
    // Issue #2425: build a full EffectAuditEntry locally, then under
    // exclusive audit_ring_mtx_ store data and publish_seq (release).
    // Readers use try_load_audit_* (shared lock + acquire double-check).
    void record_audit(Effect required, Effect actual, TenantId tenant, const EffectProvenance& prov,
                      bool denied, std::string_view op, const char* reason_hint = nullptr) {
        // AC3: release on audit_seq increment pairs with acquire loads.
        const auto seq = audit_seq.fetch_add(1, std::memory_order_release);
        EffectAuditEntry entry{};
        entry.seq = seq;
        entry.timestamp_ms = 0; // filled by caller if needed
        entry.required = required;
        entry.actual = actual;
        entry.tenant_id = tenant;
        entry.prov = prov;
        entry.denied = denied;
        // Issue #2427 AC4: stamp policy mode observed at audit time.
        entry.sandbox_mode = sandbox_mode.load(std::memory_order_acquire);
        const auto n = std::min(op.size(), sizeof(entry.op) - 1);
        std::memcpy(entry.op, op.data(), n);
        entry.op[n] = '\0';
        {
            std::unique_lock<std::shared_mutex> wlock(audit_ring_mtx_);
            auto& slot = audit_ring[seq % kAuditRing];
            slot.data = entry;
            // Publish after full write: readers that observe this value
            // (acquire) see a complete entry, never a mid-field mix.
            slot.publish_seq.store(seq + 1, std::memory_order_release);
        }
        g_capability_effect_metrics().capability_audit_total.fetch_add(1,
                                                                       std::memory_order_relaxed);

        // Dual-write unified SecurityEvent surface (#2075/#2054/#2225/#2388).
        using ::aura::core::security_event::kSecurityAuditFoldIssue;
        using ::aura::core::security_event::SecurityEventKind;
        using ::aura::core::security_event_wal::emit_security_event_durable;
        (void)kSecurityAuditFoldIssue;
        // Issue #3090: do NOT synthesize SE mid to `epoch ?: 1`. The old
        // `prov.mutation_id != 0 ? prov.mutation_id : (epoch ?: 1)` produced
        // phantom mid=1 entries that could not be joined with Typed trail /
        // grant refuse mid=0 events. Let mid=0 flow into the SE so Agent
        // joins via SE.reason (mid-fallback-refused / grant-mid-refused) +
        // mid=0 across trail ↔ grant ↔ effect-check surfaces (#3090 AC4).
        // Soft / quiet recording path may emit mid=0 here; SE.reason carries
        // the failure class — that is the canonical refuse shape.
        const auto mid = prov.mutation_id;
        // Issue #3844: SE.epoch is WorkspaceEpoch Mutation only — never
        // fall through to mid (TypedMid ≠ Mutation). Soft observe invent
        // (if any) is stamped into prov.epoch upstream via
        // stamp_grant_mutation_epoch / make_grant_provenance.
        const auto epoch = prov.epoch;
        const auto kind = denied ? SecurityEventKind::EffectDeny : SecurityEventKind::EffectAllow;
        const char* reason = reason_hint;
        if (reason == nullptr) {
            reason = denied ? "capability-effect-deny" : "effect-allow";
            if (denied) {
                const auto bits = static_cast<std::uint16_t>(required);
                if (has_effect(required, Effect::Mutate))
                    reason = "mutate-deny";
                else if (has_effect(required, Effect::Ffi))
                    reason = "ffi-deny";
                else if (has_effect(required, Effect::Render))
                    reason = "render-deny";
                (void)bits;
            }
        }
        emit_security_event_durable(kind, tenant, mid, epoch, static_cast<std::uint16_t>(required),
                                    op, reason, denied, static_cast<std::int64_t>(prov.fiber_id));
    }

    // Issue #2425: acquire load of global audit_seq.
    [[nodiscard]] std::uint64_t load_audit_seq() const noexcept {
        return audit_seq.load(std::memory_order_acquire);
    }

    // Issue #2425: TSAN-clean snapshot of the slot that held `seq`
    // (seq % kAuditRing). Returns false if never published, overwritten
    // by a newer wrap, or publish_seq double-check fails.
    [[nodiscard]] bool try_load_audit_seq(std::uint64_t seq, EffectAuditEntry& out) const noexcept {
        const auto idx = seq % kAuditRing;
        for (int attempt = 0; attempt < 8; ++attempt) {
            std::shared_lock<std::shared_mutex> rlock(audit_ring_mtx_);
            const auto& slot = audit_ring[idx];
            const auto pub = slot.publish_seq.load(std::memory_order_acquire);
            if (pub == 0)
                return false;
            // Fully published marker is entry.seq + 1.
            if (pub != seq + 1) {
                // Slot reused by a different generation (ring wrap) or
                // concurrent publish still settling — retry once more.
                if (attempt + 1 < 8)
                    continue;
                return false;
            }
            out = slot.data;
            const auto pub2 = slot.publish_seq.load(std::memory_order_acquire);
            if (pub2 == pub && out.seq == seq)
                return true;
        }
        return false;
    }

    // Issue #2425: load the most recently published entry (best-effort
    // under concurrency / wrap). False when ring is empty.
    [[nodiscard]] bool try_load_latest_audit(EffectAuditEntry& out) const noexcept {
        const auto seq = load_audit_seq();
        if (seq == 0)
            return false;
        // audit_seq is next-to-allocate; latest published is seq - 1.
        return try_load_audit_seq(seq - 1, out);
    }

    // Issue #2023 / #2386: grant MacroSelfEvo effect + store policy limits.
    // Issue #2386: stamp grant_epoch / grant_fiber_id / bound_mutation_id
    // with the same apply discipline as grant() (#2055) so retain-window
    // (#2154) and hard fiber isolation (#2151) apply to macro expand grants.
    // Single lock scope (grant/revoke also lock — do not nest).
    // Callers should pass make_grant_provenance(...) when available; empty
    // prov is filled with non-zero Mutation epoch (force-bind style).
    //
    // Issue #3145 AC4: `caller_principal` is the explicit caller principal
    // (Evaluator::capability_tenant_id_). Default 0 falls back to the
    // process-global `default_tenant` for legacy direct callers without an
    // Evaluator context (tests / tooling); production Evaluator paths MUST
    // pass the explicit principal so the admin check resolves the real
    // per-Evaluator principal instead of the often-zero default_tenant.
    // The check already runs under `mtx`, so no additional lock is needed
    // (TOCTOU closure is implicit — the read is atomic w.r.t. concurrent
    // grant/revoke).
    bool grant_macro_self_evo(TenantId tenant, MacroSelfEvoPolicy policy = {},
                              const EffectProvenance& prov_in = {}, TenantId caller_principal = 0) {
        EffectProvenance prov = prov_in;
        // Issue #3844: stamp Mutation epoch; hard face keeps 0 (no phantom 1).
        // Soft may still observe-stamp via stamp_grant_mutation_epoch.
        if (prov.epoch == 0)
            prov.epoch = stamp_grant_mutation_epoch();
        // Issue #3459: phantom mid synthesis is Soft/Off-only contract
        // (#2531 parity). Production (Restricted/Strict) refuses mid==0
        // below — one refuse policy with grant() (#3090); no epoch|1
        // phantom rows (they cannot join the Typed trail while the SE
        // says mid=0 refused).
        {
            const auto mode_pre = sandbox_mode.load(std::memory_order_acquire);
            const bool fail_closed_pre = (mode_pre == EffectSandboxMode::Restricted ||
                                          mode_pre == EffectSandboxMode::Strict);
            if (!fail_closed_pre && prov.mutation_id == 0)
                prov.mutation_id = prov.epoch;
        }
        if (prov.fiber_id == 0)
            prov.fiber_id = effect_fiber_id_or(0);

        std::scoped_lock<std::mutex> lock(mtx);
        // Issue #3029: production Restricted/Strict requires TenantAdmin
        // (or "tenant-admin" / "capability") on the CALLER principal.
        // Soft/Off (sandbox_mode==Off) is zero-cost.
        // Issue #3145 AC4: caller_principal is the explicit principal
        // (Evaluator::capability_tenant_id_); fallback to default_tenant
        // only for legacy direct callers.
        {
            const auto mode = sandbox_mode.load(std::memory_order_acquire);
            if (mode != EffectSandboxMode::Off) {
                auto has_admin = [&](TenantId t) -> bool {
                    // Issue #3362: use effects_for_locked (under mtx) which
                    // strips wildcard-only TenantAdmin / MacroSelfEvo bits
                    // (#3144) — closes the privilege-escalation path where a
                    // `*` grant alone could pass the admin check and then
                    // synthesize explicit TA via security:grant-effect!. Now
                    // aligns with try_grant_capability_string_path_privileged_locked
                    // / try_grant_cross_tenant_privileged (all use the same
                    // effects_for_locked face). Caller holds mtx so the
                    // _locked variant is safe.
                    return has_effect(effects_effective_for_locked(t, prov.mutation_id),
                                      Effect::TenantAdmin);
                };
                const auto caller = caller_principal != 0
                                        ? caller_principal
                                        : default_tenant.load(std::memory_order_acquire);
                // Issue #4133: caller-only TenantAdmin — aligned with
                // grant_cross_tenant's caller-only fence (#3800). This
                // supersedes #3904's caller-OR-target posture: under
                // caller-OR-target a non-TA caller could mint MacroSelfEvo
                // onto a TA-holding target via the registry API, widening
                // privilege-mint power scoped to the TARGET's admin bit.
                // Target-only TA is deny; the same-tenant self-mint still
                // requires caller TA (no target-TA shortcut). SE reason
                // string + deny counter stay stable (#3029 contract).
                if (!has_admin(caller)) {
                    auto& met = g_capability_effect_metrics();
                    met.capability_macro_self_evo_grant_deny_total.fetch_add(
                        1, std::memory_order_relaxed);
                    using ::aura::core::security_event::SecurityEventKind;
                    using ::aura::core::security_event_wal::emit_security_event_durable;
                    emit_security_event_durable(
                        SecurityEventKind::EffectDeny, tenant, prov.mutation_id, prov.epoch,
                        static_cast<std::uint16_t>(Effect::MacroSelfEvo), "macro-self-evo",
                        "macro-self-evo-grant-needs-tenant-admin", /*denied=*/true,
                        static_cast<std::int64_t>(prov.fiber_id));
                    return false;
                }
            }
        }
        // Issue #3459: one refuse policy with grant() (#3090) — production
        // refuses prov.mutation_id == 0 BEFORE any write. The old front
        // synthesis (mid = epoch|1) made the in-apply refuse dead and
        // stamped phantom bound_mid rows that cannot join the Typed trail.
        {
            const auto mode_refuse = sandbox_mode.load(std::memory_order_acquire);
            const bool fail_closed = (mode_refuse == EffectSandboxMode::Restricted ||
                                      mode_refuse == EffectSandboxMode::Strict);
            if (fail_closed && prov.mutation_id == 0) {
                auto& met_refuse = g_capability_effect_metrics();
                met_refuse.capability_grant_mid_refused_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
                using ::aura::core::security_event::SecurityEventKind;
                using ::aura::core::security_event_wal::emit_security_event_durable;
                emit_security_event_durable(SecurityEventKind::EffectDeny, tenant,
                                            /*mid=*/0, /*epoch=*/prov.epoch,
                                            static_cast<std::uint16_t>(Effect::MacroSelfEvo),
                                            "macro-self-evo", "grant-mid-refused",
                                            /*denied=*/true,
                                            static_cast<std::int64_t>(prov.fiber_id));
                return false;
            }
        }
        auto& vec = by_tenant[tenant];
        auto apply = [&](CapabilityGrant& g) {
            // Issue #3774: capture live session residual BEFORE mutating
            // revoked/session_bound (same shape as grant_locked #2944).
            const bool was_session = g.session_bound && !g.revoked;
            g.effects = g.effects | Effect::MacroSelfEvo;
            g.revoked = false;
            g.bound_mutation_id = prov.mutation_id;
            g.bound_node_id = prov.node_id;
            g.grant_epoch = prov.epoch;
            g.grant_fiber_id = prov.fiber_id;
            // Issue #3090: production refuse parity with grant(). Refuse when
            // Restricted/Strict and prov.mutation_id == 0 (same shape; macro
            // self-evo apply is gated by TenantAdmin fence #3029 above, but
            // this refuse is mid-specific and independent of TenantAdmin).
            {
                const auto mode_refuse = sandbox_mode.load(std::memory_order_acquire);
                const bool fail_closed = (mode_refuse == EffectSandboxMode::Restricted ||
                                          mode_refuse == EffectSandboxMode::Strict);
                if (fail_closed && g.bound_mutation_id == 0) {
                    auto& met_refuse = g_capability_effect_metrics();
                    met_refuse.capability_grant_mid_refused_total.fetch_add(
                        1, std::memory_order_relaxed);
                    using ::aura::core::security_event::SecurityEventKind;
                    using ::aura::core::security_event_wal::emit_security_event_durable;
                    emit_security_event_durable(SecurityEventKind::EffectDeny, tenant,
                                                /*mid=*/0, /*epoch=*/prov.epoch,
                                                static_cast<std::uint16_t>(Effect::MacroSelfEvo),
                                                "macro-self-evo", "grant-mid-refused",
                                                /*denied=*/true,
                                                static_cast<std::int64_t>(prov.fiber_id));
                    return;
                }
            }
            // Issue #2531: Soft/Off keeps the legacy optional mid — the
            // Soft/Off-only pre-synthesis above (#3459 contract) already
            // stamped prov.mutation_id from the epoch, and the refuse block
            // above (#3090 parity) returned for production bound_mid==0.
            // Issue #3599: the leftover `grant_epoch ?: 1` tail is gone —
            // production refuses (above), never binds a phantom 1.
            // Issue #3721: production MSE grant is the same lifetime as
            // other high-risk grants (#2882/#3561) — session-bound to the
            // granting mutation and single-use (first successful
            // check_and_record_effect consumes it, #2586). Soft/Off keeps
            // the legacy flags (no session_bound force). The explicit
            // durable admin path (grant_effect_durable) never routes
            // through this apply, so sticky durable MSE rows are
            // unaffected.
            {
                const auto mode_life = sandbox_mode.load(std::memory_order_acquire);
                if (mode_life == EffectSandboxMode::Restricted ||
                    mode_life == EffectSandboxMode::Strict) {
                    g.session_bound = true;
                    g.single_use = true;
                }
            }
            g.revoke_epoch = 0;
            auto& met = g_capability_effect_metrics();
            met.capability_grant_total.fetch_add(1, std::memory_order_relaxed);
            if (prov.epoch != 0)
                met.capability_grant_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
            if (prov.fiber_id != 0)
                met.capability_grant_fiber_bound_total.fetch_add(1, std::memory_order_relaxed);
            // Issue #3774: MSE production session rows arm the same live
            // residual + orphan sweep as grant_locked / grant_session.
            // Soft/Off keeps legacy flags (no session_bound force) → no bump.
            if (g.session_bound && !was_session) {
                met.capability_session_grant_total.fetch_add(1, std::memory_order_relaxed);
                met.capability_live_session_grants.fetch_add(1, std::memory_order_relaxed);
            } else if (!g.session_bound && was_session) {
                auto cur = met.capability_live_session_grants.load(std::memory_order_relaxed);
                if (cur > 0)
                    met.capability_live_session_grants.fetch_sub(1, std::memory_order_relaxed);
            }
        };
        for (auto& g : vec) {
            if (g.name == "macro-self-evo") {
                apply(g);
                macro_self_evo_by_tenant[tenant] = policy;
                return true;
            }
        }
        CapabilityGrant g;
        g.name = "macro-self-evo";
        g.effects = Effect::MacroSelfEvo;
        g.tenant_id = tenant;
        apply(g);
        vec.push_back(std::move(g));
        macro_self_evo_by_tenant[tenant] = policy;
        return true;
    }

    // Issue #2023 / #2386: revoke MacroSelfEvo + stamp revoke_epoch (#2055).
    void revoke_macro_self_evo(TenantId tenant, std::uint64_t revoke_at_epoch = 0) {
        std::scoped_lock<std::mutex> lock(mtx);
        auto it = by_tenant.find(tenant);
        if (it != by_tenant.end()) {
            for (auto& g : it->second) {
                if (g.name == "macro-self-evo") {
                    // Issue #3774: clear session_bound + decrement live residual
                    // (parity with revoke_session_grants_for_mid_locked).
                    const bool was_session = g.session_bound;
                    g.revoked = true;
                    g.effects = Effect::None;
                    g.session_bound = false;
                    auto ep = revoke_at_epoch;
                    if (ep == 0)
                        ep = ::aura::core::current_mutation_epoch();
                    // Issue #3902: hard-face invent only — Soft keeps 0
                    // honest unset (same vocabulary as #3875 named revoke).
                    if (ep == 0 && capability_epoch_hard_face())
                        ep = 1;
                    g.revoke_epoch = ep;
                    auto& met = g_capability_effect_metrics();
                    met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                    met.capability_revoke_epoch_bound_total.fetch_add(1, std::memory_order_relaxed);
                    if (was_session) {
                        auto cur =
                            met.capability_live_session_grants.load(std::memory_order_relaxed);
                        if (cur > 0)
                            met.capability_live_session_grants.fetch_sub(1,
                                                                         std::memory_order_relaxed);
                    }
                }
            }
        }
        macro_self_evo_by_tenant.erase(tenant);
    }

    [[nodiscard]] std::optional<MacroSelfEvoPolicy> macro_self_evo_policy(TenantId tenant) const {
        // Caller should hold mtx for a strict snapshot; unlocked read is
        // best-effort for observability (map may race with grant/revoke).
        auto it = macro_self_evo_by_tenant.find(tenant);
        if (it == macro_self_evo_by_tenant.end())
            return std::nullopt;
        return it->second;
    }

    // Issue #4575: PostureObserve reason soft-auto-grant. op is mint,
    // revoke, refuse, or rearm. Does not take mtx.
    void emit_soft_posture(TenantId tenant, std::uint64_t mid, std::uint64_t epoch,
                           std::uint16_t bits, const char* op, bool denied) noexcept {
        using ::aura::core::security_event::SecurityEventKind;
        using ::aura::core::security_event_wal::emit_security_event_durable;
        emit_security_event_durable(SecurityEventKind::PostureObserve, tenant, mid, epoch, bits,
                                    op != nullptr ? op : "", kSoftAutoGrantReason, denied,
                                    /*fiber_id=*/0);
    }

    // Issue #5885: host mint of the narrow rebind grant. Not a soft
    // session and not an Effect bit. The allow path in
    // check_and_record_effect joins this row by kRebindGrantReason.
    void emit_rebind_grant(TenantId tenant, std::uint64_t mid, std::uint64_t epoch) noexcept {
        arm_rebind_grant();
        using ::aura::core::security_event::SecurityEventKind;
        using ::aura::core::security_event_wal::emit_security_event_durable;
        emit_security_event_durable(SecurityEventKind::PostureObserve, tenant, mid, epoch,
                                    /*bits=*/0, "mint", kRebindGrantReason, /*denied=*/false,
                                    /*fiber_id=*/0);
    }

    // Issue #4575: host mint. Restricted only, non-zero Mutation mid,
    // caller_principal 0 session token (#3996). Refuses Strict and Off.
    // Caller emits the mint SecurityEvent. Returns false with no row
    // when the mode or the mid is refused.
    bool begin_soft_session(TenantId tenant, std::uint32_t workspace_id, Effect effects,
                            const EffectProvenance& prov) {
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        if (mode != EffectSandboxMode::Restricted || prov.mutation_id == 0)
            return false;
        std::scoped_lock<std::mutex> lock(mtx);
        if (!grant_locked(tenant, kSoftAutoGrantName, effects, prov,
                          /*single_use=*/false, /*session_bound=*/true,
                          /*caller_principal=*/0, /*soft_session=*/true, workspace_id,
                          kSoftAutoGrantReason))
            return false;
        soft_session_active_ = true;
        soft_session_tenant_ = tenant;
        soft_session_workspace_ = workspace_id;
        soft_session_effects_ = effects;
        soft_session_mint_mid_ = prov.mutation_id;
        return true;
    }

    // Host-side MacroSelfEvo for the development presets (dev / ci) and an
    // explicit `--grant macro`. The CLI is the host, so it may attach the
    // MacroSelfEvo bit to the live Soft session row of this tenant and store
    // the default policy. The bit rides the Soft row, so it follows the
    // session lifetime and its mid re-arm instead of the single-use
    // production grant_macro_self_evo row. Returns false when no Soft
    // session is live for the tenant (nothing is granted then).
    bool attach_host_macro_self_evo_to_soft_session(TenantId tenant,
                                                    MacroSelfEvoPolicy policy = {}) {
        std::scoped_lock<std::mutex> lock(mtx);
        if (!soft_session_active_ || tenant != soft_session_tenant_)
            return false;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        for (auto& g : it->second) {
            if (g.name == kSoftAutoGrantName && g.soft_session && !g.revoked) {
                g.effects = g.effects | Effect::MacroSelfEvo;
                soft_session_effects_ = soft_session_effects_ | Effect::MacroSelfEvo;
                macro_self_evo_by_tenant[tenant] = policy;
                return true;
            }
        }
        return false;
    }

    // Issue #4575: caller MUST hold mtx. Bind the live Soft row to the
    // check mid so the production join admits it. No-op when the session
    // is inactive, the tenant or workspace differs, or the row is already
    // armed for this mid. Emits one rearm event only when the bound mid
    // changes.
    void rearm_soft_session_locked(TenantId tenant, const EffectProvenance& prov) {
        if (!soft_session_active_ || tenant != soft_session_tenant_)
            return;
        if (prov.workspace_id != soft_session_workspace_ || prov.mutation_id == 0)
            return;
        // Issue #4692: the mint gate is Restricted, tenant 0, not
        // hard-capture, and not multi-tenant. #3630 can arm those after
        // the host mint. Do not re-bind the row onto the live mid; leave
        // it to expire with the old mid or an explicit revoke. Soft/Off
        // never reaches here (need_grant is false).
        const auto mode = sandbox_mode.load(std::memory_order_acquire);
        if (mode != EffectSandboxMode::Restricted || tenant != 0 ||
            ::aura::core::provenance::hard_capture_tenant_active() ||
            ::aura::core::provenance::multi_tenant_env_active())
            return;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return;
        const CapabilityGrant* row = nullptr;
        for (const auto& g : it->second) {
            if (g.name == kSoftAutoGrantName) {
                row = &g;
                break;
            }
        }
        if (row == nullptr)
            return;
        const auto prev = row->bound_mutation_id;
        const bool same = !row->revoked && row->soft_session && prev == prov.mutation_id &&
                          row->effects == soft_session_effects_ &&
                          row->workspace_id == soft_session_workspace_;
        if (same)
            return;
        if (!grant_locked(tenant, kSoftAutoGrantName, soft_session_effects_, prov,
                          /*single_use=*/false, /*session_bound=*/true,
                          /*caller_principal=*/0, /*soft_session=*/true, soft_session_workspace_,
                          kSoftAutoGrantReason))
            return;
        if (prev != prov.mutation_id) {
            emit_soft_posture(tenant, prov.mutation_id, prov.epoch,
                              static_cast<std::uint16_t>(soft_session_effects_), "rearm",
                              /*denied=*/false);
        }
    }

    // Issue #4575: caller MUST hold mtx. True when the live Soft row is
    // what authorized this check, so the EffectAllow reason can join it.
    [[nodiscard]] bool soft_session_covers_locked(TenantId tenant, const EffectProvenance& prov,
                                                  Effect required) const {
        if (!soft_session_active_ || tenant != soft_session_tenant_)
            return false;
        if (prov.workspace_id != soft_session_workspace_)
            return false;
        if (required != Effect::None && !has_effect(soft_session_effects_, required))
            return false;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        for (const auto& g : it->second) {
            if (g.name != kSoftAutoGrantName)
                continue;
            if (g.revoked || g.stolen || !g.soft_session)
                return false;
            if (prov.mutation_id != 0 && g.bound_mutation_id != prov.mutation_id)
                return false;
            return required == Effect::None || has_effect(g.effects, required);
        }
        return false;
    }

    // Issue #4575: lock internally. True only when the live Soft row
    // covers this tenant, workspace, and every required bit. Callers
    // use it to skip unset-principal isolation for that self-call.
    // A foreign ref is the caller's decision; this does not see it.
    [[nodiscard]] bool soft_session_admits_self(TenantId tenant, std::uint32_t workspace,
                                                std::uint16_t req_bits) {
        std::scoped_lock<std::mutex> lock(mtx);
        if (!soft_session_active_ || tenant != soft_session_tenant_)
            return false;
        if (workspace != soft_session_workspace_)
            return false;
        if (req_bits != 0 &&
            (static_cast<std::uint16_t>(soft_session_effects_) & req_bits) != req_bits)
            return false;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return false;
        for (const auto& g : it->second) {
            if (g.name != kSoftAutoGrantName)
                continue;
            if (g.revoked || g.stolen || !g.soft_session)
                return false;
            return req_bits == 0 || (static_cast<std::uint16_t>(g.effects) & req_bits) == req_bits;
        }
        return false;
    }

    // Issue #5163: workspace of the live Soft row when it holds every
    // required bit for this tenant. Empty when the session is inactive,
    // the tenant differs, the row is revoked, or a bit is missing. Does
    // not compare the caller's workspace; a child heap update inherits
    // this id only when the caller asks. Lock internally.
    [[nodiscard]] std::optional<std::uint32_t>
    soft_session_grant_workspace(TenantId tenant, std::uint16_t req_bits) {
        std::scoped_lock<std::mutex> lock(mtx);
        if (!soft_session_active_ || tenant != soft_session_tenant_)
            return std::nullopt;
        if (req_bits != 0 &&
            (static_cast<std::uint16_t>(soft_session_effects_) & req_bits) != req_bits)
            return std::nullopt;
        auto it = by_tenant.find(tenant);
        if (it == by_tenant.end())
            return std::nullopt;
        for (const auto& g : it->second) {
            if (g.name != kSoftAutoGrantName)
                continue;
            if (g.revoked || g.stolen || !g.soft_session)
                return std::nullopt;
            if (req_bits != 0 && (static_cast<std::uint16_t>(g.effects) & req_bits) != req_bits)
                return std::nullopt;
            return g.workspace_id;
        }
        return std::nullopt;
    }

    // Issue #4575: caller MUST hold mtx. The next effects_for_locked
    // skips a Soft row for a different workspace, then the caller disarms.
    // Other effects_for_locked callers leave this false.
    void arm_soft_workspace_filter_locked(std::uint32_t workspace_id) noexcept {
        soft_workspace_filter_ = true;
        soft_workspace_filter_id_ = workspace_id;
    }
    void disarm_soft_workspace_filter_locked() noexcept { soft_workspace_filter_ = false; }

    void clear_for_test() {
        std::scoped_lock<std::mutex> lock(mtx);
        by_tenant.clear();
        macro_self_evo_by_tenant.clear();
        soft_session_active_ = false;
        soft_session_tenant_ = 0;
        soft_session_workspace_ = 0;
        soft_session_effects_ = Effect::None;
        soft_session_mint_mid_ = 0;
        soft_workspace_filter_ = false;
        soft_workspace_filter_id_ = 0;
        disarm_rebind_grant();
        sandbox_mode = EffectSandboxMode::Off;
        {
            // Issue #2425: clear published slots under ring mutex.
            std::unique_lock<std::shared_mutex> wlock(audit_ring_mtx_);
            for (auto& slot : audit_ring) {
                slot.data = EffectAuditEntry{};
                slot.publish_seq.store(0, std::memory_order_relaxed);
            }
            audit_seq.store(0, std::memory_order_relaxed);
        }
        grant_min_valid_epoch_.store(0, std::memory_order_relaxed);
        grant_epoch_retain_window_.store(0, std::memory_order_relaxed);
        hard_fiber_isolation_.store(false, std::memory_order_relaxed);
    }
};

// Forward decl — trampoline body needs the registry accessor.
[[nodiscard]] inline CapabilityRegistry& g_capability_registry() noexcept;

// Issue #2154: trampoline installed once so Mutation epoch bumps advance
// the sliding grant fence without workspace_epoch → capability include cycle.
inline void grant_epoch_window_bump_trampoline(std::uint64_t new_ep) noexcept {
    g_capability_registry().on_mutation_epoch_bump(new_ep);
}

inline void install_grant_epoch_window_hook() noexcept {
    static std::atomic<bool> done{false};
    bool expected = false;
    if (done.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        ::aura::core::set_mutation_epoch_bump_hook(&grant_epoch_window_bump_trampoline);
    }
}

inline CapabilityRegistry& g_capability_registry() noexcept {
    static CapabilityRegistry r;
    install_grant_epoch_window_hook();
    return r;
}

// Issue #3207: caller MUST hold registry mtx. Steal/abort counter bump
// + mid revoke without taking mtx again (std::mutex is non-recursive).
inline std::size_t
revoke_session_grants_on_steal_or_abort_locked(std::uint64_t session_mid, bool steal,
                                               std::uint32_t fiber_id = 0) noexcept {
    if (session_mid == 0)
        return 0;
    auto& met = g_capability_effect_metrics();
    auto& reg = g_capability_registry();
    // Issue #3209: mark_stolen before revoke so a resume consume that
    // interleaves after this lock still denies (stolen skip) even if a
    // later dtor revoke is the commutative no-op. fiber_id=0 marks every
    // live grant bound to this mid (legacy); under Restricted+MT (#3799)
    // fiber_id=0 is fail-closed in mark/revoke (no peer collateral).
    (void)reg.mark_session_bound_stolen_for_mid_locked(session_mid, fiber_id);
    const char* reason = steal ? "session-mid-steal-exit" : "session-mid-abort-exit";
    const auto orphan_before =
        met.session_bound_orphan_detected_total.load(std::memory_order_relaxed);
    const auto n = reg.revoke_session_grants_for_mid_locked(session_mid, reason, fiber_id);
    if (n > 0) {
        if (steal)
            met.capability_session_revoke_steal_total.fetch_add(n, std::memory_order_relaxed);
        else
            met.capability_session_revoke_abort_total.fetch_add(n, std::memory_order_relaxed);
    } else if (fiber_id == 0) {
        // Issue #3799: fail-closed mid-only under Restricted+MT — orphan
        // already bumped in revoke; also nudge steal/abort counter so
        // Agents can join the refuse without a new query key.
        const auto orphan_delta =
            met.session_bound_orphan_detected_total.load(std::memory_order_relaxed) - orphan_before;
        if (orphan_delta > 0) {
            if (steal)
                met.capability_session_revoke_steal_total.fetch_add(orphan_delta,
                                                                    std::memory_order_relaxed);
            else
                met.capability_session_revoke_abort_total.fetch_add(orphan_delta,
                                                                    std::memory_order_relaxed);
        }
    }
    return n;
}

// Issue #3048: single steal / force-cancel / non-Guard abort entry.
// Reuses revoke_session_grants_for_mid (no second revoke policy).
// steal=true → SE "session-mid-steal-exit"; else "session-mid-abort-exit".
// Zero cost when session_mid==0 or capability_live_session_grants==0 (AC4)
// under Soft/Off. Restricted/Strict take mtx even at live==0 (#3207).
// Second call is a no-op after the first (AC3, grants already revoked).
// Do not call while holding mtx — use the _locked sibling.
inline std::size_t revoke_session_grants_on_steal_or_abort(std::uint64_t session_mid, bool steal,
                                                           std::uint32_t fiber_id = 0) noexcept {
    if (session_mid == 0)
        return 0;
    auto& met = g_capability_effect_metrics();
    auto& reg = g_capability_registry();
    const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
    const bool production =
        (mode == EffectSandboxMode::Restricted || mode == EffectSandboxMode::Strict);
    if (!production && met.capability_live_session_grants.load(std::memory_order_relaxed) == 0)
        return 0; // AC4: Soft / empty live residual — no lock
    std::scoped_lock<std::mutex> lock(reg.mtx);
    return revoke_session_grants_on_steal_or_abort_locked(session_mid, steal, fiber_id);
}

// AC1: check_and_record_effect — core enforcement entry.
// Returns true if allowed. Always records audit + metrics.
//
// Policy:
//   Off: always allow (still audit as enforced)
//   Restricted: if sandbox_active, require grant bits
//   Strict: always require grant bits for non-None required effects
//
// wildcard_ok: caller may pass true if kCapWildcard held (Evaluator bridge).
// Issue #5163: grant_workspace, when set, is the workspace the Soft row
// is matched against (rearm, filter, provenance, cover reason). Audit
// provenance stays `prov`, so a child heap update still records the child.
inline bool check_and_record_effect(Effect required, Effect actual, const EffectProvenance& prov,
                                    TenantId tenant, std::string_view op = "effect",
                                    bool wildcard_ok = false, bool sandbox_active = false,
                                    std::optional<std::uint32_t> grant_workspace = std::nullopt) {
    auto& reg = g_capability_registry();
    auto& met = g_capability_effect_metrics();
    met.capability_check_total.fetch_add(1, std::memory_order_relaxed);

    bool allowed = true;
    // Issue #5885: set when the narrow grant, not a Mutate bit, admitted
    // this check. The reason joins the mint row.
    bool narrow_rebind = false;
    // Issue #2426: acquire load of atomic sandbox mode.
    const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
    const bool need_grant = (mode == EffectSandboxMode::Strict) ||
                            (mode == EffectSandboxMode::Restricted && sandbox_active);

    {
        std::scoped_lock<std::mutex> lock(reg.mtx);
        const auto hard0 = met.capability_fiber_hard_deny_total.load(std::memory_order_relaxed);
        // Issue #3363: unify the need_grant path — `wildcard_ok` no longer
        // skips the #3144 effects_for_locked strip. Wildcard-only TA/MSE
        // bits are stripped by effects_for_locked (per #3144), so a `*`
        // grant alone cannot satisfy require_effect(TenantAdmin |
        // MacroSelfEvo). Provenance fence stays. Soft/Off (`need_grant
        // ==false`): zero-cost short-circuit. `wildcard_ok` parameter
        // retained for backward compat (unused for allow).
        // Issue #5163: match the Soft row on the session workspace when
        // the caller says so. Copying prov keeps the audit on the child.
        EffectProvenance grant_prov = prov;
        if (grant_workspace.has_value())
            grant_prov.workspace_id = *grant_workspace;
        if (need_grant && required != Effect::None) {
            // Issue #3126: locked variant (caller already holds mtx).
            // Issue #4038: join posture bits on the caller mid so stale
            // session rows (exited outermost) do not contribute bits that
            // provenance_ok_locked skips anyway.
            // Issue #4575: re-arm the Soft row onto this mid first, then
            // drop a row whose workspace is not the check's workspace.
            // The join call stays the #4038 two-argument cite.
            reg.rearm_soft_session_locked(tenant, grant_prov);
            reg.arm_soft_workspace_filter_locked(grant_prov.workspace_id);
            const Effect held = reg.effects_for_locked(tenant, prov.mutation_id);
            reg.disarm_soft_workspace_filter_locked();
            // Require full coverage of required bits (not just any overlap).
            const auto req_u = static_cast<std::uint16_t>(required);
            const auto held_u = static_cast<std::uint16_t>(held);
            if ((held_u & req_u) != req_u)
                allowed = false;
            // Issue #5885: mutate:rebind is the only op this grant covers.
            // A wider mask (Mutate|Write, Mutate|MacroSelfEvo) still fails.
            // Provenance of a real Mutate grant, when one is held, still
            // runs below — this admission is only the missing-bit case.
            if (!allowed && required == Effect::Mutate && op == kRebindGrantOp &&
                rebind_grant_is_armed()) {
                allowed = true;
                narrow_rebind = true;
            }
            if (allowed && !reg.provenance_ok_locked(tenant, prov, required)) {
                allowed = false;
                met.capability_provenance_mismatch_total.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const auto hard1 = met.capability_fiber_hard_deny_total.load(std::memory_order_relaxed);
        // Issue #2151 / #2388: Agent-stable reason when hard fiber isolation denies.
        // Issue #3363: stamp "via-wildcard" when caller passed wildcard_ok
        // but the bit check denied — observability only (no allow effect).
        // Issue #5894: a kernel-self rebind records with the sandbox inactive,
        // so the missing-bit arm above does not run. The allow still joins
        // the mutate:rebind grant. A held Mutate bit keeps its own reason.
        if (!narrow_rebind && allowed && !need_grant && required == Effect::Mutate &&
            op == kRebindGrantOp && rebind_grant_is_armed())
            narrow_rebind = true;
        const char* reason_hint = (!allowed && hard1 > hard0)               ? "fiber-grant-mismatch"
                                  : (wildcard_ok && need_grant && !allowed) ? "via-wildcard-denied"
                                                                            : nullptr;
        // Issue #4575: an allow that the Soft row authorized joins later
        // audit by this reason. Deny reasons stay as they were.
        if (reason_hint == nullptr && allowed && narrow_rebind)
            reason_hint = kRebindGrantReason;
        else if (reason_hint == nullptr && allowed &&
                 reg.soft_session_covers_locked(tenant, grant_prov, required))
            reason_hint = kSoftAutoGrantReason;
        reg.record_audit(required, actual, tenant, prov, !allowed, op, reason_hint);

        // Issue #2586: single-use grant auto-revoke on successful allow.
        // Skip when required is None (no effect to match grants against).
        // Issue #4297: holding `*` must not skip that consume. A production
        // `grant_capability("*")` is itself single_use, and a sibling
        // single-use Mutate on the same tenant contributed the same bits.
        // wildcard_ok stays a deny-reason hint only (`via-wildcard-denied`).
        // Soft/Off (`need_grant` false) does not grow a consume fence just
        // because `*` is held; the non-wildcard #2586 Off counter stays.
        // Issue #3207: consume + live_session_grants fetch_sub stay under
        // this same lock (no lock-drop vs TenantScope cascade revoke).
        // Issue #3209: stolen skip below is the resume-after-steal deny
        // (no single-use-consumed) when mark_stolen happened-before this lock.
        if (allowed && required != Effect::None && (!wildcard_ok || need_grant)) {
            auto it = reg.by_tenant.find(tenant);
            if (it != reg.by_tenant.end()) {
                for (auto& g : it->second) {
                    if (g.revoked || !g.single_use)
                        continue;
                    // Issue #4575: the Soft row is not single-use. Two
                    // Mutate checks in one boundary both succeed.
                    if (g.soft_session)
                        continue;
                    // Issue #3142 AC2: stolen entries are skipped — caller cannot
                    // consume a stolen SessionBound grant (no double-consume
                    // after fiber steal).
                    if (g.stolen)
                        continue;
                    if (!has_effect(g.effects, required))
                        continue;
                    // Issue #4297 / #4038: a session row bound to another mid
                    // did not contribute bits (effects_for_locked skips it).
                    // Leave it for outermost exit / steal / abort.
                    const bool other_session_mid = prov.mutation_id != 0 &&
                                                   (mode == EffectSandboxMode::Restricted ||
                                                    mode == EffectSandboxMode::Strict) &&
                                                   g.session_bound &&
                                                   g.bound_mutation_id != prov.mutation_id;
                    if (other_session_mid)
                        continue;
                    const bool was_session = g.session_bound;
                    g.revoked = true;
                    g.effects = Effect::None;
                    g.session_bound = false; // #2944: no longer live session
                    auto ep = ::aura::core::current_mutation_epoch();
                    // Issue #3902: align grant-row revoke stamps with the
                    // #3875 vocabulary — invent 1 only on the capability
                    // hard face; Soft keeps 0 honest unset (forensic rows
                    // must not phantom-collide with a later real epoch=1).
                    if (ep == 0 && capability_epoch_hard_face())
                        ep = 1;
                    g.revoke_epoch = ep;
                    met.capability_single_use_consumed_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
                    met.capability_revoke_total.fetch_add(1, std::memory_order_relaxed);
                    if (was_session) {
                        auto cur =
                            met.capability_live_session_grants.load(std::memory_order_relaxed);
                        if (cur > 0)
                            met.capability_live_session_grants.fetch_sub(1,
                                                                         std::memory_order_relaxed);
                    }
                    // #2586 AC5: audit / SE dual-write reason "single-use-consumed"
                    // (record_audit pushes to SecurityEvent ring + WAL via
                    // emit_security_event_durable).
                    reg.record_audit(required, Effect::None, tenant, prov,
                                     /*denied=*/false, op, "single-use-consumed");
                }
            }
        }
    }

    if (allowed)
        met.capability_effect_enforced_total.fetch_add(1, std::memory_order_relaxed);
    else
        met.capability_effect_denied_total.fetch_add(1, std::memory_order_relaxed);
    return allowed;
}

// Issue #2055 / #3844: build EffectProvenance stamped with WorkspaceEpoch
// Mutation + fiber. Epoch matches current Mutation epoch at grant time;
// under production_defaults || Full, epoch=0 stays 0 (no phantom 1). Soft
// may observe-stamp 1 when Mutation is unset (#2493 AC4). When
// force_mutation_bind is true (sandbox != Off), mutation_id defaults to the
// mutation epoch if the caller left it zero (#2074 anti-sticky). Pass
// fiber_id from aura_fiber_current_id() at the Evaluator boundary (core
// header stays free of fiber TLS).
[[nodiscard]] inline EffectProvenance
make_grant_provenance(std::uint64_t provenance_mutation_id = 0, bool force_mutation_bind = true,
                      std::uint32_t node_id = 0, std::uint32_t fiber_id = 0) noexcept {
    EffectProvenance prov;
    prov.node_id = node_id;
    prov.fiber_id = fiber_id;
    const auto me = ::aura::core::current_mutation_epoch();
    // Issue #3844: Epoch = WorkspaceEpoch Mutation only. Hard face
    // (production_defaults || Full): 0 stays 0 — never invent phantom 1.
    // Soft: optional observe stamp via stamp_grant_mutation_epoch (#2493).
    // #3837 is deny-SE mid invent on string write-fence — different site.
    prov.epoch = stamp_grant_mutation_epoch();
    if (force_mutation_bind) {
        // Issue #2531: production (sandbox != Off) grant mid join must be
        // non-zero so provenance_ok mid compare cannot silently skip.
        // Fallback chain: caller mid → Mutation epoch → 0.
        // Issue #3090: do NOT fall through to `epoch ?: 1` — that synthesized
        // phantom mid=1 entries which broke mid-join alignment with
        // resolve_audit_mutation_id's refuse path (mid=0). Returning
        // mutation_id=0 lets the upper grant() apply refuse path bump
        // capability_grant_mid_refused_total + emit SE reason="grant-mid-refused"
        // instead of stamping a phantom mid=1 that cannot be joined with the
        // typed-trail / effect-check surfaces.
        prov.mutation_id = provenance_mutation_id != 0 ? provenance_mutation_id : me;
        // No `prov.epoch ?: 1` fallback: 0 is the canonical "no caller mid,
        // no Mutation epoch" signal; grant() apply will refuse under
        // Restricted/Strict per #3090 AC1.
    } else {
        prov.mutation_id = provenance_mutation_id;
    }
    return prov;
}

inline void reset_capability_effects_for_test() noexcept {
    g_capability_registry().clear_for_test();
    g_capability_registry().set_grant_min_valid_epoch(0);
    // set_grant_epoch_retain_window(0) only stores; clear_for_test already zeroed K.
    g_capability_registry().set_grant_epoch_retain_window(0);
    g_capability_registry().set_hard_fiber_isolation(false);
    set_effect_fiber_id_override(0);
    auto& m = g_capability_effect_metrics();
    m.capability_effect_enforced_total.store(0, std::memory_order_relaxed);
    m.capability_effect_denied_total.store(0, std::memory_order_relaxed);
    m.capability_provenance_mismatch_total.store(0, std::memory_order_relaxed);
    m.capability_mid_join_zero_deny_total.store(0, std::memory_order_relaxed); // #2707
    m.capability_grant_total.store(0, std::memory_order_relaxed);
    m.capability_revoke_total.store(0, std::memory_order_relaxed);
    m.capability_check_total.store(0, std::memory_order_relaxed);
    m.capability_audit_total.store(0, std::memory_order_relaxed);
    m.macro_self_evo_check_total.store(0, std::memory_order_relaxed);
    m.macro_self_evo_allowed_total.store(0, std::memory_order_relaxed);
    m.macro_self_evo_denied_total.store(0, std::memory_order_relaxed);
    m.macro_self_evo_depth_clamp_total.store(0, std::memory_order_relaxed);
    m.macro_self_evo_pass_clamp_total.store(0, std::memory_order_relaxed);
    m.capability_grant_epoch_bound_total.store(0, std::memory_order_relaxed);
    m.capability_revoke_epoch_bound_total.store(0, std::memory_order_relaxed);
    m.capability_grant_fiber_bound_total.store(0, std::memory_order_relaxed);
    m.capability_fiber_mismatch_total.store(0, std::memory_order_relaxed);
    m.capability_epoch_fence_hit_total.store(0, std::memory_order_relaxed);
    m.capability_mutation_bridge_split_total.store(0, std::memory_order_relaxed);
    m.capability_fiber_hard_deny_total.store(0, std::memory_order_relaxed);
    // Issue #2883: reset side-effect hard-deny counter for the
    // residual fiber-principal-mismatch hard face.
    m.capability_fiber_principal_mismatch_hard_deny_total.store(0, std::memory_order_relaxed);
    m.capability_grant_epoch_window_advance_total.store(0, std::memory_order_relaxed);
    m.capability_single_use_consumed_total.store(0, std::memory_order_relaxed); // #2586
    // Issue #2882: reset production-default single-use override counters
    // (forced-on + durable admin overrides).
    m.capability_high_risk_forced_single_use_total.store(0, std::memory_order_relaxed);
    m.capability_durable_high_risk_grant_total.store(0, std::memory_order_relaxed);
    // Issue #2944: session grant lifecycle.
    m.capability_session_grant_total.store(0, std::memory_order_relaxed);
    m.capability_session_revoke_total.store(0, std::memory_order_relaxed);
    m.capability_live_session_grants.store(0, std::memory_order_relaxed);
    // Issue #2967: durable high-risk call-site deny counter.
    m.capability_durable_grant_deny_total.store(0, std::memory_order_relaxed);
    // Issue #2969: registry write-fence foreign-tenant deny counter.
    m.capability_grant_foreign_tenant_deny_total.store(0, std::memory_order_relaxed);
    // Issue #3029: grant_macro_self_evo TenantAdmin fence deny counter.
    m.capability_macro_self_evo_grant_deny_total.store(0, std::memory_order_relaxed);
    // Issue #3048: steal / abort session-revoke breakdown.
    m.capability_session_revoke_steal_total.store(0, std::memory_order_relaxed);
    m.capability_session_revoke_abort_total.store(0, std::memory_order_relaxed);
    // Issue #3090: production grant refused when prov.mutation_id == 0
    // (Restricted/Strict). Reset alongside the rest of the grant counters.
    m.capability_grant_mid_refused_total.store(0, std::memory_order_relaxed);
    // Issue #3177: durable high-risk session_bound stamping counter
    // (Restricted/Strict). Reset alongside the rest of the durable / session
    // lifecycle counters.
    m.capability_durable_session_bound_total.store(0, std::memory_order_relaxed);
    m.macro_mutate_capability_deny_total.store(0, std::memory_order_relaxed);
}

struct CapabilityEffectStatsSnapshot {
    std::uint64_t enforced = 0;
    std::uint64_t denied = 0;
    std::uint64_t provenance_mismatch = 0;
    // Issue #2707: zero mid join denials under Restricted/Strict.
    std::uint64_t mid_join_zero_deny = 0;
    std::uint64_t grants = 0;
    std::uint64_t revokes = 0;
    std::uint64_t checks = 0;
    std::uint64_t audits = 0;
    int phase = kCapabilityModelPhase;
    int issue = kCapabilityModelIssue;
    int sandbox_mode = 0;
    // Issue #2023
    std::uint64_t macro_self_evo_checks = 0;
    std::uint64_t macro_self_evo_allowed = 0;
    std::uint64_t macro_self_evo_denied = 0;
    std::uint64_t macro_self_evo_depth_clamps = 0;
    std::uint64_t macro_self_evo_pass_clamps = 0;
    // Issue #2055
    std::uint64_t grant_epoch_bound = 0;
    std::uint64_t revoke_epoch_bound = 0;
    std::uint64_t grant_fiber_bound = 0;
    std::uint64_t fiber_mismatch = 0;
    std::uint64_t epoch_fence_hits = 0;
    // Issue #2149
    std::uint64_t mutation_bridge_split = 0;
    // Issue #2151
    std::uint64_t fiber_hard_deny = 0;
    // Issue #2883: side-effect entry-point hard deny when current fiber
    // resume had a hard principal mismatch under production.
    std::uint64_t fiber_principal_mismatch_hard_deny = 0;
    int hard_fiber_isolation = 0;
    // Issue #2154
    std::uint64_t grant_min_valid_epoch = 0;
    std::uint64_t grant_epoch_retain_window = 0;
    std::uint64_t grant_epoch_window_advance = 0;
    // Issue #2586
    std::uint64_t capability_single_use_consumed = 0;
    // Issue #2882: production default single-use overrides for high-risk
    // (Mutate / MacroSelfEvo / TenantAdmin / Syscall) under Restricted/Strict.
    std::uint64_t capability_high_risk_forced_single_use = 0;
    std::uint64_t capability_durable_high_risk_grant = 0;
    // Issue #2944: mutation-session grant lifecycle.
    std::uint64_t capability_session_grant = 0;
    std::uint64_t capability_session_revoke = 0;
    std::uint64_t capability_live_session_grants = 0;
    // Issue #2967: durable high-risk call-site deny (missing TenantAdmin /
    // empty audit reason under production).
    std::uint64_t capability_durable_grant_deny = 0;
    // Issue #2969: registry write-fence foreign-tenant deny.
    std::uint64_t capability_grant_foreign_tenant_deny = 0;
    // Issue #3029: grant_macro_self_evo TenantAdmin fence deny.
    std::uint64_t capability_macro_self_evo_grant_deny = 0;
    // Issue #3048: steal / abort session-revoke breakdown (additive to
    // capability_session_revoke; Agent-readable vs normal session-mid-exit).
    std::uint64_t capability_session_revoke_steal = 0;
    std::uint64_t capability_session_revoke_abort = 0;
    // Issue #3090: production (Restricted/Strict) grant refused when
    // prov.mutation_id == 0. Distinct from mid_join_zero_deny (#2707,
    // check side): this is the grant-write-side refuse counter. Additive
    // on query:capability-effect-stats (key grant-mid-refused-total).
    std::uint64_t grant_mid_refused = 0;
    // Issue #3177: durable high-risk session_bound stamping counter
    // (Restricted/Strict production force). Reuses the existing
    // session_grant_total surface for live residual, but this separate
    // counter lets Agent dashboards chart the durable→session-bound force
    // separately from #2944 explicit session grants.
    std::uint64_t capability_durable_session_bound = 0;
    // Issue #3542: mutate MacroIntroduced opt-out without MacroSelfEvo.
    std::uint64_t macro_mutate_capability_deny = 0;
};

// Issue #2430: multi-field consistent snapshot (#1840 / #2426 pattern).
// 22+ atomic loads without double-check can tear under concurrent
// grant/revoke/check_and_record_effect writers. Retry up to 16 times
// verifying the hottest counters (enforced/denied/grants/checks) did
// not move mid-snapshot; best-effort after retries.
[[nodiscard]] inline CapabilityEffectStatsSnapshot snapshot_capability_effect_stats() noexcept {
    auto& m = g_capability_effect_metrics();
    auto& reg = g_capability_registry();
    CapabilityEffectStatsSnapshot s;
    s.phase = kCapabilityModelPhase;
    s.issue = kCapabilityModelIssue;
    for (int attempt = 0; attempt < ::aura::scale::kBits16; ++attempt) {
        s.enforced = m.capability_effect_enforced_total.load(std::memory_order_acquire);
        s.denied = m.capability_effect_denied_total.load(std::memory_order_acquire);
        s.provenance_mismatch =
            m.capability_provenance_mismatch_total.load(std::memory_order_acquire);
        s.mid_join_zero_deny =
            m.capability_mid_join_zero_deny_total.load(std::memory_order_acquire); // #2707
        s.grants = m.capability_grant_total.load(std::memory_order_acquire);
        s.revokes = m.capability_revoke_total.load(std::memory_order_acquire);
        s.checks = m.capability_check_total.load(std::memory_order_acquire);
        s.audits = m.capability_audit_total.load(std::memory_order_acquire);
        s.sandbox_mode = static_cast<int>(reg.sandbox_mode.load(std::memory_order_acquire));
        s.macro_self_evo_checks = m.macro_self_evo_check_total.load(std::memory_order_acquire);
        s.macro_self_evo_allowed = m.macro_self_evo_allowed_total.load(std::memory_order_acquire);
        s.macro_self_evo_denied = m.macro_self_evo_denied_total.load(std::memory_order_acquire);
        s.macro_self_evo_depth_clamps =
            m.macro_self_evo_depth_clamp_total.load(std::memory_order_acquire);
        s.macro_self_evo_pass_clamps =
            m.macro_self_evo_pass_clamp_total.load(std::memory_order_acquire);
        s.grant_epoch_bound = m.capability_grant_epoch_bound_total.load(std::memory_order_acquire);
        s.revoke_epoch_bound =
            m.capability_revoke_epoch_bound_total.load(std::memory_order_acquire);
        s.grant_fiber_bound = m.capability_grant_fiber_bound_total.load(std::memory_order_acquire);
        s.fiber_mismatch = m.capability_fiber_mismatch_total.load(std::memory_order_acquire);
        s.epoch_fence_hits = m.capability_epoch_fence_hit_total.load(std::memory_order_acquire);
        s.mutation_bridge_split =
            m.capability_mutation_bridge_split_total.load(std::memory_order_acquire);
        s.fiber_hard_deny = m.capability_fiber_hard_deny_total.load(std::memory_order_acquire);
        // Issue #2883: hard-deny at side-effect entry on fiber principal
        // mismatch under production/Restricted.
        s.fiber_principal_mismatch_hard_deny =
            m.capability_fiber_principal_mismatch_hard_deny_total.load(std::memory_order_acquire);
        s.hard_fiber_isolation = reg.hard_fiber_isolation() ? 1 : 0;
        s.grant_min_valid_epoch = reg.grant_min_valid_epoch();
        s.grant_epoch_retain_window = reg.grant_epoch_retain_window();
        s.grant_epoch_window_advance =
            m.capability_grant_epoch_window_advance_total.load(std::memory_order_acquire);
        s.capability_single_use_consumed =
            m.capability_single_use_consumed_total.load(std::memory_order_acquire); // #2586
        // Issue #2882: production default single-use override counters.
        s.capability_high_risk_forced_single_use =
            m.capability_high_risk_forced_single_use_total.load(std::memory_order_acquire);
        s.capability_durable_high_risk_grant =
            m.capability_durable_high_risk_grant_total.load(std::memory_order_acquire);
        // Issue #2944: session grant lifecycle.
        s.capability_session_grant =
            m.capability_session_grant_total.load(std::memory_order_acquire);
        s.capability_session_revoke =
            m.capability_session_revoke_total.load(std::memory_order_acquire);
        s.capability_live_session_grants =
            m.capability_live_session_grants.load(std::memory_order_acquire);
        // Issue #2967: durable high-risk call-site deny.
        s.capability_durable_grant_deny =
            m.capability_durable_grant_deny_total.load(std::memory_order_acquire);
        // Issue #2969: registry write-fence foreign-tenant deny.
        s.capability_grant_foreign_tenant_deny =
            m.capability_grant_foreign_tenant_deny_total.load(std::memory_order_acquire);
        // Issue #3029: grant_macro_self_evo TenantAdmin fence.
        s.capability_macro_self_evo_grant_deny =
            m.capability_macro_self_evo_grant_deny_total.load(std::memory_order_acquire);
        // Issue #3048: steal / abort session-revoke breakdown.
        s.capability_session_revoke_steal =
            m.capability_session_revoke_steal_total.load(std::memory_order_acquire);
        s.capability_session_revoke_abort =
            m.capability_session_revoke_abort_total.load(std::memory_order_acquire);
        // Issue #3090: production grant refused when prov.mutation_id == 0.
        s.grant_mid_refused = m.capability_grant_mid_refused_total.load(std::memory_order_acquire);
        // Issue #3177: durable high-risk session_bound stamping counter.
        s.capability_durable_session_bound =
            m.capability_durable_session_bound_total.load(std::memory_order_acquire);
        // Issue #3542: mutate MacroIntroduced opt-out without MacroSelfEvo.
        s.macro_mutate_capability_deny =
            m.macro_mutate_capability_deny_total.load(std::memory_order_acquire);

        // Double-check most-bumped counters for torn multi-field view.
        if (m.capability_effect_enforced_total.load(std::memory_order_acquire) == s.enforced &&
            m.capability_effect_denied_total.load(std::memory_order_acquire) == s.denied &&
            m.capability_grant_total.load(std::memory_order_acquire) == s.grants &&
            m.capability_check_total.load(std::memory_order_acquire) == s.checks &&
            m.capability_audit_total.load(std::memory_order_acquire) == s.audits &&
            m.capability_revoke_total.load(std::memory_order_acquire) == s.revokes) {
            return s;
        }
    }
    return s; // best-effort after retries
}

// Issue #2023 / #2386: consult MacroSelfEvo capability at macro expand entry.
//
// Policy:
//   Sandbox Off: always allow; effective.max_* = 0 means "no clamp"
//                (caller max_passes + internal MAX_HYGIENE_DEPTH).
//   Strict / Restricted+active without MacroSelfEvo grant: deny.
//   Granted with max_depth==0 or max_expansion_passes==0: deny (zero limits).
//   Granted with positive limits: allow + return policy for clamping.
//   Issue #2386: provenance_ok (epoch fence / hard fiber) after bit check —
//   same fence as Mutate grants (#2055/#2151/#2154).
//
// wildcard_ok: kCapWildcard holders inherit default permissive MacroSelfEvo
// with default policy (32 passes / 256 depth) when no explicit grant.
// call_fiber_id: live fiber for hard isolation / audit (0 → effect override only).
// record: false skips the effect-audit row (#4447). Counters still update.
[[nodiscard]] inline MacroSelfEvoCheck
check_macro_self_evo(TenantId tenant, bool sandbox_active = false, bool wildcard_ok = false,
                     std::uint32_t call_fiber_id = 0, std::uint64_t caller_mid = 0,
                     bool record = true, bool probe = false) noexcept {
    auto& reg = g_capability_registry();
    auto& met = g_capability_effect_metrics();
    met.macro_self_evo_check_total.fetch_add(1, std::memory_order_relaxed);

    MacroSelfEvoCheck out;
    // Issue #2426: acquire load of atomic sandbox mode.
    const auto mode = reg.sandbox_mode.load(std::memory_order_acquire);
    const bool need_grant = (mode == EffectSandboxMode::Strict) ||
                            (mode == EffectSandboxMode::Restricted && sandbox_active);

    // Issue #2386: non-empty EffectProvenance for audit + provenance_ok.
    EffectProvenance call_prov{};
    {
        const auto me = ::aura::core::current_mutation_epoch();
        // Issue #3844: hard face keeps Mutation epoch 0; Soft may observe-stamp.
        call_prov.epoch = stamp_grant_mutation_epoch();
        // Issue #3594: check provenance key — no phantom mid=1. caller_mid
        // (live session mid / TypedMid join) wins; else Mutation epoch.
        // epoch=0 → mutation_id=0 hits the provenance fence below
        // (fail-closed; reuses capability_mid_join_zero_deny_total +
        // kCapabilityDenyReasonProvenanceFence — no refuse synthesis).
        call_prov.mutation_id = caller_mid != 0 ? caller_mid : me;
        call_prov.fiber_id = effect_fiber_id_or(call_fiber_id);
    }

    if (!need_grant) {
        // Off / Restricted-inactive: preserve historical unconstrained behaviour.
        out.allowed = true;
        out.effective.max_expansion_passes = 0; // 0 = no pass clamp
        out.effective.max_depth = 0;            // 0 = use MAX_HYGIENE_DEPTH
        out.effective.allow_rest_hygiene = true;
        out.effective.allow_concurrent_fiber = true;
        // Issue #2243: Off / Restricted-inactive keeps historical unconstrained
        // behavior — force_hygienic OFF, no gensym-map-size ceiling, no
        // per-fiber violation budget. Multi-tenant enforcement comes from
        // the granted-policy path (MacroSelfEvoPolicy{} defaults are ON).
        out.effective.force_hygienic = false;
        out.effective.max_gensym_map_size = 0;
        out.effective.max_violations_per_fiber = 0;
        met.macro_self_evo_allowed_total.fetch_add(1, std::memory_order_relaxed);
        return out;
    }

    std::scoped_lock<std::mutex> lock(reg.mtx);
    const Effect held = reg.effects_for(tenant);
    const bool has_bit = has_effect(held, Effect::MacroSelfEvo);
    auto pol_it = reg.macro_self_evo_by_tenant.find(tenant);
    const bool has_policy = pol_it != reg.macro_self_evo_by_tenant.end();

    if (!has_bit && !wildcard_ok) {
        out.allowed = false;
        out.deny_reason = "MacroSelfEvo capability not granted";
        met.macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3304: stamp parallel capability-deny code so Agent tooling
        // can key on it via capability_deny_last_reason_string().
        note_capability_deny_last_reason(kCapabilityDenyReasonNotGranted);
        if (record) {
            reg.record_audit(Effect::MacroSelfEvo, held, tenant, call_prov, true,
                             probe ? "macro-self-evo-probe" : "macro-self-evo",
                             "macro-self-evo-not-granted");
        }
        return out;
    }

    // Issue #2386: epoch fence / hard fiber isolation / bound mid (parity grant()).
    if (!reg.provenance_ok(tenant, call_prov, Effect::MacroSelfEvo)) {
        out.allowed = false;
        out.deny_reason = "MacroSelfEvo provenance fence (epoch/fiber/mid)";
        met.macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
        met.capability_provenance_mismatch_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3304: stamp parallel capability-deny code (epoch / fiber / mid).
        note_capability_deny_last_reason(kCapabilityDenyReasonProvenanceFence);
        if (record) {
            reg.record_audit(Effect::MacroSelfEvo, held, tenant, call_prov, true,
                             probe ? "macro-self-evo-probe" : "macro-self-evo",
                             "macro-self-evo-provenance-fence");
        }
        return out;
    }

    MacroSelfEvoPolicy pol{};
    if (has_policy)
        pol = pol_it->second;
    else if (wildcard_ok) {
        // Wildcard → default policy (still bounded vs unconstrained Off mode).
        pol = MacroSelfEvoPolicy{};
    } else {
        out.allowed = false;
        out.deny_reason = "MacroSelfEvo policy missing";
        met.macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3304: stamp parallel capability-deny code (policy missing).
        note_capability_deny_last_reason(kCapabilityDenyReasonPolicyMissing);
        if (record) {
            reg.record_audit(Effect::MacroSelfEvo, held, tenant, call_prov, true,
                             probe ? "macro-self-evo-probe" : "macro-self-evo",
                             "macro-self-evo-policy-missing");
        }
        return out;
    }

    // Zero limits = explicit deny (AC: not granted or limits are zero).
    if (pol.max_depth == 0 || pol.max_expansion_passes == 0) {
        out.allowed = false;
        out.deny_reason = "MacroSelfEvo limits are zero";
        met.macro_self_evo_denied_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #3304: stamp parallel capability-deny code (limits zero).
        note_capability_deny_last_reason(kCapabilityDenyReasonLimitsZero);
        if (record) {
            reg.record_audit(Effect::MacroSelfEvo, held, tenant, call_prov, true,
                             probe ? "macro-self-evo-probe" : "macro-self-evo",
                             "macro-self-evo-limits-zero");
        }
        return out;
    }

    out.allowed = true;
    out.effective = pol;
    met.macro_self_evo_allowed_total.fetch_add(1, std::memory_order_relaxed);
    if (record) {
        reg.record_audit(Effect::MacroSelfEvo, held | Effect::MacroSelfEvo, tenant, call_prov,
                         false, probe ? "macro-self-evo-probe" : "macro-self-evo");
    }
    return out;
}

// Map security cap name → Effect bit.
//
// Issue #2387: tenant-admin + syscall join the matrix (epoch / fiber bind).
// Issue #2489: remaining high-risk sensitive caps promoted —
//   - self-evo / synthesize / strategy → MacroSelfEvo (AI self-modify)
//   - sys-open / sys-write → Syscall | Write (raw syscall + write)
//   - sys-read → Syscall | Read
//   - agent → TenantAdmin (cross-tenant agent spawn adjacency)
//   - capability → TenantAdmin (meta-privilege: cap:grant / cap:revoke)
//
// Issue #2532: write / policy-control caps join the matrix (epoch / fiber /
// retain-window via provenance_ok). SECURITY_EXEMPT read-only observability
// (effect_for_cap_name == None) remains string-list only:
//   compile, compile-stats, compile-dirty, compile-deopt, exception-control,
//   macro, query, sandbox
//   — comment token: SECURITY_EXEMPT: read-only observability
//
// Mapping table (write/control promoted):
//   workspace  → Mutate | TenantAdmin  (structural / policy write)
//   fiber      → TenantAdmin           (spawn / control plane)
//
// has_capability(needed) consults this map first; effect-mapped names hit
// g_capability_registry().effects_for(tenant) + provenance_ok (epoch fence /
// hard fiber / sliding retain window) so grant_capability / grant_effect_-
// capability / revoke_effect_capability are single-authority.
[[nodiscard]] inline Effect effect_for_cap_name(std::string_view name) noexcept {
    if (name == "mutate")
        return Effect::Mutate;
    if (name == "io" || name == "io-read")
        return Effect::Read;
    if (name == "io-write")
        return Effect::Write;
    if (name == "exec")
        return Effect::Exec;
    if (name == "ffi")
        return Effect::Ffi;
    if (name == "network")
        return Effect::Network;
    if (name == "render")
        return Effect::Render;
    if (name == "macro-self-evo" || name == "macro_self_evo" || name == "MacroSelfEvo")
        return Effect::MacroSelfEvo;
    if (name == "tenant-admin")
        return Effect::TenantAdmin;
    if (name == "syscall")
        return Effect::Syscall;
    // Issue #2489: high-risk residual promoted (see block comment above).
    if (name == "self-evo" || name == "synthesize" || name == "strategy")
        return Effect::MacroSelfEvo;
    if (name == "sys-open" || name == "sys-write")
        return Effect::Syscall | Effect::Write;
    if (name == "sys-read")
        return Effect::Syscall | Effect::Read;
    if (name == "agent")
        return Effect::TenantAdmin;
    if (name == "capability")
        return Effect::TenantAdmin;
    // Issue #2532: write / control plane (not pure query).
    if (name == "workspace")
        return Effect::Mutate | Effect::TenantAdmin;
    if (name == "fiber")
        return Effect::TenantAdmin;
    if (name == "*")
        return Effect::Read | Effect::Write | Effect::Exec | Effect::Mutate | Effect::Network |
               Effect::Ffi | Effect::Render | Effect::MacroSelfEvo | Effect::TenantAdmin |
               Effect::Syscall;
    // SECURITY_EXEMPT: read-only observability (compile/query/sandbox/macro/…).
    return Effect::None;
}

// Issue #3141: kCapWildcard write-fence gate for string-path grant_capability.
// Under production mode (Restricted/Strict), a tenant holding kCapWildcard
// (which gives full Effect mask via `effect_for_cap_name("*")`) cannot
// write privilege-bearing cap names ("self-evo"/"synthesize"/"strategy"/
// "tenant-admin"/"capability"/"agent"/"workspace"/"fiber") without explicit
// TenantAdmin grant. Closes privilege escalation via wildcard → full mask →
// check passes → grant succeeds.
//
// Caller MUST hold registry `mtx`. AC3 Soft/Off zero-cost (one relaxed
// load + early-out before any scan).
//
// Return: true = allow; false = deny (counter bumped + SE emitted).
inline bool try_grant_capability_string_path_privileged_locked(
    TenantId caller, std::string_view /*cap_name*/, std::uint16_t eff_bits,
    const std::uint64_t* deny_mid = nullptr) noexcept {
    using namespace ::aura::core::capability;

    // AC3: Soft / sandbox=off zero-cost (no scan).
    const auto mode = g_capability_registry().sandbox_mode.load(std::memory_order_acquire);
    if (mode == EffectSandboxMode::Off)
        return true;

    // Only fence on privilege-bearing names (TenantAdmin / MacroSelfEvo).
    constexpr std::uint16_t kPrivilegeMask = static_cast<std::uint16_t>(Effect::TenantAdmin) |
                                             static_cast<std::uint16_t>(Effect::MacroSelfEvo);
    if ((eff_bits & kPrivilegeMask) == 0)
        return true;

    auto& reg = g_capability_registry();

    // AC2: caller has explicit TenantAdmin (not wildcard-only) → allow.
    // If caller is NOT a wildcard-only holder, the regular effects_for_locked
    // check applies: explicit TenantAdmin (via any non-wildcard string grant)
    // passes; no explicit TenantAdmin fails the standard check.
    if (!reg.holds_wildcard_only_locked(caller)) {
        // Issue #4440: no session mid on the string fence; retain / epoch-0 /
        // hard fiber still apply. caller_mid 0 does not fail a fresh admin.
        const Effect held = reg.effects_effective_for_locked(caller, /*caller_mid=*/0);
        return (static_cast<std::uint16_t>(held) &
                static_cast<std::uint16_t>(Effect::TenantAdmin)) != 0;
    }

    // AC1: wildcard-only holder attempting privilege-bearing grant → deny.
    g_capability_effect_metrics().capability_wildcard_write_fence_deny_total.fetch_add(
        1, std::memory_order_relaxed);

    // Dual-write to SecurityEvent ring + WAL for forensic join (mid + fiber + epoch).
    // Issue #3837 / #3801: TypedMid-then-epoch SSOT via aura_isolation_deny_se_mid
    // (same resolver family as IsolationDeny / production_deny_se_mid). Never
    // synthesize mid=1 when epoch=0 — Soft Soft-gen / mid=1 observe stays on
    // Soft arms only (#2493). Weak hook → epoch when audit TU not linked.
    using ::aura::core::current_mutation_epoch;
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    const auto epoch = current_mutation_epoch();
    const auto mid =
        deny_mid != nullptr
            ? *deny_mid
            : ((aura_isolation_deny_se_mid != nullptr) ? aura_isolation_deny_se_mid() : epoch);
    const auto fid = static_cast<std::int64_t>(effect_fiber_id_or(0));
    emit_security_event_durable(SecurityEventKind::EffectDeny, caller, mid, epoch, eff_bits,
                                "grant_capability",
                                "wildcard-write-fence-needs-explicit-tenant-admin",
                                /*denied=*/true, fid);
    return false;
}

// Issue #3141: counter accessor for query surface.
[[nodiscard]] inline std::uint64_t capability_wildcard_write_fence_deny_total_v_read() noexcept {
    return g_capability_effect_metrics().capability_wildcard_write_fence_deny_total.load(
        std::memory_order_relaxed);
}

} // namespace aura::core::capability

#endif // AURA_CORE_CAPABILITY_MODEL_HH
