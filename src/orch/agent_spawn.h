#include "core/scale_constants.hh"
// agent_spawn.h — Issue #1588 / #1879 / #1880: unified agent spawn.
//
// STATUS: Advanced / Experimental (Issue #1945, 2026-07 through 2026-10).
// See docs/agent-orchestration-status.md for MVP scope + status.
// Single-agent MVP (spawn + join + send/recv + AgentHandle/AgentSpec +
// OrchModuleStats) is production-safe.
//
// Issue #1966: multi-agent public surface removed from orch/:
//   - AgentRegistry / global_agent_registry → evaluator-local name table
//     (orch:spawn-agent / orch:agent-join bookkeeping only)
//   - conduct_parallel → use serve::parallel_orch::parallel_intend
// Linter: scripts/coverage/modules/orch_mvp_scope.py --strict (reintroduction guard).
// Header API under aura::orch; pairs with serve/parallel_orch and multi_fiber_mailbox.
// Issue #1879: spawn body exit + join force StableNodeRef provenance refresh.
// Issue #1880: ResourceQuota preflight (arena/mailbox/fibers) + try_acquire
// body wrapper (typed ResourceQuotaExceeded, no panic).
// Issue #2008: opt-in agent keepalive / heartbeat (mailbox-native; default off).
// Issue #2009: AgentHandle is move-only RAII for arena reservations
// (destructor + explicit release_agent_memory_reservation are idempotent).
#ifndef AURA_ORCH_AGENT_SPAWN_H
#define AURA_ORCH_AGENT_SPAWN_H
#include "core/runtime_config.hh"
#include "core/parse_number.hh" // #4936 exception-free parse
#include "core/resource_quota.hh"
#include "core/sandbox.hh"               // Issue #3434/#3494: is_sandbox_active() + MT spawn gate
#include "orch/security_schedule_gate.h" // Issue #3777: schedule-gate-at-spawn preflight
#include "serve/fiber.h"
#include "serve/multi_fiber_mailbox.h"
#include "serve/parallel_orch.h"
#include "serve/scheduler.h"
// Issue #2852: forward declare AgentScope (full definition lives in
// agent_scope.h which includes this header — circular include avoided by
// declaring here). apply_workflow body is defined in agent_scope.h right
// after AgentScope is fully defined so it can call scope.watch_all.
namespace aura::orch {
class AgentScope;
} // namespace aura::orch
// Issue #2884: agent_send_safe takes an optional opaque Evaluator* (as
// void*) for the auto handoff_ref path. DO NOT import or forward-declare
// aura.compiler.evaluator / aura::compiler::Evaluator from this header —
// it is included from evaluator_ctor.cpp's global module fragment:
//   * import → GCC "module already imported" during ddi/dyndep scan
//   * forward-decl in aura::compiler → ambiguous Evaluator vs module export
// Method calls go through aura_orch_agent_send_handoff (extern "C" hook;
// strong def in evaluator_fiber_mutation.cpp, weak no-op in fiber_bridge.cpp).
#include <atomic>
#include <optional>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include "core/ownership.hh" // Issue #4936: NoCopy
// Evaluator hooks (strong defs in evaluator_fiber_mutation.cpp; weak no-ops
// in fiber_bridge.cpp for serve-only link units).
extern "C" void aura_evaluator_post_resume_refresh();
extern "C" void aura_evaluator_on_fiber_join(void* joined_fiber);
// Issue #1880 / #2118: MutationBoundary around agent body (0=ok, 1=reject).
// register_soft_boundary: when 1 (default), fiber path soft-registers
// per-fiber mutation depth for steal/GC visibility without full Guard.
extern "C" int aura_orch_agent_body_try_acquire();
extern "C" int aura_orch_agent_body_try_acquire_ex(int register_soft_boundary);
extern "C" void aura_orch_agent_body_release_guard();
// Issue #2884: make_stamped_ref + handoff_ref for agent_send_safe.
// Returns 1 on success (*out_token = exported id), 0 on handoff fail /
// missing evaluator / null args. Never throws.
extern "C" int aura_orch_agent_send_handoff(void* evaluator, std::uint64_t node_id,
                                            std::uint64_t* out_token) noexcept;
namespace aura::orch {
inline constexpr int kOrchModulePhase = 4; // #1881 orch health observability
inline constexpr int kOrchModuleIssue = 1881;
// Issue #2153: configurable secondary drain after non-Ok join cancel.
inline constexpr int kJoinDrainTimeoutIssue = 2153;
// Issue #2397: reclaimed vs body-still-running after residual hard-reclaim.
inline constexpr int kJoinDrainReclaimStillRunningIssue = 2397;
// Issue #2158: per-Evaluator agent apply mutex (replace process-static orch_eval_mu).
inline constexpr int kAgentApplyPerEvalMutexIssue = 2158;
// Issue #3216: three session-local identity planes + observation-only
// HandoffToken. Planes are name-table (per-Evaluator bookkeeping),
// scope-handle (AgentScope::handles_ supervision), and directory
// (directory_snapshot / orch:agent-directory read-only projection).
// HandoffToken / join_via_handoff is NOT a fourth plane — it is a
// read-only observer that closes the lifecycle gap without moving
// ownership. Production hashes expose identity-plane +
// handoff-token-present; Soft skips intern (zero extra).
inline constexpr int kIdentityPlaneHandoffBoundaryIssue = 3216;
// Issue #3273: make the cross-Evaluator handoff observation-only contract
// explicit in types + Aura hashes. join_via_handoff / orch:join-via-token
// never take ownership, never release the source reservation, never detach
// the source mailbox, and never move the name into the importer table —
// there is no path that releases source-side state from the importer. The
// typed result carries observation_only / reservation_held_by_source and
// the Aura hash exposes observation-only / ownership=source /
// reservation-held-by-source under production. No process-global registry
// (Session-local Scope + per-Evaluator name table remain SSOT); cross-Eval
// stays an explicit token pass.
inline constexpr int kHandoffObservationOnlyIssue = 3273;
// Issue #4004: HandoffToken carries Scheduler source-live flag so
// join_via_handoff / import-proxy watch do not deref Fiber* after
// ~Scheduler. Token stays in the stash (re-observe). No new query key.
inline constexpr int kHandoffSourceLiveIssue = 4004;
// Issue #3220: production auto-wait Timeout still holds reservation /
// name-table until ~AgentHandle. directory / scope-resolve mark
// lifecycle=reclaimed-pending so Agents do not reuse the name.
inline constexpr int kReclaimedPendingLifecycleIssue = 3220;
// Issue #3334: production long-lived C++ host typed abandon after
// Reclaimed auto-wait Timeout. Soft / Off stay zero-cost.
inline constexpr int kReclaimedAbandonIssue = 3334;
// Issue #3529: production Reclaimed + body-alive quota recycle after
// AURA_RECLAIMED_QUOTA_TIMEOUT_MS (default 60s). Soft / Off stay zero-cost.
inline constexpr int kReclaimedQuotaForceReleaseIssue = 3529;
inline constexpr std::uint64_t kReclaimedQuotaTimeoutMsDefault = 60000;
// Issue #3564: #3529 recycle on Aura name-table / Scope find+put (not
// only ~AgentHandle / ensure_reclaimed_cleanup). Long-lived Evaluator
// slots never dtor until drain; find/put is the non-dtor path. Soft /
// Off stay zero-cost. Reuses reclaimed_quota_force_released_total.
inline constexpr int kReclaimedNameTableQuotaRecycleIssue = 3564;
// Issue #3644: second recycle on the resolution planes — after the #3564
// quota-only arm, a stuck Reclaimed slot still holds its mailbox + name
// until Evaluator drain. Done body → full Done-path cleanup; live body →
// abandon shape once quota is gone. Soft / Off / not stuck: no-op.
inline constexpr int kReclaimedSlotSecondRecycleIssue = 3644;
// Issue #3805: abandon / force-recycle live-body shape clears pending
// flags + name while the fiber may still run (#2661). Name-table must
// retire the map key (erase + fresh insert) — never move-assign over the
// live fiber — and directory / scope-resolve must not present the
// abandoned ghost as a live send/join target once the name has moved on.
inline constexpr int kAbandonedLiveNameReuseIssue = 3805;
// Issue #3841: quota-only recycle must not clear must_wait_reclaimed as
// "cleaned". ensure / batch callers used to clear must_wait on
// maybe_force_release_reclaimed_quota success → auto-wait exited Done
// while deferred / mailbox / live body remained; abandon_reclaimed went
// Invalid. Keep must_wait; set quota_recycled_pending for host/stats.
// Soft / Off: helper stays production-gated (unchanged).
inline constexpr int kQuotaRecycleMustWaitSsotIssue = 3841;
// Issue #3999: wait_reclaimed Cancelled (#3953 cooperative poll) is not
// Done. ensure keeps must_wait; abandon is not Cleaned. Reservation /
// mailbox stay until Ok or Timeout abandon. Soft !must_wait stays no-op.
inline constexpr int kCancelledReclaimedMustWaitIssue = 3999;
// Issue #3842: AgentScope::sweep_reclaimed_pending drains Scope-owned
// Reclaimed-pending handles (reservation/mailbox/name plane) without
// requiring the host to remember ensure_reclaimed_cleanup per handle.
// Spawn via Scope already registers into handles_ (no process-global
// AgentRegistry). Soft: no new force path. Aura orch:* auto-wait unchanged.
inline constexpr int kScopeSweepReclaimedPendingIssue = 3842;
// Issue #3336: production C++ send preference — agent_send_safe (or
// explicit `// orch-raw-send-ok`) for non-test TUs. Raw agent_send
// remains for zero-cost non-held_ref / already-stamped.
inline constexpr int kAgentSendSafePreferenceIssue = 3336;
// Issue #3565: production recv of held_ref with handoff_completed==false
// (post-steal stamp clear) is not a successful payload delivery. Soft
// still delivers (#3111 AC3). Reuses handoff_reject_total /
// held_ref_stale_after_steal_total. No new query key.
inline constexpr int kRecvHeldRefAfterStealIssue = 3565;
// Issue #4001: C++ agent_recv_result / agent_recv_safe returns a typed
// RecvResult under production Guard-live (recv-under-boundary) and
// production stale held_ref (handoff-required). Raw agent_recv stays
// payload-or-empty (nullopt) for existing callers. Soft empty quiet.
// No new query key.
inline constexpr int kRecvTypedStatusIssue = 4001;
// Issue #4137: steal×held_ref face of the recv preference family. Post-
// steal stale held_ref is typed "handoff-required" on agent_recv_result /
// agent_recv_safe; the raw payload-or-empty wrapper's nullopt coincides
// with last_recv_stale_handoff == true (documented dual-track, no new
// counter — reuses held_ref_post_steal_check_total /
// held_ref_stale_after_steal_total).
inline constexpr int kRecvStealHandoffIssue = 4137;
// Issue #4026: agent_recv on import_proxy is typed-deny (Soft+prod).
// Cross-Evaluator proxy shares mailbox with source — recv would dual-
// consume. send/ask/reply stay allowed (liaison). No new query key.
inline constexpr int kRecvProxyDeniedIssue = 4026;
// Issue #4139: cross-Evaluator observe-only token join is NOT
// reclaim-complete — an Ok result while the exported snapshot carries
// source_must_wait_reclaimed leaves the source Evaluator owing the real
// lifecycle close (ensure_reclaimed_cleanup / Scope sweep / join; mailbox
// + quota + name all still held by the source). Observability only: the
// handoff_join_via_token_source_pending_total counter bumps, ownership
// never moves (no ownership-transfer saga, no process-global registry).
inline constexpr int kJoinTokenSourcePendingIssue = 4139;
// Issue #3566: mailbox BP note/decay isolation — named-scope hook must
// not poison the process bucket or block quiet-tenant decay. Soft empty
// / "-" stay process bucket. No new query key.
inline constexpr int kMailboxBpScopeNoteDecayIssue = 3566;
// Issue #2155: quota-reject spawn path — no name-table put, no arena leak.
inline constexpr int kSpawnQuotaNoLeakIssue = 2155;
// Issue #2159: fiber-native keepalive helper (replace detached std::thread).
inline constexpr int kFiberNativeKeepaliveIssue = 2159;
// Default secondary drain window after request_cancel (#2082 preserved).
inline constexpr std::uint64_t kDefaultJoinDrainMs = 2000;
// Issue #2227: hard-reclaim orphan deadline ceiling. The
// orch join path computes the per-call hard_ms as
// min(drain_ms * 8, kJoinDrainResidualHardMsDefault) so the
// cooperative cancel has 8x the drain window before the
// Scheduler reaps the fiber. 30s is the upper bound — long
// enough to absorb a GC pause or short I/O stall without
// reaping prematurely, short enough that production cancel
// storms converge within a minute.
inline constexpr std::uint64_t kJoinDrainResidualHardMsDefault = 30000;
// Issue #3595: production reclaimed-cleanup retry budget for the join
// surface — the same #2227 shape as the reaper hard deadline: the
// caller's drain window scaled 8x, capped at
// kJoinDrainResidualHardMsDefault. Issue #4659: drain_ms=0 (cancel-only
// join) gets the max(drain_ms, 1) floor — an 8ms bounded window instead
// of a zero deadline, so the join_agents shared residual pass (#3631)
// still polls at its 200us cadence and cleans a Reclaimed body that
// exits just after the old zero-budget instant break. drain>0 keeps
// drain*8 (#3595); the 30s cap is unchanged (#2227). No new env /
// query key.
[[nodiscard]] inline constexpr std::uint64_t
reclaimed_retry_budget_ms(std::uint64_t drain_ms) noexcept {
    return std::min(std::max(drain_ms, std::uint64_t{1}) * 8, kJoinDrainResidualHardMsDefault);
}
// Issue #2228 / #2535: mailbox-backpressure admit threshold default.
// spawn_agent_with_mailbox soft-rejects new agents (with attach_mailbox)
// when the process-wide mailbox_bp_recent_total is >= this threshold.
// Issue #2535: production default is a mild gate (32) so producer BP storms
// cannot unbounded-spawn consumers without env opt-in. Opt-out:
//   AURA_ORCH_BP_ADMIT_THRESHOLD=0  — disable gate (legacy / diagnostic,
//   zero cost: no decay work, no BP reject). N>0 enables/overrides.
// Invalid env falls back to kMailboxBpAdmitThresholdDefault.
inline constexpr std::uint64_t kMailboxBpAdmitThresholdDefault = 32;
// Issue #2398 / #2228 lineage sentinel for query:orch-module-stats.
inline constexpr int kMailboxBpAdmitIssue = 2228;
inline constexpr int kMailboxBpRecentWindowIssue = 2398;
// Issue #2535: production-default mild BP admit (threshold default non-zero).
inline constexpr int kMailboxBpAdmitDefaultOnIssue = 2535;
// Issue #2399: AgentScope concurrent access detection (metric + optional abort).
inline constexpr int kAgentScopeConcurrentMisuseIssue = 2399;
// Issue #2946: production default concurrent hard deny (structured fail).
inline constexpr int kAgentScopeConcurrentHardDenyIssue = 2946;
// Issue #2633: scope-local mailbox BP recent gauge. Cap on the bounded
// map of per-scope gauges. Named overflow counts
// spawn_bp_scope_overflow_total and does not write the process bucket
// (#3804). 256 covers typical multi-tenant
// hosts without per-scope allocation storms (each entry = ~24 bytes
// atomic + string copy on insert).
// Issue #2778: gauges are no longer immortal — erase_scope_bp_gauge /
// reset_scope_bp_map_for_test free entries; at-cap insert LRU-evicts
// the coldest last_event_us slot (still bumps overflow for dashboards).
// Issue #2780: decay zeros under the same map mutex as note's
// fetch_add / last_event_us (no snapshot-then-zero race); skips
// scopes whose last_event_us is still inside the quiet window.
inline constexpr std::size_t kMailboxBpScopeMapCap = 256;
inline constexpr int kMailboxBpScopeGaugeIssue = 2633;
inline constexpr int kMailboxBpScopeMapLifecycleIssue = 2778;
// Issue #3337: production AgentScope dtor erases its named BP gauge;
// at-cap production does not LRU-evict live tenants (overflow-only
// for new named scopes). Soft/Off LRU + process-bucket unchanged.
inline constexpr int kMailboxBpScopeOverflowTeardownIssue = 3337;
// Issue #3804: production overflow cohort must not share admit pressure
// across unrelated named scopes (fail-closed typed BpAdmit with distinct
// deny-detail). Soft/Off LRU path unchanged.
inline constexpr int kMailboxBpScopeOverflowCohortIssue = 3804;
inline constexpr int kMailboxBpScopeDecayRaceIssue = 2780;
// Issue #2887: AgentScope::watch_all on_backpressure degrade (Cancel /
// Throttle / optional RestartN) for BP-hot producers — complements
// admit soft-reject of new attach_mailbox spawns (#2228/#2535).
inline constexpr int kAgentBpDegradeIssue = 2887;
// Issue #3251: unified deny-class on Aura spawn/join/send fail hashes.
inline constexpr int kAgentDenyClassIssue = 3251;
// Issue #3777: production schedule-gate deny fails spawn before
// fiber/mailbox/name commit (same rollback face as quota/BP).
// Soft/Off keep body try_acquire path (zero-cost preflight skip).
inline constexpr int kScheduleGateAtSpawnIssue = 3777;
enum class AgentDenyClass : std::uint8_t {
    None = 0,
    Quota = 1,
    BpAdmit = 2,
    ScheduleGate = 3,
    TryAcquire = 4,
    Handoff = 5,
    Closed = 6,
    Other = 7,
};
[[nodiscard]] inline const char* agent_deny_class_name(AgentDenyClass c) noexcept {
    switch (c) {
        case AgentDenyClass::Quota:
            return "quota";
        case AgentDenyClass::BpAdmit:
            return "bp-admit";
        case AgentDenyClass::ScheduleGate:
            return "schedule-gate";
        case AgentDenyClass::TryAcquire:
            return "try-acquire";
        case AgentDenyClass::Handoff:
            return "handoff";
        case AgentDenyClass::Closed:
            return "closed";
        case AgentDenyClass::Other:
            return "other";
        default:
            return nullptr;
    }
}
// Issue #3250: RestartN fuel is AgentScope::spawn specs_ (copyable body).
// Bare spawn_agent_with_mailbox / empty body: skip (observable) rather
// than silent no-op; production degrades to Cancel.
inline constexpr int kRestartNSpecBoundaryIssue = 3250;
// Issue #2228 / #2535: env resolution for the BP admit threshold.
// Returns the configured threshold (0 = admit control off). Parses
// AURA_ORCH_BP_ADMIT_THRESHOLD as a uint64; missing/empty/invalid
// falls back to kMailboxBpAdmitThresholdDefault (32, #2535).
// Explicit env=0 remains the production opt-out.
inline std::uint64_t resolve_mailbox_bp_admit_threshold() noexcept {
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_ORCH_BP_ADMIT_THRESHOLD);
    if (!env || !*env)
        return kMailboxBpAdmitThresholdDefault;
    try {
        const auto v = static_cast<std::uint64_t>(std::stoull(env));
        return v;
    } catch (...) {
        return kMailboxBpAdmitThresholdDefault;
    }
}
// Issue #2948: SSOT BP threshold resolve for spawn admit + watch_all
// on_backpressure. One pure helper so multi-tenant hosts cannot drift
// between `:bp-admit-threshold` (spec) and `AgentFailurePolicy::bp_threshold`
// (watch) semantics.
//
// Intentional asymmetry (preserve #2591 vs #2887):
//   Spec path  (policy_zero_means_process_default=false):
//     nullopt  → process default (env / #2535 default 32)
//     0        → ALWAYS REJECT this spawn under attach_mailbox
//                (source="spec-admit-off"; always_reject=true)
//     N > 0    → local threshold N (source="spec-override")
//   Policy path (policy_zero_means_process_default=true):
//     nullopt or 0 → process default (source="process" / "off")
//     N > 0        → local threshold N (source="policy")
//   Process env=0 → threshold=0, always_reject=false, source="off"
//     (gate inactive — admit/degrade no-op; distinct from spec-0).
//
// scope_id only tags using_scope_gauge (load recent via
// load_mailbox_bp_recent). Threshold value does not depend on scope.
inline constexpr int kBpThresholdSsotIssue = 2948;
// Issue #3015: production AgentScope auto-inherits a scope-local
// bp_scope_id when the caller left it empty (no process-bucket
// cross-poison). Explicit "-" keeps the process bucket (opt-in).
inline constexpr int kBpScopeInheritIssue = 3015;
inline constexpr std::string_view kBpScopeProcessBucket = "-";
// Inline body — same as agent_scope.h:91-99. Both headers define the
// function inline (ODR allows identical inline definitions across TUs
// when they appear in headers). agent_spawn.h callers
// (resolve_bare_bp_scope_id below) need the body visible without
// pulling in agent_scope.h's 3884-line surface.
[[nodiscard]] inline bool production_scope_bp_inherit() noexcept {
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    if (sb != nullptr && sb[0] != '\0' && std::string_view(sb) == "off")
        return false;
    return aura::compiler::typed_audit::production_defaults_active();
}
// Issue #3179: production bare spawn must NOT default bp_scope_id to the
// process bucket — a BP storm in tenant A would otherwise soft-reject
// unrelated bare agents in tenant B via the same process-wide recent
// gauge. Scope path already auto-fills (#3015 inherit + #3147 handle
// persistence). Bare path was missing the parallel:
//   spawn_agent_with_mailbox only *persisted* the resolved spec.bp_scope_id,
//   it never invented a stable, session-local key when the caller left
//   it empty. The Aura orch:spawn-agent primitive defaulted to {} and
//   only mutated it on explicit :bp-scope-id kwarg.
//
// Fix is a thin resolver called from spawn_agent_with_mailbox (the
// Aura primitive also funnels through this surface, so a single wire
// point covers both). Soft / AURA_SANDBOX=off stays zero-cost (resolver
// returns {} → process bucket, AC2). Explicit :bp-scope-id wins (AC3).
// Scope path unchanged — #3015 inherit still authoritative, no
// double-prefix (AC4). Production prefers the spawn's resolved tenant
// first (Issue #3672 — the caller passes the spec.tenant_id / parent /
// TLS ladder result), then the TLS quota tenant id
// ("t:<tid>") so two concurrent tenants do not share a gauge (AC1 /
// AC5). Last-resort fallback uses a process-global monotonic counter
// ("bare:<seq>") so each new bare spawn gets a unique key when no
// tenant context is bound. No new global registry; keys are
// caller-scoped and die with the Spawn site.
[[nodiscard]] inline std::string resolve_bare_bp_scope_id(std::string_view explicit_id,
                                                          std::uint64_t spec_tenant = 0) noexcept {
    if (!explicit_id.empty())
        return std::string(explicit_id);
    if (!production_scope_bp_inherit())
        return {}; // Soft / sandbox=off (AC2)
    // Production: prefer the spawn's own resolved tenant (Issue #3672 —
    // the caller passes the spec.tenant_id → parent assigned → TLS ladder
    // result so bare orch:spawn-agent agents of one tenant share a gauge),
    // then the TLS quota tenant when bound. Matches orch admission
    // preflight (`current_quota_tenant()`) so the BP gauge and the
    // fiber-quota gauge see the same isolation key.
    const auto tid =
        spec_tenant != 0 ? spec_tenant : aura::core::resource_quota::current_quota_tenant();
    if (tid != 0) {
        // #3179 AC1 / AC5: distinct tenants under production get
        // distinct non-empty non-process keys — a BP storm in tenant A
        // does not soft-reject tenant B.
        return "t:" + std::to_string(tid);
    }
    // No tenant context bound: fall back to a process-global monotonic
    // "bare:<seq>" id. Each fresh spawn under this path gets a unique
    // key so within-Evaluator / cross-Evaluator bare agents without a
    // tenant still don't share a gauge. Per-Evaluator stickiness could
    // be revisited if Hosts want shared gauges across bare agents of
    // the same Evaluator (#3179 AC1: distinct tenants / sessions do
    // not share).
    static std::atomic<std::uint64_t> g_bare_bp_seq{0};
    const auto n = g_bare_bp_seq.fetch_add(1, std::memory_order_relaxed);
    return "bare:" + std::to_string(n);
}
struct BpThresholdDecision {
    std::uint64_t threshold = 0; // 0 + !always_reject = gate off for this decision
    bool always_reject = false;  // #2591 spec override=0
    bool using_process_default = false;
    bool using_scope_gauge = false;
    bool override_active = false;   // spawn counter routing (#2591/#2633)
    const char* source = "process"; // process | off | spec-override | spec-admit-off | policy
};
// Pure: same inputs → same decision (no atomics). Callers may bump
// optional resolve counters after the fact.
[[nodiscard]] inline BpThresholdDecision
resolve_bp_threshold(std::optional<std::uint64_t> override_threshold, std::string_view scope_id,
                     bool policy_zero_means_process_default) noexcept {
    BpThresholdDecision d;
    d.using_scope_gauge = !scope_id.empty();
    const auto process = resolve_mailbox_bp_admit_threshold();
    if (!override_threshold.has_value()) {
        d.threshold = process;
        d.using_process_default = true;
        d.source = (process == 0) ? "off" : "process";
        return d;
    }
    const auto v = *override_threshold;
    if (v == 0) {
        if (policy_zero_means_process_default) {
            // #2887: policy bp_threshold=0 → process admit default.
            d.threshold = process;
            d.using_process_default = true;
            d.source = (process == 0) ? "off" : "process";
            return d;
        }
        // #2591: spec bp_admit_threshold=0 → admit off for THIS spawn
        // (always reject under attach_mailbox). NOT the same as process
        // env=0 (gate off) or policy 0 (process default).
        d.threshold = 0;
        d.always_reject = true;
        d.override_active = true;
        d.source = "spec-admit-off";
        return d;
    }
    // N > 0: explicit local threshold.
    d.threshold = v;
    d.override_active = true;
    d.using_process_default = false;
    d.source = policy_zero_means_process_default ? "policy" : "spec-override";
    return d;
}
// Issue #2465 / #2398: quiet-period window for mailbox_bp_recent_total.
// Without decay, the "recent" counter is process-wide cumulative forever —
// once AURA_ORCH_BP_ADMIT_THRESHOLD > 0, a past storm permanently soft-rejects
// attach_mailbox spawns until process restart. #2398 makes it a real recent
// signal: if no new BP events for window_ms, the next admit preflight zeros
// the gauge (quiet-period reset). send_backpressure_total stays cumulative.
//
// Default = 30s (matches kJoinDrainResidualHardMsDefault / #2465).
// Env (either name; WINDOW preferred per #2398):
//   AURA_ORCH_BP_WINDOW_MS=N  — sliding quiet-period window
//   AURA_ORCH_BP_DECAY_MS=N   — alias kept for #2465 deployments
// N=0 disables decay (diagnostic-only; counter truly monotonic).
inline constexpr std::uint64_t kMailboxBpDecayMsDefault = 30000;
inline constexpr std::uint64_t kMailboxBpWindowMsDefault = kMailboxBpDecayMsDefault;
inline std::uint64_t resolve_mailbox_bp_decay_ms() noexcept {
    // Prefer #2398 WINDOW_MS; fall back to #2465 DECAY_MS; else default.
    const char* window = ::aura::config::raw(::aura::config::Key::AURA_ORCH_BP_WINDOW_MS);
    if (window && *window) {
        if (const auto v = aura::core::parse_leading_int<std::uint64_t>(window))
            return *v;
        // unparsable: fall through to DECAY_MS / default
    }
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_ORCH_BP_DECAY_MS);
    if (!env || !*env)
        return kMailboxBpWindowMsDefault;
    return aura::core::parse_leading_int<std::uint64_t>(env).value_or(kMailboxBpWindowMsDefault);
}
// Issue #2398: alias — window_ms is the public name for the quiet period.
inline std::uint64_t resolve_mailbox_bp_window_ms() noexcept {
    return resolve_mailbox_bp_decay_ms();
}
// Last time mailbox_bp_recent_total was quiet-period reset (orch_now_us).
// compare_exchange_strong ensures only one thread zeros per window.
// Helpers note_mailbox_bp_recent_event / maybe_decay_mailbox_bp_recent
// live after orch_now_us + g_orch_module_stats (below).
inline std::atomic<std::uint64_t> g_mailbox_bp_last_decay_us{0};
// Issue #2398: last BP event timestamp (orch_now_us). Quiet-period
// decay triggers when now - last_event > window_ms (no new BP).
inline std::atomic<std::uint64_t> g_mailbox_bp_last_event_us{0};
// Issue #2633: per-scope BP gauge. recent counter + last_event_us for
// per-bucket quiet-period decay. Heap-allocated only on first touch
// of a scope (sparse: most processes use <10 scopes).
struct ScopeBpGauge {
    std::atomic<std::uint64_t> recent{0};
    std::atomic<std::uint64_t> last_event_us{0};
    // Issue #3632: sender attribution sketch — 4-slot top-sender sketch
    // (fiber id + bp count), appended at struct END (#2906 — stale module
    // BMI reads at offset zero are unaffected). Bumped by the note path
    // under g_scope_bp_map_mtx; reset with the quiet window (#2398);
    // freed with the gauge (#3337 / reset_scope_bp_map_for_test).
    std::atomic<std::uint64_t> top_sender_fiber[4]{};
    std::atomic<std::uint64_t> top_sender_bp[4]{};
};
// Issue #2633 / #2778: bounded map of scope-local BP gauges. First
// touch inserts (idempotent), mutex-protected since insertions are
// rare but lookups can race with fiber push/fanout under load. Cap
// = kMailboxBpScopeMapCap (256). shared_ptr so erase/LRU/reset can
// drop map entries without UAF against concurrent lookup / decay
// snapshot holders (raw unique_ptr + immortal was the #2633 leak).
// Overflow at cap: LRU-evict coldest last_event_us + bump
// spawn_bp_scope_overflow_total (dashboards still see pressure).
inline std::mutex g_scope_bp_map_mtx{};
inline std::unordered_map<std::string, std::shared_ptr<ScopeBpGauge>> g_scope_bp_map{};
// CI red (test_orch_agent_batch / test_agent_name_table_isolation): the
// per-Evaluator AgentScope registry in agent_scope.h is process-global and
// body prims reach it from scheduler workers while the session thread drops
// or resets a scope. The container mutex lives here because agent_scope.h is
// the ScopeEnterGuard surface and must not grow a second lock scheme
// (#2777 / #2946 forbid std::mutex there).
inline std::mutex g_evaluator_agent_scopes_mtx{};
// Issue #3127 / #3804: overflow-only BP gauge for named scopes that
// hit kMailboxBpScopeMapCap under production. Note path still bumps
// this gauge + spawn_bp_scope_overflow_* for dashboards. Issue #3804:
// admit must NOT share this recent across unrelated overflow peers —
// load_mailbox_bp_recent returns 0 for missing named scopes; spawn
// fail-closes with deny-detail mailbox-bp-scope-overflow. Soft/Off
// never touches this gauge (zero extra cost). Decay in
// maybe_decay_mailbox_bp_recent (production-gated).
struct ScopeBpOverflowGauge {
    std::atomic<std::uint64_t> recent{0};
    std::atomic<std::uint64_t> last_event_us{0};
};
inline ScopeBpOverflowGauge g_scope_bp_overflow{};
// Short drain for keepalive helper fiber after body join (#2159).
inline constexpr std::uint64_t kDefaultKeepaliveHelperDrainMs = 500;
// Issue #2783: keepalive helper must exit when body is hard-reclaimed
// (#2227) so it does not park forever after JoinStatus::Reclaimed.
inline constexpr int kKeepaliveHelperReclaimIssue = 2783;
// Issue #2153: primary join timeout + secondary cancel-drain policy.
// primary_ms nullopt = wait forever; drain_ms=0 = cancel only (no wait).
// Issue #2970: optional auto-wait after JoinStatus::Reclaimed — nullopt =
// off (preserve current zero-cost behavior); 0 = wait forever; N>0 =
// deadline ms. When set and Fiber::join returns Reclaimed, join_agent /
// join_agents call wait_reclaimed_body once so hosts do not have to
// remember the second prim call (closes #2661 host footgun).
// Issue #3012: production + unset wait does **not** inject a deadline
// (Soft / explicit nullopt stay zero-cost). Instead join surfaces
// must_wait_reclaimed so hosts fail-closed; ~AgentHandle finishes
// cleanup if the host never waited.
struct JoinPolicy {
    std::optional<std::uint64_t> primary_ms{};
    std::uint64_t drain_ms = kDefaultJoinDrainMs;
    std::optional<std::uint64_t> wait_reclaimed_ms{};
    // Issue #4724: total wall-clock budget for the WHOLE join call
    // (primary wait + cancel/drain). The Aura orch:scope-join-all
    // surface sets it from :timeout-ms when the caller did not pass an
    // explicit :drain-ms, so :timeout-ms 3000 no longer returns after
    // 3000 + drain (5000 ms). nullopt = unset -> the historical
    // primary_ms + drain_ms contract, unchanged for C++ callers.
    std::optional<std::uint64_t> total_budget_ms{};
};
// Issue #4725: process-unique pairing key for the #4697 keyed pending-body
// root on the orch spawn path. The key only matches a root with its
// release (the pin itself is the evaluator closure watermark), so it must
// not collide with CLI-thread fiber ids (0x4000_0000 | seq) or with the
// small scheduler Fiber ids; this range is reserved for the pairing.
inline std::uint64_t next_orch_pending_body_token() noexcept {
    static std::atomic<std::uint64_t> seq{0x2000'0000'0000'0000ull};
    return seq.fetch_add(1, std::memory_order_relaxed);
}
// Issue #3012: documented mild deadline hosts should pass when the
// Reclaimed hash carries must-wait-reclaimed=1. Not auto-injected
// into C++ JoinPolicy (keeps Soft/nullopt zero-cost; #2661 body-stack
// stays). Issue #3051: Aura orch:agent-join / orch:scope-join-all apply
// this deadline once when must_wait_reclaimed && the caller did not
// pass :wait-reclaimed-ms.
inline constexpr std::uint64_t kProductionWaitReclaimedMsDefault = 50;
// Issue #3334: host-opt-in abandon after production Reclaimed Timeout.
// max_second_wait_ms nullopt → kProductionWaitReclaimedMsDefault (50).
// Soft / cleaned / abandoned-live: abandon_reclaimed is a no-op (Invalid).
// Issue #3841: production owed = must_wait OR (deferred && quota_recycled).
struct AbandonReclaimedOpts {
    std::optional<std::uint64_t> max_second_wait_ms{};
};
enum class AbandonReclaimedOutcome : std::uint8_t {
    Invalid = 0,   // Soft / Off / cleaned / abandoned-live — zero wait
    Cleaned = 1,   // body exited during second wait — Done-path cleanup
    Abandoned = 2, // Timeout — typed abandon (reservation+name+mailbox)
};
struct AbandonReclaimedResult {
    AbandonReclaimedOutcome outcome = AbandonReclaimedOutcome::Invalid;
    serve::JoinStatus wait_status = serve::JoinStatus::Invalid;
    std::uint64_t wait_us = 0;
    bool still_running = false;
    bool reservation_released = false;
    bool mailbox_detached = false;
    bool name_cleared = false;
    bool body_stack_untouched = true;
};
// Issue #3206: short drain after residual cancel / join-drain (existing
// join path recycles reservation/mailbox; #2661 no early free).
inline constexpr std::uint64_t kResidualJoinDrainMs = 50;
// Same probe mailbox / runtime ABI already use (strong def in
// typed_mutation_audit_hooks.cpp). Avoid importing evaluator from orch.
extern "C" int aura_production_defaults_active_probe() noexcept;
// Orch-local alias — do not import typed_audit into this header.
[[nodiscard]] inline bool production_defaults_active() noexcept {
    return aura_production_defaults_active_probe() != 0;
}
// Issue #3012: production Restricted/Strict (probe on, AURA_SANDBOX!=off)
// must surface must-wait-reclaimed after Reclaimed when wait_reclaimed_ms
// is unset. Soft / sandbox=off: false (zero extra join work).
[[nodiscard]] inline bool production_reclaimed_must_wait() noexcept {
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    if (sb && *sb && std::string_view(sb) == "off")
        return false;
    return aura_production_defaults_active_probe() != 0;
}
// Estimated per-agent arena footprint + mailbox high-water bytes (#1880).
inline constexpr std::uint64_t kOrchAgentArenaBytes = 4096;
inline constexpr std::uint64_t kOrchMailboxSlotBytes = 64;
[[nodiscard]] inline std::uint64_t estimate_agent_memory_bytes(std::size_t mailbox_high_water,
                                                               bool attach_mailbox) noexcept {
    std::uint64_t n = kOrchAgentArenaBytes;
    if (attach_mailbox)
        n += static_cast<std::uint64_t>(mailbox_high_water) * kOrchMailboxSlotBytes;
    return n;
}
// ── Process-wide orch module stats ─────────────────────
struct OrchModuleStats {
    std::atomic<std::uint64_t> agents_spawned{0};
    std::atomic<std::uint64_t> agents_joined{0};
    std::atomic<std::uint64_t> agents_send{0};
    std::atomic<std::uint64_t> agents_recv{0};
    std::atomic<std::uint64_t> spawn_failures{0};
    // Issue #3434: production Restricted+MT / Strict spawn denied because
    // no tenant resolved (spec.tenant_id / parent assigned / quota TLS all
    // 0). Additive — hosts branch on the "tenant-required" deny to fix
    // their spawn policy. Soft/Off / legacy single-tenant stay zero.
    std::atomic<std::uint64_t> spawn_tenant_required_total{0};
    std::atomic<std::uint64_t> parallel_batches{0};
    // Issue #1600
    std::atomic<std::uint64_t> spawn_quota_rejects{0};
    // Issue #2155: quota-reject accounting invariants (no leaked arena / put).
    // no_leak_ok: reject path left reserved_memory_bytes==0 (or defensive release).
    // leak_detect: should stay 0 in production (residual reserved on reject).
    // no_leak: last reject path verified clean (Agent gauge 0|1).
    std::atomic<std::uint64_t> spawn_quota_reject_no_leak_ok_total{0};
    std::atomic<std::uint64_t> spawn_quota_reject_leak_detect_total{0};
    std::atomic<std::uint32_t> spawn_quota_reject_no_leak{0};
    // Issue #1879: StableNodeRef + linear ownership on orch spawn/join/steal.
    std::atomic<std::uint64_t> stable_ref_auto_refresh_total{0};
    std::atomic<std::uint64_t> fiber_steal_provenance_enforced_total{0};
    std::atomic<std::uint64_t> linear_violation_prevented_total{0};
    // Issue #1880: ResourceQuota rejects + try_acquire body rejects.
    std::atomic<std::uint64_t> resource_quota_rejects_total{0};
    std::atomic<std::uint64_t> agent_body_try_acquire_rejects_total{0};
    std::atomic<std::uint64_t> agent_body_try_acquire_ok_total{0};
    // Issue #2118: soft mutation-boundary registration for agent fiber body
    // (steal/GC visibility without full Guard on small fiber stacks).
    std::atomic<std::uint64_t> orch_agent_boundary_entered_total{0};
    std::atomic<std::uint64_t> orch_agent_steal_skipped_boundary_total{0};
    std::atomic<std::uint64_t> orch_agent_boundary_skip_pure_total{0}; // AC2 pure path
    // Issue #1881: observability — hot-path counters (no dead bumps).
    std::atomic<std::uint64_t> agents_active{0}; // spawn - joined (approx live)
    std::atomic<std::uint64_t> send_backpressure_total{0};
    // Issue #2228: process-wide mailbox backpressure event counter
    // (mirrors send_backpressure_total but separated so the spawn
    // admission preflight can read it without conflating with the
    // cumulative send BP count). Bumped in the 2 strong-def push /
    // broadcast_fanout BP sites (line 449 / 966). Reset-for-test
    // helper (reset_orch_module_stats_for_test) clears both
    // mailbox_bp_recent_total and spawn_bp_admit_reject_total together.
    std::atomic<std::uint64_t> mailbox_bp_recent_total{0};
    // Issue #2228: spawn admission-reject counter — bumped every
    // time spawn_agent_with_mailbox soft-rejects a new agent
    // because the process-wide BP condition is at/above the
    // configured admit threshold. Reserved memory stays 0 (no
    // leak per #2155 / #2227 sibling contract).
    std::atomic<std::uint64_t> spawn_bp_admit_reject_total{0};
    // Issue #2591: per-spec override deny counter (separate from the
    // process-default spawn_bp_admit_reject_total above). Multi-tenant
    // hosts can distinguish "process default storm" (gauge too hot
    // against env threshold) from "local override storm" (gauge too
    // hot against per-spec threshold — usually a single noisy scope
    // or producer).
    std::atomic<std::uint64_t> spawn_bp_admit_reject_override_total{0};
    // Issue #2633: per-scope BP admit deny counter. Multi-tenant hosts
    // can distinguish "process default storm" (spawn_bp_admit_reject_total)
    // vs "local override storm" (spawn_bp_admit_reject_override_total,
    // #2591) vs "scope-local storm" (this counter, #2633). Each storm
    // type bumps its own counter — no double-counting.
    std::atomic<std::uint64_t> spawn_bp_admit_reject_scope_total{0};
    // Issue #2633 / #3804 / #4371: scope-map overflow counter. Bumped
    // when a new named bp_scope_id finds the map already at
    // kMailboxBpScopeMapCap (256). Production writes
    // g_scope_bp_overflow.recent plus this counter and
    // spawn_bp_scope_overflow_dropped_total. It does not write the process
    // bucket or mailbox_bp_recent_total. Admit fail-closes on
    // the #3804 overflow cohort (deny-detail mailbox-bp-scope-overflow).
    // Soft/Off LRU-evicts and inserts, bumps this counter, and leaves
    // the overflow gauge untouched.
    std::atomic<std::uint64_t> spawn_bp_scope_overflow_total{0};
    std::atomic<std::uint64_t> send_closed_total{0};
    // Issue #2848: language-path (orch:agent-send) auto handoff_ref for
    // StableNodeRef-bearing payloads. auto_handoff = successful export +
    // stamp of held_ref_token/handoff_completed before push; handoff_fail =
    // structured typed failure (never ambiguous Closed conflation with
    // mailbox-closed). Ordinary string/int/bool payloads never touch these
    // (zero-cost short-circuit). #2663 mailbox gate remains defense-in-depth
    // for raw C++ MultiFiberMailbox::push callers.
    std::atomic<std::uint64_t> agent_send_auto_handoff_total{0};
    std::atomic<std::uint64_t> agent_send_handoff_fail_total{0};
    // Issue #2884: agent_send_safe C++ helper observability. Total calls
    // (covers both auto-handoff path + zero-cost fall-through). Plus a
    // dedicated counter for the distinct PushStatus::HandoffRequired
    // return value so Agent dashboards can chart 'C++ caller asked us
    // to push, handoff_ref refused' separately from the underlying
    // handoff_reject (#2663 mailbox) counter.
    std::atomic<std::uint64_t> agent_send_safe_total{0};
    std::atomic<std::uint64_t> agent_send_safe_handoff_required_total{0};
    std::atomic<std::uint64_t> recv_empty_total{0};
    std::atomic<std::uint64_t> join_wait_us_total{0};
    std::atomic<std::uint64_t> join_ok_total{0};
    std::atomic<std::uint64_t> join_fail_total{0};
    // Issue #2153: secondary drain after cancel on non-Ok join.
    // residual = fiber still !is_done() after drain window (cancelled-leaked).
    std::atomic<std::uint64_t> join_drain_residual_total{0};
    // Issue #2227: hard-reclaim counter — bumped every time the
    // orch join path observes a residual fiber and registers it
    // for force-reclaim (Scheduler::note_orphan_fiber). The
    // actual force-reap is driven by Scheduler::reap_orphans_now
    // (driven by tests + scheduler tick). Reset-for-test helper
    // (reset_orch_module_stats_for_test) clears both this and
    // join_drain_residual_total together.
    std::atomic<std::uint64_t> join_drain_residual_reclaim_total{0};
    // Issue #2397: distinguish logical reclaim from body still
    // burning CPU/stack. still_running is a process gauge (+1 on
    // mark_reclaimed while !Done, −1 on body exit or Fiber dtor
    // abandon). body_retired counts reclaimed bodies that finally
    // returned (trampoline after set_state Done). Zero cost on Ok
    // join path (only mark_reclaimed / body-exit / dtor touch these).
    // Mirrored from Fiber statics via aura_orch_note_join_drain_* hooks.
    std::atomic<std::uint64_t> join_drain_residual_still_running{0};
    std::atomic<std::uint64_t> join_drain_residual_body_retired_total{0};
    std::atomic<std::uint64_t> join_drain_us_total{0};
    // Issue #2661: P0(orch/fiber) Reclaimed resource safety — joiner
    // cleanup path counter. Bumped every time the post-join cleanup
    // helper runs on a Reclaimed join (deferred global-table drop
    // only, never body-stack free). When non-zero, the
    // reservation / mailbox / name-table are held until the body
    // actually exits (Fiber dtor / note_body_exit_if_reclaimed).
    // Mirrors the #2498 orphan-roots metric so dashboards can
    // distinguish "still draining" from "deferred".
    std::atomic<std::uint64_t> join_reclaimed_deferred_cleanup_total{0};
    // Issue #2743: Aura orch:agent-join outcomes with status="reclaimed"
    // (language surface). Distinct from join_reclaimed_deferred_cleanup_total
    // which counts C++ complete_agent_join_cleanup Reclaimed path.
    std::atomic<std::uint64_t> agent_join_reclaimed_total{0};
    // Issue #2924: wait_reclaimed_body observability (additive).
    // total = all wait calls; timeout = residual still running after wait;
    // cleanup = Done-path cleanup completed after body exit.
    std::atomic<std::uint64_t> wait_reclaimed_total{0};
    std::atomic<std::uint64_t> wait_reclaimed_timeout_total{0};
    std::atomic<std::uint64_t> wait_reclaimed_cleanup_total{0};
    // Issue #2925: producer BP self-throttle (per-handle consecutive BP budget).
    // enter = budget crossed; clear = Ok push or quiet window healed throttle.
    std::atomic<std::uint64_t> agent_producer_throttle_enter_total{0};
    std::atomic<std::uint64_t> agent_producer_throttle_clear_total{0};
    // Issue #2636: residual reclaim observability — body-age tracking
    // (steady_clock ns at mark_reclaimed → body exit / Fiber dtor).
    // gauge on max/sum (CAS on max under contention); counter on samples.
    // force_safepoint_on_orphan_total tracks the env-opt-in path
    // explicitly (separate from #2533 unconditional residual_force_safepoint_total_
    // which tracks the underlying nudge regardless of opt-in state).
    // Mirrored from Fiber statics via aura_orch_note_residual_body_age_ms +
    // aura_orch_bump_force_safepoint_on_orphan_total weak hooks.
    std::atomic<std::uint64_t> join_drain_residual_body_age_ms_max{0};
    std::atomic<std::uint64_t> join_drain_residual_body_age_ms_sum{0};
    std::atomic<std::uint64_t> join_drain_residual_body_age_samples{0};
    std::atomic<std::uint64_t> force_safepoint_on_orphan_total{0};
    // Issue #2229: supervision policy metrics (parallel batch
    // FailurePolicy #2007 + RestartN extension). Bumped by
    // AgentScope::watch_all(AgentFailurePolicy) when on_stall ==
    // RestartN, plus the circuit-like consecutive-stall cap and
    // the exhausted-after-max-restarts signal.
    std::atomic<std::uint64_t> agent_restart_total{0};
    std::atomic<std::uint64_t> agent_restart_exhausted_total{0};
    // Issue #3250: RestartN attempted but no copyable specs_ body
    // (bare / name-table handle). Production only (Soft: zero extra).
    std::atomic<std::uint64_t> agent_restart_skipped_no_spec_total{0};
    std::atomic<std::uint64_t> agent_consecutive_stall_total{0};
    // Issue #3052: per-handle Timeout/Cancelled seen by join_all
    // on_join_fail (not Reclaimed-deferred). RestartN still bumps
    // agent_restart_total. Default ReportOnly → this counter only.
    std::atomic<std::uint64_t> agent_join_fail_total{0};
    // Issue #2887: BP-storm producer degrade under AgentScope::watch_all
    // (on_backpressure != ReportOnly + scope/process recent ≥ thr).
    // agent_bp_degrade_total: any applied non-ReportOnly action (Cancel /
    // Throttle / RestartN). agent_bp_cancel_total: request_cancel path.
    // agent_bp_throttle_total: cooperative helper_stop-only path.
    // Default policy is ReportOnly → these stay 0 (AC1).
    std::atomic<std::uint64_t> agent_bp_degrade_total{0};
    std::atomic<std::uint64_t> agent_bp_cancel_total{0};
    std::atomic<std::uint64_t> agent_bp_throttle_total{0};
    // Issue #2948: SSOT resolve_bp_threshold call counter (optional audit).
    // Bumped once per spawn-admit / watch degrade resolve. source tag is
    // not histogrammed (keep process-wide cheap).
    std::atomic<std::uint64_t> bp_threshold_resolve_total{0};
    // Issue #3015: AgentScope::spawn filled an empty bp_scope_id from the
    // scope's session-local key (production inherit). process_bucket_used
    // = attach_mailbox admit still routed to the process gauge under
    // production (direct spawn / explicit "-"). Soft does not bump
    // (zero extra atomic on the Soft empty path).
    std::atomic<std::uint64_t> spawn_bp_scope_inherited_total{0};
    std::atomic<std::uint64_t> spawn_bp_process_bucket_used_total{0};
    // Issue #2756: workflow-level FailurePolicy composition counters.
    // Bumped by compose_workflow_policy / note_workflow_residual_reclaim_
    // under_policy. Additive — #2007/#2229/#2539 surfaces unchanged.
    std::atomic<std::uint64_t> workflow_compose_total{0};
    std::atomic<std::uint64_t> workflow_retry_total{0};        // composed RetryN
    std::atomic<std::uint64_t> workflow_circuit_open_total{0}; // composed CircuitBreaker
    std::atomic<std::uint64_t> workflow_residual_reclaim_under_policy_total{0};
    // Issue #2843: Aura orch:compose-workflow prim invocations (additive).
    std::atomic<std::uint64_t> workflow_compose_aura_total{0};
    // Issue #2852: supervised-batch / workflow-apply counter (additive —
    // bumps once per apply_workflow call regardless of phase outcome).
    // Lets Agents observe supervise-batch adoption without changing the
    // underlying batch / residual metrics surfaces (#2539/#2756).
    std::atomic<std::uint64_t> workflow_apply_total{0}; // #2852
    // Issue #2974: multi-stage workflow run (ordered DAG stages over
    // parallel_intend + optional scope watch). Additive — compose / apply
    // counters above are unchanged for callers that never use run_workflow.
    std::atomic<std::uint64_t> workflow_run_total{0};        // #2974
    std::atomic<std::uint64_t> workflow_stage_fail_total{0}; // #2974
    std::atomic<std::uint32_t> workflow_failure_policy_wired{1};
    // Issue #2588: Aura language surface for AgentScope supervision
    // (orch:scope-spawn / orch:scope-watch / orch:scope-join-all /
    // orch:scope-cancel-all). Counters per public prim invocation;
    // scope_active is a process gauge (spawn_count - join_all_ok_count
    // - cancel_all_count, approx live scopes that still own handles).
    // scope_watch_restart_count mirrors the RestartN bump per
    // AgentScope::watch_all(policy) re-spawn path.
    std::atomic<std::uint64_t> scope_spawn_total{0};
    // Issue #2926: session-local scope-resolve (find by name; no global registry).
    std::atomic<std::uint64_t> scope_resolve_total{0};
    std::atomic<std::uint64_t> scope_resolve_miss_total{0};
    // Issue #2631: hierarchical AgentScope — orch:scope-child prim.
    // Bumped per successful parent.spawn_child() call. Tree cancel /
    // ~AgentScope semantics unchanged (#2537) — the child is owned
    // by the parent, parent.cancel_all propagates top-down.
    std::atomic<std::uint64_t> scope_child_total{0}; // #2631
    std::atomic<std::uint64_t> scope_watch_total{0};
    std::atomic<std::uint64_t> scope_watch_restart_count{0};
    std::atomic<std::uint64_t> scope_join_all_total{0};
    std::atomic<std::uint64_t> scope_cancel_all_total{0};
    std::atomic<std::uint64_t> scope_dropped_total{0};
    // Issue #2751: session-level Agent directory surface
    // (orch:agent-directory). Per-Evaluator / per-AgentScope snapshot;
    // NOT a process-global registry. agent_directory_total = prim
    // invocations; agent_directory_entries_total = sum of entry counts
    // returned (observability for dashboard fan-out).
    std::atomic<std::uint64_t> agent_directory_total{0};
    std::atomic<std::uint64_t> agent_directory_entries_total{0};
    // Issue #3125: cross-scope directory merge
    // (orch:cross-scope-directory). Per-call aggregate across an
    // explicit span<AgentScope* const> input (caller-supplied; not a
    // global walk). Mirrors the #2751 per-scope surface but joins
    // N sources into one snapshot. cross_scope_directory_total =
    // prim invocations; cross_scope_directory_entries_total = sum of
    // returned CrossScopeSnapshot::entries.size() across calls;
    // cross_scope_directory_sources_total = sum of input span size
    // across calls (so dashboards can chart fan-out independently of
    // per-call size). NOT a process-global registry — caller passes
    // the explicit scope list, same contract as #2751.
    std::atomic<std::uint64_t> cross_scope_directory_total{0};
    std::atomic<std::uint64_t> cross_scope_directory_entries_total{0};
    std::atomic<std::uint64_t> cross_scope_directory_sources_total{0};
    // Issue #2231: agent-ask request/response channel metrics.
    // Bumped by the C++ helper agent_ask(...) and the Aura
    // primitive (orch:agent-ask name payload [:timeout-ms n]).
    // agent_ask_total counts successful Ok returns; agent_ask_timeout_total
    // counts wait-window expirations. Both share the same
    // process-wide atomic surface as the send/recv counters above.
    std::atomic<std::uint64_t> agent_ask_total{0};
    std::atomic<std::uint64_t> agent_ask_timeout_total{0};
    // Issue #2401: agent-reply standard response path metrics.
    // agent_reply_total = successful pushes of reply::<corr>::body;
    // agent_reply_fail_total = unknown-corr / closed / backpressure.
    std::atomic<std::uint64_t> agent_reply_total{0};
    std::atomic<std::uint64_t> agent_reply_fail_total{0};
    // Issue #2538: typed correlation path (MailKind + correlation_id).
    // agent_ask_typed_match_total: Ok match via kind/corr fields (no text parse).
    // agent_reply_typed_total: reply pushes that stamped typed fields.
    std::atomic<std::uint64_t> agent_ask_typed_match_total{0};
    std::atomic<std::uint64_t> agent_reply_typed_total{0};
    // Issue #2008: keepalive / liveness.
    std::atomic<std::uint64_t> keepalive_emitted_total{0};
    std::atomic<std::uint64_t> stalled_agents_total{0};
    std::atomic<std::uint64_t> last_keepalive_us{0}; // process-wide most recent emit
    std::atomic<std::uint64_t> keepalive_cancels_total{0};
    std::atomic<std::uint64_t> keepalive_helpers_spawned{0};
    std::atomic<std::uint64_t> keepalive_helper_spawn_fail{0};
    // Issue #2159: helpers that completed join (Done) after body join/scope.
    std::atomic<std::uint64_t> keepalive_helpers_joined_total{0};
    // Issue #2783: helper self-exited because body Fiber::is_reclaimed()
    // (hard-reclaim residual of non-yielding body + keepalive).
    std::atomic<std::uint64_t> keepalive_helper_reclaim_exit_total{0};
    // Issue #2783: helper still !is_done() after join drain+cancel — registered
    // as Scheduler orphan so it cannot leak forever in owned_fibers_.
    std::atomic<std::uint64_t> keepalive_helper_orphan_total{0};
    // Issue #2158: per-Evaluator agent_apply_mu_ acquire accounting.
    // wait_us includes uncontended lock time (usually ~0) + contention wait.
    std::atomic<std::uint64_t> agent_apply_lock_acquisitions_total{0};
    std::atomic<std::uint64_t> agent_apply_lock_wait_us_total{0};
    // Issue #2163: parallel-intend :pure #t path (skip eval_mu for pure thunks).
    std::atomic<std::uint64_t> pure_parallel_batches_total{0};
    std::atomic<std::uint64_t> pure_parallel_tasks_total{0};
    // Task applied under pure but mutation observed → pure-contract-violated.
    std::atomic<std::uint64_t> pure_contract_violated_total{0};
    // pure=#t requested but this task forced the lock (boundary held / unsafe).
    std::atomic<std::uint64_t> pure_fallback_locked_total{0};
    // Issue #2662: process-wide host flag for pure-parallel force-lock on
    // violation. Issue #2838: under production_defaults_active() (and not
    // Soft / AURA_SANDBOX=off) the *effective* policy defaults to true even
    // when this atomic is false — see resolve_parallel_intend_force_lock_
    // on_violation(). Host-set true is always honored; env opt-out
    // AURA_PARALLEL_INTEND_FORCE_LOCK=0 restores Soft throughput under
    // production. Atomic default remains false so Soft/unit ergonomics
    // stay zero-cost unless production resolves the default on.
    // NOT a transactional isolation promise — best-effort hardening only.
    // Cross-check: tests/orch/test_parallel_intend_pure_contract AC6 +
    // scripts/coverage/modules/coverage.py /
    // parallel_intend_force_lock_prod_default.py.
    std::atomic<bool> parallel_intend_force_lock_on_violation{false};
    // Issue #2838: bumped once per parallel-intend pure batch where the
    // production default force-lock policy was injected (host flag was
    // false, env unset, production_defaults && !sandbox=off). Mirrors
    // agent_no_yield_default_applied_total (#2585).
    std::atomic<std::uint64_t> parallel_intend_force_lock_default_applied_total{0};
    // Issue #2399: AgentScope concurrent misuse detection (metric path).
    // Bumped when a second thread enters spawn/join_all/watch_all/cancel_all
    // (and read APIs after #2777) while another thread already holds the scope.
    // Default metric-only under Soft; production hard-deny under #2946.
    // AURA_AGENT_SCOPE_CONCURRENT_ABORT=1 hard-aborts; =0 forces metric-only.
    // Not a lock — ownership model stays single-owner serialize (no mutex).
    std::atomic<std::uint64_t> agent_scope_concurrent_misuse_total{0};
    // Issue #2976: MutexGuarded API enter (only when ScopeConcurrency::
    // MutexGuarded). SingleOwner never bumps this (zero-lock default).
    std::atomic<std::uint64_t> agent_scope_mutex_guarded_enter_total{0};
    // Issue #2946: production hard-deny face of concurrent enter (structured
    // fail — second enter does not mutate handles_). Subset of misuse_total.
    std::atomic<std::uint64_t> agent_scope_concurrent_hard_deny_total{0};
    // Issue #2777: concurrent enter specifically on directory_snapshot /
    // orch:agent-directory read path (subset of misuse_total). Agents can
    // alert on multi-tenant directory races without joining all sites.
    std::atomic<std::uint64_t> directory_snapshot_concurrent_total{0};
    // Issue #2781: hierarchy cancel_all walked a child via unlocked
    // propagation (parent already serializes). Counts child scopes that
    // received cancel without a per-child ScopeEnterGuard — so dashboards
    // can distinguish hierarchy churn from real concurrent misuse.
    std::atomic<std::uint64_t> agent_scope_hierarchy_cancel_total{0};
    // Issue #2782: Scheduler destroyed while AgentScope still live
    // (observer path) / ops after dangling. invalidated = observer
    // fired; dangling = subsequent fail-closed op saw null sched_.
    std::atomic<std::uint64_t> agent_scope_scheduler_invalidated_total{0};
    std::atomic<std::uint64_t> agent_scope_scheduler_dangling_total{0};
    // Issue #2540: cooperative yield contract (AgentSpec.max_no_yield_ms).
    // Bumped when agent_poll forces Fiber::yield after the no-yield window.
    // Zero cost when max_no_yield_ms==0 (no coop state, poll is no-op).
    std::atomic<std::uint64_t> agent_forced_yield_total{0};
    // Issue #2585: production default coop window applied when
    // AgentSpec.max_no_yield_ms==0 and !dev_off (default 50ms).
    // Opt-out via env AURA_AGENT_MAX_NO_YIELD_MS=0 keeps zero-cost.
    // Bumped once per spawn that injects the default (advisory).
    std::atomic<std::uint64_t> agent_no_yield_default_applied_total{0};
    // Issue #2543: orch self-throttle when aot-hot-update-health_bp < budget.
    // Advisory only (never hard-fails mutate). Bumped on agent body enter /
    // parallel-intend when throttle fires. last_force_reason mirrors
    // force_reason_code (0=ok … 6=deferred-reemit).
    std::atomic<std::uint64_t> orch_hot_update_health_throttle_total{0};
    std::atomic<std::int64_t> orch_hot_update_health_last_force_reason{0};
    // Issue #3127: overflow-only bucket dropped event counter
    // (production-gated). Bumped when a named scope hits
    // kMailboxBpScopeMapCap and is redirected to g_scope_bp_overflow
    // under production_defaults_active. Soft/Off keeps the existing
    // LRU-evict + insert behavior (this counter stays 0). Additive at
    // struct end (per #2906; never insert mid-struct).
    std::atomic<std::uint64_t> spawn_bp_scope_overflow_dropped_total{0};
    // Issue #3148: cross-Evaluator lifecycle close via HandoffToken
    // (join_via_handoff C++ helper + orch:join-via-token Aura prim).
    // handoff_join_via_token_total = all join_via_handoff calls (Ok /
    // Timeout / Invalid). handoff_join_via_token_timeout_total = the
    // subset that hit the timeout deadline while the body was still
    // running (mirrors wait_reclaimed_timeout_total semantics —
    // importer observation only, no source-side release). Invalid
    // calls (Soft/Off / unused handoff: token mailbox==null or
    // fiber==null) bump total only, not timeout. Additive at struct
    // end per #2906 / AC6.
    std::atomic<std::uint64_t> handoff_join_via_token_total{0};
    std::atomic<std::uint64_t> handoff_join_via_token_timeout_total{0};
    // Issue #3220: production auto-wait Timeout while the handle is
    // still live (must_wait_reclaimed, no second wait). Additive at
    // struct end (#2906). Soft never bumps (auto-wait gated).
    std::atomic<std::uint64_t> host_forget_reclaimed_risk_total{0};
    // Issue #3206: production + explicit residual preference action
    // (CancelOnResidual / JoinDrainOnResidual). Soft / Report stay 0.
    // Appended at struct end (#2906).
    std::atomic<std::uint64_t> workflow_residual_cancel_total{0};
    std::atomic<std::uint64_t> workflow_residual_join_drain_total{0};
    // Issue #3208: production default on_join_fail Cancel path (unset
    // policy only). Soft / explicit ReportOnly stay 0. Additive at
    // struct end (#2906); agent_join_fail_total still counts the
    // Timeout/Cancelled observation.
    std::atomic<std::uint64_t> agent_join_fail_action_cancel_total{0};
    // Issue #3297: ~AgentHandle called while the Reclaimed body is
    // still non-yielding (`reclaimed_deferred_cleanup && fiber &&
    // !fiber->is_done()`). The dtor unconditionally calls
    // release_reservation_if_any() even though the body may still run,
    // so `agent_arena_usage_bytes` is briefly under-accounted relative
    // to live body until the body exits. Not a permanent leak (#3012
    // accepts "anti-permanent-leak" priority); only observable. Soft
    // / body-already-exit / explicit `wait_reclaimed_ms` paths stay
    // zero. Appended at struct end (#2906 discipline).
    std::atomic<std::uint64_t> reclaimed_dtor_under_account_total{0};
    // Issue #3334: production host typed abandon after Reclaimed auto-wait
    // Timeout (bounded second wait, then detach mailbox attach + release
    // reservation + clear name; never free body-stack while !is_done).
    // Distinct from reclaimed_dtor_under_account_total (dtor last-resort).
    // Soft / Off / !must_wait_reclaimed: never bumped. Appended at struct
    // end (#2906).
    std::atomic<std::uint64_t> reclaimed_abandon_total{0};
    // Issue #3336: raw agent_send saw unstamped held_ref (unsafe
    // preference vs agent_send_safe). Quiet path (no held_ref /
    // already-stamped) does not store. Appended at struct END (#2906).
    std::atomic<std::uint64_t> agent_send_raw_held_ref_total{0};
    // Issue #3337: production AgentScope / session teardown erased a
    // named BP gauge (map pressure drops after tenant churn). Soft /
    // empty / "-" never bump. Appended at struct END (#2906).
    std::atomic<std::uint64_t> scope_bp_gauge_teardown_erase_total{0};
    // Issue #3529 / #3564: production force-released a still-held
    // Reclaimed reservation after reclaim-stuck ≥ timeout (dtor /
    // ensure / AgentNameTable::find+put / AgentScope::find). Soft /
    // Off / age < timeout: never bumped. Issue #3644: the second-
    // recycle done-body arm (full Done-path cleanup on a stuck done
    // body — it releases the reservation) bumps it too. Appended at
    // struct END (#2906). Reuses query:orch-module-stats.
    std::atomic<std::uint64_t> reclaimed_quota_force_released_total{0};
    // Issue #4022: RestartN re-spawn hit spawn-admit deny (quota /
    // mailbox-BP / schedule-gate / tenant-required). Does NOT bump
    // agent_restart_total and does NOT burn max_restarts. Soft/Off
    // get the real count (correctness). Appended at struct END (#2906).
    std::atomic<std::uint64_t> agent_restart_spawn_denied_total{0};
    // Issue #4026: agent_recv hit import_proxy (cross-Evaluator dual-
    // consumer reject). Soft/Off bump too (ownership typed reject).
    // Appended at struct END (#2906). Reuses query:orch-module-stats.
    std::atomic<std::uint64_t> recv_proxy_denied_total{0};
    // Issue #4139: observe-only token join returned while the exported
    // snapshot carried source_must_wait_reclaimed — the importer-visible
    // result (Ok included) is NOT reclaim-complete; the source Evaluator
    // still owes ensure_reclaimed_cleanup / Scope sweep / join (mailbox +
    // quota + name stay held by the source). Bumps only when the pending
    // flag is set — Soft/Off and the common pending=false path stay
    // zero-cost (no atomic op). Appended at struct END (#2906). Reuses
    // query:orch-module-stats.
    std::atomic<std::uint64_t> handoff_join_via_token_source_pending_total{0};
};
// Issue #2636: env opt-in flag for force-safepoint on mark_reclaimed.
// Default ON preserves the existing #2533 unconditional force-safepoint
// behavior (production baseline). Set AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN=0
// for Soft / Off metric-only mode (no force-safepoint call — only observe).
// Cached on first call; production-side resolver lives in
// evaluator_fiber_mutation.cpp (aura_force_safepoint_on_orphan_enabled_default
// weak hook). This orch-side accessor is the strong-def reader that the
// weak hook falls back to when the orch module is linked into serve-only
// binaries without the evaluator.
[[nodiscard]] inline bool resolve_force_safepoint_on_orphan_enabled() noexcept {
    static const bool cached = []() {
        const char* e =
            ::aura::config::raw(::aura::config::Key::AURA_FORCE_FIBER_SAFEPOINT_ON_ORPHAN);
        if (!e || *e == '\0')
            return true; // default = production (preserve #2533 behavior)
        const std::string s(e);
        return !(s == "0" || s == "off" || s == "false" || s == "Off" || s == "OFF");
    }();
    return cached;
}
// Issue #2636: bump body-age stats — max via CAS, sum/samples always.
// age_ms is the elapsed milliseconds from mark_reclaimed → body exit
// Issue #2636: g_orch_module_stats (moved up so inline functions below can
// reference it; the inline-variable C++17 definition is deduped across TUs
// by the linker).
inline OrchModuleStats g_orch_module_stats{};
// Issue #3245: long-lived C++ hosts that keep AgentHandle after
// production auto-wait Timeout MUST call ensure_reclaimed_cleanup
// (or wait_reclaimed_body) before name reuse / second supervision.
// Issue #3842: Scope-owned handles can instead call
// AgentScope::sweep_reclaimed_pending (SSOT still ensure_reclaimed_cleanup).
// Moving a still-pending handle (vector / hand-off) re-bumps the
// existing host_forget_reclaimed_risk_total so hosts that only saw
// the join-time bump still get a hold-path signal. Soft: must_wait
// is false → one bool check, no extra atomic.
inline constexpr int kEnsureReclaimedCleanupAdoptionIssue = 3245;
// Issue #3272: close the production host-forget residual after the 50ms
// auto-wait Timeout. ensure_reclaimed_cleanup stays the SSOT second-wait
// (no second cleanup path); hosts that keep AgentHandle in long-lived
// vectors / hand it across components MUST call it (or wait_reclaimed_body)
// once the body exits so reservation + mailbox reclaim — dtor is the last
// resort, never a process-global registry. Aura join / scope-join-all hashes
// surface cleanup-pending / cleanup-pending-count on the risk path only
// (additive; Soft / explicit wait stay zero-cost).
inline constexpr int kHostForgetWindowCloseIssue = 3272;
inline void note_reclaimed_pending_hold(bool pending) noexcept {
    if (!pending)
        return;
    g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(1, std::memory_order_relaxed);
}
// or Fiber dtor abandon. Idempotent on zero (caller checks start_ns!=0).
inline void note_residual_body_age_ms(std::uint64_t age_ms) noexcept {
    auto& os = g_orch_module_stats;
    auto cur = os.join_drain_residual_body_age_ms_max.load(std::memory_order_relaxed);
    while (age_ms > cur) {
        if (os.join_drain_residual_body_age_ms_max.compare_exchange_weak(
                cur, age_ms, std::memory_order_acq_rel, std::memory_order_relaxed))
            break;
    }
    os.join_drain_residual_body_age_ms_sum.fetch_add(age_ms, std::memory_order_relaxed);
    os.join_drain_residual_body_age_samples.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2636: bump env-opt-in force-safepoint counter (called by
// aura_orch_bump_force_safepoint_on_orphan_total weak hook from fiber.cpp).
inline void bump_force_safepoint_on_orphan_total() noexcept {
    g_orch_module_stats.force_safepoint_on_orphan_total.fetch_add(1, std::memory_order_relaxed);
}
// Issue #2008: conventional mailbox keepalive payload prefix.
// Payload form: "keepalive:<steady_us>" with MailPriority::High.
inline constexpr std::string_view kKeepalivePrefix = "keepalive:";
[[nodiscard]] inline bool is_keepalive_payload(std::string_view payload) noexcept {
    return payload.size() >= kKeepalivePrefix.size() &&
           payload.compare(0, kKeepalivePrefix.size(), kKeepalivePrefix) == 0;
}
[[nodiscard]] inline bool is_keepalive_message(const serve::mf_mailbox::MailMessage& msg) noexcept {
    return is_keepalive_payload(msg.payload);
}
// Shared liveness state between body fiber, keepalive helper, and supervisor.
struct AgentLiveness {
    std::atomic<bool> body_done{false};
    std::atomic<bool> helper_stop{false}; // stop keepalive without marking body done
    std::atomic<std::uint64_t> last_keepalive_us{0};
    // Issue #3954: body-owned progress clock (orch:agent-touch / note_agent_progress
    // / body-entry seed). Helper emit must not stamp this — hung bodies stay
    // distinguishable from a live helper.
    std::atomic<std::uint64_t> body_progress_us{0};
    std::atomic<std::uint64_t> emitted{0};
    std::uint32_t interval_ms = 0;
};
// Issue #2540: per-agent cooperative yield budget (long-running body contract).
// Shared body ↔ poll sites. null / max_no_yield_ms==0 ⇒ zero cost.
struct AgentCoopYield {
    std::uint32_t max_no_yield_ms = 0; // 0 = off
    std::atomic<std::uint64_t> last_coop_us{0};
};
inline constexpr int kAgentMaxNoYieldIssue = 2540;
[[nodiscard]] inline std::uint64_t orch_now_us() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}
// Fiber-id → coop state for agent_poll() without an AgentHandle (body loops).
// Registered for the body lifetime only when max_no_yield_ms > 0.
// agent_poll implementations live after AgentHandle + g_orch_module_stats.
inline std::mutex g_agent_coop_mu;
inline std::unordered_map<std::uint64_t, std::shared_ptr<AgentCoopYield>> g_agent_coop_by_fiber;
inline void register_agent_coop(std::uint64_t fiber_id,
                                std::shared_ptr<AgentCoopYield> coop) noexcept {
    if (!coop || fiber_id == 0 || coop->max_no_yield_ms == 0)
        return;
    std::scoped_lock<std::mutex> lock(g_agent_coop_mu);
    g_agent_coop_by_fiber[fiber_id] = std::move(coop);
}
inline void unregister_agent_coop(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return;
    std::scoped_lock<std::mutex> lock(g_agent_coop_mu);
    g_agent_coop_by_fiber.erase(fiber_id);
}
[[nodiscard]] inline std::shared_ptr<AgentCoopYield>
lookup_agent_coop(std::uint64_t fiber_id) noexcept {
    if (fiber_id == 0)
        return nullptr;
    std::scoped_lock<std::mutex> lock(g_agent_coop_mu);
    auto it = g_agent_coop_by_fiber.find(fiber_id);
    if (it == g_agent_coop_by_fiber.end())
        return nullptr;
    return it->second;
}
// Cooperative sleep for keepalive cadence (steal-friendly yield loop).
// Issue #2159: when running on a fiber, yield in coarser wall-clock slices
// (check clock every N yields) to avoid multi-worker yield-spin thrash that
// races with mailbox notify + body join. Host-thread callers still sleep.
inline void fiber_sleep_ms(std::uint32_t ms) noexcept {
    if (!serve::g_current_fiber) {
        if (ms == 0)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return;
    }
    if (ms == 0) {
        serve::Fiber::yield(serve::YieldReason::Explicit);
        return;
    }
    // Fiber identity is invariant across migration; a cached TLS address is not.
    serve::Fiber* const migration_fiber = serve::g_current_fiber;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    // Coarser cadence: ~1 yield per ~100µs wall budget is enough for cancel
    // responsiveness without saturating the scheduler.
    constexpr int kYieldsPerClockCheck = 8;
    while (std::chrono::steady_clock::now() < deadline) {
        if (migration_fiber->is_cancel_requested())
            return;
        for (int i = 0; i < kYieldsPerClockCheck; ++i) {
            if (migration_fiber->is_cancel_requested())
                return;
            serve::Fiber::yield(serve::YieldReason::Explicit);
        }
    }
}
// Issue #2228 / #2398: record one process-wide mailbox BP event for the
// admit "recent" gauge + last-event clock. Called from push/fanout BP
// sites (via aura_orch_note_mailbox_backpressure strong def) and from
// orch agent_send / emit_keepalive when those paths already counted BP.
// Issue #2633: optional scope_id routes the bump to a per-scope gauge
// (bounded map, cap kMailboxBpScopeMapCap). empty scope_id = process
// bucket (legacy / backward-compat with #2591).
// Issue #2778: at-cap insert LRU-evicts the coldest last_event_us entry
// (keeps isolation for the new scope) and bumps
// spawn_bp_scope_overflow_total so dashboards still see pressure.
// Hosts can also call erase_scope_bp_gauge on tenant teardown.
inline void note_mailbox_bp_recent_event(std::string_view scope_id = {},
                                         std::uint64_t from_fiber = 0) noexcept {
    // Issue #4327: "-" is the explicit process-bucket opt-in (#3015).
    // The admit preflight rewrites it to empty before load_mailbox_bp_recent,
    // so note must land on the same process counter — a "-" storm used to
    // park pressure on a named "-" gauge while mailbox_bp_recent_total
    // stayed quiet and the next "-" spawn was admitted. Same bucket on
    // admit, note, and load; named as:/t:/bare: gauges stay isolated.
    if (scope_id == kBpScopeProcessBucket)
        scope_id = {};
    const auto now_us = orch_now_us();
    if (scope_id.empty()) {
        g_orch_module_stats.mailbox_bp_recent_total.fetch_add(1, std::memory_order_relaxed);
        g_mailbox_bp_last_event_us.store(now_us, std::memory_order_release);
        return;
    }
    // Issue #2780: fetch_add + last_event_us under the map mutex so
    // concurrent maybe_decay cannot snapshot-then-zero past a live
    // increment (silent BP event loss → under-admit).
    {
        std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
        auto it = g_scope_bp_map.find(std::string{scope_id});
        ScopeBpGauge* gauge = nullptr;
        if (it == g_scope_bp_map.end()) {
            if (g_scope_bp_map.size() >= kMailboxBpScopeMapCap) {
                // Issue #3337 / #3804: production does not LRU-evict a live
                // tenant to make room. New named scopes bump the overflow
                // observability gauge + counters (no per-scope insert).
                // Admit fail-closes with distinct deny-detail (#3804) —
                // peers do not share overflow.recent for BpAdmit.
                // Live gauges stay. Soft/Off keeps LRU-evict + insert
                // (overflow gauge never touched — zero extra cost).
                if (production_defaults_active()) {
                    g_scope_bp_overflow.recent.fetch_add(1, std::memory_order_relaxed);
                    g_scope_bp_overflow.last_event_us.store(now_us, std::memory_order_release);
                    g_orch_module_stats.spawn_bp_scope_overflow_total.fetch_add(
                        1, std::memory_order_relaxed);
                    g_orch_module_stats.spawn_bp_scope_overflow_dropped_total.fetch_add(
                        1, std::memory_order_relaxed);
                    return;
                }
                // Issue #2778: LRU-evict coldest last_event_us (quiet /
                // never-touched scopes first). Prefer free path over
                // permanent process-bucket fallback so multi-tenant
                // isolation does not die after 256 distinct ids.
                auto coldest = g_scope_bp_map.begin();
                auto coldest_us =
                    coldest->second ? coldest->second->last_event_us.load(std::memory_order_relaxed)
                                    : std::uint64_t{0};
                for (auto jt = g_scope_bp_map.begin(); jt != g_scope_bp_map.end(); ++jt) {
                    const auto us = jt->second
                                        ? jt->second->last_event_us.load(std::memory_order_relaxed)
                                        : std::uint64_t{0};
                    if (us < coldest_us) {
                        coldest = jt;
                        coldest_us = us;
                    }
                }
                g_scope_bp_map.erase(coldest);
                g_orch_module_stats.spawn_bp_scope_overflow_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            auto g = std::make_shared<ScopeBpGauge>();
            gauge = g.get();
            g_scope_bp_map.emplace(std::string{scope_id}, std::move(g));
        } else {
            gauge = it->second.get();
        }
        if (!gauge)
            return;
        // last_event_us before recent so a concurrent decay that races
        // the lock still sees "active" if it re-checks last_event under
        // the same mutex (#2780 skip-active path).
        gauge->last_event_us.store(now_us, std::memory_order_release);
        gauge->recent.fetch_add(1, std::memory_order_relaxed);
        // Issue #3632: sender attribution sketch — bump the matching
        // from_fiber slot, claim a zero slot, else replace the min-bp
        // slot. Under g_scope_bp_map_mtx (serialized vs the decay reset);
        // observability readers race acceptably (relaxed atomics).
        // from_fiber == 0 (unknown sender) skips — no bogus zero-key.
        // Process bucket / Soft path (empty scope_id) never reaches here
        // (#3632 AC3: sketch cost only on the scoped case).
        if (from_fiber != 0) {
            std::size_t min_i = 0;
            std::uint64_t min_v = ~std::uint64_t{0};
            bool bumped = false;
            for (std::size_t i = 0; i < 4; ++i) {
                const auto f = gauge->top_sender_fiber[i].load(std::memory_order_relaxed);
                if (f == from_fiber) {
                    gauge->top_sender_bp[i].fetch_add(1, std::memory_order_relaxed);
                    bumped = true;
                    break;
                }
                if (f == 0) {
                    gauge->top_sender_fiber[i].store(from_fiber, std::memory_order_relaxed);
                    gauge->top_sender_bp[i].store(1, std::memory_order_relaxed);
                    bumped = true;
                    break;
                }
                const auto b = gauge->top_sender_bp[i].load(std::memory_order_relaxed);
                if (b < min_v) {
                    min_v = b;
                    min_i = i;
                }
            }
            if (!bumped) {
                gauge->top_sender_fiber[min_i].store(from_fiber, std::memory_order_relaxed);
                gauge->top_sender_bp[min_i].store(1, std::memory_order_relaxed);
            }
        }
    }
    // Issue #3566: named notes must NOT advance the process last-event
    // clock — a storm in A used to block quiet-period decay of B.
}
// Issue #2633 / #2778: lookup helper for scope-local gauge. Returns a
// shared_ptr (null if not yet inserted / empty scope_id). shared_ptr
// keeps the gauge alive across concurrent erase/LRU/reset so the
// caller can safely read atomics after the map lock is released.
// Empty scope_id → nullptr (caller should fall back to process bucket).
inline std::shared_ptr<ScopeBpGauge> lookup_scope_bp_gauge(std::string_view scope_id) noexcept {
    if (scope_id.empty())
        return nullptr;
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    auto it = g_scope_bp_map.find(std::string{scope_id});
    if (it == g_scope_bp_map.end())
        return nullptr;
    return it->second;
}
// Issue #2948: load the BP recent gauge a spawn/watch decision should
// compare against for `scope_id`. empty → process bucket; named scope
// → scope gauge (0 if no events yet). Single relaxed load (or one map
// lookup); no hist walk. Same source for admit + degrade (AC4).
[[nodiscard]] inline std::uint64_t load_mailbox_bp_recent(std::string_view scope_id) noexcept {
    // Issue #4327: "-" is the process bucket on load too (admit rewrites,
    // note normalizes; load must agree for watch/degrade readers).
    if (scope_id == kBpScopeProcessBucket)
        scope_id = {};
    if (scope_id.empty()) {
        return g_orch_module_stats.mailbox_bp_recent_total.load(std::memory_order_relaxed);
    }
    if (auto gauge = lookup_scope_bp_gauge(scope_id))
        return gauge->recent.load(std::memory_order_relaxed);
    // Issue #3804: named scope missing from the map must NOT inherit
    // shared g_scope_bp_overflow.recent (cross-scope admit crosstalk
    // after #3127/#3337). Return 0; production admit fail-closes via
    // named_scope_bp_on_overflow_cohort with distinct deny-detail.
    // Soft/Off: also 0 (LRU path inserts before load in steady state).
    // Process-bucket recent is never touched by named-scope paths.
    return 0;
}
// Issue #3804: production named scope that cannot insert at
// kMailboxBpScopeMapCap (not in map, map full). Soft/Off / empty /
// process-bucket sentinel → false (zero extra cost under Soft).
[[nodiscard]] inline bool named_scope_bp_on_overflow_cohort(std::string_view scope_id) noexcept {
    if (scope_id.empty() || scope_id == kBpScopeProcessBucket)
        return false;
    if (!production_defaults_active())
        return false;
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    if (g_scope_bp_map.find(std::string{scope_id}) != g_scope_bp_map.end())
        return false;
    return g_scope_bp_map.size() >= kMailboxBpScopeMapCap;
}
// Issue #2778: explicit free of one scope gauge (tenant / session
// teardown). Returns true if an entry was erased. Concurrent
// lookup/decay holders keep the gauge alive via shared_ptr until
// they drop their refs.
inline bool erase_scope_bp_gauge(std::string_view scope_id) noexcept {
    if (scope_id.empty())
        return false;
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    return g_scope_bp_map.erase(std::string{scope_id}) > 0;
}
// Issue #3337: production Scope / session teardown. Erases the named
// gauge when id is non-empty and not the process-bucket sentinel.
// Idempotent. Soft / Off / empty / "-": no lock, no atomic.
inline bool maybe_erase_scope_bp_gauge_on_teardown(std::string_view scope_id) noexcept {
    if (scope_id.empty() || scope_id == kBpScopeProcessBucket)
        return false;
    if (!production_defaults_active())
        return false;
    const bool erased = erase_scope_bp_gauge(scope_id);
    if (erased)
        g_orch_module_stats.scope_bp_gauge_teardown_erase_total.fetch_add(
            1, std::memory_order_relaxed);
    return erased;
}
// Issue #3931: unique per-agent "bare:<seq>" gauges (tenant-0 naked
// production spawn) must not fill the 256-cap map. Named as:N / t:N /
// explicit :bp-scope-id stay until Scope teardown. Idempotent. Soft
// never inserts unique bare keys (resolver returns {}).
inline void maybe_erase_bare_bp_gauge(std::string_view scope_id) noexcept {
    if (scope_id.size() < 5 || scope_id.compare(0, 5, "bare:") != 0)
        return;
    (void)maybe_erase_scope_bp_gauge_on_teardown(scope_id);
}
// Issue #3943: production spawn-agent gauges for tenant / explicit /
// Scope-named keys ("t:<tid>", ":bp-scope-id", "as:N") previously never
// tore down — after 256 distinct keys note_mailbox_bp_recent_event hit
// kMailboxBpScopeMapCap and dropped events (#3804 overflow, no insert).
// Refcount per key under the gauge map's own mutex: +1 per spawn that
// resolves the id, -1 at ~AgentHandle; the gauge erases when the last
// reference drops (shared-tenant agents keep the gauge alive for each
// other). Unique "bare:<seq>" keys keep the #3931 join/dtor erase and
// never increment here — release no-ops on absent ref entries. Soft:
// the resolver returned {} so both helpers no-op on the empty id.
inline std::unordered_map<std::string, std::uint64_t> g_scope_bp_refs{};
inline void note_scope_bp_gauge_ref(const std::string& scope_id) noexcept {
    if (scope_id.empty() || scope_id.compare(0, 5, "bare:") == 0)
        return;
    std::scoped_lock lock(g_scope_bp_map_mtx);
    ++g_scope_bp_refs[scope_id];
}
// Issue #3942: post-attach held_ref revalidation. A steal that lands
// before the body's first instruction skips the on_steal_complete walk
// (the fiber's mailbox back-pointer is null at steal time — set only in
// this body's attach, on the fiber's own thread). Running the same walk
// here — post-attach, pre-consumption, still on the fiber's own thread —
// forces any pre-steal stamp back through the handoff gate (#3565):
// identical consumer contract to the #3111 AC1 walk, without any
// cross-thread mailbox_ write. Production face only; zero cost when the
// queue holds no held_ref messages.
inline void
maybe_revalidate_held_ref_after_attach(serve::mf_mailbox::MultiFiberMailbox& mb) noexcept {
    if (!aura::compiler::typed_audit::production_defaults_active())
        return;
    auto* f = serve::g_current_fiber;
    if (!f)
        return;
    // Issue #3967: only clear stamps when a steal landed since the last
    // walk. No-steal send-before-attach must keep handoff_completed.
    const auto seq = f->steal_seq();
    if (seq <= f->last_held_ref_revalidate_seq())
        return;
    aura::serve::mf_mailbox::revalidate_held_ref_after_steal();
    mb.for_each_pending_held_ref_for_fiber(f, [](auto& m) {
        if (m.handoff_completed) {
            m.handoff_completed = false;
            aura::serve::mf_mailbox::bump_held_ref_stale_after_steal();
        }
    });
    f->set_last_held_ref_revalidate_seq(seq);
}
inline void maybe_release_scope_bp_gauge_ref(const std::string& scope_id) noexcept {
    if (scope_id.empty())
        return;
    bool erase_now = false;
    {
        std::scoped_lock lock(g_scope_bp_map_mtx);
        auto it = g_scope_bp_refs.find(scope_id);
        if (it == g_scope_bp_refs.end())
            return;
        if (--it->second != 0)
            return;
        g_scope_bp_refs.erase(it);
        erase_now = g_scope_bp_map.find(scope_id) != g_scope_bp_map.end();
    }
    // Erase OUTSIDE the map mutex: erase_scope_bp_gauge takes
    // g_scope_bp_map_mtx itself — nesting it here would self-deadlock the
    // dtor path (observed as isolated signal=14 timeouts across
    // spawn-path batch members in the first #3941 run).
    if (erase_now && erase_scope_bp_gauge(scope_id))
        g_orch_module_stats.scope_bp_gauge_teardown_erase_total.fetch_add(
            1, std::memory_order_relaxed);
}
// Issue #2778: process-wide clear of the scope BP map (tests + session
// boundary). Returns the number of gauges dropped. Wired from
// reset_all_agent_scopes_for_test so scope lifecycle reset also frees
// the #2633 residual leak.
inline std::size_t reset_scope_bp_map_for_test() noexcept {
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    const auto n = g_scope_bp_map.size();
    g_scope_bp_map.clear();
    g_scope_bp_refs.clear(); // Issue #3943: drop refcounts with the gauges
    return n;
}
// Issue #2778: test / observability — current map occupancy under lock.
inline std::size_t scope_bp_map_size_for_test() noexcept {
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    return g_scope_bp_map.size();
}
// Issue #3632: bounded bp-hot-sender snapshot for the observability
// face — top scopes by recent, each with its 4-slot sender sketch.
// Under g_scope_bp_map_mtx (consistent with note/decay). Bounded: at
// most max_scopes rows; no process-global registry added.
struct ScopeBpHotSenderRow {
    std::string scope_id;
    std::uint64_t recent = 0;
    std::uint64_t top_sender_fiber[4]{};
    std::uint64_t top_sender_bp[4]{};
};
inline std::vector<ScopeBpHotSenderRow>
snapshot_bp_hot_senders(std::size_t max_scopes = 4) noexcept {
    std::vector<ScopeBpHotSenderRow> rows;
    {
        std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
        rows.reserve(g_scope_bp_map.size());
        for (const auto& [id, g] : g_scope_bp_map) {
            if (!g)
                continue;
            ScopeBpHotSenderRow r;
            r.scope_id = id;
            r.recent = g->recent.load(std::memory_order_relaxed);
            for (std::size_t i = 0; i < 4; ++i) {
                r.top_sender_fiber[i] = g->top_sender_fiber[i].load(std::memory_order_relaxed);
                r.top_sender_bp[i] = g->top_sender_bp[i].load(std::memory_order_relaxed);
            }
            rows.push_back(std::move(r));
        }
    }
    // Hot first — insertion sort on a ≤256-row vector, capped after.
    for (std::size_t i = 1; i < rows.size(); ++i) {
        auto cur = rows[i];
        std::size_t j = i;
        while (j > 0 && rows[j - 1].recent < cur.recent) {
            rows[j] = rows[j - 1];
            --j;
        }
        rows[j] = cur;
    }
    if (rows.size() > max_scopes)
        rows.resize(max_scopes);
    return rows;
}
// Issue #2398: quiet-period decay of mailbox_bp_recent_total.
// Zero-cost when window_ms==0. Admit preflight calls this only when
// threshold>0 (zero cost when admit control is off). One CAS winner zeros.
// Issue #2633 / #3566: also decays every per-scope gauge in g_scope_bp_map.
// Named gauges use their own last_event_us (A storming does not freeze B).
// Process bucket still keys off g_mailbox_bp_last_event_us.
// Issue #2778: map holds shared_ptr so erase/LRU cannot UAF gauges.
// Issue #2780: per-scope zero runs UNDER g_scope_bp_map_mtx (same lock
// as note_mailbox_bp_recent_event's fetch_add / last_event_us). No
// snapshot-then-zero race that silently dropped concurrent BP events.
// Additionally, skip gauges whose last_event_us is still inside the
// quiet window — preserves stormy peers when a concurrent note lands
// after the global CAS but before this lock (and true independent
// quiet-scope self-heal vs still-active peers). Process-bucket
// store(0) still has the #2465 one-off race (acceptable).
inline void maybe_decay_mailbox_bp_recent() noexcept {
    const auto window_ms = resolve_mailbox_bp_window_ms();
    if (window_ms == 0)
        return;
    const auto now_us = orch_now_us();
    const auto last_bp = g_mailbox_bp_last_event_us.load(std::memory_order_acquire);
    const auto window_us = window_ms * 1000ULL;
    // Issue #3566: do NOT early-return when the process clock is hot.
    // Named gauges decay from their own last_event_us (A storming must
    // not freeze B's quiet-period zero). Process bucket still zeros
    // only when the process clock is quiet.
    const bool process_quiet = last_bp == 0 || now_us - last_bp > window_us;
    auto last_decay = g_mailbox_bp_last_decay_us.load(std::memory_order_acquire);
    if (!g_mailbox_bp_last_decay_us.compare_exchange_strong(last_decay, now_us,
                                                            std::memory_order_acq_rel)) {
        return; // another thread won the CAS this tick
    }
    // Process bucket: store(0) may race a concurrent empty-scope note
    // (#2465 — one-off admit-when-should-deny preferred over permanent
    // denial). Scope path below is race-free under the map mutex.
    if (process_quiet && last_bp != 0)
        g_orch_module_stats.mailbox_bp_recent_total.store(0, std::memory_order_release);
    std::scoped_lock<std::mutex> lock(g_scope_bp_map_mtx);
    for (const auto& [_, g] : g_scope_bp_map) {
        if (!g)
            continue;
        const auto last = g->last_event_us.load(std::memory_order_acquire);
        // Issue #2780: skip active scopes (last_event still inside the
        // quiet window). Serializes with note under the same lock so a
        // concurrent fetch_add cannot be wiped by store(0).
        if (last != 0 && now_us - last <= window_us)
            continue;
        g->recent.store(0, std::memory_order_release);
        // Issue #3632: attribution sketch resets with the gauge quiet
        // window (same decay contract — no cross-storm residue).
        for (auto& s : g->top_sender_fiber)
            s.store(0, std::memory_order_relaxed);
        for (auto& b : g->top_sender_bp)
            b.store(0, std::memory_order_relaxed);
    }
    // Issue #3127: also decay the overflow gauge (production-gated).
    // Soft/Off never bumps overflow gauge, so last_event_us stays 0 and
    // this branch is a no-op.
    if (production_defaults_active()) {
        const auto overflow_last =
            g_scope_bp_overflow.last_event_us.load(std::memory_order_acquire);
        if (overflow_last != 0 && now_us - overflow_last > window_us) {
            g_scope_bp_overflow.recent.store(0, std::memory_order_release);
            g_scope_bp_overflow.last_event_us.store(0, std::memory_order_release);
        }
    }
}
// Issue #4785: BP admit retry hint. The gauge only decays after the
// quiet window (#2398, default 30 s) measured from the LAST BP event on
// the gauge that rejected the spawn. A flat 50 ms hint made hosts spin
// ~600 rejected retries per window. Report the time left until that
// window ends (min 1 ms); window 0 / unknown keeps the legacy 50 ms.
[[nodiscard]] inline std::uint64_t
mailbox_bp_admit_retry_after_ms(std::string_view scope_id) noexcept {
    constexpr std::uint64_t kLegacyRetryMs = 50;
    const auto window_ms = resolve_mailbox_bp_window_ms();
    if (window_ms == 0)
        return kLegacyRetryMs;
    if (scope_id == kBpScopeProcessBucket)
        scope_id = {};
    std::uint64_t last_us = 0;
    if (scope_id.empty()) {
        last_us = g_mailbox_bp_last_event_us.load(std::memory_order_acquire);
    } else if (auto gauge = lookup_scope_bp_gauge(scope_id)) {
        last_us = gauge->last_event_us.load(std::memory_order_acquire);
    }
    if (last_us == 0)
        return kLegacyRetryMs;
    const auto now_us = orch_now_us();
    const auto window_us = window_ms * 1000ULL;
    const auto elapsed_us = now_us > last_us ? now_us - last_us : 0;
    if (elapsed_us >= window_us)
        return 1;
    // +1 ms: decay is strict ">" window (maybe_decay_mailbox_bp_recent).
    return (window_us - elapsed_us + 999) / ::aura::scale::kThousand + 1;
}
inline void snapshot_orch_stats(std::uint64_t& spawned, std::uint64_t& joined, std::uint64_t& sends,
                                std::uint64_t& recvs, std::uint64_t& failures,
                                std::uint64_t& parallel_batches) noexcept {
    spawned = g_orch_module_stats.agents_spawned.load(std::memory_order_relaxed);
    joined = g_orch_module_stats.agents_joined.load(std::memory_order_relaxed);
    sends = g_orch_module_stats.agents_send.load(std::memory_order_relaxed);
    recvs = g_orch_module_stats.agents_recv.load(std::memory_order_relaxed);
    failures = g_orch_module_stats.spawn_failures.load(std::memory_order_relaxed);
    parallel_batches = g_orch_module_stats.parallel_batches.load(std::memory_order_relaxed);
}
// Issue #1879: orch-specific provenance counters for Agent dashboards.
inline void snapshot_orch_provenance_stats(std::uint64_t& stable_ref_refresh,
                                           std::uint64_t& steal_provenance,
                                           std::uint64_t& linear_prevented) noexcept {
    stable_ref_refresh =
        g_orch_module_stats.stable_ref_auto_refresh_total.load(std::memory_order_relaxed);
    steal_provenance =
        g_orch_module_stats.fiber_steal_provenance_enforced_total.load(std::memory_order_relaxed);
    linear_prevented =
        g_orch_module_stats.linear_violation_prevented_total.load(std::memory_order_relaxed);
}
// Force full post-resume/steal closed loop after agent body (EnvFrame refresh +
// StableNodeRef restamp + linear probe). No-op when no Evaluator is wired.
inline void orch_agent_body_exit_provenance() noexcept {
    aura_evaluator_post_resume_refresh();
    g_orch_module_stats.fiber_steal_provenance_enforced_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
    g_orch_module_stats.stable_ref_auto_refresh_total.fetch_add(1, std::memory_order_relaxed);
    g_orch_module_stats.linear_violation_prevented_total.fetch_add(1, std::memory_order_relaxed);
}
// Force post-join linear + StableNodeRef enforcement (also covers the case
// Fiber::join skips host work when called from a fiber stack).
inline void orch_post_join_provenance(serve::Fiber* fiber) noexcept {
    if (fiber)
        aura_evaluator_on_fiber_join(static_cast<void*>(fiber));
    g_orch_module_stats.stable_ref_auto_refresh_total.fetch_add(1, std::memory_order_relaxed);
    g_orch_module_stats.linear_violation_prevented_total.fetch_add(1, std::memory_order_relaxed);
}
// ── Agent handle ───────────────────────────────────────
// Issue #2009: move-only RAII. Destructor releases any outstanding
// arena/mailbox reservation (reserved_memory_bytes). Long-lived agents must
// be stored in a container that keeps the handle alive (or join first).
// join_agent / join_agents / release_agent_memory_reservation are idempotent
// with the destructor (first call zeros reserved_memory_bytes).
struct AgentHandle {
    std::uint64_t id = 0; // Fiber::id()
    std::string name;
    serve::Fiber* fiber = nullptr;
    std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> mailbox;
    bool ok = false;
    // Issue #1600 / #1880: typed quota failure surface for Agent frameworks.
    bool quota_exceeded = false;
    std::string error; // e.g. "ResourceQuotaExceeded: fibers quota exceeded"
    // Issue #2079: structured quota-reject fields (machine-readable per Agent spec).
    // Empty / 0 when not a quota reject (success or non-quota failure).
    // Field names align with `query:resource-quota-stats` dimension names
    // ("fibers" | "memory" | "mutations") for Agent framework consistency.
    std::string quota_dimension;      // "fibers" | "memory" | "mutations" | "" (none)
    std::uint64_t quota_used = 0;     // current usage at reject time
    std::uint64_t quota_limit = 0;    // configured limit at reject time
    std::uint64_t retry_after_ms = 0; // suggested backoff (0 if unknown)
    // Issue #1880: memory reserved at spawn (released on join / scope exit).
    std::uint64_t reserved_memory_bytes = 0;
    // Issue #3049: tenant key used for the arena reserve (0 = process-global).
    std::uint64_t reserved_quota_tenant = 0;
    // Issue #2008 / #2159: keepalive / liveness (null / 0 when disabled — zero cost).
    std::uint32_t keepalive_interval_ms = 0;
    std::shared_ptr<AgentLiveness> liveness; // shared body ↔ helper ↔ supervisor
    // True when a Scheduler-owned keepalive helper fiber was started (#2159).
    bool keepalive_active = false;
    // Issue #3642: last agent_recv consumed a stale held_ref (production
    // steal-cleared; nullopt to the host, not a success). Consumed once by
    // the Aura orch:agent-recv typed handoff-required surface (#3565 AC2).
    bool last_recv_stale_handoff = false;
    // Issue #3673: last agent_recv hit the #2188 Guard-live Policy A
    // reject (boundary live, non-blocking empty). Rides the handle like
    // last_recv_stale_handoff so orch:agent-recv can surface a typed
    // deny instead of empty=#t busy-loop bait.
    bool last_recv_boundary_reject = false;
    // Issue #4026: last agent_recv hit import_proxy gate (ownership).
    // Soft/Off same typed reject. Mirrors #3642/#3673 handle out-arg
    // shape so orch:agent-recv can surface recv-proxy-denied.
    bool last_recv_proxy_denied = false;
    // Issue #2159: fiber-native helper (null when disabled / spawn failed).
    // Joined by join_agent after body; cancelled on stop / dtor (no host thread).
    serve::Fiber* keepalive_helper = nullptr;
    // Issue #2540: cooperative yield contract (0 / null = off, zero cost).
    std::uint32_t max_no_yield_ms = 0;
    std::shared_ptr<AgentCoopYield> coop;
    // Issue #2924: set when complete_agent_join_cleanup takes the Reclaimed
    // (deferred) path; cleared when Done-path cleanup runs (wait_reclaimed_body
    // or a later Ok join). Enables wait_reclaimed_body without re-joining.
    bool reclaimed_deferred_cleanup = false;
    // Issue #2925: producer BP budget (0 = off, zero cost on send path).
    // Copied from AgentSpec / env at spawn. Consecutive BP pushes on this
    // handle enter throttle (helper_stop + short-circuit BP) without cancel.
    std::uint32_t producer_bp_budget = 0;
    std::uint32_t consecutive_bp_count = 0;
    bool producer_throttled = false;
    std::uint64_t last_producer_bp_us = 0; // orch_now_us at last BP (quiet clear)
    // Issue #2970: set by join_agent / join_agents when the Reclaimed path
    // auto-waited via wait_reclaimed_body. Surface on the Aura join hash
    // (wait-reclaimed / wait-timeout keys) so hosts branch without polling.
    // Zero-cost: stays false when wait_reclaimed_ms unset (AC1).
    bool wait_reclaimed_used = false;
    bool wait_reclaimed_timeout = false;
    // Issue #3012: production + Reclaimed + wait_reclaimed_ms unset.
    // Hosts must wait or drop the handle (dtor finishes cleanup). Soft /
    // explicit wait stay false (zero-cost).
    bool must_wait_reclaimed = false;
    // Issue #3052: per-handle status from the last join_agent /
    // join_agents local derivation (#3050). Default Invalid (never
    // joined). AgentScope::join_all uses this for on_join_fail so a
    // mixed batch does not treat Ok siblings as Timeout.
    serve::JoinStatus last_join_status = serve::JoinStatus::Invalid;
    // Issue #3014: fiber stores true when try_acquire rejects (body
    // skipped). Shared so the write survives handle move / name-table
    // put. Success path never stores (no extra atomic on hot ok).
    std::shared_ptr<std::atomic<std::uint8_t>> body_acquire_rejected_slot;
    // Issue #4822: the Aura body's own failure (error value / C++ throw).
    // Written by the body fiber, read by orch:agent-join after an Ok join.
    // Shared so it survives handle move / name-table put (like #3014).
    struct BodyOutcome {
        std::mutex mu;
        bool failed = false;
        std::string error;
    };
    std::shared_ptr<BodyOutcome> body_outcome;
    [[nodiscard]] bool body_failed(std::string* msg = nullptr) const {
        if (!body_outcome)
            return false;
        std::scoped_lock<std::mutex> lk(body_outcome->mu);
        if (body_outcome->failed && msg)
            *msg = body_outcome->error;
        return body_outcome->failed;
    }
    [[nodiscard]] bool body_acquire_rejected() const noexcept {
        return body_acquire_rejected_slot &&
               body_acquire_rejected_slot->load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] AgentDenyClass body_deny_class() const noexcept {
        if (!body_acquire_rejected_slot)
            return AgentDenyClass::None;
        return static_cast<AgentDenyClass>(
            body_acquire_rejected_slot->load(std::memory_order_acquire));
    }
    // Issue #3251: spawn-time deny class (quota / bp-admit). Body
    // try_acquire / schedule-gate use body_acquire_rejected_slot.
    AgentDenyClass deny_class = AgentDenyClass::None;
    // Issue #3147: effective bp_scope_id at spawn admit (populated from
    // AgentSpec.bp_scope_id, which #3015 already auto-fills from the
    // AgentScope when production inherit is on). Empty / "-" continues
    // to route mailbox BP events to the process bucket (Soft / single-
    // agent MVP / explicit opt-in). non-empty routes to the per-scope
    // gauge via note_mailbox_bp_recent_event(h.bp_scope_id) on
    // agent_send / emit_keepalive BP arms. Appended at END (#2906) so
    // any stale module BMI reading at offset zero is unaffected.
    std::string bp_scope_id{};
    // Issue #3841: set when maybe_force_release_reclaimed_quota succeeds.
    // Quota gone; must_wait / deferred stay so auto-wait / abandon SSOT
    // does not treat recycle as cleanup-landed. Cleared on Done-path /
    // abandon / force-recycle live arm. Soft never sets (production gate).
    // Appended at END — move ctor / assign / reset must transfer (#3461).
    bool quota_recycled_pending = false;
    // Issue #3930: stamped by agent_import_handoff. join_agent /
    // join_agents on a proxy must return Invalid without cancel/drain/
    // detach — the source handle remains the only reclaim owner.
    // reserved_memory_bytes==0 is NOT the gate (quota recycle also
    // zeros it). Appended at END (#2906); move ctor / assign / reset
    // must transfer (#3461).
    bool import_proxy = false;
    // Issue #4004: Scheduler source-live flag copied at export/import.
    // Appended at END (#3461). Null on native source handles.
    std::shared_ptr<std::atomic<bool>> source_live;
    // Issue #4097: spawn +1 on agents_active. Cleared once when Done-path
    // cleanup releases the handle. Reclaimed / must-wait keeps the +1.
    // A retry join must not subtract again. Appended at END (#3461).
    bool agents_active_held = false;
    // Issue #4280: AgentSpec.region_key copied at spawn so the name-table
    // admit gate can see keys already admitted (0 = Serialized). Scope
    // admit reads specs_, not this field. Appended at END (#3461).
    std::uint64_t region_key = 0;
    // Issue #4590: true on value copies handed out by AgentScope::spawn.
    // Reads stay faithful (every field is copied); ownership actions are
    // inert — dtor / move-assign helper parking /
    // finish_reclaimed_cleanup_on_dtor / release_reservation_if_any
    // no-op — because the scope's handles_ row remains the sole owner.
    // Row mutation goes through AgentScope::handles_mut() / find().
    // Appended at END (#3461).
    bool value_snapshot = false;
    // Issue #4858: count of body failures for the CURRENT attempt (reset on
    // RestartN re-spawn). Shared with AgentSpec so the scope's stored row
    // and the value snapshot observe the same attempt. Appended at END
    // (#3461) — move ctor / assign / reset must transfer it.
    std::shared_ptr<std::atomic<std::uint32_t>> body_failure_count;
    [[nodiscard]] bool attempt_failed() const noexcept {
        return body_failure_count && body_failure_count->load(std::memory_order_acquire) != 0;
    }
    AgentHandle() = default;
    AgentHandle(const AgentHandle&) = delete;
    AgentHandle& operator=(const AgentHandle&) = delete;
    AgentHandle(AgentHandle&& o) noexcept
        : id(o.id)
        , name(std::move(o.name))
        , fiber(o.fiber)
        , mailbox(std::move(o.mailbox))
        , ok(o.ok)
        , quota_exceeded(o.quota_exceeded)
        , error(std::move(o.error))
        , quota_dimension(std::move(o.quota_dimension))
        , quota_used(o.quota_used)
        , quota_limit(o.quota_limit)
        , retry_after_ms(o.retry_after_ms)
        , reserved_memory_bytes(o.reserved_memory_bytes)
        , reserved_quota_tenant(o.reserved_quota_tenant)
        , keepalive_interval_ms(o.keepalive_interval_ms)
        , liveness(std::move(o.liveness))
        , keepalive_active(o.keepalive_active)
        , keepalive_helper(o.keepalive_helper)
        , max_no_yield_ms(o.max_no_yield_ms)
        , coop(std::move(o.coop))
        , reclaimed_deferred_cleanup(o.reclaimed_deferred_cleanup)
        , producer_bp_budget(o.producer_bp_budget)
        , consecutive_bp_count(o.consecutive_bp_count)
        , producer_throttled(o.producer_throttled)
        , last_producer_bp_us(o.last_producer_bp_us)
        , wait_reclaimed_used(o.wait_reclaimed_used)
        , wait_reclaimed_timeout(o.wait_reclaimed_timeout)
        , must_wait_reclaimed(o.must_wait_reclaimed)
        , last_join_status(o.last_join_status)
        , body_acquire_rejected_slot(std::move(o.body_acquire_rejected_slot))
        , body_outcome(std::move(o.body_outcome))
        , deny_class(o.deny_class)
        , bp_scope_id(std::move(o.bp_scope_id))
        , quota_recycled_pending(o.quota_recycled_pending)
        , import_proxy(o.import_proxy)
        , source_live(std::move(o.source_live))
        , agents_active_held(o.agents_active_held)
        , region_key(o.region_key)
        , value_snapshot(o.value_snapshot)
        , body_failure_count(std::move(o.body_failure_count)) {
        // Issue #3245: hold-path signal when a still-pending handle is
        // stored (vector / another component). Soft: pending=false.
        note_reclaimed_pending_hold(o.must_wait_reclaimed);
        o.id = 0;
        o.fiber = nullptr;
        o.ok = false;
        o.quota_exceeded = false;
        o.quota_dimension.clear();
        o.quota_used = 0;
        o.quota_limit = 0;
        o.retry_after_ms = 0;
        o.reserved_memory_bytes = 0; // prevent double-release
        o.reserved_quota_tenant = 0;
        o.keepalive_interval_ms = 0;
        o.keepalive_active = false;
        o.keepalive_helper = nullptr;
        o.max_no_yield_ms = 0;
        o.reclaimed_deferred_cleanup = false;
        o.producer_bp_budget = 0;
        o.consecutive_bp_count = 0;
        o.producer_throttled = false;
        o.last_producer_bp_us = 0;
        o.wait_reclaimed_used = false;
        o.wait_reclaimed_timeout = false;
        o.must_wait_reclaimed = false;
        o.last_join_status = serve::JoinStatus::Invalid;
        o.deny_class = AgentDenyClass::None;
        // Issue #3461: move is a complete field transfer. bp_scope_id was
        // appended at END (#2906) after deny_class and was missing from
        // both move lists — AgentNameTable::put / AgentScope::spawn
        // emplace then defaulted it to "{}" and agent_send routed BP back
        // to the process bucket (#3147/#3179 bypass). Checklist: any
        // field appended at END of AgentHandle must appear in BOTH move
        // lists AND this reset block.
        o.bp_scope_id.clear();
        o.quota_recycled_pending = false; // #3841 / #3461 END field
        o.import_proxy = false;           // #3930 / #3461 END field
        o.source_live.reset();            // #4004 / #3461 END field
        o.agents_active_held = false;     // #4097 / #3461 END field
        o.region_key = 0;                 // #4280 / #3461 END field
        o.value_snapshot = false;         // #4590 / #3461 END field
        o.body_failure_count.reset();     // #4858 / #3461 END field
    }
    AgentHandle& operator=(AgentHandle&& o) noexcept {
        if (this != &o) {
            // Release our outstanding reservation before adopting o's.
            // Issue #3012: finish deferred Reclaimed cleanup first.
            finish_reclaimed_cleanup_on_dtor();
            // Issue #4562: overwriting a proxy releases the proxy, not the
            // source. The shared AgentLiveness stays under the source handle.
            // Issue #4590: value snapshots never park the shared helper.
            if (!value_snapshot && liveness && !import_proxy)
                liveness->helper_stop.store(true, std::memory_order_release);
            id = o.id;
            name = std::move(o.name);
            fiber = o.fiber;
            mailbox = std::move(o.mailbox);
            ok = o.ok;
            quota_exceeded = o.quota_exceeded;
            error = std::move(o.error);
            quota_dimension = std::move(o.quota_dimension);
            quota_used = o.quota_used;
            quota_limit = o.quota_limit;
            retry_after_ms = o.retry_after_ms;
            reserved_memory_bytes = o.reserved_memory_bytes;
            reserved_quota_tenant = o.reserved_quota_tenant;
            keepalive_interval_ms = o.keepalive_interval_ms;
            liveness = std::move(o.liveness);
            keepalive_active = o.keepalive_active;
            keepalive_helper = o.keepalive_helper;
            max_no_yield_ms = o.max_no_yield_ms;
            coop = std::move(o.coop);
            reclaimed_deferred_cleanup = o.reclaimed_deferred_cleanup;
            producer_bp_budget = o.producer_bp_budget;
            consecutive_bp_count = o.consecutive_bp_count;
            producer_throttled = o.producer_throttled;
            last_producer_bp_us = o.last_producer_bp_us;
            wait_reclaimed_used = o.wait_reclaimed_used;
            wait_reclaimed_timeout = o.wait_reclaimed_timeout;
            must_wait_reclaimed = o.must_wait_reclaimed;
            last_join_status = o.last_join_status;
            body_acquire_rejected_slot = std::move(o.body_acquire_rejected_slot);
            body_outcome = std::move(o.body_outcome);
            deny_class = o.deny_class;
            // Issue #3461: complete field transfer (see move ctor
            // checklist — END-appended fields must appear here).
            bp_scope_id = std::move(o.bp_scope_id);
            quota_recycled_pending = o.quota_recycled_pending;
            import_proxy = o.import_proxy;
            source_live = std::move(o.source_live);
            agents_active_held = o.agents_active_held;
            region_key = o.region_key;                            // #4280 / #3461 END field
            value_snapshot = o.value_snapshot;                    // #4590 / #3461 END field
            body_failure_count = std::move(o.body_failure_count); // #4858 END field
            note_reclaimed_pending_hold(o.must_wait_reclaimed);
            o.id = 0;
            o.fiber = nullptr;
            o.ok = false;
            o.quota_exceeded = false;
            o.quota_dimension.clear();
            o.quota_used = 0;
            o.quota_limit = 0;
            o.retry_after_ms = 0;
            o.reserved_memory_bytes = 0;
            o.reserved_quota_tenant = 0;
            o.keepalive_interval_ms = 0;
            o.keepalive_active = false;
            o.keepalive_helper = nullptr;
            o.max_no_yield_ms = 0;
            o.reclaimed_deferred_cleanup = false;
            o.producer_bp_budget = 0;
            o.consecutive_bp_count = 0;
            o.producer_throttled = false;
            o.last_producer_bp_us = 0;
            o.wait_reclaimed_used = false;
            o.wait_reclaimed_timeout = false;
            o.must_wait_reclaimed = false;
            o.last_join_status = serve::JoinStatus::Invalid;
            o.body_acquire_rejected_slot.reset();
            o.body_outcome.reset();
            o.deny_class = AgentDenyClass::None;
            o.bp_scope_id.clear();            // #3461: move is a complete field transfer
            o.quota_recycled_pending = false; // #3841 / #3461 END field
            o.import_proxy = false;           // #3930 / #3461 END field
            o.source_live.reset();            // #4004 / #3461 END field
            o.agents_active_held = false;     // #4097 / #3461 END field
            o.region_key = 0;                 // #4280 / #3461 END field
            o.value_snapshot = false;         // #4590 / #3461 END field
            o.body_failure_count.reset();     // #4858 / #3461 END field
        }
        return *this;
    }
    ~AgentHandle() {
        // Issue #4590: value snapshots are inert — the handles_ row is the
        // sole owner, so helper parking / reservation release / gauge-ref
        // release must run at most once (on the row).
        if (value_snapshot) {
            return;
        }
        // Best-effort cooperative stop of keepalive helper; body_done not set
        // here so a still-running body is not misreported as Done by
        // watch_agent_liveness. No join in dtor (same as body fiber) —
        // join_agent / scope joins helper. Prefer helper_stop over cancel.
        // Issue #4562: import_proxy shares the source AgentLiveness. Dropping
        // the proxy must not park the source helper and must not set body_done.
        if (liveness && !import_proxy)
            liveness->helper_stop.store(true, std::memory_order_release);
        keepalive_active = false;
        keepalive_helper = nullptr;
        // Issue #3012: if host never waited after Reclaimed, finish
        // cleanup here (Done-path when body exited; reservation always
        // released so there is no permanent leak).
        finish_reclaimed_cleanup_on_dtor();
    }
    // Issue #2009 / #1880: idempotent reservation release (also used by join).
    void release_reservation_if_any() noexcept {
        if (value_snapshot || reserved_memory_bytes == 0)
            return;
        aura::core::resource_quota::process_resource_quota().release_agent_arena(
            reserved_memory_bytes, reserved_quota_tenant);
        reserved_memory_bytes = 0;
        reserved_quota_tenant = 0;
    }
    // Issue #4590: member-wise value copy backing AgentScope::spawn's
    // return-by-value contract. Unlike move, the source row is untouched
    // and the copy is flagged value_snapshot so its dtor / implicit
    // release paths are inert — the handles_ row remains the sole owner.
    // Checklist (move ctor #3461): any field appended at END of
    // AgentHandle must appear here too.
    [[nodiscard]] AgentHandle snapshot() const {
        AgentHandle s;
        s.id = id;
        s.name = name;
        s.fiber = fiber;
        s.mailbox = mailbox;
        s.ok = ok;
        s.quota_exceeded = quota_exceeded;
        s.error = error;
        s.quota_dimension = quota_dimension;
        s.quota_used = quota_used;
        s.quota_limit = quota_limit;
        s.retry_after_ms = retry_after_ms;
        s.reserved_memory_bytes = reserved_memory_bytes;
        s.reserved_quota_tenant = reserved_quota_tenant;
        s.keepalive_interval_ms = keepalive_interval_ms;
        s.liveness = liveness;
        s.keepalive_active = keepalive_active;
        s.keepalive_helper = keepalive_helper;
        s.max_no_yield_ms = max_no_yield_ms;
        s.coop = coop;
        s.reclaimed_deferred_cleanup = reclaimed_deferred_cleanup;
        s.producer_bp_budget = producer_bp_budget;
        s.consecutive_bp_count = consecutive_bp_count;
        s.producer_throttled = producer_throttled;
        s.last_producer_bp_us = last_producer_bp_us;
        s.wait_reclaimed_used = wait_reclaimed_used;
        s.wait_reclaimed_timeout = wait_reclaimed_timeout;
        s.must_wait_reclaimed = must_wait_reclaimed;
        s.last_join_status = last_join_status;
        s.body_acquire_rejected_slot = body_acquire_rejected_slot;
        s.body_outcome = body_outcome;
        s.deny_class = deny_class;
        s.bp_scope_id = bp_scope_id;
        s.quota_recycled_pending = quota_recycled_pending;
        s.import_proxy = import_proxy;
        s.source_live = source_live;
        s.agents_active_held = agents_active_held;
        s.region_key = region_key;
        s.value_snapshot = true;
        s.body_failure_count = body_failure_count;
        return s;
    }
    // Issue #3012: dtor / move-assign finish after Reclaimed. Defined
    // after complete_agent_join_cleanup (needs that helper).
    void finish_reclaimed_cleanup_on_dtor() noexcept;
    // Issue #3334: typed abandon after production Reclaimed Timeout.
    // Defined after wait_reclaimed_body / ensure_reclaimed_cleanup.
    [[nodiscard]] AbandonReclaimedResult abandon_reclaimed(AbandonReclaimedOpts opts = {}) noexcept;
};
// Issue #3089: portable cross-Evaluator handoff state. Captures only the
// shared / observed bits needed to route to a body fiber owned by another
// Evaluator. Does NOT introduce a process-global name table — the proxy
// handle is registered in the destination Evaluator's local AgentNameTable
// (per #1966 / #2226 contract) and the source's Scope remains the owner of
// the body fiber. Existing send/recv/BP/Reclaimed contracts are preserved
// via shared mailbox + liveness + coop (shared_ptr) and observed fiber
// state (raw pointer, source-owned). Reservation stays with the source —
// the proxy's release_reservation_if_any() is a no-op
// (reserved_memory_bytes == 0) so dtor cleanup is idempotent (#2009).
// Issue #3216: HandoffToken is observation-only — not a fourth identity
// plane. join_via_handoff / orch:join-via-token never take ownership,
// never release the source reservation, and never become a
// session-spanning workflow primitive. The three identity planes stay
// name-table | scope-handle | directory (see
// kIdentityPlaneHandoffBoundaryIssue).
struct HandoffToken {
    std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> mailbox;
    serve::Fiber* fiber = nullptr; // observed, source-owned
    std::shared_ptr<AgentLiveness> liveness;
    std::shared_ptr<AgentCoopYield> coop;
    std::uint64_t capability_tenant_id = 0;
    std::uint64_t reserved_quota_tenant = 0;
    std::uint32_t producer_bp_budget = 0;
    // Source provenance for forensics (no global side effect).
    std::uint64_t source_fiber_id = 0;
    // Issue #3148: read-only mirror of source-side lifecycle flags so
    // importer can observe still-running / Reclaimed / must-wait state
    // via join_via_handoff without holding the source handle. Set at
    // export time; subsequent src-side writes are NOT reflected (token
    // is a snapshot). Source remains sole reservation owner; these are
    // observational mirrors, NOT mutators (#2009 / #2661 preserved).
    bool source_reclaimed_deferred = false;  // mirrors src.reclaimed_deferred_cleanup
    bool source_must_wait_reclaimed = false; // mirrors src.must_wait_reclaimed
    // Issue #4004: Scheduler live flag (shared). Null when the source
    // fiber has no owner_sched (test / unspawned). Store false in
    // ~Scheduler before Fiber destroy.
    std::shared_ptr<std::atomic<bool>> source_live;
};
// Issue #3089: export a portable handoff token from a source handle.
// Captures the shared mailbox + liveness + coop + observed fiber state.
// The source handle remains valid; the token is a portable view into the
// same body fiber. No global AgentRegistry; reservation stays with the
// source. Soft / Off: a token over an unspawned handle yields
// {mailbox=null, fiber=null}; receiving is a no-op (callers can detect
// via HandoffToken::mailbox / fiber != null).
inline HandoffToken agent_export_handoff(AgentHandle& src) noexcept {
    HandoffToken tok;
    tok.mailbox = src.mailbox;
    tok.fiber = src.fiber;
    tok.liveness = src.liveness;
    tok.coop = src.coop;
    tok.capability_tenant_id = src.reserved_quota_tenant;
    tok.reserved_quota_tenant = src.reserved_quota_tenant;
    tok.producer_bp_budget = src.producer_bp_budget;
    tok.source_fiber_id = src.fiber ? src.fiber->id() : 0;
    // Issue #3148: mirror source-side lifecycle flags (read-only observers).
    tok.source_reclaimed_deferred = src.reclaimed_deferred_cleanup;
    tok.source_must_wait_reclaimed = src.must_wait_reclaimed;
    // Issue #4004: arm source-live from the owner Scheduler (or a
    // re-exported proxy's copied flag). One store at ~Scheduler.
    if (src.fiber && src.fiber->owner_sched())
        tok.source_live = src.fiber->owner_sched()->handoff_source_live();
    else
        tok.source_live = src.source_live;
    return tok;
}
// Issue #3089: import a portable handoff token on a target Evaluator.
// Creates a proxy AgentHandle that shares the source's mailbox /
// liveness / coop (via shared_ptr), observes the source's fiber state
// (raw pointer, source owns), and reserves NO quota. The proxy's dtor
// cleanup is idempotent on 0 counters / shared mailbox — no double-count,
// no global registry. dst_ev is a void* per the issue proposal (no
// Evaluator type dependency in the orch public header). sched is reserved
// for future Scheduler-owned keepalive on the proxy (no-op for now).
inline AgentHandle agent_import_handoff(HandoffToken tok, void* dst_ev,
                                        serve::Scheduler& sched) noexcept {
    (void)dst_ev; // reserved for future Evaluator-keyed name registration
    (void)sched;  // reserved for future Scheduler-owned keepalive
    AgentHandle h;
    // Issue #4756: the source body may already be Done and its fiber retired
    // by scope join-all before the token is imported. Reading tok.fiber->id()
    // here dereferenced that freed fiber (ASan heap-use-after-free). The id
    // captured at export is stable; the raw fiber pointer is borrowed and must
    // not be dereferenced by the importer.
    h.id = tok.source_fiber_id;
    h.fiber = tok.fiber;
    h.mailbox = tok.mailbox;
    h.liveness = tok.liveness;
    h.coop = tok.coop;
    h.ok = (tok.fiber != nullptr && tok.mailbox != nullptr);
    h.reserved_quota_tenant = tok.reserved_quota_tenant;
    h.producer_bp_budget = tok.producer_bp_budget;
    h.source_live = tok.source_live;
    // NO reservation; NO quota bump. The source remains the owner;
    // release_reservation_if_any() on the proxy early-exits (== 0).
    // Issue #3930: join_agent on this handle is Invalid (not a second
    // owner). Flag, not reserved_memory_bytes==0 — quota recycle also
    // zeros reservation on a real owner.
    h.import_proxy = true;
    return h;
}
// Issue #5053: publication gate for an agent body.
//
// The Aura spawn prim registers the agent's NAME in the per-Evaluator name
// table (AgentNameTable) AFTER the body fiber has been scheduled. A worker
// body that looks itself up by name (orch:agent-recv "<own name>") could
// therefore run before the name existed and fail with "unknown agent" —
// the body died and every ask to it timed out.
//
// The gate closes that window: the body waits at its first instruction until
// the caller published the handle (state = Run) or cancelled the spawn
// (state = Cancel). A body whose gate is never released must not hang, so
// the wait is bounded and falls through to running the body.
struct AgentPublishGate {
    enum class State : int { Waiting = 0, Run = 1, Cancel = 2 };
    std::atomic<int> state{static_cast<int>(State::Waiting)};
    void release(bool run) noexcept {
        state.store(static_cast<int>(run ? State::Run : State::Cancel), std::memory_order_release);
    }
    [[nodiscard]] bool run() const noexcept {
        return state.load(std::memory_order_acquire) != static_cast<int>(State::Cancel);
    }
};
struct AgentSpec {
    std::string name;
    std::function<void()> body; // required for spawn
    // Issue #5053: when set, the body waits for the caller to publish the
    // handle (see AgentPublishGate) before it runs its first instruction.
    // Null (the C++ host path) = no wait.
    std::shared_ptr<AgentPublishGate> publish_gate;
    // Issue #4851: start this body on the worker's FIFO start-order queue
    // (scope-spawn siblings begin in spawn order instead of LIFO).
    bool start_fifo = false;
    bool attach_mailbox = true;
    std::size_t mailbox_high_water = ::aura::scale::kTwoHundredFiftySix;
    // Issue #2972: per-mailbox inflight credit (0 = use high_water).
    // Aura kwarg :mailbox-credit n on (orch:spawn-agent).
    std::uint32_t mailbox_credit = 0;
    // Issue #2008 / #2159: 0 = disabled (default, zero-cost). When > 0 and
    // mailbox attached, a Scheduler-owned helper fiber emits keepalive
    // pulses at this cadence (no detached host thread).
    std::uint32_t keepalive_interval_ms = 0;
    // Issue #2118: when true (default), agent fiber body soft-registers
    // MutationBoundary depth on the per-fiber stack so steal (#2115) and
    // GC see the mutation window. Set false for pure-reasoning agents
    // that never mutate (AC2 zero-cost path — quota check only).
    bool mutation_boundary = true;
    // Issue #2540: max wall-clock ms without a cooperative yield edge.
    // 0 = off (default, zero cost). When > 0, body should call agent_poll()
    // (or orch:agent-poll / note_agent_progress) so cancel/steal/GC can
    // cooperate before residual hard-reclaim (#2227 / #2533).
    std::uint32_t max_no_yield_ms = 0;
    // Issue #2591: per-spec override for mailbox BP admit threshold
    // (multi-tenant / multi-scope isolation). nullopt = process default
    // (#2535 default=32, env override via AURA_ORCH_BP_ADMIT_THRESHOLD);
    // 0 = admit off for this spawn (always reject under attach_mailbox);
    // N > 0 = local threshold (per-spawn policy isolation; gauge is
    // still process-global). Wire surface: Aura kwarg
    // :bp-admit-threshold n on (orch:spawn-agent).
    std::optional<std::uint64_t> bp_admit_threshold{};
    // Issue #2633 / #3015: scope-local BP gauge key. empty = process
    // bucket (Soft / single-agent MVP / explicit opt-in). non-empty =
    // mailbox BP events + admit preflight route to a per-scope gauge
    // (bounded map, cap kMailboxBpScopeMapCap). "-" (kBpScopeProcessBucket)
    // is the documented process-bucket sentinel. Under production,
    // AgentScope::spawn auto-fills empty with a session-local scope key
    // so a storm in scope A cannot admit-poison B. Wire surface: Aura
    // kwarg :bp-scope-id "tenant-a" on (orch:spawn-agent).
    std::string bp_scope_id{};
    // Issue #2925: consecutive Backpressure budget before producer self-throttle.
    // 0 = off (default, zero cost on agent_send). N > 0 → after N consecutive
    // BP on the same handle enter throttle (helper_stop + short-circuit BP).
    // Does not detach mailbox or cancel body (Throttle; Cancel is watch_all).
    // Env opt-in when 0: AURA_ORCH_PRODUCER_BP_BUDGET=N (spawn-time only).
    std::uint32_t producer_bp_budget = 0;
    // Issue #3434: explicit tenant for this spawn. 0 = inherit parent
    // fiber assigned_tenant_id (or Evaluator capability tenant, filled
    // by the Aura prim). Under production Restricted+MT / Strict+MT, a
    // spawn that resolves to tenant 0 is denied ("tenant-required").
    // Issue #3494: Restricted+MT is in the gate (is_sandbox_active),
    // not only Strict+MT.
    std::uint64_t tenant_id = 0;
    // Issue #3803 / #3728: optional mutation region key for concurrent
    // multi-agent mutate. 0 = none (Serialized / agent_apply_mu_ face).
    // Non-zero stamps fiber TLS during body apply so try_acquire_for_region
    // and subsequent parallel_intend TaskSpec participation can see it.
    // AgentScope stores this on specs_ for join/workflow isolation observe.
    // No process-global AgentRegistry / saga.
    std::uint64_t region_key = 0;
    // Issue #4050: one-shot supervise body whose clock is the fiber
    // itself. `orch:supervise-batch :watch-scope #t` spawns the closure
    // wrapper (never calls agent_poll / orch:agent-touch), so an opaque
    // closure longer than the #2585 production coop window was read as
    // Stalled and cancelled+replaced under RetryN. With this flag the
    // watch path takes the fiber as the body clock: finished → Done,
    // running → Alive. Host-declared keepalive / max_no_yield_ms
    // contracts keep the normal stall path (flag stays false there).
    bool body_clock_from_fiber = false;
    // Issue #4725: the Aura closure this spec body will apply (set by the
    // orch prims; 0 / nullptr for C++ hosts with a plain std::function
    // body). The closure is a tree-walker temporary that the spawn site
    // drops on return, and since #4713 the reclaim runs with every fiber
    // thread, so it can erase the closure BEFORE the worker fiber reaches
    // apply_closure -- the body then never ran while join reported Ok (the
    // silently-lost scope task). spawn_agent_with_mailbox pins the id from
    // the spawn call until the body has applied it, reusing the
    // #4697/#4698 pinned-closure watermark (one SSOT, no second root model).
    void* body_evaluator = nullptr;
    std::uint64_t body_closure_id = 0;
    // Issue #4858: per-attempt body failure signal shared with the handle so
    // scope-join-all can distinguish "body raised" (recovery fuel) from a
    // quiet Ok. AgentScope::spawn copies it onto the handle; a RestartN
    // re-spawn resets it for the new attempt. Null for plain C++ hosts.
    std::shared_ptr<std::atomic<std::uint32_t>> body_failure_count;
};
// Issue #3250: RestartN fuel is a copyable AgentSpec body stored by
// AgentScope::spawn. Empty body (bare handle / name-table only) is
// not restartable — skip (observable) rather than silent no-op.
[[nodiscard]] inline bool agent_spec_restartable(const AgentSpec& s) noexcept {
    return static_cast<bool>(s.body);
}
// Issue #3251: unified deny-class from spawn stamps + body reject slot.
[[nodiscard]] inline AgentDenyClass classify_agent_deny(const AgentHandle& h) noexcept {
    const auto body = h.body_deny_class();
    if (body != AgentDenyClass::None)
        return body;
    if (h.deny_class != AgentDenyClass::None)
        return h.deny_class;
    if (h.ok)
        return AgentDenyClass::None;
    if (h.quota_dimension == "mailbox-bp")
        return AgentDenyClass::BpAdmit;
    if (h.quota_exceeded)
        return AgentDenyClass::Quota;
    return AgentDenyClass::Other;
}
// Issue #2925: resolve effective producer BP budget (spec wins; env fallback).
// Zero cost when both unset (returns 0). Spawn-time only — not per send.
[[nodiscard]] inline std::uint32_t resolve_producer_bp_budget(std::uint32_t spec_budget) noexcept {
    if (spec_budget > 0)
        return spec_budget;
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_ORCH_PRODUCER_BP_BUDGET);
    if (!env || !*env)
        return 0;
    try {
        return static_cast<std::uint32_t>(std::stoul(env));
    } catch (...) {
        return 0;
    }
}
// Issue #2585: production default for AgentSpec.max_no_yield_ms.
// Returns the effective coop window in milliseconds:
//   - spec_value > 0: respect it (no change).
//   - spec_value == 0 + dev_off: 0 (zero-cost, unit Soft ergonomics).
//   - spec_value == 0 + AURA_AGENT_MAX_NO_YIELD_MS=0 opt-out: 0 (zero-cost).
//   - else: 50ms default under production defaults.
//
// Caller bumps agent_no_yield_default_applied_total when the returned
// value differs from spec_value (i.e., default was injected).
[[nodiscard]] inline std::uint32_t resolve_agent_default_max_no_yield_ms(std::uint32_t spec_value,
                                                                         bool dev_off) noexcept {
    if (spec_value > 0)
        return spec_value;
    if (dev_off)
        return 0;
    const char* env = ::aura::config::raw(::aura::config::Key::AURA_AGENT_MAX_NO_YIELD_MS);
    if (env && env[0] == '0' && env[1] == '\0')
        return 0;                 // explicit operator opt-out
    return ::aura::scale::kFifty; // production default
}
// Issue #2838: production default for parallel_intend force-lock-on-violation.
// Pure decision (no side effects). Priority:
//   1. AURA_PARALLEL_INTEND_FORCE_LOCK=0 → false (operator opt-out)
//   2. AURA_PARALLEL_INTEND_FORCE_LOCK=1 → true  (operator force-on)
//   3. host_flag (atomic) true → true (host set; leave alone)
//   4. Soft / AURA_SANDBOX=off (dev_off) → false
//   5. production_defaults_active → true (production default inject)
//   6. else false
//
// default_applied is true only when case 5 fires (production injects
// default while host flag was false and env unset). Caller bumps
// parallel_intend_force_lock_default_applied_total when default_applied.
struct ParallelIntendForceLockDecision {
    bool effective = false;
    bool default_applied = false;
};
[[nodiscard]] inline int parallel_intend_force_lock_env_pref() noexcept {
    // Cached: env is process-lifetime for this gate. -1 unset, 0 off, 1 on.
    static const int cached = []() noexcept -> int {
        const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARALLEL_INTEND_FORCE_LOCK);
        if (e == nullptr || e[0] == '\0')
            return -1;
        if (e[0] == '0' && e[1] == '\0')
            return 0;
        if (e[0] == '1' && e[1] == '\0')
            return 1;
        // Accept off/false / on/true (first-char case-insensitive).
        if (e[0] == 'o' || e[0] == 'O') {
            // "off" vs "on"
            if (e[1] == 'f' || e[1] == 'F')
                return 0;
            if (e[1] == 'n' || e[1] == 'N')
                return 1;
            return -1;
        }
        if (e[0] == 'f' || e[0] == 'F')
            return 0;
        if (e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y')
            return 1;
        return -1;
    }();
    return cached;
}
[[nodiscard]] inline ParallelIntendForceLockDecision
resolve_parallel_intend_force_lock_on_violation(bool host_flag, bool production_defaults,
                                                bool dev_off) noexcept {
    ParallelIntendForceLockDecision d;
    const int env = parallel_intend_force_lock_env_pref();
    if (env == 0) {
        d.effective = false;
        return d; // operator opt-out
    }
    if (env == 1) {
        d.effective = true;
        return d; // operator force-on (not "default applied")
    }
    if (host_flag) {
        d.effective = true;
        return d; // host set atomic — leave alone
    }
    if (dev_off) {
        d.effective = false;
        return d; // Soft / sandbox=off
    }
    if (production_defaults) {
        d.effective = true;
        d.default_applied = true; // production default inject
        return d;
    }
    d.effective = false;
    return d;
}
// Issue #2540: force Fiber::yield when elapsed since last coop edge ≥
// max_no_yield_ms. Returns true when a forced yield ran.
// max_no_yield_ms==0 → always false (AC1 zero cost).
[[nodiscard]] inline bool agent_poll(AgentCoopYield& coop) noexcept {
    if (coop.max_no_yield_ms == 0)
        return false;
    auto* f = serve::g_current_fiber;
    if (!f)
        return false;
    const auto now = orch_now_us();
    const auto last = coop.last_coop_us.load(std::memory_order_relaxed);
    const auto window_us = static_cast<std::uint64_t>(coop.max_no_yield_ms) * 1000ULL;
    if (last != 0 && now >= last && (now - last) < window_us)
        return false;
    serve::Fiber::yield(serve::YieldReason::Explicit);
    coop.last_coop_us.store(orch_now_us(), std::memory_order_relaxed);
    g_orch_module_stats.agent_forced_yield_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}
[[nodiscard]] inline bool agent_poll(AgentHandle& h) noexcept {
    if (!h.coop || h.max_no_yield_ms == 0)
        return false;
    return agent_poll(*h.coop);
}
// Current-fiber path: registry installed by spawn body when max_no_yield_ms > 0.
[[nodiscard]] inline bool agent_poll() noexcept {
    auto* f = serve::g_current_fiber;
    if (!f)
        return false;
    auto coop = lookup_agent_coop(f->id());
    if (!coop)
        return false;
    return agent_poll(*coop);
}
// Spawn a fiber agent on `sched`, optionally with a private MultiFiberMailbox
// attached to the running fiber (attach happens inside the fiber so g_current_fiber
// is valid).
// Issue #1880: preflight ResourceQuota (fibers + estimated arena/mailbox memory)
// with typed ResourceQuotaExceeded (never panic). Agent body uses
// MutationBoundaryGuard::try_acquire when an Evaluator is wired.
// Emit one keepalive into `mb` and bump process + shared liveness clocks.
// Safe under backpressure (push may fail; last_keepalive only advances on Ok).
// Payload is a fixed short string to keep fiber-stack work minimal; epoch is
// carried only on AgentLiveness / process stats (not in the payload body).
inline serve::mf_mailbox::PushStatus emit_keepalive(serve::mf_mailbox::MultiFiberMailbox& mb,
                                                    std::uint64_t agent_fiber_id,
                                                    AgentLiveness* live,
                                                    std::string_view bp_scope_id = {}) {
    const auto now = orch_now_us();
    serve::mf_mailbox::MailMessage msg;
    msg.from_fiber = agent_fiber_id;
    msg.to_fiber = 0;
    msg.priority = serve::mf_mailbox::MailPriority::High;
    // Fixed payload: "keepalive:" — supervisors use is_keepalive_payload;
    // precise epoch lives in live->last_keepalive_us / process stats.
    msg.payload.assign(kKeepalivePrefix.data(), kKeepalivePrefix.size());
    // Issue #3632: sender = the emitting agent's fiber (from_fiber).
    const auto keepalive_from_fiber = msg.from_fiber;
    auto st = mb.push(std::move(msg));
    if (st == serve::mf_mailbox::PushStatus::Ok) {
        if (live) {
            live->last_keepalive_us.store(now, std::memory_order_release);
            live->emitted.fetch_add(1, std::memory_order_relaxed);
        }
        g_orch_module_stats.last_keepalive_us.store(now, std::memory_order_relaxed);
        g_orch_module_stats.keepalive_emitted_total.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.agents_send.fetch_add(1, std::memory_order_relaxed);
    } else if (st == serve::mf_mailbox::PushStatus::Backpressure) {
        // Cumulative send BP (hook also bumps when push notes BP;
        // keep explicit path so emit_keepalive remains self-contained
        // if the weak hook is a no-op in serve-only links).
        g_orch_module_stats.send_backpressure_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2228 / #2398: recent gauge + last-event for quiet-period.
        // push() already calls note_backpressure → hook which also notes
        // recent when orch is linked; this path covers serve-only links
        // where the weak hook is a no-op. Double-count under full orch
        // link is acceptable for admit (threshold is rate-ish) and
        // send_backpressure remains monotonic (AC2).
        // Issue #3147: route to handle's bp_scope_id (effective at
        // spawn admit, #3015 inherit). empty / "-" → process bucket
        // (Soft / single-agent MVP / explicit opt-in, zero behavioural
        // change). non-empty → per-scope gauge so a storm in scope A
        // does not poison the process bucket for sibling scopes.
        // Local `h` alias keeps the #3147 AC3 source-cite
        // `note_mailbox_bp_recent_event(h.bp_scope_id)` exact; the
        // helper fiber captures the string at spawn (handle may move).
        struct {
            std::string_view bp_scope_id;
        } h{bp_scope_id};
        note_mailbox_bp_recent_event(h.bp_scope_id, keepalive_from_fiber);
    } else {
        g_orch_module_stats.send_closed_total.fetch_add(1, std::memory_order_relaxed);
    }
    return st;
}
// Issue #3364: rollback_spawn_reservation — release any reserved arena
// for `h` (no-op if zero). Used by BP deny path + Scheduler::spawn nullptr
// path + schedule-gate-at-spawn (#3777) to ensure arena usage returns to
// pre-spawn on every reject (no leak under storms). Caller is responsible
// for any leak-detect / no-leak counter bumps — this helper is a pure
// release of `reserved_memory_bytes` (paired with zeroing the field).
// Mirrors the spawn-nullptr / fiber-preflight defensive release pattern.
inline void rollback_spawn_reservation(AgentHandle& h) noexcept {
    if (h.reserved_memory_bytes == 0)
        return;
    aura::core::resource_quota::process_resource_quota().release_agent_arena(
        h.reserved_memory_bytes, h.reserved_quota_tenant);
    h.reserved_memory_bytes = 0;
    h.reserved_quota_tenant = 0;
}
// Issue #2155: finalize quota-reject accounting. Contract:
//   !ok ⇒ reserved_memory_bytes == 0 (no permanent arena charge).
// Defensive release if residual reserved (should never fire). Bumps
// spawn_quota_reject_no_leak_ok_total when clean so Agents can trust storms.
inline void finalize_spawn_quota_reject(AgentHandle& h) noexcept {
    if (h.ok)
        return;
    if (h.reserved_memory_bytes != 0) {
        aura::core::resource_quota::process_resource_quota().release_agent_arena(
            h.reserved_memory_bytes, h.reserved_quota_tenant);
        h.reserved_memory_bytes = 0;
        h.reserved_quota_tenant = 0;
        g_orch_module_stats.spawn_quota_reject_leak_detect_total.fetch_add(
            1, std::memory_order_relaxed);
        g_orch_module_stats.spawn_quota_reject_no_leak.store(0, std::memory_order_relaxed);
        return;
    }
    g_orch_module_stats.spawn_quota_reject_no_leak_ok_total.fetch_add(1, std::memory_order_relaxed);
    g_orch_module_stats.spawn_quota_reject_no_leak.store(1, std::memory_order_relaxed);
}
// Issue #4017: spawn :tenant-id must match caller principal (or TenantAdmin).
// Same shape as WorkspaceIsolationPolicy::grant_cross_tenant (#3086) —
// Soft/Off short-circuits (zero force); production Restricted/Strict
// requires TenantAdmin on the caller when requested != caller. No new
// model / counter / query key. SE reason carries the deny code so audit
// replay can join tenant+fiber+mid without B-named poison from A.
[[nodiscard]] inline bool spawn_tenant_principal_allows(std::uint64_t requested,
                                                        std::uint64_t caller) noexcept {
    if (requested == 0 || requested == caller)
        return true;
    // Soft / Off: zero-cost allow (AC Soft — no new force).
    if (!production_defaults_active() || !aura::core::sandbox::is_sandbox_active())
        return true;
    auto& reg = ::aura::core::capability::g_capability_registry();
    std::scoped_lock<std::mutex> lock(reg.mtx);
    using ::aura::core::capability::Effect;
    using ::aura::core::capability::has_effect;
    // Issue #4440: session mid is the audit join (boundary mid, else epoch).
    // A non-session admin is unaffected. A stale session row does not count.
    const auto caller_mid = ::aura::compiler::typed_audit::join_audit_and_se_mid(0);
    return has_effect(reg.effects_effective_for_locked(caller, caller_mid), Effect::TenantAdmin);
}
inline void emit_spawn_tenant_spoof_se(std::uint64_t requested, std::uint64_t caller) noexcept {
    (void)requested;
    const auto epoch = ::aura::core::current_mutation_epoch();
    // mid=0 refuse-class row (#3594 / #3462) — never mint a phantom mid.
    // Stable SE reason "tenant-spoof-denied" is mid0-classifier allowlisted
    // (#3532 / #4017) so production mid=0 keeps the deny code. Detail
    // (tenant=/caller=) lives on AgentHandle::error / Aura hash error.
    const auto mid = ::aura::compiler::typed_audit::join_audit_and_se_mid(0);
    const auto fid = static_cast<std::int64_t>(aura_fiber_current_id());
    using ::aura::core::security_event::SecurityEventKind;
    using ::aura::core::security_event_wal::emit_security_event_durable;
    emit_security_event_durable(SecurityEventKind::EffectDeny, caller, mid, epoch,
                                /*effect_bits=*/0, /*op=*/"spawn", "tenant-spoof-denied",
                                /*denied=*/true, fid);
}
inline std::string spawn_tenant_spoof_error(std::uint64_t requested, std::uint64_t caller) {
    return "tenant-spoof-denied: spawn tenant=" + std::to_string(requested) +
           " caller=" + std::to_string(caller);
}
// Issue #4658 (no-owner edge): a bare spawn has no Scope owner — this
// handle's Reclaimed-pending reservation / mailbox / name slot is
// released only by ~AgentHandle, ensure_reclaimed_cleanup, or the
// #3334 abandon. A host that wants the #3842 Scope-local sweep to
// cover the slot adopts the handle into an existing AgentScope via
// AgentScope::adopt (same handles_ plane, no restart fuel) — there is
// deliberately no process-global registry. Bare spawns that never
// adopt keep today's contract. Soft / Off: unchanged zero-cost —
// adopt is host-opt-in and this spawn path gains no probe.
[[nodiscard]] inline AgentHandle spawn_agent_with_mailbox(serve::Scheduler& sched, AgentSpec spec) {
    AgentHandle h;
    h.name = std::move(spec.name);
    // Issue #4725 / #4726: pin the pending body closure BEFORE any admit-path
    // allocation below. The Aura spawn prims drop the closure temporary on
    // return and no fiber root segment references it; the #4713 reclaim on
    // this (or any) thread could erase it before the worker fiber applied
    // it, so the body silently never ran and join reported Ok. The pin is
    // the same evaluator watermark #4697/#4698 use, held until the body has
    // applied the closure. Zero cost for a spec without an Aura closure.
    void* const pin_ev = spec.body_evaluator;
    const std::uint64_t pin_cid = spec.body_closure_id;
    std::uint64_t pin_token = 0;
    if (pin_ev != nullptr && pin_cid != 0) {
        pin_token = next_orch_pending_body_token();
        aura_fiber_root_pending_body(pin_ev, pin_cid, pin_token);
    }
    // Every early return below (quota / BP / tenant / schedule deny,
    // Scheduler::spawn nullptr) releases the pin here; the spawn-success
    // path hands it to the body guard instead.
    struct OrchPendingBodyPinHold : ::aura::core::NoCopy {
        void* ev;
        std::uint64_t token;
        bool handed_off = false;
        ~OrchPendingBodyPinHold() {
            if (!handed_off && ev != nullptr && token != 0)
                aura_fiber_release_pending_body(ev, token);
        }
    } pending_body_pin{{}, pin_ev, pin_token, false};
    // Issue #4280: keep the admitted key on the handle. Name-table put
    // moves `h`; the Scope plane still reads AgentSpec::region_key.
    h.region_key = spec.region_key;
    // Issue #4858: same shared per-attempt failure counter as the spec so a
    // scope join can see a body that raised (recovery fuel), not just a
    // Timeout/Cancelled join result.
    h.body_failure_count = spec.body_failure_count;
    // Issue #3147: persist effective bp_scope_id on the handle so
    // agent_send / emit_keepalive BP arms route to the correct scope
    // gauge (process bucket when empty / "-", scope gauge otherwise).
    // #3015 already auto-fills spec.bp_scope_id from AgentScope at
    // spawn admit for production multi-Scope hosts; this just keeps
    // the resolved value alive past the admit preflight so runtime
    // BP events do not poison the process bucket.
    // Issue #3179: production + bare spawn (no AgentScope, no explicit
    // :bp-scope-id kwarg) must NOT default to the process bucket —
    // a BP storm in tenant A would otherwise soft-reject unrelated
    // bare agents in tenant B via the same process-wide recent gauge
    // (AC1 / AC5). Run the resolver once here (covers both the Aura
    // orch:spawn-agent primitive and direct C++ callers) and keep the
    // resolved value in sync between h and spec so downstream BP arms
    // (agent_send / emit_keepalive) route to the same gauge. Soft /
    // AURA_SANDBOX=off stays zero-cost (resolver returns {} →
    // process bucket, AC2). Explicit :bp-scope-id wins (AC3). Scope
    // path unchanged — #3015 inherit still authoritative, no
    // double-prefix (AC4).
    // Issue #3049: orch admission keys by TLS / parent fiber tenant.
    // Issue #3434: production spawn must stamp Fiber::assigned_tenant_id so
    // the TenantScope resume mandate (#2491/#3275/#2883/#3320) arms on the
    // orch spawn path, not just test-stamped fibers. Resolve tenant:
    // spec.tenant_id → parent fiber assigned_tenant_id → quota TLS tenant.
    // Under production Restricted+MT / Strict+MT, a spawn that still
    // resolves to 0 is denied ("tenant-required", same family as
    // unset-principal); Soft/Off and Restricted/Strict single-tenant
    // keep the legacy zero-cost path (AC4/AC5). Stamp happens after
    // Scheduler::spawn succeeds below.
    // Issue #3672: the tenant ladder resolves BEFORE the bp_scope_id so a
    // bare production spawn aggregates per tenant ("t:<spawn_tenant>")
    // instead of a unique bare:<seq> key per agent — BP admit was dark on
    // the orch:spawn-agent path. Soft / sandbox=off: the resolver still
    // returns {} (process bucket) — spawn_tenant must not bypass Soft.
    auto orch_tenant = aura::core::resource_quota::current_quota_tenant();
    if (orch_tenant == 0 && serve::g_current_fiber)
        orch_tenant = serve::g_current_fiber->assigned_tenant_id();
    std::uint64_t spawn_tenant = spec.tenant_id;
    if (spawn_tenant == 0 && serve::g_current_fiber)
        spawn_tenant = serve::g_current_fiber->assigned_tenant_id();
    if (spawn_tenant == 0)
        spawn_tenant = orch_tenant;
    // Issue #3731: one tenant for fiber preflight, arena charge,
    // reserved_quota_tenant, BP key, and Fiber::assigned_tenant_id.
    // Aura fills spec.tenant_id while quota TLS is often 0 — charging
    // orch_tenant then stamping spawn_tenant made join release the
    // wrong bucket. Prefer spawn_tenant (spec → parent → TLS).
    const auto tenant = spawn_tenant != 0 ? spawn_tenant : orch_tenant;
    h.bp_scope_id = resolve_bare_bp_scope_id(spec.bp_scope_id, spawn_tenant);
    spec.bp_scope_id = h.bp_scope_id;
    // Issue #3943: count this handle against the resolved gauge key so
    // the ~AgentHandle release erases tenant / explicit keys when the
    // last spawn-agent reference drops. Soft: resolver returned {} and
    // the helper no-ops.
    note_scope_bp_gauge_ref(h.bp_scope_id);
    if (!spec.body) {
        g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        return h;
    }
    auto& pq = aura::core::resource_quota::process_resource_quota();
    // Issue #2008 / #2080 / #2159: mailbox keepalive uses a Scheduler-owned
    // helper fiber when attach_mailbox is set; otherwise (attach_mailbox=#f
    // + interval > 0) ProgressClock mode (body `orch:agent-touch` only —
    // no helper fiber).
    const bool want_keepalive = spec.keepalive_interval_ms > 0 && spec.attach_mailbox;
    const bool want_progress_clock = spec.keepalive_interval_ms > 0 && !spec.attach_mailbox;
    // Issue #1880 / #2159: fiber capacity preflight (check only; Scheduler::spawn
    // also consumes). Mailbox keepalive needs body + helper fiber (#2159).
    const std::uint64_t fiber_preflight = want_keepalive ? 2u : 1u;
    // Issue #3049/#3434/#3672: the orch_tenant / spawn_tenant ladder moved
    // above the bp_scope_id resolver (same values, one resolution).
    // Strict / Restricted without AURA_MULTI_TENANT is still
    // single-tenant: tenant 0 is the host/kernel principal. Require a
    // non-zero stamp only when the process is actually multi-tenant
    // (Restricted+MT or Strict+MT). Issue #3220 / #3245 / #3433 / #3467
    // (2026-09-02): the gate used `||` here, which fired the deny on
    // `production + is_strict` alone (single-tenant host kernel,
    // tenant_id=0) and broke the name-table find during pending /
    // directory snapshot tests that explicitly set Strict without
    // setting AURA_MULTI_TENANT. Keep the MT conjunct (AND).
    // Issue #3494: `is_strict()` skipped Restricted+MT (commercial
    // face). `is_sandbox_active()` is Restricted||Strict so both MT
    // production faces deny tenant 0; Soft/Off stays zero-cost.
    const bool tenant_required_gate = production_defaults_active() &&
                                      aura::core::provenance::multi_tenant_env_active() &&
                                      aura::core::sandbox::is_sandbox_active();
    if (tenant_required_gate && spawn_tenant == 0) {
        g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.spawn_tenant_required_total.fetch_add(1, std::memory_order_relaxed);
        h.error = "tenant-required";
        h.deny_class = AgentDenyClass::Other;
        finalize_spawn_quota_reject(h);
        return h;
    }
    // Issue #4017: explicit spec.tenant_id must match the caller principal
    // (parent fiber assigned_tenant_id / quota TLS) unless the caller holds
    // TenantAdmin. Soft/Off / unknown caller (0) skip — preserves C++ tests
    // that stamp tenant_id without a fiber principal (#3672/#3731); Aura
    // prims gate via capability_tenant_id() before reaching here. Deny
    // BEFORE fiber/quota consume (zero side effects on spoof).
    {
        std::uint64_t caller_principal = 0;
        if (serve::g_current_fiber)
            caller_principal = serve::g_current_fiber->assigned_tenant_id();
        if (caller_principal == 0)
            caller_principal = orch_tenant;
        const std::uint64_t requested = spec.tenant_id;
        if (requested != 0 && caller_principal != 0 &&
            !spawn_tenant_principal_allows(requested, caller_principal)) {
            g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
            emit_spawn_tenant_spoof_se(requested, caller_principal);
            h.error = spawn_tenant_spoof_error(requested, caller_principal);
            h.deny_class = AgentDenyClass::Other;
            finalize_spawn_quota_reject(h);
            return h;
        }
    }
    if (auto ferr = pq.check_orchestration_fibers(/*amount=*/fiber_preflight, tenant)) {
        g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.spawn_quota_rejects.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
        pq.orch_resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
        // #1600: align preflight reject with Scheduler::spawn metric surface.
        pq.fiber_spawn_rejected_total.fetch_add(1, std::memory_order_relaxed);
        h.quota_exceeded = true;
        h.deny_class = AgentDenyClass::Quota;
        // Issue #2079: structured quota-reject fields (machine-readable per Agent spec).
        h.quota_dimension = "fibers";
        h.quota_used = ferr->used;
        h.quota_limit = ferr->limit;
        h.retry_after_ms = ::aura::scale::kFifty;
        h.error = "ResourceQuotaExceeded: " + ferr->message;
        // Issue #2155: reserved never set on fiber preflight; assert no-leak.
        finalize_spawn_quota_reject(h);
        return h;
    }
    // Issue #1880: arena + mailbox high-water memory reservation.
    const auto mem_cost = estimate_agent_memory_bytes(spec.mailbox_high_water, spec.attach_mailbox);
    if (auto merr = pq.try_consume_agent_arena(mem_cost, tenant)) {
        g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.spawn_quota_rejects.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
        h.quota_exceeded = true;
        h.deny_class = AgentDenyClass::Quota;
        // Issue #2079: structured quota-reject fields (machine-readable per Agent spec).
        h.quota_dimension = "memory";
        h.quota_used = merr->used;
        h.quota_limit = merr->limit;
        h.retry_after_ms = ::aura::scale::kHundred;
        h.error = "ResourceQuotaExceeded: " +
                  aura::core::resource_quota::ResourceQuotaManager::format_reason(*merr);
        // Issue #2155: try_consume failed ⇒ no permanent arena charge / reserved=0.
        finalize_spawn_quota_reject(h);
        return h;
    }
    h.reserved_memory_bytes = mem_cost;
    h.reserved_quota_tenant = tenant;
    // Issue #2228: mailbox-backpressure admission preflight. When
    // attach_mailbox is requested AND the process-wide BP event count
    // is at/above the configured admit threshold, soft-reject the
    // spawn with the same no-leak contract as #2155 (reserved=0).
    // Preflight runs AFTER the fiber + arena preflights so quota
    // rejects still get the fiber/memory structured fields
    // (quota_dimension = "fibers" / "memory"); BP is a separate
    // admission dimension so Agent frameworks can branch on it.
    if (spec.attach_mailbox) {
        // Issue #2228 / #2398 / #2535 / #2591 / #2633 / #2948:
        // mailbox-BP admit gate via SSOT resolve_bp_threshold.
        //   nullopt → process default; 0 → always reject THIS spawn
        //   (#2591); N>0 → local threshold. Scope id selects the gauge
        //   (load_mailbox_bp_recent) — same helper watch_all uses.
        std::string_view scope_id = spec.bp_scope_id;
        // Issue #3015: "-" is explicit process-bucket opt-in (never a
        // named gauge). Soft / empty stays the process bucket.
        if (scope_id == kBpScopeProcessBucket)
            scope_id = {};
        const auto thr_d = resolve_bp_threshold(spec.bp_admit_threshold, scope_id,
                                                /*policy_zero_means_process_default=*/false);
        g_orch_module_stats.bp_threshold_resolve_total.fetch_add(1, std::memory_order_relaxed);
        const bool scope_active = thr_d.using_scope_gauge;
        const bool override_active = thr_d.override_active;
        const auto threshold = thr_d.threshold;
        // Production + empty scope id: observable process-bucket risk
        // (operators can fail-closed). Soft / sandbox=off: no extra atomic.
        if (scope_id.empty() && production_reclaimed_must_wait()) {
            g_orch_module_stats.spawn_bp_process_bucket_used_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        auto reject_bp = [&](std::uint64_t bp_recent, std::uint64_t thr_limit) {
            g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
            if (scope_active) {
                g_orch_module_stats.spawn_bp_admit_reject_scope_total.fetch_add(
                    1, std::memory_order_relaxed);
            } else if (override_active) {
                g_orch_module_stats.spawn_bp_admit_reject_override_total.fetch_add(
                    1, std::memory_order_relaxed);
            } else {
                g_orch_module_stats.spawn_bp_admit_reject_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            h.quota_exceeded = true;
            h.deny_class = AgentDenyClass::BpAdmit;
            h.quota_dimension = "mailbox-bp";
            h.quota_used = bp_recent;
            h.quota_limit = thr_limit;
            // Issue #4785: hint = remaining quiet window, not a flat 50 ms.
            // thr_limit==0 is the spec override "always reject" (#2591):
            // no window will ever admit, keep the legacy hint.
            h.retry_after_ms = thr_limit == 0 ? std::uint64_t{::aura::scale::kFifty}
                                              : mailbox_bp_admit_retry_after_ms(scope_id);
            h.error =
                "AdmissionRejected: mailbox backpressure (bp_recent=" + std::to_string(bp_recent) +
                " >= threshold=" + std::to_string(thr_limit) +
                " override=" + (override_active ? "true" : "false") + " source=" + thr_d.source +
                ")";
            // Issue #3364: release arena BEFORE clearing reserved_memory_bytes.
            // finalize_spawn_quota_reject only releases when the field is non-zero,
            // so the legacy `h.reserved_memory_bytes = 0; finalize(...)` order made
            // finalize take the no_leak_ok arm WITHOUT releasing — process/tenant
            // Memory quota stayed charged while handle reported clean. rollback_spawn_reservation
            // (Issue #3364 helper) restores the correct order and is reused by
            // the Scheduler::spawn nullptr path below.
            rollback_spawn_reservation(h);
            finalize_spawn_quota_reject(h);
        };
        if (thr_d.always_reject) {
            // #2591 / #2948: spec override=0 → admit off for THIS spawn
            // even when bp_recent=0 (distinct from process env=0 = gate off).
            reject_bp(/*bp_recent=*/0, /*thr_limit=*/0);
            return h;
        }
        if (threshold > 0) {
            // Issue #2398: quiet-period decay; #2633 also decays scope gauges.
            maybe_decay_mailbox_bp_recent();
            // Issue #3804: production overflow cohort — fail-closed typed
            // BpAdmit with distinct deny-detail. Do not load shared
            // overflow.recent (unrelated peers must not cross-admit).
            // Soft/Off: named_scope_bp_on_overflow_cohort is always false.
            if (named_scope_bp_on_overflow_cohort(scope_id)) {
                g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
                // Distinguish from scope-local deny (spawn_bp_admit_reject_scope_total).
                g_orch_module_stats.spawn_bp_scope_overflow_total.fetch_add(
                    1, std::memory_order_relaxed);
                h.quota_exceeded = true;
                h.deny_class = AgentDenyClass::BpAdmit;
                h.quota_dimension = "mailbox-bp-scope-overflow";
                h.quota_used = static_cast<std::uint64_t>(kMailboxBpScopeMapCap);
                h.quota_limit = static_cast<std::uint64_t>(kMailboxBpScopeMapCap);
                h.retry_after_ms = ::aura::scale::kFifty;
                h.error = "AdmissionRejected: mailbox BP scope-map overflow cohort "
                          "(cap=" +
                          std::to_string(kMailboxBpScopeMapCap) +
                          "; deny-detail=mailbox-bp-scope-overflow)";
                rollback_spawn_reservation(h);
                finalize_spawn_quota_reject(h);
                return h;
            }
            // #2948: same load path as watch_all degrade.
            const auto bp_recent = load_mailbox_bp_recent(scope_id);
            if (bp_recent >= threshold) {
                reject_bp(bp_recent, threshold);
                return h;
            }
        }
    }
    // Issue #3777: production schedule-gate-at-spawn preflight.
    // Quota/BP already roll back before fiber+mailbox+name commit; schedule-gate
    // used to deny only at body try_acquire (acq==2 / #3251) leaving husks until
    // join Done-path. Under production defaults, admit_security_schedule before
    // Scheduler::spawn / mailbox attach / name put — same rollback face as BP.
    // Soft/Off: skip entirely (zero-cost; body try_acquire path remains).
    // Body-path ScheduleGate (#3251 deny_storm skip) stays as belt if preflight
    // races a later flap.
    if (production_defaults_active()) {
        const auto sb_mode =
            aura::core::sandbox::g_sandbox_mode_atomic().load(std::memory_order_acquire);
        const auto sched_in =
            make_security_schedule_input_live(sb_mode, /*production_defaults=*/true,
                                              /*soft_mode=*/false, h.bp_scope_id);
        if (auto sched_reason = admit_security_schedule(sched_in); sched_reason.has_value()) {
            // Issue #4444: commit-not-ready denies a new mutate at
            // dispatch, and the #3251 body path still runs the agent.
            // Failing the spawn stores an ok=false handle. Production
            // compact keeps that slot (#3366), so a supervise-batch
            // child never goes idle. deny_storm and the other hard
            // reasons still fail closed before fiber commit.
            const bool commit_not_ready =
                sched_reason->find("security-schedule:commit-not-ready") != std::string::npos;
            if (!commit_not_ready) {
                g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
                h.quota_exceeded = true; // structured admit-reject hash face (#2079/#3251)
                h.deny_class = AgentDenyClass::ScheduleGate;
                h.quota_dimension = "security-schedule";
                h.retry_after_ms = ::aura::scale::kFifty;
                h.error = *sched_reason;
                rollback_spawn_reservation(h);
                finalize_spawn_quota_reject(h);
                return h;
            }
        }
    }
    auto mb = spec.attach_mailbox ? std::make_shared<serve::mf_mailbox::MultiFiberMailbox>(
                                        spec.mailbox_high_water, spec.mailbox_credit)
                                  : nullptr;
    if (mb)
        mb->set_bp_scope_id(h.bp_scope_id);
    auto body = std::move(spec.body);
    auto attach = spec.attach_mailbox;
    // Issue #2080: ProgressClock mode shares the same liveness struct + clock
    // (last_keepalive_us) as MailboxKeepalive, so watch_agent_liveness can use
    // the same staleness check across both modes.
    const auto ka_interval =
        (want_keepalive || want_progress_clock) ? spec.keepalive_interval_ms : 0u;
    std::shared_ptr<AgentLiveness> live;
    if (want_keepalive || want_progress_clock) {
        live = std::make_shared<AgentLiveness>();
        live->interval_ms = ka_interval;
    }
    // Issue #2585: production default coop window under !dev_off.
    // dev_off follows security_defaults.hh convention (AURA_SANDBOX=off).
    // The effective window is what the spawn path installs; default
    // injection (50ms) bumps agent_no_yield_default_applied_total once.
    const char* sb_e = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    const bool dev_off_agent = sb_e && *sb_e && std::string_view(sb_e) == "off";
    const auto spec_max_no_yield_ms = spec.max_no_yield_ms;
    const auto effective_max_no_yield_ms =
        resolve_agent_default_max_no_yield_ms(spec_max_no_yield_ms, dev_off_agent);
    // Issue #2540: coop yield state only when effective window > 0 (zero-cost
    // when off; AC1 of #2540 preserved when opted out via AURA_AGENT_MAX_NO_YIELD_MS=0).
    std::shared_ptr<AgentCoopYield> coop;
    if (effective_max_no_yield_ms > 0) {
        coop = std::make_shared<AgentCoopYield>();
        coop->max_no_yield_ms = effective_max_no_yield_ms;
        coop->last_coop_us.store(orch_now_us(), std::memory_order_relaxed);
        // Issue #2585: count default injection (spec==0 → effective>0).
        if (effective_max_no_yield_ms != spec_max_no_yield_ms) {
            g_orch_module_stats.agent_no_yield_default_applied_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
    const bool register_soft = spec.mutation_boundary;
    // Issue #3014: heap flag so the fiber can mark try_acquire reject
    // after this handle is moved into the name table / caller.
    auto body_acq_rej = std::make_shared<std::atomic<std::uint8_t>>(0);
    h.body_acquire_rejected_slot = body_acq_rej;
    const bool start_fifo = spec.start_fifo;
    // Issue #5053: the Aura spawn prim publishes the handle in the name
    // table AFTER this fiber is scheduled. Without the gate the body can run
    // first and its own name lookup (orch:agent-recv "<own name>") fails
    // with "unknown agent".
    auto publish_gate = spec.publish_gate;
    serve::Fiber* f = sched.spawn(
        [body = std::move(body), mb, attach, live, coop, progress_clock = want_progress_clock,
         register_soft, body_acq_rej, pin_ev = pending_body_pin.ev,
         pin_token = pending_body_pin.token, publish_gate]() mutable {
            // Issue #4725: release the pending-body pin once the body has been
            // applied -- also on the try_acquire skip path and when the
            // closure is no longer live. Declared first so it runs LAST: the
            // pin covers the whole body application, not just its entry.
            struct OrchPendingBodyPinRelease : ::aura::core::NoCopy {
                void* ev;
                std::uint64_t token;
                ~OrchPendingBodyPinRelease() {
                    if (ev != nullptr && token != 0)
                        aura_fiber_release_pending_body(ev, token);
                }
            } pin_release{{}, pin_ev, pin_token};
            // Issue #5053: wait until the caller published the handle (or
            // cancelled the spawn). The wait is bounded: a caller that never
            // releases the gate must not hang the body.
            if (publish_gate) {
                const auto deadline = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(::aura::scale::kTwoThousand);
                while (publish_gate->state.load(std::memory_order_acquire) ==
                       static_cast<int>(AgentPublishGate::State::Waiting)) {
                    if (std::chrono::steady_clock::now() >= deadline)
                        break;
                    std::this_thread::sleep_for(std::chrono::microseconds(::aura::scale::kFifty));
                }
                if (!publish_gate->run())
                    return; // cancelled spawn: the body never runs
            }
            // Issue #2540: register fiber-local coop state for agent_poll().
            struct CoopReg {
                std::uint64_t fid = 0;
                explicit CoopReg(const std::shared_ptr<AgentCoopYield>& c) {
                    if (!c || !serve::g_current_fiber)
                        return;
                    fid = serve::g_current_fiber->id();
                    register_agent_coop(fid, c);
                    c->last_coop_us.store(orch_now_us(), std::memory_order_relaxed);
                }
                CoopReg(const CoopReg&) = delete;
                CoopReg& operator=(const CoopReg&) = delete;
                CoopReg(CoopReg&&) = delete;
                CoopReg& operator=(CoopReg&&) = delete;
                ~CoopReg() { unregister_agent_coop(fid); }
            } coop_reg(coop);
            // The body can migrate; keep the fiber value, not a TLS address.
            serve::Fiber* const attached_fiber = attach && mb ? serve::g_current_fiber : nullptr;
            if (attached_fiber) {
                mb->attach(attached_fiber);
                // Issue #3942: covers the pre-first-instruction steal —
                // the on_steal_complete walk skipped it (null mailbox at
                // steal time); re-run the revalidation now that this
                // fiber is bound, before the body can consume anything.
                maybe_revalidate_held_ref_after_attach(*mb);
            }
            // Issue #2080: ProgressClock mode — seed last_keepalive_us at body
            // entry so watch_agent_liveness has a baseline even if the body
            // never calls `orch:agent-touch`. MailboxKeepalive mode seeds the
            // same clock from emit_keepalive (#2008 / #2159 helper fiber).
            // Issue #3954: always seed body_progress_us when liveness exists
            // (helper emit must not stamp this clock).
            if (live) {
                const auto t0 = orch_now_us();
                live->body_progress_us.store(t0, std::memory_order_release);
                if (progress_clock) {
                    live->last_keepalive_us.store(t0, std::memory_order_release);
                    g_orch_module_stats.last_keepalive_us.store(t0, std::memory_order_relaxed);
                }
            }
            // Issue #1880 / #2118: try_acquire mutation boundary when Evaluator
            // is bound. On fiber: soft-registers per-fiber depth when
            // mutation_boundary is true (default) so steal/GC see the window;
            // mutation_boundary=false keeps pure-reasoning zero-cost (AC2).
            // On reject: skip body (typed quota path already recorded); no panic.
            // Issue #2006: provenance closed-loop only after a successful body
            // that actually entered the acquire path — reject must not call
            // aura_evaluator_post_resume_refresh or bump provenance counters.
            const int acq = aura_orch_agent_body_try_acquire_ex(register_soft ? 1 : 0);
            if (acq == 0) {
                g_orch_module_stats.agent_body_try_acquire_ok_total.fetch_add(
                    1, std::memory_order_relaxed);
                body();
                aura_orch_agent_body_release_guard();
                // Issue #1879: after successful agent body, force StableNodeRef
                // provenance validation + auto pin/refresh + linear ownership
                // probe so COW / steal / GC cannot leave dangling refs for join.
                orch_agent_body_exit_provenance();
            } else {
                // Issue #3014 / #3251: per-handle reject class (join hash).
                // acq==2 schedule-gate; else try-acquire. Success path does not store.
                if (body_acq_rej) {
                    const auto cls =
                        (acq == 2) ? AgentDenyClass::ScheduleGate : AgentDenyClass::TryAcquire;
                    body_acq_rej->store(static_cast<std::uint8_t>(cls), std::memory_order_release);
                }
                g_orch_module_stats.agent_body_try_acquire_rejects_total.fetch_add(
                    1, std::memory_order_relaxed);
                g_orch_module_stats.resource_quota_rejects_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            // Issue #2008: signal keepalive helper to stop.
            if (live)
                live->body_done.store(true, std::memory_order_release);
            if (attached_fiber)
                mb->detach(attached_fiber);
        },
        2uz * ::aura::scale::kOneK * ::aura::scale::kOneK, start_fifo);
    if (!f) {
        // Issue #1600 / #2155: Scheduler::spawn returns nullptr on fiber
        // ResourceQuota after arena was already reserved — must release
        // before return so agent_arena_usage_bytes does not leak under storms.
        // Issue #3364: use the shared rollback helper (replaces the inline
        // `pq.release_agent_arena + zero fields` sequence so BP / nullptr /
        // schedule-gate-at-spawn (#3777) share one release path).
        rollback_spawn_reservation(h);
        g_orch_module_stats.spawn_failures.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.spawn_quota_rejects.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
        h.quota_exceeded = true;
        h.deny_class = AgentDenyClass::Quota;
        // Issue #2079: structured quota-reject fields (Scheduler::spawn nullptr
        // mirrors the fiber preflight reject; we snapshot current quota state).
        h.quota_dimension = "fibers";
        h.quota_used = pq.used(aura::core::resource_quota::Dimension::Fibers);
        h.quota_limit = pq.limit(aura::core::resource_quota::Dimension::Fibers);
        h.retry_after_ms = ::aura::scale::kFifty;
        h.error = "ResourceQuotaExceeded: fibers quota exceeded";
        finalize_spawn_quota_reject(h);
        return h;
    }
    // Issue #4725: a fiber exists, so the body guard owns the release now.
    pending_body_pin.handed_off = true;
    // Issue #3942: NOTE — an earlier cut bound the fiber's primary
    // mailbox here (right after Scheduler::spawn returned) so the
    // steal-complete walk would see it. That shape wrote the fiber's
    // mailbox member from the spawner thread while the fiber could
    // already be running on a worker (data race; observed as a SIGSEGV
    // in test_scope_join_tree_visibility). The revalidation now runs at
    // body entry instead — see maybe_revalidate_held_ref_after_attach
    // and the attach-time call below.
    h.fiber = f;
    h.id = f->id();
    h.mailbox = mb;
    // Issue #4639: record the caller's scope for this fiber. The agent
    // body detaches its mailbox when the body ends (MultiFiberMailbox::
    // detach clears the fiber's primary-mailbox back-pointer), so a
    // later caller that resolved its bp_scope_id from the mailbox fell
    // back to the PROCESS bucket and a sibling scope's starve throttle
    // denied it. The registry keeps the caller's own scope resolvable
    // while the agent lives.
    serve::mf_mailbox::register_caller_scope(h.id, mb);
    h.ok = true;
    // Issue #3434: stamp the resolved tenant (spec / parent / quota TLS)
    // on the production spawn path so the TenantScope resume mandate
    // (#2491/#3275/#2883/#3320) arms without a test-harness setter.
    // Soft/Off / legacy single-tenant with tenant 0 stays unstamped
    // (AC4/AC5 — resume hook no-op, zero extra lock).
    if (spawn_tenant != 0)
        f->set_assigned_tenant_id(spawn_tenant);
    h.keepalive_interval_ms = ka_interval;
    h.liveness = live;
    h.max_no_yield_ms = effective_max_no_yield_ms;
    h.coop = std::move(coop);
    // Issue #2925: producer BP budget (0 = off). Spec wins; env fallback.
    h.producer_bp_budget = resolve_producer_bp_budget(spec.producer_bp_budget);
    h.consecutive_bp_count = 0;
    h.producer_throttled = false;
    h.last_producer_bp_us = 0;
    g_orch_module_stats.agents_spawned.fetch_add(1, std::memory_order_relaxed);
    g_orch_module_stats.agents_active.fetch_add(1, std::memory_order_relaxed);
    h.agents_active_held = true; // Issue #4097: one-shot; Done-path releases
    // Issue #2008 / #2159: optional Scheduler-owned keepalive helper fiber
    // (mailbox-native pulses). Fiber-native so cancel/GC/steal share the agent
    // lifecycle; shared_ptr keeps MultiFiberMailbox + AgentLiveness alive across
    // steals. Helper must not assume g_current_fiber is the agent body — emit
    // uses mailbox only (no attach, no Evaluator apply). Default path zero-cost.
    // Issue #2783: capture body Fiber* so helper exits when body is
    // hard-reclaimed (#2227) — otherwise helper_stop-only park + non-yielding
    // body leaves the helper alive forever after JoinStatus::Reclaimed.
    if (want_keepalive && mb && live) {
        const auto agent_id = h.id;
        const auto interval = ka_interval;
        auto mb_keep = mb; // shared ownership with handle + helper
        auto live_keep = live;
        // Issue #3147: capture effective scope at spawn (handle may move).
        const auto ka_bp_scope = h.bp_scope_id;
        serve::Fiber* body_ptr = f; // non-owning; body outlives helper or is reclaimed
        serve::Fiber* helper =
            sched.spawn([mb_keep, live_keep, agent_id, interval, body_ptr, ka_bp_scope]() {
                if (!mb_keep || !live_keep)
                    return;
                // Immediate first pulse (same as host-thread path #2008).
                (void)emit_keepalive(*mb_keep, agent_id, live_keep.get(), ka_bp_scope);
                // Stay alive until body_done / body reclaimed / cancel.
                // helper_stop only suppresses further emits so supervisors can
                // age the clock for stall detection without the helper fiber
                // completing while the body is still running (Done trampoline
                // under multi-worker steal races mailbox attachers on the body).
                // Issue #2783: body is_reclaimed() is a hard exit — body will
                // never write again / never set body_done from the body path.
                const auto interval_ms = std::max<std::uint32_t>(1, interval);
                // Issue #5526: the deadline park is a win for long intervals.
                // Short intervals (tests / 10 ms-class heartbeats) keep the
                // legacy 1 ms yield sleep so the helper stays on its spawning
                // worker instead of round-robining a deadline requeue onto a
                // busy body's worker.
                const bool park_ok = interval_ms >= ::aura::scale::kHundred;
                auto next_emit =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
                bool exited_on_reclaim = false;
                // Fiber identity is invariant across migration; a cached TLS address is not.
                serve::Fiber* const migration_fiber = serve::g_current_fiber;
                while (!live_keep->body_done.load(std::memory_order_acquire)) {
                    if (migration_fiber && migration_fiber->is_cancel_requested())
                        break;
                    // Issue #2783: hard-reclaim of body → leave helper loop.
                    if (body_ptr && body_ptr->is_reclaimed()) {
                        exited_on_reclaim = true;
                        break;
                    }
                    // Issue #5526: park on the scheduler deadline instead of
                    // fiber_sleep_ms(1) yield-spinning. The helper has no
                    // eventfd waker; a bounded slice keeps body_done /
                    // helper_stop / reclaim observation within 100 ms while
                    // cutting the switch rate from ~1 kHz to <=10 Hz.
                    if (migration_fiber && park_ok && migration_fiber->deadline_park_supported()) {
                        const auto now_park = std::chrono::steady_clock::now();
                        long long wait_ms = ::aura::scale::kHundred;
                        if (now_park < next_emit) {
                            wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          next_emit - now_park)
                                          .count();
                        }
                        wait_ms = std::clamp<long long>(wait_ms, 1, ::aura::scale::kHundred);
                        // State Waiting before arming the deadline (see
                        // Scheduler::wait_fd).
                        migration_fiber->set_state(serve::FiberState::Waiting);
                        migration_fiber->set_park_deadline_ms(static_cast<int>(wait_ms));
                        serve::Fiber::yield(serve::YieldReason::BlockingIO);
                        migration_fiber->clear_park_deadline();
                    } else {
                        fiber_sleep_ms(1);
                    }
                    if (live_keep->body_done.load(std::memory_order_acquire))
                        break;
                    if (migration_fiber && migration_fiber->is_cancel_requested())
                        break;
                    if (body_ptr && body_ptr->is_reclaimed()) {
                        exited_on_reclaim = true;
                        break;
                    }
                    // helper_stop: park without emit (stall-sim / join signal)
                    // while body is still live. Once body_done is set (join_agent)
                    // the while condition exits; once reclaimed, branch above exits.
                    if (live_keep->helper_stop.load(std::memory_order_acquire))
                        continue;
                    const auto now = std::chrono::steady_clock::now();
                    if (now < next_emit)
                        continue;
                    (void)emit_keepalive(*mb_keep, agent_id, live_keep.get(), ka_bp_scope);
                    next_emit = now + std::chrono::milliseconds(interval_ms);
                }
                if (exited_on_reclaim) {
                    g_orch_module_stats.keepalive_helper_reclaim_exit_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            });
        if (helper) {
            h.keepalive_helper = helper;
            h.keepalive_active = true;
            g_orch_module_stats.keepalive_helpers_spawned.fetch_add(1, std::memory_order_relaxed);
        } else {
            // Body still runs; keepalive disabled for this agent.
            g_orch_module_stats.keepalive_helper_spawn_fail.fetch_add(1, std::memory_order_relaxed);
            h.keepalive_interval_ms = 0;
            h.keepalive_active = false;
            h.keepalive_helper = nullptr;
        }
    }
    return h;
}
// Issue #1880 / #2009: release spawn-time memory reservation (idempotent,
// zero-cost after first call). Safe under concurrent join + scope exit:
// first caller zeros reserved_memory_bytes; second is a no-op.
inline void release_agent_memory_reservation(AgentHandle& h) noexcept {
    h.release_reservation_if_any();
}
// Issue #2661: P0(orch/fiber) Reclaimed resource safety — single
// post-join cleanup protocol. Mirrors the JoinStatus::Reclaimed
// contract (#2467) at the orch layer. The body may still be running
// under a non-yielding tight loop; joiner MUST NOT free body-stack
// owned objects on that path. Only global-table pointers (mailbox
// attach, EnvFrame slots) are safe to drop — the Fiber dtor /
// note_body_exit_if_reclaimed pair still-running gauge handles the
// rest when the body actually returns. On Ok / Timeout / Cancelled
// (body Done) the full cleanup (detach mailbox, release reservation,
// name-table drop via scope dtor) runs as before.
//
// Mailbox detach: MultiFiberMailbox::detach(fiber) clears the
// attach pointer from the global mailbox table (#2498 sibling
// contract). On Reclaimed we SKIP this — the body may still post
// messages; a premature detach leaves a dangling pointer on a
// published mailbox. The body itself (or ~Fiber) performs the
// detach once it stops running.
//
// Reservation release: deferred on Reclaimed — reserved_memory_bytes
// stays non-zero until the body exits so the arena quota gauge is
// not under-counted.
//
// Name-table drop: handled by ~AgentHandle / scope dtor (#2082 /
// #2155) — idempotent with this helper, so calling release here on
// the Reclaimed path is a no-op via ~AgentHandle (the reservation
// stays held; the dtor will release on actual fiber exit).
//
// Soft / sandbox=off: gates unchanged; soft paths always use the
// Ok / Timeout / Cancelled branch since joiners in unit tests
// force Reclaimed only via non-yielding tight loops.
// Forward decl — join_keepalive_helper defined below; Reclaimed cleanup
// path may call it (#2783 defense in depth).
inline void join_keepalive_helper(AgentHandle& h,
                                  std::uint64_t drain_ms = kDefaultKeepaliveHelperDrainMs) noexcept;
// Issue #2885: per-join still-running SLA on the Reclaimed path. The Aura
// (orch:agent-join) hash surfaces still-running / reclaim-age-ms /
// deferred-cleanup keys only when status=reclaimed (zero-cost on other paths
// per AC2; AC3 preserves #2661 mechanics — global-table only, no body-stack
// free). The C++ helper itself stays unchanged; the per-Fiber timestamps and
// still-running flag live in Fiber (#2397 / #2636 lineage) and are read by
// the Aura surface at join return.
//
// Issue #2945: Reclaimed join hash also surfaces reservation-held
// (reserved_memory_bytes != 0) and mailbox-held (mailbox != nullptr) so
// Agents branch cleanup / quota policy from the hash alone without
// polling C++ residual state. complete_agent_join_cleanup Reclaimed
// branch still skips release_agent_memory_reservation / mailbox->detach
// (#2661 preserved). Keys absent on Ok / Timeout / Cancelled (#2885 AC2).
// Issue #4097 / #4299: shared saturating agents_active decrement. Called
// once per held one-shot — either from release_agents_active_once (the
// handle still owns it) or at the Fiber Done/reap edge when the one-shot
// was transferred to a still-live body before the handle was dropped.
inline void release_agents_active_decrement_once() noexcept {
    auto cur = g_orch_module_stats.agents_active.load(std::memory_order_relaxed);
    for (;;) {
        const auto next = cur > 0 ? cur - 1 : 0;
        if (g_orch_module_stats.agents_active.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_relaxed))
            break;
    }
}
// Issue #4097: agents_active is spawn − released. Reclaimed / must-wait
// keeps the +1. Done-path cleanup (body done, reservation released)
// subtracts once. A retry on an already-released slot is a no-op.
inline void release_agents_active_once(AgentHandle& h) noexcept {
    if (!h.agents_active_held)
        return;
    h.agents_active_held = false;
    release_agents_active_decrement_once();
}
// Issue #4299: live-abandon transfer. The two live-abandon writers
// (maybe_force_recycle_reclaimed_slot live arm / abandon_reclaimed
// Timeout arm) drop the only AgentHandle while the body is still live;
// agents_active_held would die with it and agents_active would climb for
// the process lifetime (release_agents_active_once is only reached from
// a Done-path cleanup). Move the one-shot onto the Fiber instead: the
// gauge stays held until on_fiber_done / reap_orphans_now consumes it.
// The handle flag is cleared so a later ~AgentHandle cannot double-drop.
inline void transfer_agents_active_oneshot_to_fiber(AgentHandle& h) noexcept {
    if (!h.agents_active_held || !h.fiber)
        return;
    h.fiber->set_agents_active_oneshot_transferred();
    h.agents_active_held = false;
}
// Forward decl — cancel_and_drain_fiber is defined below (join_agent
// area). The live-abandon writers above call it with drain_ms=0
// (request_cancel + note_orphan_fiber) so the still-live body is handed
// to the Scheduler orphan reaper instead of leaking off the name-table.
inline void cancel_and_drain_fiber(serve::Fiber* f, std::uint64_t drain_ms) noexcept;
// Issue #4393: AgentNameTable::put refused this fresh spawn (pending
// race or a still-running occupant). The handle was not stored. Transfer
// the agents_active one-shot onto the Fiber (#4299) and cancel it so
// on_fiber_done consumes the gauge. This handle's reservation is
// released; the occupant's reservation stays because put did not
// move-assign. #2661: no body-stack free.
inline void release_refused_spawn(AgentHandle& h) noexcept {
    if (h.fiber && !h.fiber->is_done()) {
        if (h.agents_active_held)
            transfer_agents_active_oneshot_to_fiber(h);
        cancel_and_drain_fiber(h.fiber, /*drain_ms=*/0);
    } else if (h.agents_active_held) {
        release_agents_active_once(h);
    }
    if (h.mailbox && h.fiber)
        h.mailbox->detach(h.fiber);
    // Issue #4639: the spawn was refused - the fiber never owned a
    // caller scope, so drop the registry entry again.
    serve::mf_mailbox::unregister_caller_scope(h.id);
    h.mailbox.reset();
    h.release_reservation_if_any();
    h.ok = false;
    h.id = 0;
}
inline void complete_agent_join_cleanup(AgentHandle& h, serve::JoinResult jr) noexcept {
    if (jr.status == serve::JoinStatus::Reclaimed) {
        // Defer path: global tables only, never body-stack.
        if (h.fiber)
            h.fiber->release_orphan_roots();
        // Issue #2783: defense in depth — join_agent already joins the
        // helper before this call, but if a caller routes Reclaimed
        // cleanup without join_keepalive_helper, drain residual helper.
        if (h.keepalive_helper)
            join_keepalive_helper(h, kDefaultKeepaliveHelperDrainMs);
        h.reclaimed_deferred_cleanup = true; // Issue #2924: wait_reclaimed_body gate
        g_orch_module_stats.join_reclaimed_deferred_cleanup_total.fetch_add(
            1, std::memory_order_relaxed);
        return;
    }
    // Done / cooperative end (Ok / Timeout / Cancelled / Invalid):
    // full cleanup. Idempotent with the body-exit / dtor pair —
    // second caller is a no-op.
    if (h.mailbox && h.fiber)
        h.mailbox->detach(h.fiber);
    // Issue #4639: the agent ended - the fiber no longer resolves a
    // caller scope, so drop the registry entry (the schedule gate falls
    // back to the process bucket again, as before the registry existed).
    serve::mf_mailbox::unregister_caller_scope(h.id);
    release_agent_memory_reservation(h);
    // Issue #4097: only a finished body drops the live gauge. A fiber
    // that is still running stays counted until a later Done-path.
    if (!h.fiber || h.fiber->is_done())
        release_agents_active_once(h);
    h.reclaimed_deferred_cleanup = false; // Issue #2924: Done path completed
    // Issue #3467: Done-path cleanup is the name-reuse gate. Hosts
    // check must_wait_reclaimed || reclaimed_deferred_cleanup before
    // put; leaving must_wait set after wait_reclaimed_body completed
    // blocked same-name put after cleanup.
    h.must_wait_reclaimed = false;
    h.quota_recycled_pending = false; // #3841: Done-path is fully cleaned
    // Issue #3931: drop unique bare:N gauge so 256 naked spawns cannot
    // overflow a later named as:N admit. Named / tenant keys stay.
    maybe_erase_bare_bp_gauge(h.bp_scope_id);
    // Name-table drop: deferred to ~AgentHandle / scope dtor
    // (idempotent with this helper).
}
// Issue #3529: production reclaim-stuck timeout. Soft callers must not
// reach getenv (zero extra). Default 60s; AURA_RECLAIMED_QUOTA_TIMEOUT_MS
// overrides (0 = immediately eligible, soak/unit).
[[nodiscard]] inline std::uint64_t reclaimed_quota_timeout_ms() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_RECLAIMED_QUOTA_TIMEOUT_MS);
    if (!e || *e == '\0')
        return kReclaimedQuotaTimeoutMsDefault;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(e, &end, 10);
    if (end == e)
        return kReclaimedQuotaTimeoutMsDefault;
    return static_cast<std::uint64_t>(v);
}
[[nodiscard]] inline std::uint64_t reclaimed_age_ms(const serve::Fiber* f) noexcept {
    if (!f)
        return 0;
    const auto start = f->mark_reclaimed_steady_clock_ns();
    if (start <= 0)
        return 0;
    const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    if (now <= start)
        return 0;
    return static_cast<std::uint64_t>(now - start) / 1000000ULL;
}
[[nodiscard]] inline bool reclaimed_quota_stuck_past_timeout(const serve::Fiber* f) noexcept {
    return reclaimed_age_ms(f) >= reclaimed_quota_timeout_ms();
}
// Issue #3564: production Reclaimed quota recycle without ~AgentHandle.
// Aura name-table / Scope hold the handle until Evaluator drain /
// tree_settled drop, so #3529's dtor arm never runs. Call from find/put
// (and keep dtor / ensure as #3529). Quota only — no body-stack free
// (#2661), no mailbox detach while !is_done(). Pending flags stay so
// wait_reclaimed_body still finds the name and #3467 same-name put
// stays denied. Soft / Off: two bool loads then production gate (no
// getenv). Live (flags false) find is two bools, no atomic.
[[nodiscard]] inline bool maybe_force_release_reclaimed_quota(AgentHandle& h) noexcept {
    if (!h.reclaimed_deferred_cleanup && !h.must_wait_reclaimed)
        return false;
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    if (!h.fiber || h.fiber->is_done() || h.reserved_memory_bytes == 0)
        return false;
    if (!reclaimed_quota_stuck_past_timeout(h.fiber))
        return false;
    g_orch_module_stats.reclaimed_quota_force_released_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
    h.release_reservation_if_any();
    // Issue #3841: quota only — pending flags stay. Mark recycled so
    // hosts / abandon can see quota-gone-but-cleanup-owed (must_wait
    // must NOT be cleared by callers as "cleaned").
    h.quota_recycled_pending = true;
    return true;
}
// Issue #3598: same-plane retire predicate shared by the name-table and
// Scope planes. A slot is reclaimable-clean when the Done-path cleanup has
// run (neither pending flag set), the body is gone (fiber null or done),
// and no arena reservation is held (reserved_memory_bytes == 0 — the
// reservation pins the slot until the Done-path join releases it, so a
// done-but-not-yet-joined agent stays resolvable). Pending slots never
// match (#3467 — wait_reclaimed_body still resolves the name); live slots
// never match. Cost: two bool loads + fiber-null check + one is_done load
// — no new atomic, no getenv (AC3).
// Issue #4854: release a settled handle's Scheduler Fiber object.
//
// #3905 keeps every spawned Fiber in Scheduler::owned_fibers_ until
// ~Scheduler because a Reclaimed-pending AgentHandle may still answer by
// name. Once the handle is Done-path-cleaned (is_done, no must_wait /
// deferred flags) and its mailbox is detached, that Fiber* is unreachable
// from the name table / handles_ / directory / join planes. Holding the
// object is then pure retention: a long-running orch host paid a Fiber
// object plus its heap bookkeeping per spawn-agent / scope-spawn forever
// (the #4854 linear RSS growth).
//
// Nulls h.fiber only when the scheduler accepted the retire; a refused
// retire (live body, attached mailbox, foreign scheduler) leaves the
// handle untouched so a later settle can retry. Never frees early (#2661).
[[nodiscard]] inline bool retire_settled_handle_fiber(AgentHandle& h) noexcept {
    if (h.fiber == nullptr)
        return false;
    if (!h.fiber->is_done())
        return false;
    if (h.must_wait_reclaimed || h.reclaimed_deferred_cleanup)
        return false;
    if (h.fiber->mailbox() != nullptr)
        return false;
    serve::Fiber* f = h.fiber;
    serve::Scheduler* sched = f->owner_sched();
    if (sched == nullptr)
        return false;
    if (!sched->retire_done_fiber(f))
        return false;
    h.fiber = nullptr;
    h.id = 0;
    return true;
}
[[nodiscard]] inline bool slot_is_reclaimable_clean(const AgentHandle& h) noexcept {
    // Issue #4756: an import proxy is never a reclaimable clean ghost. It
    // reserves nothing and only *observes* the source-owned fiber, so a
    // done body is its normal liaison state — not a Done-path-cleaned
    // owner slot. #3598's find-retire erased the proxy slot and turned the
    // #4026 recv typed deny into `orch:agent-recv: unknown agent` (a
    // RefError, not the deny hash) whenever the source body had finished
    // first, and it dereferenced the borrowed fiber after the source could
    // retire it. Keep the proxy slot until the owning Evaluator drains it.
    if (h.import_proxy)
        return false;
    if (h.must_wait_reclaimed || h.reclaimed_deferred_cleanup)
        return false;
    if (h.fiber && !h.fiber->is_done())
        return false;
    return h.reserved_memory_bytes == 0;
}
// Issue #3805: abandon / force-recycle live-body husk. Pending flags are
// already cleared and the name/mailbox arms have run, but the body may
// still be live (#2661 — never free body-stack here). Distinct from
// slot_is_reclaimable_clean (body done). Cost: two bool loads + fiber /
// mailbox / name checks — no new atomic, no getenv. Soft never produces
// this shape via force-recycle (production gate); the predicate is still
// shape-based so a defensive retire stays correct if a host called
// abandon_reclaimed under production and then flipped Soft mid-session.
[[nodiscard]] inline bool slot_is_abandoned_live(const AgentHandle& h) noexcept {
    if (h.must_wait_reclaimed || h.reclaimed_deferred_cleanup)
        return false;
    if (!h.fiber || h.fiber->is_done())
        return false;
    if (h.reserved_memory_bytes != 0)
        return false;
    // Abandon shape markers (force-recycle live arm / abandon_reclaimed
    // Timeout): name cleared + mailbox detach/reset.
    return h.name.empty() && !h.mailbox;
}
// Issue #4393: still-running occupant. Distinct from the #3805 abandon
// husk (that retires) and from Reclaimed-pending (#3467/#3497). Cost:
// the abandon predicate plus ok / fiber / is_done — no new atomic.
[[nodiscard]] inline bool slot_is_live_running(const AgentHandle& h) noexcept {
    if (slot_is_abandoned_live(h))
        return false;
    return h.ok && h.fiber && !h.fiber->is_done();
}
// Issue #4645: owner-drop close. Three production reclaim writers detach
// the source fiber and then drop the source shared_ptr WITHOUT closing the
// mailbox: abandon_reclaimed (Timeout arm), maybe_force_recycle_reclaimed_
// slot (live arm) and the live-Reclaimed ~AgentHandle cleanup arm. The
// mailbox OBJECT survives — an import proxy still
// holds the very same shared_ptr — so a later proxy agent_send /
// agent_ask still pushes Ok into a queue that has no consumer left: the
// source handle is gone (the name retires as slot_is_abandoned_live) and
// the proxy recv is a typed deny (#4026). Close the mailbox on the
// owner-drop edge so that later push is PushStatus::Closed — the Aura
// hash surfaces status=closed with the EXISTING deny-class 'closed' and
// the queued messages are dropped by the existing close() contract
// (#2972). Only the three owner-drop writers call this: the Done-path
// (detach WITHOUT reset) keeps the mailbox open because the source still
// owns it, so the liaison send/recv face stays Ok (#4026 / #4139).
inline void close_owner_dropped_mailbox(AgentHandle& h) noexcept {
    if (!h.mailbox)
        return;
    // Issue #4002: a production close detaches live attachers so
    // Fiber::mailbox_ cannot dangle after the owner drops the mailbox.
    h.mailbox->close();
    h.mailbox.reset();
}
// Issue #3644: second recycle for Reclaimed slots that survived the
// #3564 quota-only arm. Runs on the same resolution planes (name-table
// find / put walk, Scope find) with an ordering contract, not a flag:
//   - body already done (join missed the Done-path — pending flags set,
//     is_done()): full complete_agent_join_cleanup(Ok) — mailbox detach
//     + reservation release + both pending flags cleared, so the slot
//     retires clean (slot_is_reclaimable_clean) and same-name put is a
//     fresh insert. First visit — #3564's helper never touches done
//     bodies (is_done() guard), so no #3564 AC sees this arm. #2661:
//     a done body has no live stack to free.
//   - body still live: requires reserved_memory_bytes == 0, i.e. the
//     #3564 quota arm already ran on an earlier visit. First visit with
//     quota held returns false so #3564 keeps its exact semantics
//     (quota released, flags stay, #3467 deny stays). On the later
//     visit this is the abandon_reclaimed (#3334) mailbox + name arms:
//     detach + reset mailbox, release reservation (no-op), clear name
//     + both pending flags — #3805 retires the map key on the next
//     find/put (erase + fresh insert; never move-assign over the live
//     fiber), wait_reclaimed on the abandoned slot goes Invalid.
//     Body-stack never freed (#2661);
//     clearing reclaimed_deferred_cleanup keeps ~AgentHandle from
//     re-counting under-account (same reason #3334 clears it).
//   - Soft / Off / not stuck / no pending flags: no-op (false).
// Counters (no new query key): the done arm bumps
// reclaimed_quota_force_released_total (the cleanup releases the
// reservation); the live arm bumps reclaimed_abandon_total (identical
// outcome to an explicit abandon_reclaimed Timeout).
[[nodiscard]] inline bool maybe_force_recycle_reclaimed_slot(AgentHandle& h) noexcept {
    if (!h.reclaimed_deferred_cleanup && !h.must_wait_reclaimed)
        return false;
    if (!aura::compiler::typed_audit::production_defaults_active())
        return false;
    if (!reclaimed_quota_stuck_past_timeout(h.fiber))
        return false;
    if (h.fiber && h.fiber->is_done()) {
        serve::JoinResult done_jr;
        done_jr.status = serve::JoinStatus::Ok;
        complete_agent_join_cleanup(h, done_jr);
        g_orch_module_stats.reclaimed_quota_force_released_total.fetch_add(
            1, std::memory_order_relaxed);
        return true;
    }
    // Issue #3968: first post-timeout find is the live abandon arm even
    // when quota is still held. Two-visit (quota then mailbox) left
    // name+mailbox parked until a second resolve. Keep #2661 (no stack
    // free). Same-name put after this visit is a fresh insert (#3467
    // deny only while pending flags stay).
    if (h.reserved_memory_bytes != 0) {
        g_orch_module_stats.reclaimed_quota_force_released_total.fetch_add(
            1, std::memory_order_relaxed);
        h.release_reservation_if_any();
        h.quota_recycled_pending = true;
    }
    // Issue #4299: hand the still-live abandoned body to the reaper
    // (request_cancel + note_orphan_fiber) and transfer the agents_active
    // one-shot onto the Fiber before the name/handle are dropped. The
    // #3805 name-table/scope retire that follows owns the residual Fiber
    // via the Scheduler orphan list, not the handle.
    if (h.fiber && !h.fiber->is_done()) {
        if (h.agents_active_held)
            transfer_agents_active_oneshot_to_fiber(h);
        cancel_and_drain_fiber(h.fiber, /*drain_ms=*/0);
    }
    if (h.mailbox && h.fiber)
        h.mailbox->detach(h.fiber);
    // Issue #4645: the owner drops the mailbox here — close it first so a
    // stale import proxy cannot push into a queue that has no consumer.
    close_owner_dropped_mailbox(h);
    h.release_reservation_if_any();
    h.name.clear();
    h.must_wait_reclaimed = false;
    h.reclaimed_deferred_cleanup = false;
    h.quota_recycled_pending = false; // #3841: abandon-shape settles recycle
    g_orch_module_stats.reclaimed_abandon_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Issue #3012: ~AgentHandle / move-assign finish after Reclaimed.
// If the body has exited, run Done-path cleanup (mailbox detach +
// reservation). Always release reservation so a host that never
// waited cannot leak quota. Does not free body-stack while the
// fiber is still running (#2661).
inline void AgentHandle::finish_reclaimed_cleanup_on_dtor() noexcept {
    // Issue #4590: value snapshots are inert (the handles_ row owns
    // cleanup; see ~AgentHandle).
    if (value_snapshot) {
        return;
    }
    if (reclaimed_deferred_cleanup && fiber && fiber->is_done()) {
        serve::JoinResult done_jr;
        done_jr.status = serve::JoinStatus::Ok;
        complete_agent_join_cleanup(*this, done_jr);
    }
    // Issue #3297: bump under-account counter BEFORE unconditional
    // release_reservation_if_any() when the body may still run under
    // production posture (reclaimed_deferred_cleanup && fiber &&
    // !fiber->is_done() && production_defaults_active()).
    // Production-gated to match #3297 acceptance "Soft / Off 零行为变化 /
    // 无新 atomic": Soft / Off paths stay zero. Soft / body-already-exit /
    // explicit wait_reclaimed_ms paths stay zero by the gate condition
    // (production-off OR fiber done).
    if (reclaimed_deferred_cleanup && fiber && !fiber->is_done() &&
        aura::compiler::typed_audit::production_defaults_active()) {
        g_orch_module_stats.reclaimed_dtor_under_account_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        // Issue #4326: third live-Reclaimed writer (~AgentHandle). #4299
        // covered abandon_reclaimed / maybe_force_recycle_reclaimed_slot;
        // a scope-member dtor / drain_for_cleanup that skips both still
        // drops the handle with agents_active_held set and the body live,
        // so agents_active would climb for the process lifetime (the
        // Done-path release lives in complete_agent_join_cleanup, already
        // returned Reclaimed). Transfer the one-shot onto the Fiber before
        // the handle dies: on_fiber_done / reap_orphans_now then consumes
        // it (consume_agents_active_oneshot). Soft/Off unchanged (arm
        // gate). #2661: no body-stack free.
        if (agents_active_held) {
            transfer_agents_active_oneshot_to_fiber(*this);
        }
        // Issue #3529 / #3564: recycle when reclaim-stuck ≥ timeout.
        // Soft skipped by the production gate (no getenv). #2661
        // body-stack is not freed; #3012 still releases quota below.
        (void)maybe_force_release_reclaimed_quota(*this);
        // Issue #3880: live-Reclaimed dtor must detach mailbox like
        // abandon_reclaimed Timeout so ~AgentHandle dropping the
        // shared_ptr cannot UAF Fiber::mailbox_. No body-stack free.
        if (mailbox && fiber) {
            mailbox->detach(fiber);
        }
        // Issue #4645: owner-drop close — the live Reclaimed dtor arm drops
        // the source shared_ptr, so close the mailbox before the reset.
        close_owner_dropped_mailbox(*this);
    }
    release_reservation_if_any();
    must_wait_reclaimed = false;
    quota_recycled_pending = false; // #3841
    // Issue #3931: dtor of a naked production handle frees bare:N.
    maybe_erase_bare_bp_gauge(bp_scope_id);
    // Issue #3943: release this handle's gauge reference — the gauge
    // erases when the last referencing handle dies (idempotent: absent
    // ref entries and already-erased gauges are no-ops).
    maybe_release_scope_bp_gauge_ref(bp_scope_id);
}
// Issue #2924: wait for still-running body after JoinStatus::Reclaimed.
// Hosts call this instead of ad-hoc polling after still-running=1.
//   - Invalid / no-op unless Reclaimed deferred cleanup is pending (or
//     fiber is_reclaimed + still live). Zero cost on Ok/Timeout/Cancelled.
//   - Timeout while body still running: status=Timeout, still_running=true,
//     **no** reservation release / mailbox detach (#2661 preserved).
//   - Body exit: runs Done-path complete_agent_join_cleanup once
//     (idempotent with ~AgentHandle / second wait).
struct WaitReclaimedResult {
    serve::JoinStatus status = serve::JoinStatus::Invalid;
    std::uint64_t wait_us = 0;
    bool still_running = false;
    bool cleanup_completed = false;
};
// Issue #3953: reclaim-wait poll. Fiber context yields (steal/GC/cancel);
// host-thread stays 200us sleep. Returns true if this-fiber cancel should
// abort the wait. Does not Fiber::join (join already returned Reclaimed).
inline bool wait_reclaimed_poll_once() noexcept {
    if (auto* cf = serve::g_current_fiber) {
        if (cf->is_cancel_requested())
            return true;
        serve::Fiber::yield(serve::YieldReason::Explicit);
        return cf->is_cancel_requested();
    }
    std::this_thread::sleep_for(std::chrono::microseconds(::aura::scale::kTwoHundred));
    return false;
}
[[nodiscard]] inline WaitReclaimedResult
wait_reclaimed_body(AgentHandle& h, std::optional<std::uint64_t> timeout_ms = {}) noexcept {
    WaitReclaimedResult out;
    g_orch_module_stats.wait_reclaimed_total.fetch_add(1, std::memory_order_relaxed);
    serve::Fiber* f = h.fiber;
    const bool deferred = h.reclaimed_deferred_cleanup;
    const bool fiber_reclaimed_live =
        f && f->is_reclaimed() && (!f->is_done() || f->still_running_after_reclaim_counted());
    if (!deferred && !fiber_reclaimed_live) {
        // AC3: non-Reclaimed join path — Invalid, zero cost.
        out.status = serve::JoinStatus::Invalid;
        return out;
    }
    if (!f) {
        out.status = serve::JoinStatus::Invalid;
        return out;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const bool has_deadline = timeout_ms.has_value();
    const auto deadline = has_deadline ? t0 + std::chrono::milliseconds(*timeout_ms)
                                       : std::chrono::steady_clock::time_point{};
    // Poll cooperative exit. Host-thread sleep (no Fiber::join — join already
    // returned Reclaimed; re-join would race residual cleanup contracts).
    // Issue #3953: on a fiber, yield + cancel instead of pinning the worker.
    while (!f->is_done()) {
        if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
            out.status = serve::JoinStatus::Timeout;
            out.still_running = f->still_running_after_reclaim_counted() || !f->is_done();
            out.cleanup_completed = false;
            out.wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            g_orch_module_stats.wait_reclaimed_timeout_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            return out; // AC2: no reservation release / mailbox detach
        }
        if (wait_reclaimed_poll_once()) {
            out.status = serve::JoinStatus::Cancelled;
            out.still_running = f->still_running_after_reclaim_counted() || !f->is_done();
            out.cleanup_completed = false;
            out.wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            return out; // #2661: no reservation release on cancel
        }
    }
    // Body exited — pair still-running gauge if reclaim path counted it.
    f->note_body_exit_if_reclaimed();
    out.still_running = false;
    out.wait_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    if (h.reclaimed_deferred_cleanup) {
        serve::JoinResult done_jr;
        done_jr.status = serve::JoinStatus::Ok;
        complete_agent_join_cleanup(h, done_jr);
        out.cleanup_completed = true;
        g_orch_module_stats.wait_reclaimed_cleanup_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        // Already cleaned (second wait / dtor raced) — idempotent no-op.
        out.cleanup_completed = false;
    }
    out.status = serve::JoinStatus::Ok;
    return out;
}
// Issue #3148: cross-Evaluator lifecycle close via HandoffToken (Option B
// per the issue body). join_via_handoff is a read-only observer that
// closes the lifecycle gap left by #3089 (import created a proxy handle
// but importer had no structured way to wait / observe the source-owned
// body without holding the source handle). The function polls the
// fiber through the token's observed pointer, mirrors source-side
// lifecycle flags onto the result, and returns Ok / Reclaimed / Timeout
// like wait_reclaimed_body — but does NOT modify source state, does
// NOT release source reservation, does NOT detach source mailbox, and
// does NOT take ownership of the body. Soft / Off / unused handoff:
// token mailbox==null or fiber==null ⇒ Invalid, zero extra atomic
// (counters unchanged). Source remains sole reservation owner; proxy
// dtor continues to be a no-op on reservation (#2009 preserved).
//
// Issue #3273: observation-only contract is explicit in the typed
// result — JoinViaTokenResult carries observation_only=true and
// reservation_held_by_source=true on every path (including Invalid),
// and there is no importer-side release/detach surface on the type.
// Callers cannot confuse this with join_agent ownership; the
// importer never becomes the owner and never frees source state. The
// Aura wrapper (orch:join-via-token) mirrors this with observation-only
// / ownership=source / reservation-held-by-source keys under production.
// Cross-Eval coordination stays an explicit token pass — no plane merge
// (handoff is not a fourth identity plane, #3216) and no process-global
// registry.
//
// Counter reuse: bumps handoff_join_via_token_total on every call and
// handoff_join_via_token_timeout_total on the Timeout subset. Does
// NOT bump wait_reclaimed_total (different call site — C++ importer
// observer vs C++ host handle waiter); the additive counter pair at
// the end of OrchModuleStats is the observability surface per AC6.
//
// Issue #4139: observe-only means NOT reclaim-complete. A token join
// that returns Ok (body exited) while the exported snapshot carried
// source_must_wait_reclaimed / source_reclaimed_deferred leaves the
// source Evaluator owing the real lifecycle close: reservation, mailbox
// attach, and name-table slot are all still held by the SOURCE until it
// runs ensure_reclaimed_cleanup (#3087) / Scope sweep (#3842/#4115) /
// join. The importer-side belief "joined → done" is exactly the
// closed-loop residual this issue observes: the helper now bumps
// handoff_join_via_token_source_pending_total when a result carries the
// pending-source snapshot so production hosts can alarm on the
// belief-vs-owed gap. Documentation + observability only — ownership
// never moves here (no ownership-transfer saga, no process-global
// AgentRegistry).
//
// Issue #4282: product decision — session-local Scope plus this
// observe-only HandoffToken is the multi-Evaluator ceiling. There is
// no ownership-transfer prim: importer Ok does not ensure, sweep, or
// unpublish on the source. The source Evaluator still owes
// ensure_reclaimed_cleanup / Scope sweep / name unpublish after an
// importer-visible Ok while source_must_wait_reclaimed. Soft/Off stay
// observe-only. Hosts close the loop on the source Evaluator.
//
// Same shape as wait_reclaimed_body (#2924): read fiber pointer,
// cooperative poll loop with host-thread sleep, deadline-driven
// Timeout arm that preserves #2661 no-early-free (no source-side
// release on Timeout). The Importer does not own the reservation, so
// the source-side #2661 invariant is structurally guaranteed — there
// is nothing for this helper to release.
struct JoinViaTokenPolicy {
    std::optional<std::uint64_t> timeout_ms{}; // nullopt = poll-until-done
    bool observe_only = true; // reserved for future; current impl always observe-only
};
struct JoinViaTokenResult {
    serve::JoinStatus status = serve::JoinStatus::Invalid;
    std::uint64_t wait_us = 0;
    bool still_running = false;
    // Issue #3148: mirror of source-side flags at observation time so
    // importer can branch on lifecycle state without re-importing. Set
    // from token.source_reclaimed_deferred / source_must_wait_reclaimed
    // (mirrored at export per #3148).
    bool source_reclaimed_deferred = false;
    bool source_must_wait_reclaimed = false;
    // Issue #3273: observation-only contract made explicit in the typed
    // result — this result can NEVER be confused with join_agent
    // ownership. observation_only is always true for this API (there is
    // no ownership-transfer mode); reservation_held_by_source is always
    // true (the importer never releases the source reservation, never
    // detaches the source mailbox, and never takes body ownership —
    // #2009 / #2661 preserved). There is deliberately no importer-side
    // release/detach surface on this type.
    bool observation_only = true;           // always true for join_via_handoff
    bool reservation_held_by_source = true; // source is sole reservation owner
    // Issue #4004: source Scheduler gone — Invalid without Fiber deref.
    bool source_gone = false;
};
[[nodiscard]] inline bool
handoff_source_gone(const std::shared_ptr<std::atomic<bool>>& live) noexcept {
    return live && !live->load(std::memory_order_acquire);
}
[[nodiscard]] inline JoinViaTokenResult join_via_handoff(const HandoffToken& tok,
                                                         JoinViaTokenPolicy jp = {}) noexcept {
    JoinViaTokenResult out;
    serve::Fiber* f = tok.fiber;
    // AC4: Soft / Off / unused handoff — zero extra atomic. Valid path
    // gate is the shared mailbox + observed fiber pointer; the importer
    // cannot observe a body the source never exported.
    if (!f || !tok.mailbox) {
        out.status = serve::JoinStatus::Invalid;
        return out;
    }
    // Mirror source-side lifecycle flags from token (read-only observers
    // set at export time). Importer sees what source has at export time
    // (snapshot semantics — subsequent src-side writes are NOT reflected
    // because the importer does not have the source handle). Issue #4139:
    // mirrored BEFORE the source-gone gate so every post-validity result
    // (including instant source-gone) carries the exported snapshot.
    out.source_reclaimed_deferred = tok.source_reclaimed_deferred;
    out.source_must_wait_reclaimed = tok.source_must_wait_reclaimed;
    // Issue #4139: observe-only join returned while the source still owes
    // reclaim cleanup (must_wait_reclaimed / deferred cleanup + mailbox +
    // quota all still held by the source Evaluator). An Ok here is NOT
    // reclaim-complete — the source side must still run
    // ensure_reclaimed_cleanup (#3087) / Scope sweep (#3842/#4115) / join.
    // One relaxed add only when the pending flag is set; Soft/Off and the
    // common pending=false path stay zero-cost (no atomic op).
    if (out.source_must_wait_reclaimed)
        g_orch_module_stats.handoff_join_via_token_source_pending_total.fetch_add(
            1, std::memory_order_relaxed);
    // Issue #4004: source-gone before any Fiber deref.
    if (handoff_source_gone(tok.source_live)) {
        out.status = serve::JoinStatus::Invalid;
        out.source_gone = true;
        g_orch_module_stats.handoff_join_via_token_total.fetch_add(1, std::memory_order_relaxed);
        return out;
    }
    g_orch_module_stats.handoff_join_via_token_total.fetch_add(1, std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    const bool has_deadline = jp.timeout_ms.has_value();
    const auto deadline = has_deadline ? t0 + std::chrono::milliseconds(*jp.timeout_ms)
                                       : std::chrono::steady_clock::time_point{};
    for (;;) {
        if (handoff_source_gone(tok.source_live)) {
            out.status = serve::JoinStatus::Invalid;
            out.source_gone = true;
            out.wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            return out;
        }
        if (f->is_done())
            break;
        if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
            if (handoff_source_gone(tok.source_live)) {
                out.status = serve::JoinStatus::Invalid;
                out.source_gone = true;
                out.wait_us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count());
                return out;
            }
            out.status = serve::JoinStatus::Timeout;
            out.still_running = f->still_running_after_reclaim_counted() || !f->is_done();
            out.wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            g_orch_module_stats.handoff_join_via_token_timeout_total.fetch_add(
                1, std::memory_order_relaxed);
            return out; // AC2: no reservation release / mailbox detach
        }
        // Issue #3953: same cooperative poll as wait_reclaimed_body.
        if (wait_reclaimed_poll_once()) {
            if (handoff_source_gone(tok.source_live)) {
                out.status = serve::JoinStatus::Invalid;
                out.source_gone = true;
                out.wait_us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count());
                return out;
            }
            out.status = serve::JoinStatus::Cancelled;
            out.still_running = f->still_running_after_reclaim_counted() || !f->is_done();
            out.wait_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t0)
                                               .count());
            return out;
        }
    }
    if (handoff_source_gone(tok.source_live)) {
        out.status = serve::JoinStatus::Invalid;
        out.source_gone = true;
        out.wait_us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        return out;
    }
    // Body exited — surface Ok or Reclaimed based on fiber state.
    out.still_running = false;
    out.wait_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    out.status = f->is_reclaimed() ? serve::JoinStatus::Reclaimed : serve::JoinStatus::Ok;
    return out;
}
// Issue #3051: Aura language surface only. After join_agent / join_all
// returns with must_wait_reclaimed and the caller did not pass
// :wait-reclaimed-ms, run one short wait_reclaimed_body using
// kProductionWaitReclaimedMsDefault (50ms). Soft / explicit wait /
// must_wait=false: no-op (zero extra wait / counter). Does **not**
// change C++ JoinPolicy default (#3012 AC4). Reuses wait_reclaimed_*
// counters (#2924). Returns folded wait_us (0 on no-op).
//
// Issue #3087: SSOT for the production auto-wait. ensure_reclaimed_cleanup
// is the public helper C++ hosts call once after join_agent when they keep
// the AgentHandle long-term (vector-of-handles, hand to another component,
// poll-later pattern) — closes the "host forgets the second wait_reclaimed"
// quota/mailbox-attach leak window. maybe_auto_wait_reclaimed_production
// delegates here so the wait logic lives in one place. Same shape as
// WorkspaceIsolationPolicy::grant_cross_tenant / try_grant_cross_tenant_privileged
// post-#3086 and CapabilityRegistry::grant_macro_self_evo post-#3029.
//
// Issue #3245: production contract — if must_wait_reclaimed after the
// 50ms auto-wait Timeout, the host MUST call this (or wait_reclaimed_body)
// before name reuse / second supervision. Soft / Off: must_wait is false
// → this stays a no-op. Issue #3934: production explicit
// wait_reclaimed_ms Timeout on a still-running Reclaimed body arms
// must_wait so this helper is not Invalid. Timeout keeps #2661
// no-early-free.
[[nodiscard]] inline WaitReclaimedResult ensure_reclaimed_cleanup(AgentHandle& h) noexcept {
    // AC: zero-cost when Soft/Off (the production gate is the
    // must_wait_reclaimed flag set in join_agent). Issue #3934: production
    // explicit JoinPolicy{.wait_reclaimed_ms = N} Timeout on a live
    // Reclaimed body now arms the same flag; Done/Soft stay a no-op.
    if (!h.must_wait_reclaimed) {
        WaitReclaimedResult out;
        out.status = serve::JoinStatus::Invalid;
        return out; // zero extra wait / counter / lock
    }
    auto wr = wait_reclaimed_body(h, kProductionWaitReclaimedMsDefault);
    h.wait_reclaimed_used = true;
    h.wait_reclaimed_timeout = (wr.status == serve::JoinStatus::Timeout);
    // Issue #3146: mirror the join_agent Timeout arm — leave
    // must_wait_reclaimed=true on Timeout so long-term-handle hosts still
    // know the body is running and reservation/mailbox are still held
    // (#2661 no-early-free). Ok path clears the flag (#3110 AC1 — host
    // sees cleanup completed). wait_reclaimed_body does not release /
    // detach on Timeout, so the flag is the only host-visible signal.
    // Issue #3999: Cancelled (#3953 cooperative abort) is the same owed
    // face — must_wait stays so maybe_auto_wait cannot silent-Done.
    h.must_wait_reclaimed =
        (wr.status == serve::JoinStatus::Timeout || wr.status == serve::JoinStatus::Cancelled);
    // Issue #3529 / #3564: long-lived host recycle. After auto-wait
    // Timeout, if production + body still alive + reclaim-stuck ≥
    // timeout, release quota (not body-stack). Soft / age < timeout:
    // unchanged (#2661 no-early-free). Issue #3841: do NOT clear
    // must_wait on recycle success — auto-wait must not exit as Done
    // solely from quota force-release while deferred/mailbox/live body
    // remain. Helper sets quota_recycled_pending; find/put leave flags
    // (#3564 AC1).
    if (wr.status == serve::JoinStatus::Timeout)
        (void)maybe_force_release_reclaimed_quota(h);
    return wr;
}
[[nodiscard]] inline std::uint64_t maybe_auto_wait_reclaimed_production(
    AgentHandle& h, bool caller_passed_wait_reclaimed_ms,
    std::uint64_t retry_budget_ms = kJoinDrainResidualHardMsDefault) noexcept {
    if (caller_passed_wait_reclaimed_ms || !h.must_wait_reclaimed)
        return 0;
    // Issue #3087: delegate to the SSOT helper so the wait logic
    // (50 ms deadline + flag writes) lives in one place.
    // Issue #3595: bounded production retry — close the host-forget window
    // on the join surface. Every wait still goes through
    // ensure_reclaimed_cleanup (the only second-wait SSOT — no third
    // cleanup function): the loop re-arms the 50 ms deadline until a
    // still-running Reclaimed body exits (Ok → Done-path cleanup clears
    // must_wait) or the budget expires. Call sites pass
    // reclaimed_retry_budget_ms(drain_ms); Soft / Off / explicit
    // :wait-reclaimed-ms early-return above — zero extra loop (AC3).
    // Budget expiry leaves flags + cleanup-pending exactly as the one-shot
    // did: no auto-abandon (#3334 stays host-opt-in), no body-stack free
    // (#2661 no-early-free). The #3220 host-forget risk counter moves here
    // (one bump per expiry) so the C++ and Aura join paths share it.
    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t waited_us = 0;
    for (;;) {
        const auto wr = ensure_reclaimed_cleanup(h);
        waited_us += wr.wait_us;
        // Issue #3841: must_wait stays true after quota-only recycle, so
        // this Done exit means body exit + cleanup — never quota alone.
        if (!h.must_wait_reclaimed)
            return waited_us; // body exited + cleanup landed (AC1)
        // Issue #3999: Cancelled keeps must_wait; do not spin the 50ms
        // ensure until drain×8 — poll_once returns immediately on cancel.
        if (wr.status == serve::JoinStatus::Cancelled)
            return waited_us;
        const auto elapsed_ms =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        // Issue #4659: an Invalid SSOT poll (nothing waitable after the
        // flag armed — fiber gone or done-not-counted) returns at zero
        // wait_us; with a nonzero floor budget the elapsed check could
        // never fire and the loop would spin at zero elapsed forever.
        // Route it through the same expiry arm — the host_forget face is
        // unchanged from the drain=0 one-shot this floor replaces.
        if (wr.status == serve::JoinStatus::Invalid || elapsed_ms >= retry_budget_ms) {
            // Body still live after the bounded window — host-visible
            // signal unchanged (cleanup-pending #3272); reuse #3220 risk.
            g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                1, std::memory_order_relaxed);
            return waited_us; // AC2
        }
    }
}
// Issue #3631: batch residual-wait for join_agents — ONE shared budget for
// the whole Reclaimed residual set (wall ~= budget, not N x budget; the
// serial per-handle auto-wait pinned the joining host thread in 200us
// polls for N x reclaimed_retry_budget_ms worst case). Contract-preserving
// shape: a shared-deadline poll over the residual fibers (same 200us
// cadence + done/timeout semantics as wait_reclaimed_body) — deliberately
// NOT Fiber::join: join already returned Reclaimed for these fibers and
// re-join would race residual cleanup contracts (see wait_reclaimed_body).
//   - body exited  -> note_body_exit_if_reclaimed + Done-path
//     complete_agent_join_cleanup when deferred cleanup is pending
//     (+ wait_reclaimed_cleanup_total); must_wait cleared (#3467).
//   - budget expiry -> wait_reclaimed_timeout_total per residual fiber,
//     must_wait stays set (#3146 host-visible signal), #3529/#3564 quota
//     recycle per handle, and host_forget_reclaimed_risk_total bumps ONCE
//     per batch (was per-handle expiry before #3631).
struct WaitReclaimedBatchResult {
    std::uint64_t wait_us = 0;
    std::size_t cleaned = 0;
    std::size_t still_running = 0;
};
inline WaitReclaimedBatchResult
maybe_auto_wait_reclaimed_batch(std::span<AgentHandle> agents,
                                std::uint64_t retry_budget_ms) noexcept {
    WaitReclaimedBatchResult out;
    std::vector<serve::Fiber*> residual;
    for (auto& a : agents)
        // Issue #3939: explicit wait already consumed the one-shot
        // (wait_reclaimed_used). Keep must_wait armed (#3934) so
        // ensure/abandon/sweep stay valid; do not stack drain×8.
        if (a.must_wait_reclaimed && a.fiber && !a.wait_reclaimed_used)
            residual.push_back(a.fiber);
    if (residual.empty())
        return out; // Soft/Off / no production gate: zero extra wait (AC3)
    g_orch_module_stats.wait_reclaimed_total.fetch_add(residual.size(), std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::milliseconds(retry_budget_ms);
    for (;;) {
        bool all_done = true;
        for (auto* f : residual)
            if (f && !f->is_done()) {
                all_done = false;
                break;
            }
        if (all_done)
            break;
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        // Issue #3953: fiber yield / host 200us — shared poll with wait_reclaimed_body.
        if (wait_reclaimed_poll_once())
            break;
    }
    out.wait_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    bool any_still_running = false;
    for (auto& a : agents) {
        if (!a.must_wait_reclaimed || !a.fiber || a.wait_reclaimed_used)
            continue;
        a.wait_reclaimed_used = true;
        if (a.fiber->is_done()) {
            a.fiber->note_body_exit_if_reclaimed();
            if (a.reclaimed_deferred_cleanup) {
                serve::JoinResult done_jr;
                done_jr.status = serve::JoinStatus::Ok;
                complete_agent_join_cleanup(a, done_jr);
                g_orch_module_stats.wait_reclaimed_cleanup_total.fetch_add(
                    1, std::memory_order_relaxed);
                ++out.cleaned;
            }
            // must_wait cleared by complete_agent_join_cleanup (#3467).
        } else {
            a.wait_reclaimed_timeout = true;
            g_orch_module_stats.wait_reclaimed_timeout_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
            ++out.still_running;
            any_still_running = true;
            // #3529/#3564 quota recycle mirror (ensure_reclaimed_cleanup
            // Timeout arm) — per handle. Issue #3841: must_wait stays;
            // helper sets quota_recycled_pending (not "cleaned").
            (void)maybe_force_release_reclaimed_quota(a);
        }
    }
    if (any_still_running) {
        // Issue #3220 host-forget risk: ONE bump per batch expiry (was
        // per-handle expiry before #3631).
        g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(1,
                                                                       std::memory_order_relaxed);
    }
    return out;
}
// Issue #4136: caller-passed Reclaimed sweep for raw host vectors. The
// existing drain planes are all ownership-bound: AgentScope::
// sweep_reclaimed_pending (#3842, also join_all end-of-join #4115) only
// drains Scope-owned handles_, and name-table find/put recycle
// (#3564/#3644) only runs for hosts that resolve by name. A production
// host that keeps a bare std::vector<AgentHandle> (or moves handles out
// of a Scope) never hits either plane: after join_agent / join_agents
// re-derive Reclaimed + must_wait (#3433/#3012/#3110) and the bounded
// auto-wait (#3087/#3595/#3631) expires with the body still live, the
// reservation / mailbox / name stay owed until an explicit
// ensure_reclaimed_cleanup / the #3334 abandon helper / ~AgentHandle.
// This is the closed-loop bypass for the production C++ long-run path
// that does not use Scope or name resolve.
//
// sweep_handles gives that host a one-call drain over its OWN storage:
// same SSOT as ensure_reclaimed_cleanup (no second cleanup model), no
// process-global AgentRegistry (the caller keeps ownership; the span is
// never reordered / erased — no #3776 compaction here), and the same
// per-handle arms as the Scope sweep:
//   - Soft / Off: one production gate up front → zero wait / zero
//     per-handle work (identical contract to sweep_reclaimed_pending).
//   - must_wait_reclaimed → ensure_reclaimed_cleanup (#3087 SSOT): body
//     already exited → Done-path complete_agent_join_cleanup
//     (reservation released, mailbox detached, must_wait cleared
//     #3467); body still live → Timeout, everything stays owed
//     (#2661 no early free, #3146 flag stays host-visible). Issue
//     #3841: the ensure Timeout arm's quota-only recycle keeps
//     must_wait set — the slot stays honestly pending.
//   - deferred-only + Done body → wait_reclaimed_body(nullopt): the
//     rare must_wait=false husk (the auto-wait arm skips it) still
//     drains without a new force path.
//   - neither flag → skipped (not reclaimed-pending).
struct SweepHandlesResult {
    std::uint32_t cleaned = 0;       // Done-path cleanup completed
    std::uint32_t still_pending = 0; // must_wait / deferred still owed
    std::uint32_t skipped = 0;       // not reclaimed-pending
    std::uint64_t wait_us = 0;
};
[[nodiscard]] inline SweepHandlesResult sweep_handles(std::span<AgentHandle> handles) noexcept {
    SweepHandlesResult out;
    // Soft / Off: zero-cost — no ensure loop, no force path, no getenv
    // (mirror AgentScope::sweep_reclaimed_pending's single gate).
    if (!production_defaults_active())
        return out;
    for (auto& h : handles) {
        if (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup) {
            ++out.skipped;
            continue;
        }
        if (h.must_wait_reclaimed) {
            // SSOT second-wait (#3087/#3245): ensure requires must_wait.
            // Body already exited → Done-path cleanup; still live →
            // Timeout with everything owed (#2661 / #3146).
            auto wr = ensure_reclaimed_cleanup(h);
            out.wait_us += wr.wait_us;
            if (wr.cleanup_completed || (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup)) {
                ++out.cleaned;
            } else {
                ++out.still_pending;
            }
        } else if (h.fiber && h.fiber->is_done()) {
            auto wr = wait_reclaimed_body(h, /*timeout_ms=*/std::nullopt);
            out.wait_us += wr.wait_us;
            if (wr.cleanup_completed || (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup)) {
                ++out.cleaned;
            } else {
                ++out.still_pending;
            }
        } else {
            ++out.still_pending;
        }
    }
    return out;
}
// Issue #3334: production long-lived C++ hosts that keep AgentHandle in
// vectors / hand it across components and must free the name / quota
// slot without an indefinite body wait. One bounded second wait (default
// 50 ms); on body exit → Done-path cleanup; on Timeout → detach mailbox
// attach only + release reservation + clear name + bump
// reclaimed_abandon_total. Never frees body-stack while !fiber->is_done()
// (#2661). Soft / Off / already cleaned / abandoned-live husk: Invalid.
// Issue #3841: gate on owed cleanup — must_wait OR (deferred &&
// quota_recycled_pending), not must_wait alone. Soft never sets
// must_wait / quota_recycled_pending (production-gated) → stays Invalid.
// Distinct from ~AgentHandle under-account (reclaimed_dtor_under_account_total).
[[nodiscard]] inline AbandonReclaimedResult
abandon_reclaimed(AgentHandle& h, AbandonReclaimedOpts opts = {}) noexcept {
    AbandonReclaimedResult out;
    // Issue #3841: align with deferred / abandoned-live shape — both
    // pending flags clear ⇒ nothing to abandon (same as
    // slot_is_abandoned_live / cleaned). Soft: !must_wait &&
    // !quota_recycled_pending → Invalid (#3334 AC3).
    const bool owed =
        h.must_wait_reclaimed || (h.reclaimed_deferred_cleanup && h.quota_recycled_pending);
    if (!owed) {
        out.outcome = AbandonReclaimedOutcome::Invalid;
        return out; // Soft / Off / already cleaned / abandoned-live
    }
    const auto wait_ms = opts.max_second_wait_ms.value_or(kProductionWaitReclaimedMsDefault);
    auto wr = wait_reclaimed_body(h, wait_ms);
    out.wait_status = wr.status;
    out.wait_us = wr.wait_us;
    out.still_running = wr.still_running;
    h.wait_reclaimed_used = true;
    h.wait_reclaimed_timeout = (wr.status == serve::JoinStatus::Timeout);
    if (wr.status == serve::JoinStatus::Ok) {
        h.must_wait_reclaimed = false;
        h.quota_recycled_pending = false; // #3841
        out.outcome = AbandonReclaimedOutcome::Cleaned;
        out.reservation_released = (h.reserved_memory_bytes == 0);
        return out;
    }
    if (wr.status == serve::JoinStatus::Cancelled) {
        // Issue #3999: Cancelled ≠ Cleaned. Keep must_wait / deferred;
        // reservation+mailbox still held until Ok or Timeout abandon.
        out.outcome = AbandonReclaimedOutcome::Invalid;
        return out;
    }
    // Issue #4299: before the typed abandon clears the name and drops the
    // handle, register the still-live body with the orphan reaper and
    // transfer the agents_active one-shot to the Fiber (same closed loop
    // as the force-recycle live arm). #2661 body-stack stays untouched.
    if (h.fiber && !h.fiber->is_done()) {
        if (h.agents_active_held)
            transfer_agents_active_oneshot_to_fiber(h);
        cancel_and_drain_fiber(h.fiber, /*drain_ms=*/0);
    }
    // Timeout: typed abandon. Mailbox attach only — never body-stack.
    if (h.mailbox && h.fiber) {
        h.mailbox->detach(h.fiber);
        out.mailbox_detached = true;
    }
    // Issue #4645: the owner drops the mailbox here — close it first so a
    // stale import proxy cannot push into a queue that has no consumer.
    close_owner_dropped_mailbox(h);
    h.release_reservation_if_any();
    out.reservation_released = true;
    h.name.clear();
    out.name_cleared = true;
    out.body_stack_untouched = !h.fiber || !h.fiber->is_done();
    h.must_wait_reclaimed = false;
    h.reclaimed_deferred_cleanup = false; // dtor must not re-count under-account
    h.quota_recycled_pending = false;     // #3841
    g_orch_module_stats.reclaimed_abandon_total.fetch_add(1, std::memory_order_relaxed);
    out.outcome = AbandonReclaimedOutcome::Abandoned;
    return out;
}
inline AbandonReclaimedResult AgentHandle::abandon_reclaimed(AbandonReclaimedOpts opts) noexcept {
    return aura::orch::abandon_reclaimed(*this, opts);
}
// Stop keepalive helper (if any). Sets helper_stop so the fiber-native helper
// exits its 1ms poll loop (#2159). Does not request_cancel by default — cancel
// mid yield-spin races the trampoline under multi-worker steal. join_keepalive
// may cancel as a last resort after a drain window. Does not mark body_done.
// Does not join (see join_keepalive_helper).
inline void stop_keepalive_helper(AgentHandle& h) noexcept {
    if (h.liveness)
        h.liveness->helper_stop.store(true, std::memory_order_release);
    h.keepalive_active = false;
}
// Issue #2159: join fiber-native keepalive helper after body (short drain).
// Idempotent: null helper or already-Done is a no-op. Clears keepalive_helper.
// Issue #2783: if helper still !is_done() after drain+cancel (e.g. body was
// Reclaimed and helper missed the exit window), request_force_safepoint +
// register as Scheduler orphan so the helper cannot leak in owned_fibers_
// forever. Bumps keepalive_helper_orphan_total for dashboards.
inline void join_keepalive_helper(AgentHandle& h, std::uint64_t drain_ms) noexcept {
    if (!h.keepalive_helper)
        return;
    // Cooperative: body_done (join_agent sets this) + helper_stop.
    if (h.liveness)
        h.liveness->body_done.store(true, std::memory_order_release);
    stop_keepalive_helper(h);
    if (h.keepalive_helper && !h.keepalive_helper->is_done()) {
        auto jr = serve::Fiber::join(h.keepalive_helper, std::optional<std::uint64_t>{drain_ms});
        // Last-resort cancel only if cooperative stop did not finish.
        if (jr.status != serve::JoinStatus::Ok && h.keepalive_helper &&
            !h.keepalive_helper->is_done()) {
            h.keepalive_helper->request_cancel();
            h.keepalive_helper->request_force_safepoint(); // #2533 / #2783
            (void)serve::Fiber::join(h.keepalive_helper, std::optional<std::uint64_t>{drain_ms});
        }
    }
    if (h.keepalive_helper && h.keepalive_helper->is_done()) {
        g_orch_module_stats.keepalive_helpers_joined_total.fetch_add(1, std::memory_order_relaxed);
    } else if (h.keepalive_helper && !h.keepalive_helper->is_done()) {
        // Issue #2783: residual helper — register orphan so Scheduler reaps it.
        g_orch_module_stats.keepalive_helper_orphan_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* sched = h.keepalive_helper->owner_sched()) {
            const std::uint64_t hard_ms = std::min<std::uint64_t>(
                drain_ms > 0 ? drain_ms * 8 : kJoinDrainResidualHardMsDefault,
                kJoinDrainResidualHardMsDefault);
            sched->note_orphan_fiber(h.keepalive_helper, hard_ms);
        }
    }
    h.keepalive_helper = nullptr;
    h.keepalive_active = false;
}
// Issue #2153: request_cancel + optional secondary join; bump residual if
// the body is still live after the drain window (cooperative cancel only).
// drain_ms=0 → cancel only (no secondary wait). Never runs on Ok path.
//
// Issue #2227: residual path now also drives the hard-reclaim protocol.
// After the cooperative drain, !is_done() means the body didn't yield
// / didn't poll is_cancel_requested(). We register the fiber with its
// owner Scheduler for force-reclaim after a hard deadline, then bump
// join_drain_residual_reclaim_total. The Scheduler's reap_orphans_now
// (called by the IO thread tick + tests) drops the fiber from its
// tracking maps and marks it reclaimed_ so existing joiners see
// "logically done" via is_done(). Non-yielding bodies still leak
// stack until they return — documented limitation, same as #2153.
inline void cancel_and_drain_fiber(serve::Fiber* f, std::uint64_t drain_ms) noexcept {
    if (!f || f->is_done())
        return;
    f->request_cancel();
    if (drain_ms > 0) {
        const auto t0 = std::chrono::steady_clock::now();
        (void)serve::Fiber::join(f, std::optional<std::uint64_t>{drain_ms});
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        g_orch_module_stats.join_drain_us_total.fetch_add(us, std::memory_order_relaxed);
    }
    if (!f->is_done()) {
        g_orch_module_stats.join_drain_residual_total.fetch_add(1, std::memory_order_relaxed);
        if (auto* sched = f->owner_sched()) {
            // Issue #2227: hard deadline = drain_ms * 8 (4x headroom
            // over drain_ms so the cooperative cancel has a real
            // chance, capped at kJoinDrainResidualHardMsDefault).
            const std::uint64_t hard_ms = std::min<std::uint64_t>(
                drain_ms > 0 ? drain_ms * 8 : kJoinDrainResidualHardMsDefault,
                kJoinDrainResidualHardMsDefault);
            sched->note_orphan_fiber(f, hard_ms);
        }
        g_orch_module_stats.join_drain_residual_reclaim_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
    }
}
// Batch cancel+drain for not-yet-Done fibers (join_agents / AgentScope).
inline void cancel_and_drain_fibers(std::span<serve::Fiber* const> fibers,
                                    std::uint64_t drain_ms) noexcept {
    if (fibers.empty())
        return;
    for (auto* f : fibers) {
        if (f && !f->is_done())
            f->request_cancel();
    }
    std::vector<serve::Fiber*> not_done;
    not_done.reserve(fibers.size());
    for (auto* f : fibers) {
        if (f && !f->is_done())
            not_done.push_back(f);
    }
    if (not_done.empty())
        return;
    if (drain_ms > 0) {
        const auto t0 = std::chrono::steady_clock::now();
        (void)serve::Fiber::join(std::span<serve::Fiber* const>(not_done),
                                 std::optional<std::uint64_t>{drain_ms});
        const auto us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - t0)
                                           .count());
        g_orch_module_stats.join_drain_us_total.fetch_add(us, std::memory_order_relaxed);
    }
    std::uint64_t residual = 0;
    for (auto* f : not_done) {
        if (f && !f->is_done())
            ++residual;
    }
    if (residual > 0) {
        g_orch_module_stats.join_drain_residual_total.fetch_add(residual,
                                                                std::memory_order_relaxed);
        // Issue #2227: batch hard-reclaim — register each residual
        // fiber with its owner Scheduler. Bumps the reclaim counter
        // once per fiber (matches the residual count for AgentScope
        // / join_agents paths). Best-effort: fibers without an
        // owner_sched (test / host-thread) are skipped.
        const std::uint64_t hard_ms =
            std::min<std::uint64_t>(drain_ms > 0 ? drain_ms * 8 : kJoinDrainResidualHardMsDefault,
                                    kJoinDrainResidualHardMsDefault);
        for (auto* f : not_done) {
            if (!f || f->is_done())
                continue;
            if (auto* sched = f->owner_sched()) {
                sched->note_orphan_fiber(f, hard_ms);
            }
            g_orch_module_stats.join_drain_residual_reclaim_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }
}
// Join a single agent (Fiber::join) + Issue #1879 post-join provenance.
// Issue #2008 / #2159: stop helper → join body (primary) → join helper (short drain).
// Issue #2153: JoinPolicy controls primary timeout + secondary drain_ms.
[[nodiscard]] inline serve::JoinResult join_agent(AgentHandle& h, JoinPolicy policy) {
    // Issue #4724: same total-budget origin/clamp for policy.total_budget_ms:
    // the caller total budget bounds the primary wait AND the cancel/drain
    // that follows a non-Ok join (previously :timeout-ms 3000 returned
    // after 3000 + drain_ms = 5000 ms). Unset budget keeps the historical
    // primary_ms + drain_ms contract byte-for-byte.
    const auto join_t0 = std::chrono::steady_clock::now();
    const auto budgeted_drain_ms = [&policy, join_t0]() -> std::uint64_t {
        if (!policy.total_budget_ms.has_value())
            return policy.drain_ms;
        const auto used =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - join_t0)
                                           .count());
        if (used >= *policy.total_budget_ms)
            return 0;
        return std::min<std::uint64_t>(policy.drain_ms, *policy.total_budget_ms - used);
    };
    if (!h.ok || !h.fiber) {
        serve::JoinResult r;
        r.status = serve::JoinStatus::Invalid;
        return r;
    }
    // Issue #3930: imported handoff proxy is observation-only. Must not
    // cancel/drain/detach the source fiber or shared mailbox. Soft/Off
    // same fail-closed (ownership, not a wait budget).
    if (h.import_proxy) {
        serve::JoinResult r;
        r.status = serve::JoinStatus::Invalid;
        return r;
    }
    // Issue #2008 / #2159: stop keepalive helper first (signal + cancel fiber).
    stop_keepalive_helper(h);
    if (h.liveness)
        h.liveness->body_done.store(true, std::memory_order_release);
    auto jr = serve::Fiber::join(h.fiber, policy.primary_ms);
    g_orch_module_stats.agents_joined.fetch_add(1, std::memory_order_relaxed);
    g_orch_module_stats.join_wait_us_total.fetch_add(jr.wait_us, std::memory_order_relaxed);
    if (jr.status == serve::JoinStatus::Ok)
        g_orch_module_stats.join_ok_total.fetch_add(1, std::memory_order_relaxed);
    else
        g_orch_module_stats.join_fail_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2082 / #2153: On non-Ok join (Timeout / Cancelled / Invalid), the
    // body fiber may still be running and allocating. Releasing the arena
    // reservation now would under-account live work. request_cancel + policy
    // drain window (default 2s); residual metric if body still live (tight
    // non-yielding loop). Reservation release remains idempotent (#2009).
    if (jr.status != serve::JoinStatus::Ok)
        cancel_and_drain_fiber(h.fiber, budgeted_drain_ms());
    // Issue #2159: join helper after body (short drain; no host-thread leak).
    {
        const auto helper_drain = policy.drain_ms == 0
                                      ? kDefaultKeepaliveHelperDrainMs
                                      : std::min(policy.drain_ms, kDefaultKeepaliveHelperDrainMs);
        join_keepalive_helper(h, helper_drain);
    }
    // Issue #4097: do not subtract agents_active here. A still-running
    // body is re-derived to Reclaimed below and keeps its spawn +1 until
    // Done-path cleanup. release_agents_active_once is one-shot.
    // Issue #1879: mandate join-path StableNodeRef / linear enforcement
    // even when Fiber::join skipped host refresh (nested fiber join).
    // Provenance only on Ok (AC4) — never after cancel/drain path.
    if (jr.status == serve::JoinStatus::Ok)
        orch_post_join_provenance(h.fiber);
    // Issue #1880 / #2082: free arena/mailbox reservation only after
    // Ok join or after cancel+drain best-effort above. Idempotent with
    // ~AgentHandle (#2009 invariant preserved).
    // Issue #2661: route through the unified post-join cleanup helper —
    // Reclaimed path drops only global tables (mailbox attach pointer
    // via Fiber::release_orphan_roots) and bumps the deferred-cleanup
    // metric; never frees body-stack owned objects. Ok / Timeout /
    // Cancelled path runs the full detach + reservation release as
    // before (idempotent with ~AgentHandle).
    // Issue #3433: one cleanup policy for "join returned non-Ok and the
    // body is still running or already marked reclaimed". Fiber::join
    // may return Timeout / Cancelled while the body is a tight
    // non-yielding loop; cancel_and_drain_fiber may also leave the
    // fiber reclaimed (is_reclaimed()) after this call. Re-derive the
    // local status from post-drain fiber liveness — mirroring the
    // per-handle derivation join_agents already does (#3050) — so the
    // same still-running body gets Reclaimed-defer (mailbox attached,
    // reservation held) instead of the Done-path detach+release. A
    // body already Done keeps its join status (Ok / Timeout), so a
    // reclaimed-and-exited fiber still releases normally (#3245 AC2).
    // Soft / sandbox=off / explicit wait_reclaimed_ms: no new wait
    // (AC3) — only the local re-derive (same cost as join_agents pays).
    serve::JoinResult local = jr;
    if (h.fiber && (h.fiber->is_reclaimed() || local.status != serve::JoinStatus::Ok) &&
        !h.fiber->is_done())
        local.status = serve::JoinStatus::Reclaimed;
    jr.status = local.status; // surface the derived policy (Aura hash + host)
    complete_agent_join_cleanup(h, jr);
    // Issue #2970: optional auto-wait after JoinStatus::Reclaimed —
    // hosts must not have to remember a second wait_reclaimed_body call
    // (closes the #2661 host footgun). wait_reclaimed_ms nullopt = off
    // (AC1: zero cost, identical to pre-issue join); 0 = wait forever;
    // N>0 = deadline ms. Body exit → Done-path cleanup runs once
    // (idempotent with #2924); timeout keeps the Reclaimed contract
    // (no early free, #2661 preserved) and surfaces still-running.
    // Issue #3012: production + unset wait → must_wait_reclaimed (no
    // extra poll / no wait_reclaimed_* bump). Soft / sandbox=off stay
    // false. Dtor finishes cleanup if the host never waited.
    // Issue #3953: remember if a prior join already burned the retry
    // budget — repeated polls on a stuck name must not re-arm drain×8.
    const bool wait_already_consumed = h.wait_reclaimed_used;
    h.wait_reclaimed_used = false;
    h.wait_reclaimed_timeout = false;
    h.must_wait_reclaimed = false;
    if (jr.status == serve::JoinStatus::Reclaimed && !policy.wait_reclaimed_ms.has_value() &&
        production_reclaimed_must_wait()) {
        h.must_wait_reclaimed = true;
        // Issue #3110: auto-wait to close the host-forget cleanup window.
        // Hosts that store the handle in a vector / hand it to another
        // component must not have to remember a second wait_reclaimed_body
        // call (closes the #2661 host footgun on the C++ path; Aura
        // language path already auto-injects via #3051/#3087). Soft /
        // sandbox=off / unset production_reclaimed_must_wait stays false
        // here (AC3 zero cost). Timeout preserves #2661 no-early-free.
        // Issue #3595: one SSOT with the Aura prims — the bounded retry
        // wrapper (ensure_reclaimed_cleanup loop, budget =
        // reclaimed_retry_budget_ms(drain_ms)) now owns the flag writes
        // (#3146) and the #3220 host_forget bump. Issue #4659: drain=0
        // gets the 8ms floor; each SSOT poll still waits up to 50ms, so
        // this single-handle window stays one ensure arm — the floor's
        // real window is the join_agents shared pass (#3631), whose
        // 200us cadence makes small budgets effective.
        // Issue #3953: 2nd+ join_agent on a stuck name uses the 50ms
        // ensure budget, not drain×8.
        const auto budget = wait_already_consumed ? kProductionWaitReclaimedMsDefault
                                                  : reclaimed_retry_budget_ms(policy.drain_ms);
        jr.wait_us += maybe_auto_wait_reclaimed_production(
            h, /*caller_passed_wait_reclaimed_ms=*/false, budget);
    }
    if (jr.status == serve::JoinStatus::Reclaimed && policy.wait_reclaimed_ms.has_value()) {
        auto wr = wait_reclaimed_body(h, policy.wait_reclaimed_ms);
        jr.wait_us += wr.wait_us; // fold auto-wait into join wait-us (AC4)
        h.wait_reclaimed_used = true;
        h.wait_reclaimed_timeout = (wr.status == serve::JoinStatus::Timeout);
        // Issue #3934: explicit wait Timeout on a still-running Reclaimed
        // body still owes cleanup — same must_wait as omit-kwarg production
        // so ensure/abandon/sweep are not Invalid. Done path stays one-shot.
        // Soft / Off: production_reclaimed_must_wait() is false.
        if (h.wait_reclaimed_timeout && production_reclaimed_must_wait() && h.fiber &&
            !h.fiber->is_done())
            h.must_wait_reclaimed = true;
    }
    h.last_join_status = jr.status; // Issue #3052: per-handle join_fail fuel
    return jr;
}
// Backward-compatible: primary timeout only, default drain_ms=2000 (#2082).
[[nodiscard]] inline serve::JoinResult join_agent(AgentHandle& h,
                                                  std::optional<std::uint64_t> timeout_ms = {}) {
    return join_agent(h, JoinPolicy{.primary_ms = timeout_ms, .drain_ms = kDefaultJoinDrainMs});
}
// Join many agents + Issue #1879 post-join provenance per fiber.
// Issue #2008 / #2159: stop helpers → join bodies → join helpers (short drain).
// Issue #2153: JoinPolicy for primary + secondary drain.
[[nodiscard]] inline serve::JoinResult join_agents(std::span<AgentHandle> agents,
                                                   JoinPolicy policy) {
    // Issue #4724: wall-clock origin + clamp for policy.total_budget_ms:
    // the caller total budget bounds the primary wait AND the cancel/drain
    // that follows a non-Ok join (previously :timeout-ms 3000 returned
    // after 3000 + drain_ms = 5000 ms). Unset budget keeps the historical
    // primary_ms + drain_ms contract byte-for-byte.
    const auto join_t0 = std::chrono::steady_clock::now();
    const auto budgeted_drain_ms = [&policy, join_t0]() -> std::uint64_t {
        if (!policy.total_budget_ms.has_value())
            return policy.drain_ms;
        const auto used =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                           std::chrono::steady_clock::now() - join_t0)
                                           .count());
        if (used >= *policy.total_budget_ms)
            return 0;
        return std::min<std::uint64_t>(policy.drain_ms, *policy.total_budget_ms - used);
    };
    for (auto& a : agents) {
        if (a.import_proxy) // Issue #3930: proxy is not a join owner
            continue;
        stop_keepalive_helper(a);
        if (a.liveness)
            a.liveness->body_done.store(true, std::memory_order_release);
    }
    std::vector<serve::Fiber*> fibers;
    fibers.reserve(agents.size());
    for (auto& a : agents) {
        if (a.ok && a.fiber && !a.import_proxy)
            fibers.push_back(a.fiber);
    }
    if (fibers.empty()) {
        serve::JoinResult r;
        r.status = serve::JoinStatus::Invalid;
        return r;
    }
    auto jr = serve::Fiber::join(std::span<serve::Fiber* const>(fibers), policy.primary_ms);
    g_orch_module_stats.agents_joined.fetch_add(fibers.size(), std::memory_order_relaxed);
    g_orch_module_stats.join_wait_us_total.fetch_add(jr.wait_us, std::memory_order_relaxed);
    if (jr.status == serve::JoinStatus::Ok)
        g_orch_module_stats.join_ok_total.fetch_add(fibers.size(), std::memory_order_relaxed);
    else
        g_orch_module_stats.join_fail_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #2082 / #2153: On non-Ok batch join, cancel + drain before release.
    if (jr.status != serve::JoinStatus::Ok)
        cancel_and_drain_fibers(std::span<serve::Fiber* const>(fibers), budgeted_drain_ms());
    // Issue #2159: join keepalive helpers after bodies.
    {
        const auto helper_drain = policy.drain_ms == 0
                                      ? kDefaultKeepaliveHelperDrainMs
                                      : std::min(policy.drain_ms, kDefaultKeepaliveHelperDrainMs);
        for (auto& a : agents) {
            if (a.import_proxy) // Issue #3930
                continue;
            join_keepalive_helper(a, helper_drain);
        }
    }
    // Issue #4097: per-handle Done-path releases agents_active inside
    // complete_agent_join_cleanup. Subtracting fibers.size() here counted
    // still-running Reclaimed bodies as gone, and a retry subtracted again.
    if (jr.status == serve::JoinStatus::Ok) {
        for (auto& a : agents) {
            if (a.fiber && !a.import_proxy)
                orch_post_join_provenance(a.fiber);
        }
    }
    // Issue #3050: per-handle cleanup after batch Fiber::join(span).
    // The returned `jr` stays the aggregate (AC2 — first non-Ok / worst
    // case). Each handle derives a local status from fiber reclaim/done
    // so a single Reclaimed sibling cannot pin every reservation.
    // #2661: still-running reclaimed bodies keep the deferred path
    // (no body-stack free). Soft / unset wait: no extra wait (AC3).
    // Issue #3433: one cleanup policy for "join returned non-Ok and the
    // body is still running or already marked reclaimed" — mirrors the
    // single-handle join_agent re-derive (#3433). A live (not Done) body
    // under a non-Ok aggregate defers like Reclaimed (mailbox attached,
    // reservation held) instead of the Done-path detach+release; only a
    // Done body takes Ok. Same still-running body gets the same policy
    // whether the batch join returned Reclaimed or Timeout.
    for (auto& a : agents) {
        if (a.import_proxy) { // Issue #3930: not a reclaim owner
            a.last_join_status = serve::JoinStatus::Invalid;
            continue;
        }
        serve::JoinResult local = jr;
        if (a.fiber && (a.fiber->is_reclaimed() || local.status != serve::JoinStatus::Ok) &&
            !a.fiber->is_done()) {
            local.status = serve::JoinStatus::Reclaimed;
        } else if (a.fiber && a.fiber->is_done()) {
            local.status = serve::JoinStatus::Ok;
        }
        if (local.status == serve::JoinStatus::Ok && a.fiber && jr.status != serve::JoinStatus::Ok)
            orch_post_join_provenance(a.fiber);
        complete_agent_join_cleanup(a, local);
        // Issue #2970 / #3012: wait / must-wait only on THIS handle's
        // Reclaimed status — not the batch aggregate.
        a.wait_reclaimed_used = false;
        a.wait_reclaimed_timeout = false;
        a.must_wait_reclaimed = false;
        if (local.status == serve::JoinStatus::Reclaimed && !policy.wait_reclaimed_ms.has_value() &&
            production_reclaimed_must_wait()) {
            a.must_wait_reclaimed = true;
            // Issue #3110: auto-wait to close the host-forget cleanup window.
            // Issue #3631: the WAIT itself is deferred to ONE shared-budget
            // batch pass after this loop (was serial per-handle here —
            // N x reclaimed_retry_budget_ms worst case pinned the joining
            // host thread in 200us polls). Flag writes stay per-handle
            // (#3146); the batch helper owns the wait, Done-path cleanup,
            // timeout flags, and the #3220 host_forget bump (once per
            // batch, not per handle). Soft / sandbox=off / unset
            // production_reclaimed_must_wait stays zero cost (AC3).
            // Budget expiry preserves #2661 no-early-free.
        }
        if (local.status == serve::JoinStatus::Reclaimed && policy.wait_reclaimed_ms.has_value()) {
            auto wr = wait_reclaimed_body(a, policy.wait_reclaimed_ms);
            jr.wait_us += wr.wait_us;
            a.wait_reclaimed_used = true;
            a.wait_reclaimed_timeout = (wr.status == serve::JoinStatus::Timeout);
            // Issue #3934: mirror join_agent — production explicit Timeout
            // on a live Reclaimed body still owes cleanup.
            if (a.wait_reclaimed_timeout && production_reclaimed_must_wait() && a.fiber &&
                !a.fiber->is_done())
                a.must_wait_reclaimed = true;
        }
        // Issue #3052 / #3208: cleanup may remap a Done body to Ok (#3433)
        // or a still-running Timeout body to Reclaimed (#3433 defer, do not
        // free the stack). Join-fail fuel is the aggregate Timeout/Cancelled
        // unless the handle is truly reclaimed-live (#2661 / #3208 AC3
        // mark_reclaimed is not fuel). A still-running Timeout that is
        // not is_reclaimed() must keep Timeout so production Cancel /
        // RestartN fire instead of looking like a quiet Ok/Reclaimed skip.
        const bool reclaimed_live_fuel =
            a.reclaimed_deferred_cleanup ||
            (a.fiber && a.fiber->is_reclaimed() && !a.fiber->is_done());
        if (!reclaimed_live_fuel &&
            (jr.status == serve::JoinStatus::Timeout || jr.status == serve::JoinStatus::Cancelled))
            a.last_join_status = jr.status;
        else
            a.last_join_status = local.status; // Issue #3052: per-handle (not batch jr)
    }
    // Issue #3631: ONE shared residual budget for the whole batch — the
    // serial per-handle auto-wait above cost N x reclaimed_retry_budget_ms
    // worst case on non-yielding Reclaimed bodies (host thread pinned in
    // 200us polls). Single shared-deadline pass (contract-preserving: NOT
    // Fiber::join — re-join races residual cleanup contracts, see
    // wait_reclaimed_body), then last_join_status re-derivation for
    // residual handles (#3050 formula — the serial path classified each
    // handle after its own wait; same semantics, post-wait state).
    {
        const auto batch =
            maybe_auto_wait_reclaimed_batch(agents, reclaimed_retry_budget_ms(policy.drain_ms));
        jr.wait_us += batch.wait_us;
        for (auto& a : agents) {
            if (!a.wait_reclaimed_used || !a.fiber)
                continue;
            serve::JoinResult local = jr;
            if ((a.fiber->is_reclaimed() || local.status != serve::JoinStatus::Ok) &&
                !a.fiber->is_done())
                local.status = serve::JoinStatus::Reclaimed;
            else if (a.fiber->is_done())
                local.status = serve::JoinStatus::Ok;
            const bool reclaimed_live_fuel =
                a.reclaimed_deferred_cleanup || (a.fiber->is_reclaimed() && !a.fiber->is_done());
            if (!reclaimed_live_fuel && (jr.status == serve::JoinStatus::Timeout ||
                                         jr.status == serve::JoinStatus::Cancelled))
                a.last_join_status = jr.status;
            else
                a.last_join_status = local.status;
        }
    }
    return jr;
}
[[nodiscard]] inline serve::JoinResult join_agents(std::span<AgentHandle> agents,
                                                   std::optional<std::uint64_t> timeout_ms = {}) {
    return join_agents(agents,
                       JoinPolicy{.primary_ms = timeout_ms, .drain_ms = kDefaultJoinDrainMs});
}
// Issue #2848: stamp MailMessage after a successful Evaluator::handoff_ref so
// the #2663 push/broadcast gate admits the held-ref payload. Language path
// (orch:agent-send) auto-calls this after handoff. Issue #3013 / #3212:
// raw agent_send and direct mailbox->push both return HandoffRequired
// for unstamped held_ref_token (mailbox still bumps handoff_reject_total
// — defense in depth, never weakens the mailbox gate). Closed is
// true-closed / linear-viol only.
inline void stamp_mail_message_handoff_completed(serve::mf_mailbox::MailMessage& msg,
                                                 std::uint64_t held_token) noexcept {
    msg.held_ref_token = held_token;
    msg.handoff_completed = true;
}
// Forward decl — agent_send_safe falls through to agent_send (defined below).
[[nodiscard]] inline serve::mf_mailbox::PushStatus agent_send(AgentHandle& h,
                                                              serve::mf_mailbox::MailMessage msg);
// Issue #2884: unified C++ helper that auto-runs the #2848 handoff_ref
// path for StableNodeRef-bearing payloads. Mirrors the language
// (orch:agent-send) auto-handoff surface but for C++ callers
// (agent_send / direct mailbox->push). Unifies the contract split
// between (a) the Aura prim and (b) raw C++ helper — both now route
// through the same handoff_ref + stamp + bump metric flow.
//
// Behaviour:
//   - If msg.held_ref_token has value + handoff_completed is false +
//     ev != nullptr → call make_stamped_ref + handoff_ref; on success
//     stamp handoff_completed + bump agent_send_auto_handoff_total and
//     proceed to raw agent_send (Ok / Backpressure path); on fail bump
//     agent_send_handoff_fail_total + return PushStatus::HandoffRequired
//     (distinct from Closed — never ambiguous Closed conflation per
//     AC1).
//   - Otherwise (string / int / bool payload, no held_ref_token, no
//     ev pointer, or already-stamped) → zero-cost fall through to raw
//     agent_send. Issue #3013 / #3212: raw agent_send and mailbox
//     push/broadcast with un-stamped held_ref_token both return
//     HandoffRequired (same typed fail as this helper) instead of
//     ambiguous Closed. Mailbox gate still rejects (#2663 defense
//     in depth); status is now aligned.
//
// Caller rules:
//   - ev must outlive the call (raw pointer, not owned). Real type is
//     aura::compiler::Evaluator* — pass as void* so this header never
//     imports or forward-declares the evaluator module (see top comment).
//   - MailMessage held_ref_token must hold the StableNodeRef.id value
//     (per the #2848 stamp convention); the hook looks up the current
//     gen via make_stamped_ref + tries handoff_ref.
// AC1 source-cite: optional Evaluator* parameter (opaque void* ABI).
[[nodiscard]] inline serve::mf_mailbox::PushStatus
agent_send_safe(AgentHandle& h, serve::mf_mailbox::MailMessage msg,
                void* ev /* Evaluator* */ = nullptr) noexcept {
    using Status = serve::mf_mailbox::PushStatus;
    // AC2: zero-cost fall through when no held_ref_token / already stamped
    // / no evaluator pointer — C++ callers passing string/int/bool or
    // already-stamped messages pay nothing.
    if (ev && msg.held_ref_token.has_value() && !msg.handoff_completed) {
        // Issue #2839 / #2689 lineage (via aura_orch_agent_send_handoff):
        // make_stamped_ref rehydrates StableNodeRef then handoff_ref
        // re-exports. Hook keeps this header free of module imports.
        std::uint64_t out_token = 0;
        const int rc = aura_orch_agent_send_handoff(ev, *msg.held_ref_token, &out_token);
        if (rc != 1) {
            // Structured typed failure — NOT Closed. C++ callers can
            // disambiguate mailbox-closed from export-stale /
            // handoff-required via the distinct HandoffRequired status.
            g_orch_module_stats.agent_send_handoff_fail_total.fetch_add(1,
                                                                        std::memory_order_relaxed);
            // Issue #2884: dedicated counter for the distinct typed fail
            // return value so Agent dashboards can chart C++ helper
            // handoff_required independently of mailbox-closed.
            g_orch_module_stats.agent_send_safe_handoff_required_total.fetch_add(
                1, std::memory_order_relaxed);
            return Status::HandoffRequired;
        }
        stamp_mail_message_handoff_completed(msg, out_token);
        g_orch_module_stats.agent_send_auto_handoff_total.fetch_add(1, std::memory_order_relaxed);
    }
    // Bump the total helper-call counter (covers both paths).
    g_orch_module_stats.agent_send_safe_total.fetch_add(1, std::memory_order_relaxed);
    return agent_send(h, std::move(msg));
}
// Issue #2848 lineage: schema / query surface for auto handoff metrics.
inline constexpr int kAgentSendAutoHandoffIssue = 2848;
// Issue #2925: clear producer throttle after quiet window (#2398 BP window)
// or when consecutive BP has been healed by Ok. budget==0 is a no-op.
// Returns true if throttle was cleared this call.
inline bool maybe_clear_producer_throttle(AgentHandle& h) noexcept {
    if (h.producer_bp_budget == 0 || !h.producer_throttled)
        return false;
    const auto window_ms = resolve_mailbox_bp_window_ms();
    if (window_ms == 0) {
        // Window disabled: only Ok push clears (caller clears consecutive).
        return false;
    }
    const auto now = orch_now_us();
    if (h.last_producer_bp_us == 0 || now - h.last_producer_bp_us <= window_ms * 1000ULL)
        return false;
    h.producer_throttled = false;
    h.consecutive_bp_count = 0;
    g_orch_module_stats.agent_producer_throttle_clear_total.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// Send a message to an agent's mailbox (if any).
// Issue #1881: bump all outcomes (ok / backpressure / closed) — no dead path.
// Issue #2848: auto handoff_ref for StableNodeRef payloads lives on the
// language path (orch:agent-send) and on agent_send_safe.
// Issue #3013 / #3212 / #3336: prefer agent_send_safe for new C++
// call sites. Production (non-test) TUs must use agent_send_safe or
// annotate `// orch-raw-send-ok` (linter). Raw agent_send is kept
// for Zero-cost when no held_ref_token / already stamped; unstamped
// held_ref still returns HandoffRequired (not Closed).
// Issue #2925: optional producer_bp_budget self-throttle after N consecutive
// BP (default 0 = off / zero extra work). Does not cancel body or detach
// mailbox (Throttle; Cancel remains watch_all / explicit).
[[nodiscard]] inline serve::mf_mailbox::PushStatus agent_send(AgentHandle& h,
                                                              serve::mf_mailbox::MailMessage msg) {
    if (!h.ok || !h.mailbox) {
        g_orch_module_stats.send_closed_total.fetch_add(1, std::memory_order_relaxed);
        return serve::mf_mailbox::PushStatus::Closed;
    }
    // Issue #3013: unstamped held_ref is a typed handoff miss, not Closed.
    // One optional + bool — same cost the mailbox gate would pay; skip
    // the lock and do not bump send_closed / handoff_reject.
    if (msg.held_ref_token.has_value() && !msg.handoff_completed) {
        g_orch_module_stats.agent_send_handoff_fail_total.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.agent_send_safe_handoff_required_total.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #3336: chart raw-path unstamped held_ref (not quiet path).
        g_orch_module_stats.agent_send_raw_held_ref_total.fetch_add(1, std::memory_order_relaxed);
        return serve::mf_mailbox::PushStatus::HandoffRequired;
    }
    // #2925: when throttled, short-circuit BP without growing the queue
    // (unbounded producer spin stays BP without enqueue pressure).
    if (h.producer_bp_budget > 0 && h.producer_throttled) {
        (void)maybe_clear_producer_throttle(h);
        if (h.producer_throttled) {
            g_orch_module_stats.send_backpressure_total.fetch_add(1, std::memory_order_relaxed);
            // Do not re-bump process/recent gauge on every short-circuit —
            // throttle already reacted to storm; avoid permanent admit poison.
            return serve::mf_mailbox::PushStatus::Backpressure;
        }
    }
    msg.to_fiber = h.id;
    // Issue #3632: capture the sender before the move — the BP arm below
    // attributes the gauge bump to msg.from_fiber.
    const auto send_from_fiber = msg.from_fiber;
    // Issue #4563: a prior push on this thread can leave self_noted set.
    // Mutation-hold / delivery-safety return before note_self_backpressure,
    // so a stale true would skip the one note those arms still need.
    serve::mf_mailbox::clear_mailbox_bp_self_noted();
    auto st = h.mailbox->push(std::move(msg));
    if (st == serve::mf_mailbox::PushStatus::Ok) {
        g_orch_module_stats.agents_send.fetch_add(1, std::memory_order_relaxed);
        if (h.producer_bp_budget > 0) {
            h.consecutive_bp_count = 0;
            if (h.producer_throttled) {
                h.producer_throttled = false;
                g_orch_module_stats.agent_producer_throttle_clear_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
    } else if (st == serve::mf_mailbox::PushStatus::Backpressure) {
        g_orch_module_stats.send_backpressure_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #2228 / #2398: recent gauge + last-event (see agent_send).
        // Issue #3147: route to handle's bp_scope_id (effective at spawn
        // admit, #3015 inherit) so the helper fiber's keepalive BP bumps
        // the same per-scope gauge as body sends. empty / "-" →
        // process bucket (Soft / single-agent MVP, zero behavioural
        // change). Mirrors the agent_send BP arm fix so a storm in
        // scope A does not poison the process bucket for siblings.
        // Issue #4563: one logical send charges one admit gauge once.
        // Skip when push already noted this same scope (#4384 shape).
        // Production + empty handle + a named mailbox notes that mailbox
        // scope, or skips — never note_mailbox_bp_recent_event("").
        // Non-empty handle scope (including "-") keeps the call below.
        const auto mb_scope = h.mailbox->bp_scope_id();
        const bool push_noted_same = serve::mf_mailbox::mailbox_bp_self_noted() &&
                                     mb_scope == std::string_view{h.bp_scope_id};
        if (!push_noted_same) {
            const bool named_mb = !mb_scope.empty() && mb_scope != kBpScopeProcessBucket;
            if (production_defaults_active() && h.bp_scope_id.empty() && named_mb) {
                if (!serve::mf_mailbox::mailbox_bp_self_noted())
                    note_mailbox_bp_recent_event(mb_scope, send_from_fiber);
            } else {
                note_mailbox_bp_recent_event(h.bp_scope_id, send_from_fiber);
            }
        }
        if (h.producer_bp_budget > 0) {
            ++h.consecutive_bp_count;
            h.last_producer_bp_us = orch_now_us();
            if (!h.producer_throttled && h.consecutive_bp_count >= h.producer_bp_budget) {
                h.producer_throttled = true;
                // Throttle semantics (#2887 sibling): cooperative helper_stop
                // only — no body cancel and no mailbox detach (AC4).
                // Issue #4562: proxy throttle is local. Do not park the
                // source keepalive helper on the shared liveness.
                if (h.liveness && !h.import_proxy)
                    h.liveness->helper_stop.store(true, std::memory_order_release);
                g_orch_module_stats.agent_producer_throttle_enter_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
    } else
        g_orch_module_stats.send_closed_total.fetch_add(1, std::memory_order_relaxed);
    return st;
}
// Issue #4001: typed C++ recv (AskResult twin). Production Guard-live
// Policy A and production stale held_ref are non-Ok statuses so hosts
// do not busy-loop on nullopt. Soft / quiet empty stay status="empty".
// Raw agent_recv remains payload-or-empty.
struct RecvResult {
    bool ok = false;
    // "ok" | "empty" | "recv-under-boundary" | "handoff-required" |
    // "no-mailbox" | "recv-proxy-denied" (#4026)
    const char* status = "empty";
    std::optional<serve::mf_mailbox::MailMessage> message;
};
// Issue #4722: the identity of the fiber that is consuming / replying on
// THIS thread. Scheduler fibers answer through g_current_fiber; the CLI
// thread backend (fiber:spawn without a scheduler, --load oneshot) has no
// Fiber object and answers through the messaging bridge's body-id hook.
// 0 = host thread / outside any fiber body (no identity to compare).
[[nodiscard]] inline std::uint64_t orch_current_fiber_id() noexcept {
    if (serve::g_current_fiber != nullptr)
        return serve::g_current_fiber->id();
    if (aura::messaging::g_cli_body_fiber_id != nullptr) {
        const auto id = aura::messaging::g_cli_body_fiber_id();
        if (id > 0)
            return static_cast<std::uint64_t>(id);
    }
    return 0;
}
// Issue #4722: delivery receipt writer (defined with the pending-ask table
// below, declared here because agent_recv_result pops before that table).
inline void note_ask_delivered_to(std::uint64_t corr_id, std::uint64_t fiber_id) noexcept;
// Blocking/non-blocking recv on agent mailbox — typed status SSOT.
// Issue #1881: bump empty/timeout path (recv_empty) as well as success.
[[nodiscard]] inline RecvResult agent_recv_result(AgentHandle& h, bool wait = true,
                                                  int timeout_ms = -1) {
    RecvResult out;
    if (!h.ok || !h.mailbox) {
        g_orch_module_stats.recv_empty_total.fetch_add(1, std::memory_order_relaxed);
        out.status = "no-mailbox";
        return out;
    }
    // Issue #4026: import_proxy is observation+liaison only — recv would
    // dual-consume the shared mailbox with the source body. Soft/Off same
    // fail-closed (ownership, not a posture). send/ask/reply stay allowed.
    // Distinct from empty-recv (no recv_empty_total bump).
    if (h.import_proxy) {
        g_orch_module_stats.recv_proxy_denied_total.fetch_add(1, std::memory_order_relaxed);
        h.last_recv_proxy_denied = true;
        h.last_recv_stale_handoff = false;
        h.last_recv_boundary_reject = false;
        out.status = "recv-proxy-denied";
        return out;
    }
    h.last_recv_proxy_denied = false;
    bool stale_handoff = false;
    bool boundary_reject = false;
    auto m = h.mailbox->recv(wait, timeout_ms, h.id, &stale_handoff, &boundary_reject);
    const bool prod = aura::compiler::typed_audit::production_defaults_active();
    if (stale_handoff) {
        // Issue #3642: stale held_ref is not a successful recv (AC1) — bare
        // C++ hosts see nullopt. The signal rides the handle so the Aura
        // orch:agent-recv typed handoff-required (#3565 AC2) still fires.
        // Consume-side counters already bumped by the mailbox gate.
        // Issue #4137: steal×held_ref face — typed here; the raw wrapper
        // dual-track (nullopt ≡ last_recv_stale_handoff) is doc-pinned.
        h.last_recv_stale_handoff = true;
        h.last_recv_boundary_reject = false;
        g_orch_module_stats.recv_empty_total.fetch_add(1, std::memory_order_relaxed);
        out.status = prod ? "handoff-required" : "empty";
        return out;
    }
    h.last_recv_stale_handoff = false;
    // Issue #3673: the Guard-live Policy A reject rides the handle too
    // (same shape as the #3642 stale flag) so orch:agent-recv can surface
    // a typed deny instead of empty=#t busy-loop bait.
    h.last_recv_boundary_reject = boundary_reject;
    if (boundary_reject && prod) {
        // Issue #4001: typed C++ status — Policy A already refused park;
        // do not look like quiet empty.
        g_orch_module_stats.recv_empty_total.fetch_add(1, std::memory_order_relaxed);
        out.status = "recv-under-boundary";
        return out;
    }
    if (m) {
        // Issue #3565: production unstamped held_ref is not a successful
        // recv (mailbox already cleared payload). Soft delivers + counts.
        // (#3642: the mailbox consumes stale as nullopt, so this defensive
        // path only fires when the mailbox probe and the typed-audit probe
        // disagree; agents_recv stays honest either way.)
        const bool stale_held = m->held_ref_token.has_value() && !m->handoff_completed && prod;
        if (!stale_held) {
            g_orch_module_stats.agents_recv.fetch_add(1, std::memory_order_relaxed);
            out.ok = true;
            out.status = "ok";
            // Issue #4722: record who consumed an ask (delivery receipt) so the
            // #4061 production reply gate can accept that exact responder
            // without widening to "any fiber that knows the corr". A forger
            // that never popped the ask leaves delivered_to == 0.
            if (m->kind == serve::mf_mailbox::MailKind::Ask && m->correlation_id != 0)
                note_ask_delivered_to(m->correlation_id, orch_current_fiber_id());
            out.message = std::move(m);
        } else {
            // Defensive #3565: keep the message for the Aura flag path;
            // typed status is still handoff-required.
            h.last_recv_stale_handoff = true;
            out.status = "handoff-required";
            out.message = std::move(m);
        }
        return out;
    }
    g_orch_module_stats.recv_empty_total.fetch_add(1, std::memory_order_relaxed);
    out.status = "empty";
    return out;
}
// Issue #4001: C++ preference (agent_send_safe twin). Same RecvResult.
[[nodiscard]] inline RecvResult agent_recv_safe(AgentHandle& h, bool wait = true,
                                                int timeout_ms = -1) {
    return agent_recv_result(h, wait, timeout_ms);
}
// Payload-or-empty wrapper. Production Guard-live / stale still nullopt;
// check agent_recv_result / last_recv_* flags before wait-retry.
// Issue #4137: post-steal stale held_ref nullopt coincides with
// last_recv_stale_handoff == true (raw dual-track documented). Hosts
// that do not read the flag / held_ref_stale_after_steal_total must use
// agent_recv_result / agent_recv_safe — the steal face is typed
// "handoff-required", never quiet empty (busy-loop bait).
[[nodiscard]] inline std::optional<serve::mf_mailbox::MailMessage>
agent_recv(AgentHandle& h, bool wait = true, int timeout_ms = -1) {
    return agent_recv_result(h, wait, timeout_ms).message;
}
// Issue #2231 / #2401 / #2538: agent-ask request/response helpers.
// No process-global AgentRegistry (#1966): a short-lived pending-ask
// table maps corr_id → per-ask reply mailbox so agent_reply can find
// the destination (not an agent map).
//
// Protocol layers (both active; dual-write for compatibility):
//   Typed (#2538): MailMessage.kind = Ask|Reply + correlation_id
//     → ask↔reply match without parsing payload text.
//   Legacy (#2231/#2401): payload prefixes
//     request: "ask:<corr-id>:" + body
//     reply:   "reply:<corr-id>:" + body
//
// Interleave safety (AC5 #2231): the reply mailbox is unique per ask,
// so concurrent asks to the same target don't drop unrelated messages.
inline constexpr int kAgentAskIssue = 2231;
inline constexpr int kAgentReplyIssue = 2401;
inline constexpr int kAgentAskTypedCorrIssue = 2538;
struct AskResult {
    bool ok = false;
    std::string status;  // "ok" | "timeout" | "no-mailbox" | "malformed"
    std::string payload; // reply body (empty on timeout / malformed)
    std::uint64_t correlation_id = 0;
};
// Issue #2401: structured result for agent_reply (no hang).
struct ReplyResult {
    bool ok = false;
    // "ok" | "unknown-corr" | "closed" | "backpressure" | "no-mailbox"
    // | "reply-not-target" (#4061, production only)
    std::string status;
};
// Issue #2538: parsed ask envelope (typed fields preferred, text fallback).
struct AskEnvelope {
    std::uint64_t correlation_id = 0;
    std::string_view body; // view into MailMessage::payload
    bool typed = false;    // true when match used MailKind/correlation_id
};
// Pending-ask route: one wait-window mailbox plus the ask target's fiber
// id. Not an AgentRegistry — the row dies with the ask (#1966).
// Issue #4061: target_fiber is the id agent_ask already stamped on the
// outbound MailMessage. Production reply must match it. A shared_ptr
// assignment (test injection) stores the mailbox and clears the fiber.
struct PendingAskRoute {
    std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> mailbox;
    std::uint64_t target_fiber = 0;
    // Issue #4722: fiber that actually consumed the ask from the target's
    // mailbox (delivery receipt). The #4061 production gate compares the
    // REPLIER against target_fiber only, which refuses a legitimate
    // in-process responder that is not the agent body but did receive the
    // request (the :attach-mailbox / shared-mailbox responder pattern). The
    // receipt is written by agent_recv_result on the pop, so a forger that
    // never received the ask still has delivered_to == 0 and stays refused.
    std::uint64_t delivered_to = 0;
    // Issue #4506/#4722: asker fiber id for directed wake on the per-ask
    // reply mailbox (anonymous broadcast held_ref must not wake the asker).
    std::uint64_t asker_fiber = 0;
    PendingAskRoute() = default;
    PendingAskRoute(std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> mb,
                    std::uint64_t fiber = 0)
        : mailbox(std::move(mb))
        , target_fiber(fiber) {}
    PendingAskRoute& operator=(std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> mb) {
        mailbox = std::move(mb);
        target_fiber = 0;
        delivered_to = 0;
        asker_fiber = 0;
        return *this;
    }
};
// Pending-ask table: corr_id → per-ask reply route.
// Lifetime = one agent_ask wait window only (RAII unregister).
// NOT AgentRegistry / global agent map (#1966).
inline std::mutex g_pending_ask_mu;
inline std::unordered_map<std::uint64_t, PendingAskRoute> g_pending_asks;
// Issue #4722: record the fiber that popped the ask from the target mailbox.
// Best-effort by design (the asker may already have timed out and erased the
// row): a missing row is not an error, and a later duplicate pop of the same
// corr just overwrites with the same consumer.
inline void note_ask_delivered_to(std::uint64_t corr_id, std::uint64_t fiber_id) noexcept {
    if (corr_id == 0 || fiber_id == 0)
        return;
    std::scoped_lock<std::mutex> lock(g_pending_ask_mu);
    auto it = g_pending_asks.find(corr_id);
    if (it != g_pending_asks.end())
        it->second.delivered_to = fiber_id;
}
[[nodiscard]] inline std::string format_ask_prefix(std::uint64_t corr_id) {
    std::string p;
    p.reserve(::aura::scale::kTwentyFour);
    p.append("ask:");
    p.append(std::to_string(corr_id));
    p.append(":");
    return p;
}
[[nodiscard]] inline std::string format_reply_prefix(std::uint64_t corr_id) {
    std::string p;
    p.reserve(::aura::scale::kTwentyFour);
    p.append("reply:");
    p.append(std::to_string(corr_id));
    p.append(":");
    return p;
}
[[nodiscard]] inline std::string format_ask_payload(std::uint64_t corr_id, std::string_view body) {
    std::string p = format_ask_prefix(corr_id);
    p.append(body);
    return p;
}
[[nodiscard]] inline std::string format_reply_payload(std::uint64_t corr_id,
                                                      std::string_view body) {
    std::string p = format_reply_prefix(corr_id);
    p.append(body);
    return p;
}
// Issue #2538: extract ask corr+body. Prefers typed MailKind::Ask +
// correlation_id (no payload text parse). Falls back to "ask:<id>:" prefix.
[[nodiscard]] inline std::optional<AskEnvelope>
try_parse_ask(const serve::mf_mailbox::MailMessage& m) noexcept {
    using serve::mf_mailbox::MailKind;
    if (m.kind == MailKind::Ask && m.correlation_id != 0) {
        AskEnvelope e;
        e.correlation_id = m.correlation_id;
        e.typed = true;
        const auto prefix = format_ask_prefix(m.correlation_id);
        if (m.payload.size() >= prefix.size() && m.payload.compare(0, prefix.size(), prefix) == 0) {
            e.body = std::string_view(m.payload).substr(prefix.size());
        } else {
            // Pure typed body (no dual-write prefix).
            e.body = std::string_view(m.payload);
        }
        return e;
    }
    // Legacy text-prefix path (#2231).
    constexpr std::string_view kAsk = "ask:";
    if (m.payload.size() < kAsk.size() || m.payload.compare(0, kAsk.size(), kAsk) != 0)
        return std::nullopt;
    const auto colon = m.payload.find(':', kAsk.size());
    if (colon == std::string::npos)
        return std::nullopt;
    const auto corr_s = m.payload.substr(kAsk.size(), colon - kAsk.size());
    std::uint64_t corr = 0;
    try {
        corr = static_cast<std::uint64_t>(std::stoull(corr_s));
    } catch (...) {
        return std::nullopt;
    }
    if (corr == 0)
        return std::nullopt;
    AskEnvelope e;
    e.correlation_id = corr;
    e.typed = false;
    e.body = std::string_view(m.payload).substr(colon + 1);
    return e;
}
// Issue #2538: extract reply body for expected corr. Typed path first.
// Returns nullopt when message is not a matching reply.
[[nodiscard]] inline std::optional<std::string>
try_match_reply(const serve::mf_mailbox::MailMessage& m, std::uint64_t expected_corr,
                bool* matched_typed = nullptr) noexcept {
    using serve::mf_mailbox::MailKind;
    if (matched_typed)
        *matched_typed = false;
    if (m.kind == MailKind::Reply && m.correlation_id == expected_corr && expected_corr != 0) {
        if (matched_typed)
            *matched_typed = true;
        const auto prefix = format_reply_prefix(expected_corr);
        if (m.payload.size() >= prefix.size() && m.payload.compare(0, prefix.size(), prefix) == 0) {
            return m.payload.substr(prefix.size());
        }
        // Pure typed body (no dual-write prefix) — AC1: no text parse needed
        // for match; body is the full payload.
        return m.payload;
    }
    // Legacy text-prefix path (#2231 / #2401).
    const auto prefix = format_reply_prefix(expected_corr);
    if (m.payload.size() >= prefix.size() && m.payload.compare(0, prefix.size(), prefix) == 0) {
        if (matched_typed)
            *matched_typed = false;
        return m.payload.substr(prefix.size());
    }
    return std::nullopt;
}
// Issue #2401 / #2538: standard worker-side reply path.
// Stamps MailKind::Reply + correlation_id (typed) and dual-writes
// "reply:<corr>:" + body for legacy consumers. Pushes to:
//   1) explicit reply_dest if non-null, else
//   2) pending-ask table entry for corr_id (registered by agent_ask).
// Priority Normal (documented). Unknown corr / closed → structured fail
// (no hang). Optional `from` stamps from_fiber. Issue #4061: on the
// pending-table path, production also requires that fiber (or `from`)
// to be the ask target. Soft / Off still delivers by corr.
[[nodiscard]] inline ReplyResult
agent_reply(std::uint64_t corr_id, std::string_view body,
            serve::mf_mailbox::MultiFiberMailbox* reply_dest = nullptr, AgentHandle* from = nullptr,
            std::optional<std::uint64_t> held_token = std::nullopt) noexcept {
    ReplyResult out;
    std::shared_ptr<serve::mf_mailbox::MultiFiberMailbox> held;
    serve::mf_mailbox::MultiFiberMailbox* dest = reply_dest;
    std::uint64_t reply_wake_fiber = 0;
    if (!dest) {
        std::scoped_lock<std::mutex> lock(g_pending_ask_mu);
        auto it = g_pending_asks.find(corr_id);
        if (it == g_pending_asks.end() || !it->second.mailbox) {
            out.status = "unknown-corr";
            g_orch_module_stats.agent_reply_fail_total.fetch_add(1, std::memory_order_relaxed);
            return out;
        }
        // Issue #4061: production only. Soft / Off does not read the
        // fiber and still delivers by corr. Mismatch leaves the row.
        // Issue #4722: the target is not the only legitimate replier — an
        // in-process responder fiber (shared / :attach-mailbox consumer) that
        // RECEIVED this ask is the requester's chosen server. Accept the
        // receipt holder too; delivered_to is written by agent_recv_result on
        // the actual pop, so a fiber that never received the ask (and the
        // #4061 forged-reply fixture) still has delivered_to == 0 and fails.
        // Identity goes through orch_current_fiber_id() so the CLI thread
        // backend (no Fiber object) names its body instead of reporting 0.
        if (aura::compiler::typed_audit::production_defaults_active()) {
            std::uint64_t replier = orch_current_fiber_id();
            if (replier == 0 && from && from->ok)
                replier = from->id;
            const auto route = it->second;
            if (replier == 0 || (replier != route.target_fiber &&
                                 (route.delivered_to == 0 || replier != route.delivered_to))) {
                out.status = "reply-not-target";
                g_orch_module_stats.agent_reply_fail_total.fetch_add(1, std::memory_order_relaxed);
                return out;
            }
        }
        held = it->second.mailbox;
        dest = held.get();
        reply_wake_fiber = it->second.asker_fiber;
    }
    if (!dest) {
        out.status = "no-mailbox";
        g_orch_module_stats.agent_reply_fail_total.fetch_add(1, std::memory_order_relaxed);
        return out;
    }
    if (dest->closed()) {
        out.status = "closed";
        g_orch_module_stats.agent_reply_fail_total.fetch_add(1, std::memory_order_relaxed);
        return out;
    }
    serve::mf_mailbox::MailMessage msg;
    msg.payload = format_reply_payload(corr_id, body); // dual-write legacy prefix
    msg.priority = serve::mf_mailbox::MailPriority::Normal;
    msg.to_fiber = 0;                  // any / broadcast on per-ask temp mailbox
    msg.wake_fiber = reply_wake_fiber; // #4506/#4722: directed asker wake
    // Issue #2538: typed correlation fields (primary match path).
    msg.correlation_id = corr_id;
    msg.kind = serve::mf_mailbox::MailKind::Reply;
    if (from && from->ok)
        msg.from_fiber = from->id;
    // Issue #4049: stamped reply (post-handoff held token) rides the same
    // recv-gate contract as agent-send — handoff_completed set so the
    // consume-side stale gate never drops a live reply.
    if (held_token)
        stamp_mail_message_handoff_completed(msg, *held_token);
    // Issue #4384: per-ask reply mailboxes are born without a scope, so
    // credit / high-water note_self_backpressure used to charge the
    // process bucket before the replier note below. Copy the replier's
    // scope first. A scope the caller already set is left alone.
    if (from && from->ok && dest->bp_scope_id().empty() && !from->bp_scope_id.empty())
        dest->set_bp_scope_id(from->bp_scope_id);
    serve::mf_mailbox::clear_mailbox_bp_self_noted();
    const auto st = dest->push(std::move(msg));
    // Issue #3940: charge the same per-scope BP gauge as agent_send.
    // Issue #4049: the gauge is the REPLYING agent's scope (from), and the
    // producer-throttle arm mirrors agent_send so reply storms degrade the
    // replier, not the process. No handle under production_defaults_active:
    // the process bucket stays clean — the event lands on the at-cap
    // overflow observability gauge instead (never admit-poison for
    // unrelated tenants). Soft/Off empty scope keeps the process bucket
    // (existing contract).
    // Issue #4384: when push already noted this same scope, do not charge
    // it again. Mutation-hold / delivery-safety BP does not note inside
    // push, so the call below still runs for those arms.
    if (st == serve::mf_mailbox::PushStatus::Backpressure) {
        if (from && from->ok) {
            const bool push_noted_same = serve::mf_mailbox::mailbox_bp_self_noted() &&
                                         dest->bp_scope_id() == from->bp_scope_id;
            if (!push_noted_same)
                note_mailbox_bp_recent_event(from->bp_scope_id, from->id);
            if (from->producer_bp_budget > 0) {
                ++from->consecutive_bp_count;
                from->last_producer_bp_us = orch_now_us();
                if (!from->producer_throttled &&
                    from->consecutive_bp_count >= from->producer_bp_budget) {
                    from->producer_throttled = true;
                    // Throttle semantics (#2887): cooperative helper_stop
                    // only — no body cancel and no mailbox detach.
                    // Issue #4562: proxy throttle is local. Do not park the
                    // source keepalive helper on the shared liveness.
                    if (from->liveness && !from->import_proxy)
                        from->liveness->helper_stop.store(true, std::memory_order_release);
                    g_orch_module_stats.agent_producer_throttle_enter_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        } else if (production_defaults_active()) {
            g_scope_bp_overflow.recent.fetch_add(1, std::memory_order_relaxed);
            g_scope_bp_overflow.last_event_us.store(orch_now_us(), std::memory_order_release);
        } else {
            note_mailbox_bp_recent_event(std::string_view{}, 0);
        }
    }
    if (st == serve::mf_mailbox::PushStatus::Ok) {
        out.ok = true;
        out.status = "ok";
        g_orch_module_stats.agent_reply_total.fetch_add(1, std::memory_order_relaxed);
        g_orch_module_stats.agent_reply_typed_total.fetch_add(1, std::memory_order_relaxed);
        // Issue #4049: Ok heals the producer arm, same as agent_send.
        if (from && from->producer_bp_budget > 0) {
            from->consecutive_bp_count = 0;
            if (from->producer_throttled) {
                from->producer_throttled = false;
                g_orch_module_stats.agent_producer_throttle_clear_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
        }
        return out;
    }
    if (st == serve::mf_mailbox::PushStatus::Backpressure) {
        out.status = "backpressure";
    } else if (st == serve::mf_mailbox::PushStatus::Closed) {
        out.status = "closed";
    } else {
        out.status = "no-mailbox";
    }
    g_orch_module_stats.agent_reply_fail_total.fetch_add(1, std::memory_order_relaxed);
    return out;
}
// Overload: self handle first (issue pseudo-code shape).
[[nodiscard]] inline ReplyResult
agent_reply(AgentHandle& self, std::uint64_t corr_id, std::string_view body,
            serve::mf_mailbox::MultiFiberMailbox* reply_dest = nullptr,
            std::optional<std::uint64_t> held_token = std::nullopt) noexcept {
    return agent_reply(corr_id, body, reply_dest, &self, held_token);
}
[[nodiscard]] inline AskResult agent_ask(AgentHandle& target, std::string_view body,
                                         std::uint64_t timeout_ms) noexcept {
    AskResult out;
    if (!target.ok || !target.mailbox) {
        out.status = "no-mailbox";
        return out;
    }
    // Issue #3940: Guard-live Policy A would empty the reply recv and
    // busy-spin to timeout. Typed deny (same recv-under-boundary as
    // orch:agent-recv) — do not send then spin. Soft/Off: skip.
    if (aura::compiler::typed_audit::production_defaults_active() &&
        aura_evaluator_mutation_boundary_depth() > 0) {
        out.status = "recv-under-boundary";
        return out;
    }
    // Process atomic correlation id (no global agent map).
    static std::atomic<std::uint64_t> g_ask_corr_id{0};
    const auto corr_id = g_ask_corr_id.fetch_add(1, std::memory_order_relaxed) + 1;
    out.correlation_id = corr_id;
    // Fresh reply mailbox so unrelated traffic doesn't interleave.
    auto reply_mb = std::make_shared<serve::mf_mailbox::MultiFiberMailbox>(
        /*high_water=*/::aura::scale::kBits16);
    // Issue #4722: attach the asker for the ask window only. A per-ask
    // mailbox has no attacher, so MultiFiberMailbox::push's
    // notify_all_unlocked walk found nobody to wake: a reply landing while
    // agent_ask was parked stayed invisible until the park deadline, and the
    // deadline check (now >= deadline) then reported "timeout" with the
    // reply already queued — after which the responder's agent_reply hit
    // "unknown-corr" because the pending row died with the ask. Attach makes
    // push write the asker's eventfd + mark it Ready, so the IO thread
    // re-enqueues it and the very next recv pops the reply. Detach on every
    // exit path (RAII) restores the pre-ask fiber↔mailbox binding.
    auto* asker_fiber = serve::g_current_fiber;
    struct AskReplyAttach {
        serve::mf_mailbox::MultiFiberMailbox* mb = nullptr;
        serve::Fiber* fiber = nullptr;
        AskReplyAttach(serve::mf_mailbox::MultiFiberMailbox* m, serve::Fiber* f)
            : mb(m)
            , fiber(f) {
            if (mb != nullptr && fiber != nullptr) {
                mb->attach(fiber);
                // Issue #4506/#4722: directed wake only — agent_reply targets
                // the asker via wake_fiber; an anonymous broadcast held_ref
                // push stays queued so the steal walk clears its stamp first.
                mb->set_directed_wake_only(true);
            }
        }
        ~AskReplyAttach() {
            if (mb != nullptr) {
                mb->set_directed_wake_only(false);
                if (fiber != nullptr)
                    mb->detach(fiber);
            }
        }
        AskReplyAttach(const AskReplyAttach&) = delete;
        AskReplyAttach& operator=(const AskReplyAttach&) = delete;
        AskReplyAttach(AskReplyAttach&&) = delete;
        AskReplyAttach& operator=(AskReplyAttach&&) = delete;
    } reply_attach{reply_mb.get(), asker_fiber};
    // Issue #4384: the ask target is the replier. Stamp its scope so a
    // later reply push notes that gauge. Empty stays unset (production
    // push then refuses the process bucket). Explicit "-" is copied.
    if (!target.bp_scope_id.empty())
        reply_mb->set_bp_scope_id(target.bp_scope_id);
    // Issue #2401: register so agent_reply(corr, body) can find dest.
    {
        std::scoped_lock<std::mutex> lock(g_pending_ask_mu);
        PendingAskRoute route{reply_mb, target.id};
        if (asker_fiber != nullptr)
            route.asker_fiber = asker_fiber->id();
        g_pending_asks[corr_id] = std::move(route);
    }
    // RAII unregister on every exit path (ok / timeout / malformed / early).
    struct PendingAskGuard : ::aura::core::NoCopy {
        std::uint64_t id;
        ~PendingAskGuard() {
            std::scoped_lock<std::mutex> lock(g_pending_ask_mu);
            g_pending_asks.erase(id);
        }
    } pending_guard{{}, corr_id};
    // Issue #4506: the per-ask reply mailbox is the mailbox this fiber
    // waits on for the whole ask window, but it is never attach()ed, so
    // Fiber::mailbox_ stays the body mailbox (or null) and the #3369
    // steal walk never saw it — a held_ref reply already queued on
    // reply_mb kept its stamp through a steal and agent_ask published
    // the stale stable-ref as ok. Register reply_mb so the steal walk
    // clears the stamp (same consume gate as #3565 / #4049: recv then
    // returns stale_handoff → status handoff-required). Host threads
    // have no steal — no registration without a current fiber. Depth-
    // counted with the recv-park registration; this ask-window entry is
    // what keeps the reply mailbox visible between park/resume cycles.
    struct ParkedReplyGuard : ::aura::core::NoCopy {
        std::uint64_t fid = 0;
        serve::mf_mailbox::MultiFiberMailbox* mb = nullptr;
        ~ParkedReplyGuard() {
            if (mb != nullptr)
                serve::mf_mailbox::clear_fiber_parked_mailbox(fid, mb);
        }
    } parked_reply_guard;
    if (asker_fiber != nullptr) {
        parked_reply_guard.fid = asker_fiber->id();
        parked_reply_guard.mb = reply_mb.get();
        serve::mf_mailbox::note_fiber_parked_mailbox(parked_reply_guard.fid, parked_reply_guard.mb);
    }
    serve::mf_mailbox::MailMessage msg;
    msg.payload = format_ask_payload(corr_id, body); // dual-write legacy prefix
    msg.priority = serve::mf_mailbox::MailPriority::Normal;
    msg.to_fiber = target.id;
    // Issue #2538: typed correlation fields (primary match path).
    msg.correlation_id = corr_id;
    msg.kind = serve::mf_mailbox::MailKind::Ask;
    // Issue #3940: route through agent_send so named-scope BP / producer
    // throttle match orch:agent-send (ask storms no longer leave the
    // gauge dark). String payload stays string (no held_ref invent).
    auto st = agent_send(target, std::move(msg)); // orch-raw-send-ok
    // Issue #4040: push status is not a recv deadline. BP / handoff stay
    // on the send counters (agent_send already notes the scope gauge).
    // agent_ask_timeout_total bumps only when the reply wait expires.
    if (st == serve::mf_mailbox::PushStatus::Backpressure) {
        out.status = "backpressure";
        return out;
    }
    if (st == serve::mf_mailbox::PushStatus::HandoffRequired) {
        out.status = "handoff-required";
        return out;
    }
    if (st != serve::mf_mailbox::PushStatus::Ok) {
        out.status = "no-mailbox";
        return out;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            out.status = "timeout";
            g_orch_module_stats.agent_ask_timeout_total.fetch_add(1, std::memory_order_relaxed);
            return out;
        }
        const auto remaining_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        bool stale_handoff = false;
        bool boundary_reject = false;
        auto m = reply_mb->recv(/*wait=*/true, remaining_ms, /*fiber_id=*/0, &stale_handoff,
                                &boundary_reject);
        // Issue #3940: Guard-live Policy A empty is a typed deny, not a
        // timeout from busy-spin. Soft/Off: no extra intern (continue).
        if (boundary_reject && aura::compiler::typed_audit::production_defaults_active()) {
            out.status = "recv-under-boundary";
            return out;
        }
        // Issue #4049: the reply gate consumed a stale held_ref — typed
        // handoff-required beats continue-until-timeout (the consumed
        // message cannot come back; spinning only burns the ask budget and
        // misreports the failure as timeout).
        if (stale_handoff) {
            out.status = "handoff-required";
            return out;
        }
        if (!m)
            continue;
        // Issue #2538: typed match first, then legacy text prefix (AC1/AC2).
        bool typed = false;
        if (auto body_opt = try_match_reply(*m, corr_id, &typed)) {
            out.ok = true;
            out.status = "ok";
            out.payload = std::move(*body_opt);
            g_orch_module_stats.agent_ask_total.fetch_add(1, std::memory_order_relaxed);
            if (typed) {
                g_orch_module_stats.agent_ask_typed_match_total.fetch_add(
                    1, std::memory_order_relaxed);
            }
            return out;
        }
        // Non-matching on per-ask mailbox → malformed (AC5: no silent drop).
        out.status = "malformed";
        out.payload = m->payload;
        return out;
    }
}
// ── Issue #2008: supervisor liveness watch ─────────────
enum class KeepaliveWatchStatus : std::uint8_t {
    Alive = 0,   // keepalive (or activity) observed within stall window
    Stalled = 1, // no keepalive within stall window
    Done = 2,    // agent body finished
    Closed = 3,  // invalid handle / keepalive disabled / no mailbox
};
struct KeepaliveWatchResult {
    KeepaliveWatchStatus status = KeepaliveWatchStatus::Closed;
    std::uint64_t last_keepalive_us = 0;
    bool cancelled = false; // true when cancel_on_stall fired request_cancel
    std::optional<serve::mf_mailbox::MailMessage> message;
    // Issue #3954: distinct body vs helper stall (no new query keys).
    bool body_stalled = false;
    bool helper_stalled = false;
};
// Issue #2229: supervision policy surface for long-lived agent
// stall responses. Extends the existing StallPolicy (#2161,
// ReportOnly + Cancel) with RestartN — re-spawn the body under
// the same AgentSpec / name rules, capped at max_restarts with a
// consecutive-stall circuit. Used by AgentScope::watch_all to
// turn "kill on stall" into recoverable multi-agent coordination
// (the issue's gap). Phase A: ReportOnly + Cancel (formalize).
// Phase B: RestartN. Phase C: optional CircuitBreaker mirror of
// #2007 deferred (follow-up).
enum class AgentFailureAction : std::uint8_t {
    ReportOnly = 0, // aggregate counts only; no cancel, no restart
    Cancel = 1,     // request_cancel the stalled body + helper
    RestartN = 2,   // re-spawn body under the same AgentSpec / name rules
    // Issue #2887: cooperative producer degrade under BP storm —
    // helper_stop / yield-budget tighten only; no forced body kill
    // beyond existing reclaim protocol (AC3).
    Throttle = 3,
};
[[nodiscard]] inline const char* on_join_fail_action_name(AgentFailureAction a) noexcept {
    switch (a) {
        case AgentFailureAction::Cancel:
            return "cancel";
        case AgentFailureAction::RestartN:
            return "restart-n";
        case AgentFailureAction::Throttle:
            return "throttle";
        default:
            return "report-only";
    }
}
struct AgentFailurePolicy {
    // Response to a single stall observed in watch_all. Default
    // Cancel matches the existing StallPolicy::Cancel behaviour
    // (#2161) so callers adopting AgentFailurePolicy get the
    // same out-of-the-box semantics.
    AgentFailureAction on_stall = AgentFailureAction::Cancel;
    // Response to a non-Ok join (Timeout / Cancelled) on the
    // scope level. Default ReportOnly (AC3 / #2229 / #3052).
    // Issue #3208: the *struct* default stays ReportOnly. When
    // join_all is called without an explicit AgentFailurePolicy,
    // production injects Cancel (env AURA_JOIN_FAIL_ACTION can
    // force report/cancel). Explicit ReportOnly is unchanged.
    // RestartN re-spawns under stored specs_ from AgentScope::spawn
    // only (copyable body). Bare spawn_agent_with_mailbox / empty body
    // is not restart fuel (#3250): skip is observable
    // (agent_restart_skipped_no_spec_total + hash fields); production
    // degrades to Cancel. Soft / ReportOnly: zero extra. Reclaimed +
    // still-running / deferred is never restart/cancel fuel (#2661).
    AgentFailureAction on_join_fail = AgentFailureAction::ReportOnly;
    // Issue #2887: response when scope-local (or process) mailbox BP
    // recent ≥ bp_threshold during watch_all. Default ReportOnly —
    // no behaviour change for callers that never set the policy (AC1).
    // Cancel → request_cancel scope handles with mailboxes.
    // Throttle → cooperative helper_stop only (no body kill).
    // RestartN → same re-spawn path as on_stall RestartN (capped).
    AgentFailureAction on_backpressure = AgentFailureAction::ReportOnly;
    // Issue #2887 / #2948: BP recent threshold for on_backpressure.
    // 0 = use process admit threshold via resolve_bp_threshold
    // (policy_zero_means_process_default=true — NOT the #2591
    // spec-override=0 "always reject" meaning). Explicit N>0 overrides.
    // When both resolve to 0 (admit opt-out + no override), BP degrade
    // is a no-op. See resolve_bp_threshold comment for the asymmetry.
    std::uint64_t bp_threshold = 0;
    // RestartN cap. 0 = restart disabled (Cancel-only behaviour).
    std::uint32_t max_restarts = 0;
    // Circuit-like threshold: after this many consecutive
    // observed stalls, the scope force-downgrades to Cancel
    // even if on_stall == RestartN. Bumps
    // agent_consecutive_stall_total once per stall observed.
    std::uint32_t consecutive_stall_limit = 3;
    // Optional backoff between cancel + join drain + respawn
    // in RestartN path. 0 = no backoff (immediate respawn).
    std::uint32_t restart_backoff_ms = 0;
    // Issue #4003: production watch_all RestartN join-drain budget before
    // replace. 0 → kDefaultJoinDrainMs. Soft ignores (historical replace).
    std::uint32_t restart_drain_ms = static_cast<std::uint32_t>(kDefaultJoinDrainMs);
};
// StallPolicy (#2161) is the binary ReportOnly / Cancel subset
// preserved for callers that don't need the new RestartN surface.
// Kept in agent_scope.h for backward compat.
namespace agent_scope_compat {
    // Map StallPolicy::ReportOnly / Cancel to the new AgentFailureAction
    // enum (RestartN has no StallPolicy equivalent; callers wanting
    // RestartN must use AgentFailurePolicy directly).
    inline AgentFailureAction stall_to_failure_action(bool cancel_on_stall) noexcept {
        return cancel_on_stall ? AgentFailureAction::Cancel : AgentFailureAction::ReportOnly;
    }
} // namespace agent_scope_compat
// Issue #2539: unidirectional FailurePolicy (#2007 batch) →
// AgentFailurePolicy (#2229 long-lived) mapping bridge.
//
// Semantic boundary (documented; do not invert without a new API):
//   - FailurePolicy: body-error admit/retry under parallel_intend.
//   - AgentFailurePolicy: stall response under AgentScope::watch_all.
//   - RestartN is only meaningful for long-lived agents with keepalive;
//     max_restarts=0 leaves RestartN capped at zero (no re-spawn).
//   - Calling this bridge does not change default AgentFailurePolicy
//     or ParallelPolicy behaviour for callers that never use it (AC3).
//
// Mapping table (AC2 / #3052 AC4 / #4114):
//   FailFast        → on_stall=Cancel; production defaults (#4114) also
//                     arm on_join_fail=Cancel so a composed FailFast
//                     routes apply_workflow through compose_supervised_batch
//                     (#3969 AC2 path). Soft / Off keep ReportOnly
//                     (zero-cost observe-first). Explicit post-compose
//                     ReportOnly is still honored (#3969 AC1 face).
//   CollectAll      → on_stall=ReportOnly
//   RetryN          → on_stall=RestartN AND on_join_fail=RestartN,
//                     max_restarts from arg (retry-on-batch-fail
//                     projects onto scope join). Does not overwrite
//                     an already-constructed AgentFailurePolicy.
//                     #4237: max_restarts=0 (the default) is restart
//                     belief without fuel — compose flags it via
//                     restart_fuel_missing (no deny; observe-only).
//   CircuitBreaker  → on_stall=Cancel, consecutive_stall_limit aligned.
//                     production (#4236) also arms on_join_fail=Cancel
//                     (mirror #4114) so a composed CircuitBreaker
//                     cancels/joins live Scope agents on batch Timeout /
//                     QuotaExceeded residual. Soft / Off keep ReportOnly
//                     (zero-cost observe-first); explicit post-compose
//                     ReportOnly still wins (#3969 AC1 face).
//
// Optional language sugar (orch:supervise-batch / apply after
// parallel_intend) is deferred — this issue ships the mapping API only.
inline constexpr int kFailurePolicyBridgeIssue = 2539;
[[nodiscard]] inline AgentFailurePolicy
to_agent_policy(serve::parallel_orch::FailurePolicy p, std::uint32_t max_restarts = 0,
                std::uint32_t consecutive_stall_limit = 3,
                std::uint32_t restart_backoff_ms = 0) noexcept {
    AgentFailurePolicy out; // defaults match #2229 (Cancel / limit=3 / restarts=0)
    using FP = serve::parallel_orch::FailurePolicy;
    switch (p) {
        case FP::FailFast:
            out.on_stall = AgentFailureAction::Cancel;
            // Issue #4114: under production defaults FailFast arms
            // on_join_fail=Cancel so a composed FailFast workflow routes
            // apply_workflow through compose_supervised_batch (#3969 AC2
            // path) — batch failure cancels/joins live Scope agents
            // without a second explicit knob. Soft / Off keep ReportOnly
            // (zero-cost observe-first); an explicit post-compose
            // ReportOnly override still wins (#3969 AC1 face).
            if (production_defaults_active())
                out.on_join_fail = AgentFailureAction::Cancel;
            break;
        case FP::CollectAll:
            out.on_stall = AgentFailureAction::ReportOnly;
            break;
        case FP::RetryN:
            out.on_stall = AgentFailureAction::RestartN;
            out.on_join_fail = AgentFailureAction::RestartN; // #3052 AC4
            out.max_restarts = max_restarts;
            out.restart_backoff_ms = restart_backoff_ms;
            break;
        case FP::CircuitBreaker:
            out.on_stall = AgentFailureAction::Cancel;
            out.consecutive_stall_limit = consecutive_stall_limit;
            // Issue #4236: under production defaults CircuitBreaker also
            // arms on_join_fail=Cancel (mirror #4114 FailFast) so a
            // composed CircuitBreaker routes apply_workflow through
            // compose_supervised_batch (#3969 AC2 path) — a batch Timeout /
            // QuotaExceeded residual cancels/joins live Scope agents
            // without a second explicit knob. Soft / Off keep ReportOnly
            // (zero-cost observe-first); an explicit post-compose
            // ReportOnly override still wins (#3969 AC1 face).
            if (production_defaults_active())
                out.on_join_fail = AgentFailureAction::Cancel;
            break;
    }
    return out;
}
// Overload: pull RetryN max_retries / CircuitBreaker consecutive_fail_limit
// / retry_backoff_ms from ParallelPolicy (via resolved_failure_policy).
[[nodiscard]] inline AgentFailurePolicy
to_agent_policy(const serve::parallel_orch::ParallelPolicy& pp) noexcept {
    const auto fp = serve::parallel_orch::resolved_failure_policy(pp);
    return to_agent_policy(fp, pp.max_retries, pp.consecutive_fail_limit, pp.retry_backoff_ms);
}
// ── Issue #2756: workflow-level FailurePolicy composition ──────────────
// Composes batch FailurePolicy (#2007 parallel_intend) + long-lived
// AgentFailurePolicy (#2229 AgentScope::watch_all) + residual/reclaim
// preference into a single host-facing contract. Additive over #2539
// bridge — existing defaults unchanged when the helper is not used.
//
// Typical production workflow:
//   parallel_intend (hypothesis fan-out) → AgentScope (long-lived) → residual
//
// Non-goals: durable saga log; changing #2661 hard-reclaim mechanics;
// automatic cross-scope RestartN (still scope-local).
//
// Residual preference: Soft / Report / Defer stay observe-only (do NOT
// alter complete_agent_join_cleanup / Scheduler::note_orphan_fiber).
// Production + explicit Cancel / JoinDrain run cancel_all + short
// join_all (existing join path; #2661 no early free). Hosts observe
// residual-reclaim-under-policy-total plus residual-action.
enum class ResidualReclaimPreference : std::uint8_t {
    Report = 0, // default / Soft: observe residual only (#2661 unchanged)
    ObserveOnly = Report,
    Cancel = 1, // production + explicit: cancel_all + short join drain
    CancelOnResidual = Cancel,
    Defer = 2,     // still observe; #2661 deferred cleanup already applies
    JoinDrain = 3, // production + explicit: join_all short drain (no cancel)
    JoinDrainOnResidual = JoinDrain,
};
struct WorkflowFailurePolicy {
    // Batch phase (parallel_intend / parallel_run).
    serve::parallel_orch::FailurePolicy batch_policy =
        serve::parallel_orch::FailurePolicy::CollectAll;
    bool fail_fast = false; // convenience → FailFast (matches ParallelPolicy)
    std::uint32_t max_retries = 0;
    std::uint32_t consecutive_fail_limit = 3;
    std::uint32_t retry_backoff_ms = 0;
    // Supervision phase (AgentScope::watch_all) — filled by compose via
    // to_agent_policy (#2539). Callers may override after compose.
    AgentFailurePolicy agent_policy{};
    // Residual / reclaim preference. Soft / Report / Defer: observe-only
    // (#2661 preserved). Production + Cancel / JoinDrain: explicit action.
    ResidualReclaimPreference residual = ResidualReclaimPreference::Report;
    // Issue #3969: C++ adapter :pure flag for decide_isolation. Default
    // false (not transactional). Aura :pure stays best-effort elsewhere.
    bool pure = false;
    // Issue #4237: RestartN belief vs fuel. True when the compose armed a
    // RestartN action (on_stall and/or on_join_fail) with max_restarts == 0
    // — the policy/hash then reads "restart-n" while the scope can never
    // re-spawn (join arm exhausts; watch arm skips per #3730/#3250). Pure
    // derived face: no deny, no counter at compose — the runtime no-op
    // faces stay the existing agent_restart_exhausted_total /
    // agent_restart_skipped_no_spec_total counters. Soft / Off: policy
    // behaviour unchanged (observe-only in both faces). Appended at
    // struct END — additive over #2756/#3206/#3969 fields.
    bool restart_fuel_missing = false;
};
// Issue #4237: RestartN belief vs fuel. A composed policy arms RestartN
// (commercial restart face) but the scope re-spawn is fueled by
// max_restarts > 0 plus a restartable spec / keepalive (#3250 / #3730).
// With max_restarts == 0 the action can only exhaust / skip — the belief
// without the fuel. Derived once at compose so the Aura hash and C++
// hosts can observe "restart-n is dead fuel" without scraping counters.
// No second orch model: the runtime no-op faces are unchanged.
inline constexpr int kRestartFuelMissingIssue = 4237;
[[nodiscard]] inline bool agent_restart_fuel_missing(const AgentFailurePolicy& ap) noexcept {
    const bool restart_armed = ap.on_stall == AgentFailureAction::RestartN ||
                               ap.on_join_fail == AgentFailureAction::RestartN;
    return restart_armed && ap.max_restarts == 0;
}
inline constexpr int kWorkflowFailurePolicyIssue = 2756;
inline constexpr int kWorkflowApplySugarIssue = 2852; // #2852 supervised-batch / apply_workflow
// Issue #3495: Aura orch:supervise-batch / run-workflow residual arm
// call apply_workflow / apply_residual_reclaim_action (not a hardcoded
// observe hash). Soft / Report / Defer still observe.
inline constexpr int kSuperviseBatchApplyIssue = 3495;
// Issue #2843: Aura language surface for WorkflowFailurePolicy (compose prim).
inline constexpr int kWorkflowComposeAuraIssue = 2843;
// Issue #2974: multi-stage workflow primitive (ordered stages over
// parallel_intend + optional scope watch + residual observe-only).
inline constexpr int kWorkflowRunIssue = 2974;
// Issue #3206: residual preference can cancel / join-drain under production
// when explicitly set. Soft / Report stay observe-only.
inline constexpr int kWorkflowResidualActionIssue = 3206;
// Issue #3208: production default on_join_fail is Cancel when the
// caller left AgentFailurePolicy unset. Soft / explicit ReportOnly
// stay ReportOnly (zero extra action).
inline constexpr int kJoinFailProductionDefaultIssue = 3208;
// Issue #3969: thin compose_supervised_batch adapter. apply_workflow
// stays observe-first; the adapter runs only when the caller sets
// agent_policy.on_join_fail to something other than ReportOnly.
inline constexpr int kComposeSupervisedBatchIssue = 3969;
// Issue #4114: production FailFast compose arms on_join_fail=Cancel in
// the to_agent_policy bridge so commercial hosts that compose FailFast
// cancel/join live Scope agents on batch failure without setting a
// second explicit knob. Soft / Off keep ReportOnly (zero-cost); an
// explicit post-compose ReportOnly is still honored (#3969 AC1 face).
inline constexpr int kFailFastJoinFailProductionArmIssue = 4114;
// Issue #4236: production CircuitBreaker compose arms on_join_fail=Cancel
// in the to_agent_policy bridge (mirror #4114 FailFast) so commercial
// hosts that compose CircuitBreaker cancel/join live Scope agents on a
// batch Timeout / QuotaExceeded residual without a second explicit knob.
// Soft / Off keep ReportOnly (zero-cost); an explicit post-compose
// ReportOnly is still honored (#3969 AC1 face). No new query key — the
// cancel face reuses workflow_* / agent_join_fail_action_cancel_total.
inline constexpr int kCircuitBreakerJoinFailProductionArmIssue = 4236;
// Issue #4000: orch:supervise-batch optional :region-keys forwards into
// TaskSpec / AgentSpec (same decide_isolation SSOT as parallel-intend).
// Missing keys stay Serialized. Production + ≥2 distinct non-zero keys
// takes the RegionConcurrent eval_mu skip (#3840) and stamps fiber TLS
// so try_acquire → try_acquire_for_region (#2724). Do not auto-invent
// keys. Soft / Off unchanged. No new query key.
inline constexpr int kSuperviseBatchRegionKeysIssue = 4000;
// Issue #4050: `orch:supervise-batch` watch-scope path closes its child
// scope before returning (production drain via kResidualJoinDrainMs), the
// supervise spec is a one-shot fiber-clock body, and the returned hash
// carries the supervision outcome (scope-stalled / restart-*) with ok=false
// when production RestartN cancelled or skipped a still-live body.
inline constexpr int kSuperviseBatchScopeJoinIssue = 4050;
// Compose from batch FailurePolicy (+ residual preference). Maps agent
// via the #2539 bridge so FailFast→Cancel, RetryN→RestartN, etc.
// Bumps OrchModuleStats workflow-compose + policy-class counters.
[[nodiscard]] inline WorkflowFailurePolicy
compose_workflow_policy(serve::parallel_orch::FailurePolicy batch,
                        ResidualReclaimPreference residual = ResidualReclaimPreference::Report,
                        std::uint32_t max_retries = 0, std::uint32_t consecutive_fail_limit = 3,
                        std::uint32_t retry_backoff_ms = 0) noexcept {
    WorkflowFailurePolicy w;
    w.batch_policy = batch;
    w.max_retries = max_retries;
    w.consecutive_fail_limit = consecutive_fail_limit;
    w.retry_backoff_ms = retry_backoff_ms;
    w.residual = residual;
    w.agent_policy = to_agent_policy(batch, max_retries, consecutive_fail_limit, retry_backoff_ms);
    // Issue #4237: derive the RestartN fuel face once at compose (pure;
    // face-independent observation — no deny in either face).
    w.restart_fuel_missing = agent_restart_fuel_missing(w.agent_policy);
    // Observability (additive; no-op for callers that never compose).
    g_orch_module_stats.workflow_compose_total.fetch_add(1, std::memory_order_relaxed);
    using FP = serve::parallel_orch::FailurePolicy;
    if (batch == FP::RetryN)
        g_orch_module_stats.workflow_retry_total.fetch_add(1, std::memory_order_relaxed);
    else if (batch == FP::CircuitBreaker)
        g_orch_module_stats.workflow_circuit_open_total.fetch_add(1, std::memory_order_relaxed);
    return w;
}
// Compose from ParallelPolicy (resolved_failure_policy + field threading).
[[nodiscard]] inline WorkflowFailurePolicy compose_workflow_policy(
    const serve::parallel_orch::ParallelPolicy& pp,
    ResidualReclaimPreference residual = ResidualReclaimPreference::Report) noexcept {
    WorkflowFailurePolicy w;
    w.batch_policy = serve::parallel_orch::resolved_failure_policy(pp);
    w.fail_fast = pp.fail_fast;
    w.max_retries = pp.max_retries;
    w.consecutive_fail_limit = pp.consecutive_fail_limit;
    w.retry_backoff_ms = pp.retry_backoff_ms;
    w.residual = residual;
    w.agent_policy = to_agent_policy(pp);
    // Issue #4237: same derived fuel face on the ParallelPolicy overload.
    w.restart_fuel_missing = agent_restart_fuel_missing(w.agent_policy);
    g_orch_module_stats.workflow_compose_total.fetch_add(1, std::memory_order_relaxed);
    using FP = serve::parallel_orch::FailurePolicy;
    if (w.batch_policy == FP::RetryN)
        g_orch_module_stats.workflow_retry_total.fetch_add(1, std::memory_order_relaxed);
    else if (w.batch_policy == FP::CircuitBreaker)
        g_orch_module_stats.workflow_circuit_open_total.fetch_add(1, std::memory_order_relaxed);
    return w;
}
// Project onto ParallelPolicy for parallel_intend / parallel_run (AC1).
[[nodiscard]] inline serve::parallel_orch::ParallelPolicy
to_parallel_policy(const WorkflowFailurePolicy& w) noexcept {
    serve::parallel_orch::ParallelPolicy pp;
    pp.failure_policy = w.batch_policy;
    pp.fail_fast = w.fail_fast;
    pp.max_retries = w.max_retries;
    pp.consecutive_fail_limit = w.consecutive_fail_limit;
    pp.retry_backoff_ms = w.retry_backoff_ms;
    return pp;
}
// Project onto AgentFailurePolicy for AgentScope::watch_all (AC1).
// Returns the agent_policy field (already mapped at compose time).
[[nodiscard]] inline AgentFailurePolicy to_agent_policy(const WorkflowFailurePolicy& w) noexcept {
    return w.agent_policy;
}
// Residual preference helpers. Cancel/JoinDrain still #2661 reclaim
// (join path); they only select the action when production-armed.
[[nodiscard]] inline bool residual_prefers_cancel(const WorkflowFailurePolicy& w) noexcept {
    return w.residual == ResidualReclaimPreference::Cancel;
}
[[nodiscard]] inline bool residual_prefers_defer(const WorkflowFailurePolicy& w) noexcept {
    return w.residual == ResidualReclaimPreference::Defer;
}
[[nodiscard]] inline bool residual_prefers_join_drain(const WorkflowFailurePolicy& w) noexcept {
    return w.residual == ResidualReclaimPreference::JoinDrain;
}
// Issue #2843: string names for Aura hash projection (parity with C++ table).
[[nodiscard]] inline const char*
failure_policy_name(serve::parallel_orch::FailurePolicy p) noexcept {
    using FP = serve::parallel_orch::FailurePolicy;
    switch (p) {
        case FP::FailFast:
            return "fail-fast";
        case FP::CollectAll:
            return "collect-all";
        case FP::RetryN:
            return "retry-n";
        case FP::CircuitBreaker:
            return "circuit-breaker";
    }
    return "collect-all";
}
[[nodiscard]] inline const char* agent_failure_action_name(AgentFailureAction a) noexcept {
    switch (a) {
        case AgentFailureAction::ReportOnly:
            return "report-only";
        case AgentFailureAction::RestartN:
            return "restart-n";
        case AgentFailureAction::Throttle:
            return "throttle";
        case AgentFailureAction::Cancel:
        default:
            return "cancel";
    }
}
[[nodiscard]] inline const char* residual_preference_name(ResidualReclaimPreference r) noexcept {
    switch (r) {
        case ResidualReclaimPreference::Cancel:
            return "cancel";
        case ResidualReclaimPreference::Defer:
            return "defer";
        case ResidualReclaimPreference::JoinDrain:
            return "join-drain";
        case ResidualReclaimPreference::Report:
        default:
            return "report";
    }
}
// Issue #3206: Agent-facing residual-action (observe / cancel / join-drain).
[[nodiscard]] inline const char* residual_action_name(ResidualReclaimPreference r) noexcept {
    switch (r) {
        case ResidualReclaimPreference::Cancel:
            return "cancel";
        case ResidualReclaimPreference::JoinDrain:
            return "join-drain";
        case ResidualReclaimPreference::Defer:
        case ResidualReclaimPreference::Report:
        default:
            return "observe";
    }
}
// Bump Aura-side compose counter (prim path). C++ compose_workflow_policy
// already bumps workflow_compose_total; this is additive language surface.
inline void note_workflow_compose_aura() noexcept {
    g_orch_module_stats.workflow_compose_aura_total.fetch_add(1, std::memory_order_relaxed);
}
// Observe residual/reclaim under a workflow policy (AC2). Call when the
// host sees residual under a composed policy. Does not perform reclaim.
inline void
note_workflow_residual_reclaim_under_policy(const WorkflowFailurePolicy& /*w*/) noexcept {
    g_orch_module_stats.workflow_residual_reclaim_under_policy_total.fetch_add(
        1, std::memory_order_relaxed);
}
// Issue #2852: supervised-batch / workflow-apply sugar. One-shot helper
// that maps a composed WorkflowFailurePolicy onto (a) parallel_intend with
// the projected ParallelPolicy and (b) optional scope watch under the
// projected AgentFailurePolicy, then (c) observes residual via
// note_workflow_residual_reclaim_under_policy when batch status != Ok or
// scope stall was detected. No AgentRegistry, no conduct_parallel, no
// process-global agent map (per #2661 / #2756 / non-goals). Default
// FailurePolicy surfaces for callers that never call this helper are
// unchanged (AC1 / AC6). Soft / sandbox=off never hard-denies beyond the
// existing watch_all / parallel_intend gates (AC6).
//
// Phase A (parallel_intend): uses serve::parallel_orch::parallel_intend
// directly with the projected ParallelPolicy (Phase 1 of #2539/#2756).
// Phase B (scope watch): calls AgentScope::watch_all with the projected
// AgentFailurePolicy. When watch_scope=false, the helper still observes
// residual from Phase A alone — host can opt out of scope-phase overhead.
// Phase C (residual observe): bumps
// workflow_residual_reclaim_under_policy_total when BatchResult.status is
// not Ok OR scope watch saw any stalled handle. Does NOT change #2661
// reclaim cleanup (AC2).
//
// Returns the underlying BatchResult for callers that need ok_count /
// err_count / join_status etc. The ScopeWatchResult (when watch_scope=true)
// is accessible via the out_watch parameter; nullptr when watch_scope=false.
struct ApplyWorkflowResult {
    serve::parallel_orch::BatchResult batch;
    int scope_stalled = 0;
    int scope_alive = 0;
    int scope_done = 0;
    bool scope_watch_called = false;
    bool residual_observed = false;
    bool residual_acted = false; // Issue #3206
    const char* residual_action = "observe";
    // Issue #4050: watch-path RestartN outcome projected off ScopeWatchResult
    // (additive; no new query key). restart_deferred_body_live > 0 means the
    // production drain-before-replace left a still-live body and the replace
    // was skipped — the caller must not report ok. Fuel vs skip stays the
    // #3250/#3730 vocabulary.
    int restart_ok = 0;
    int restart_denied = 0;
    int restart_skipped_no_spec = 0;
    int restart_deferred_body_live = 0;
};
// Issue #2852: apply_workflow definition is in agent_scope.h (after the
// AgentScope class is fully defined) so it can call scope.watch_all.
// Forward declared here for callers that include agent_spawn.h first.
[[nodiscard]] ApplyWorkflowResult
apply_workflow(serve::Scheduler& sched, AgentScope& scope,
               std::span<const serve::parallel_orch::TaskSpec> tasks,
               const WorkflowFailurePolicy& w, std::uint32_t stall_timeout_ms = 0,
               bool watch_scope = true) noexcept;
// Issue #3969: FailFast/Timeout/QuotaExceeded can drive Scope
// on_join_fail. apply_workflow remains the observe-first sugar.
[[nodiscard]] ApplyWorkflowResult
compose_supervised_batch(serve::Scheduler& sched, AgentScope& scope,
                         std::span<const serve::parallel_orch::TaskSpec> tasks,
                         const WorkflowFailurePolicy& w, std::uint32_t stall_timeout_ms = 0,
                         bool watch_scope = true) noexcept;
// Issue #2974: ordered multi-stage workflow over apply_workflow surfaces.
// Each stage runs parallel_intend(tasks, batch) then optional
// AgentScope::watch_all(watch). FailFast/Timeout/Quota/Invalid (or any
// non-Ok when stop_on_batch_fail) skip remaining stages. Residual is
// observe-only via note_workflow_residual_reclaim_under_policy — no
// #2661 reclaim change. No AgentRegistry / saga / WAL.
//
// Unused callers: #2007 / #2229 / #2852 defaults unchanged (AC4).
struct WorkflowStage {
    std::span<const serve::parallel_orch::TaskSpec> tasks{};
    serve::parallel_orch::ParallelPolicy batch{};
    AgentFailurePolicy watch{};
    bool watch_scope = false;
    std::uint32_t stall_timeout_ms = 0;
    bool stop_on_batch_fail = true; // non-Ok batch → stop remaining stages
};
struct WorkflowRunResult {
    std::vector<ApplyWorkflowResult> stages;
    std::uint32_t stages_ok = 0;
    std::uint32_t stages_failed = 0;
    bool residual_observed = false;
    bool residual_acted = false; // Issue #3206
    const char* residual_action = "observe";
    std::uint32_t stopped_at = 0; // 0 = completed all; 1-based stop index
};
// True when a batch status counts as a stage failure (any non-Ok).
[[nodiscard]] inline bool workflow_stage_failed(serve::parallel_orch::BatchStatus status) noexcept {
    return status != serve::parallel_orch::BatchStatus::Ok;
}
// Project a batch FailurePolicy name onto ParallelPolicy + AgentFailurePolicy
// via compose_workflow_policy (#2539 / #2756 tables). Used when a stage
// only supplies a batch policy (Aura :failure-policy).
[[nodiscard]] inline WorkflowStage
make_workflow_stage(std::span<const serve::parallel_orch::TaskSpec> tasks,
                    serve::parallel_orch::FailurePolicy batch,
                    ResidualReclaimPreference residual = ResidualReclaimPreference::Report,
                    std::uint32_t max_retries = 0, std::uint32_t consecutive_fail_limit = 3,
                    std::uint32_t retry_backoff_ms = 0) noexcept {
    const auto w = compose_workflow_policy(batch, residual, max_retries, consecutive_fail_limit,
                                           retry_backoff_ms);
    WorkflowStage s;
    s.tasks = tasks;
    s.batch = to_parallel_policy(w);
    s.watch = to_agent_policy(w);
    return s;
}
// Issue #2974: run_workflow body is in agent_scope.h (after AgentScope)
// so it can call scope.watch_all. Forward declared here.
[[nodiscard]] WorkflowRunResult
run_workflow(serve::Scheduler& sched, AgentScope& scope, std::span<const WorkflowStage> stages,
             ResidualReclaimPreference residual = ResidualReclaimPreference::Report) noexcept;
// Wait up to stall_timeout_ms (default 2× keepalive_interval_ms, or 2×
// coop window when interval==0) for **body** progress. Helper keepalive
// freshness is helper_stalled only — a hung body with a live helper is
// Stalled (#3954). Mailbox is a non-consuming has_pending_for probe (never
// agent_recv). On stall, optionally request_cancel the agent body + helper
// and bump stalled_agents_total / keepalive_cancels_total.
[[nodiscard]] inline KeepaliveWatchResult watch_agent_liveness(AgentHandle& h,
                                                               std::uint32_t stall_timeout_ms = 0,
                                                               bool cancel_on_stall = true,
                                                               bool body_clock_from_fiber = false) {
    KeepaliveWatchResult out;
    // Issue #2080: ProgressClock mode (attach_mailbox=#f + interval > 0) is
    // accepted: the body entry seeded last_keepalive_us / body_progress_us
    // and `orch:agent-touch` keeps the body clock fresh.
    // Issue #3954: interval==0 is Closed only when there is no body clock
    // (no liveness and no coop). Production default coop can still stall.
    if (!h.ok) {
        out.status = KeepaliveWatchStatus::Closed;
        return out;
    }
    // Issue #4004: imported proxy whose source Scheduler is gone.
    if (handoff_source_gone(h.source_live)) {
        out.status = KeepaliveWatchStatus::Closed;
        return out;
    }
    // Issue #4050: one-shot supervise slot (AgentSpec::body_clock_from_fiber).
    // The closure wrapper never calls agent_poll / orch:agent-touch, so a
    // FINISHED closure is Done — never a stall (the #2585 injected coop
    // window is not a progress contract). A still-running body is still
    // watched, but it is not cancelled here: see the stall arm below.
    if (body_clock_from_fiber && h.fiber && h.fiber->is_done()) {
        out.status = KeepaliveWatchStatus::Done;
        if (h.liveness)
            out.last_keepalive_us = h.liveness->last_keepalive_us.load(std::memory_order_relaxed);
        return out;
    }
    if (h.keepalive_interval_ms == 0 && !h.liveness && !h.coop) {
        out.status = KeepaliveWatchStatus::Closed;
        return out;
    }
    if (h.liveness && h.liveness->body_done.load(std::memory_order_acquire)) {
        out.status = KeepaliveWatchStatus::Done;
        out.last_keepalive_us = h.liveness->last_keepalive_us.load(std::memory_order_relaxed);
        return out;
    }
    std::uint32_t stall_ms = stall_timeout_ms;
    if (stall_ms == 0) {
        if (h.keepalive_interval_ms > 0)
            stall_ms = std::max<std::uint32_t>(1, h.keepalive_interval_ms * 2);
        else if (h.coop && h.coop->max_no_yield_ms > 0)
            stall_ms = std::max<std::uint32_t>(1, h.coop->max_no_yield_ms * 2);
        else
            stall_ms = 1;
    }
    const auto stall_us = static_cast<std::uint64_t>(stall_ms) * 1000ull;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(stall_ms);
    auto body_last = [&]() -> std::uint64_t {
        std::uint64_t t = 0;
        if (h.liveness)
            t = std::max(t, h.liveness->body_progress_us.load(std::memory_order_acquire));
        if (h.coop)
            t = std::max(t, h.coop->last_coop_us.load(std::memory_order_acquire));
        return t;
    };
    auto helper_last = [&]() -> std::uint64_t {
        return h.liveness ? h.liveness->last_keepalive_us.load(std::memory_order_acquire) : 0;
    };
    auto age_fresh = [&](std::uint64_t last) -> bool {
        if (last == 0)
            return false;
        const auto now = orch_now_us();
        return now >= last && (now - last) < stall_us;
    };
    while (std::chrono::steady_clock::now() < deadline) {
        if (h.liveness && h.liveness->body_done.load(std::memory_order_acquire)) {
            out.status = KeepaliveWatchStatus::Done;
            out.last_keepalive_us = helper_last();
            return out;
        }
        // Issue #3954: non-consuming probe — never agent_recv (would steal
        // real mail). Pending keepalive from the helper is not body proof.
        if (h.mailbox)
            (void)h.mailbox->has_pending_for(h.id);
        const auto hlast = helper_last();
        out.last_keepalive_us = hlast;
        out.helper_stalled = h.keepalive_active && !age_fresh(hlast);
        if (age_fresh(body_last())) {
            out.status = KeepaliveWatchStatus::Alive;
            out.body_stalled = false;
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (h.liveness && h.liveness->body_done.load(std::memory_order_acquire)) {
        out.status = KeepaliveWatchStatus::Done;
        out.last_keepalive_us = helper_last();
        return out;
    }
    const auto hlast = helper_last();
    out.last_keepalive_us = hlast;
    out.helper_stalled = h.keepalive_active && !age_fresh(hlast);
    if (age_fresh(body_last())) {
        out.status = KeepaliveWatchStatus::Alive;
        out.body_stalled = false;
        return out;
    }
    // Body stall: helper may still be pulsing (helper_stalled=false).
    out.status = KeepaliveWatchStatus::Stalled;
    out.body_stalled = true;
    g_orch_module_stats.stalled_agents_total.fetch_add(1, std::memory_order_relaxed);
    // Issue #4050: a one-shot supervise slot (body_clock_from_fiber) has no
    // agent_poll / keepalive contract, so a stale injected coop window is not
    // grounds for a kill — the stall is still reported (stalled +
    // body_stalled) and the scope arm decides (production defers the replace;
    // max_restarts==0 leaves the body untouched). Every other caller keeps
    // the historical cancel_on_stall behaviour.
    if (cancel_on_stall && !body_clock_from_fiber) {
        if (handoff_source_gone(h.source_live)) {
            out.status = KeepaliveWatchStatus::Closed;
            return out;
        }
        if (h.fiber)
            h.fiber->request_cancel();
        stop_keepalive_helper(h);
        out.cancelled = true;
        g_orch_module_stats.keepalive_cancels_total.fetch_add(1, std::memory_order_relaxed);
    }
    return out;
}
// Note (Issue #2080): ProgressClock progress touch (no mailbox).
// Agents in ProgressClock mode (attach_mailbox=#f + interval > 0) call this
// from the body to update the shared last_keepalive_us clock so
// watch_agent_liveness can distinguish Alive vs Stalled. MailboxKeepalive
// mode is unchanged — the fiber-native helper owns the clock (#2159).
// Issue #2540: also a recommended cooperative poll edge when max_no_yield_ms > 0.
inline void note_agent_progress(AgentHandle& h) noexcept {
    if (h.liveness) {
        const auto t = orch_now_us();
        // Issue #3954: body-owned clock. Helper emit does not stamp this.
        h.liveness->body_progress_us.store(t, std::memory_order_release);
        if (h.mailbox == nullptr && h.keepalive_interval_ms > 0) {
            h.liveness->last_keepalive_us.store(t, std::memory_order_release);
            g_orch_module_stats.last_keepalive_us.store(t, std::memory_order_relaxed);
        }
    }
    // Issue #2540: recommended yield point for long-running bodies.
    (void)agent_poll(h);
}
// Note (Issue #1966): no multi-agent public API here.
//   - Batch parallel work: serve::parallel_orch::parallel_intend (optionally
//     bump g_orch_module_stats.parallel_batches at the call site).
//   - Name→handle bookkeeping for Aura orch:spawn-agent / orch:agent-join
//     lives in evaluator_primitives_agent.cpp (file-local table).
} // namespace aura::orch
#endif // AURA_ORCH_AGENT_SPAWN_H
