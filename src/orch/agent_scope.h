#include "core/scale_constants.hh"
// agent_scope.h — Issue #2083 / #2161: scoped multi-agent coordination.
// Issue #2226: promoted from opt-in feature flag to default multi-agent
// supervision root. AgentScope is now always available under aura::orch
// (the class body no longer lives inside a feature-flag ifdef; always on).
// Issue #2537: hierarchical parent/children tree — explicit owner pointers
// (parent_ raw non-owning + children_ unique_ptr vector). No process-global
// registry. cancel_all / ~AgentScope propagate cancel top-down; drain is
// bottom-up (children unique_ptrs destroyed before this scope joins).
//
// STATUS: Default / Documented multi-agent supervision surface.
// MVP linter (scripts/coverage/modules/orch_mvp_scope.py --strict) still forbids
// the process-global registry identifiers removed in #1966
// (AgentRegistry / global_agent_registry / conduct_parallel), so the
// "no global registry" contract from #2083 is preserved by the linter,
// not by a build-time gate.
// Issue #2161: scope-level watch_all (batch liveness + optional stall cancel).
//
// Distinct from evaluator-local OrchAgentNameTable (#2078) and
// serve::parallel_orch::parallel_intend (#1587). Issue #3216 identity
// planes (no unified resolve, no process-global table):
//   - name-table (OrchAgentNameTable / agent_names_): per-Evaluator
//     bookkeeping for Aura orch:spawn-agent / orch:agent-join.
//     Issue #3442: message prims resolve name-table first, then
//     AgentScope::find on the same Evaluator — resolve fallback, not
//     a plane merge and not a second owning put.
//   - scope-handle (AgentScope::handles_): supervision authority;
//     orch:scope-resolve live find. Issue #3776: production compacts
//     Done-path husks (name-table already erases #3598); Soft/Off append-only.
//   - directory (directory_snapshot / orch:agent-directory): read-only
//     projection of the same scope tree. Not a second name table.
//     Issue #3444: Aura orch:scope-child returns that scope_path so
//     spawn / watch / join / resolve can target a child via :path.
//   - HandoffToken / join_via_handoff: observation-only cross-Evaluator
//     lifecycle close (#3148 / #3216). Not a fourth plane; no ownership
//     move; no session-spanning workflow.
//   - parallel_intend: short-lived batch thunks (no long-lived names).
//   - AgentScope: long-lived named agents, parent-cancel + join_all
//     semantics, bound to an explicit owner (Scheduler reference).
//     Hierarchy (#2537) is a tree of scopes, still no static map.
//
// Rules (per Issue #2083 AC4 / #2226 / #2537):
//   - No process-global registry (the orch MVP scope linter still forbids
//     the multi-agent process-static identifiers removed in #1966).
//   - Scope destructor is the supervision root (cancel + best-effort drain
//     + reservation release, mirroring join_agents #2082 contract).
//   - Hierarchy (#2537): parent owns children via unique_ptr; cancel
//     propagates to descendants first, then local handles; dtor drains
//     children then self. Single-owner serial model (#2399) still applies
//     to each scope; child ops are same-thread (or explicitly serialized).
//   - Default-on (no #define required). Documented in src/orch/README.md
//     as the supported multi-agent supervision root.

#ifndef AURA_ORCH_AGENT_SCOPE_H
#define AURA_ORCH_AGENT_SCOPE_H

#include "core/runtime_config.hh"
#include "orch/agent_spawn.h"

#include "compiler/typed_mutation_audit.h" // #2946 production_defaults_active
#include "core/ownership.hh"               // #4936 immortal<T>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace aura::orch {

// Issue #2537: hierarchical AgentScope (parent/children cancel tree).
inline constexpr int kAgentScopeHierarchyIssue = 2537;

// Issue #2751: session-level Agent directory surface (per-Evaluator /
// per-AgentScope snapshot; NOT a process-global registry).
inline constexpr int kAgentDirectoryIssue = 2751;
// Issue #2777: read APIs take ScopeEnterGuard (#2399 incomplete sweep).
inline constexpr int kAgentScopeReadGuardIssue = 2777;
// Issue #2781: hierarchy cancel_all must not false-positive #2399 misuse
// when parent recursion walks children (no per-child ScopeEnterGuard).
inline constexpr int kAgentScopeHierarchyCancelIssue = 2781;
// Issue #2782: AgentScope borrowed Scheduler* lifetime — Scheduler
// notifies observers before fiber teardown; ops fail-closed if dangling.
inline constexpr int kAgentScopeSchedulerLifetimeIssue = 2782;
// Issue #2976: opt-in MutexGuarded concurrency (default SingleOwner).
inline constexpr int kAgentScopeConcurrencyIssue = 2976;
// Issue #3444: Aura addressing key for the C++ hierarchy (#2537 /
// #2631). One per-Evaluator map; :path / :child-index walks child_at.
// orch:scope-child returns scope-path matching directory_snapshot.
inline constexpr int kScopeChildAddressIssue = 3444;
// Issue #3496: Aura orch:scope-join-all root drop must see descendant
// handles (join_all/watch_all stay local; cancel_all already recurses).
inline constexpr int kJoinAllTreeSettledIssue = 3496;
// Issue #3643: optional tree join — join_all(policy, fail, tree=false)
// stays local (#3496 AC1); tree=true folds children_ in the same
// descendant order as cancel_all / directory_snapshot.
inline constexpr int kJoinAllTreeJoinIssue = 3643;
// Issue #4115: production join_all sweeps owed Reclaimed-pending handles
// once at end-of-join (sweep_reclaimed_pending SSOT; Soft / Off
// zero-cost). Closes the Scope-owned host-forget loop: hosts that never
// call orch:scope-sweep-reclaimed-pending / ensure_reclaimed_cleanup /
// abandon_reclaimed still drain Done bodies at join cadence while live
// bodies keep must_wait (#2661) and quota-only recycle keeps must_wait
// (#3841). No new registry, no new query key.
inline constexpr int kJoinAllSweepReclaimedPendingIssue = 4115;
// Issue #3497: production same-name spawn over a reclaimed-pending
// handles_ slot is a typed deny (no emplace). Name-table put already
// fail-closes; this is the scope-handle plane. Soft / Off: one
// production load, existing append (zero extra scan).
inline constexpr int kScopeSpawnPendingNameIssue = 3497;
// Issue #3776: production retires Done-path-cleaned husks from the
// scope-handle plane (compact handles_ + parallel RestartN vectors)
// so long-run Scope reuse does not accumulate O(n) ghosts while
// find/directory already skip them (#3598). Soft/Off stay append-only
// (zero compact cost; #3497 AC2/AC3 green).
inline constexpr int kScopeDoneHuskCompactIssue = 3776;
// Issue #4138: single-join compact — orch:agent-join (or a C++ host
// joining one Scope-owned handle) retires Done-path husks once after
// Done-path cleanup so handles_ / specs_ / restart vectors match
// directory/find emptiness (three-plane hygiene; the name-table plane
// already erases clean slots on find, #3598). Soft / Off stay
// append-only (compact gates on production_defaults_active, #3776 AC5);
// Reclaimed-pending (#2661/#3467) and live slots never match the husk
// predicate and are never compacted away.
inline constexpr int kScopeJoinDoneHuskCompactIssue = 4138;
// Issue #3803: AgentScope N-agents ≠ concurrent mutate — join/workflow
// hash surfaces isolation-level / region-key-missing from specs_ region_keys
// (decide_isolation SSOT). Spawning N scope agents without ≥2 distinct
// non-zero region_keys stays Serialized under production. No AgentRegistry.
inline constexpr int kAgentScopeRegionKeyIsolationIssue = 3803;
// Issue #4003: production watch_all RestartN drains before replace so a
// stalled body is not overwritten (same-name twin / uncounted reservation
// release / silent mailbox drop). Soft keeps historical immediate replace.
inline constexpr int kRestartNDrainBeforeReplaceIssue = 4003;
// Issue #4022: RestartN must not count spawn-admit deny as success
// (quota / mailbox-BP / schedule-gate / tenant-required). Soft/Off get
// real counts only — no new Soft force/abort.
inline constexpr int kRestartNSpawnAdmitDenyIssue = 4022;

// Issue #3444: directory_snapshot encodes root as "root" and children
// as "0" / "0/1". Same rule for orch:scope-child's returned path.
[[nodiscard]] inline std::string format_child_scope_path(std::string_view parent_path,
                                                         std::size_t index) {
    if (parent_path.empty() || parent_path == "root")
        return std::to_string(index);
    return std::string(parent_path) + "/" + std::to_string(index);
}

// Issue #3803: isolation observation for AgentScope join / workflow hashes.
// Built from specs_.region_key via decide_isolation (no second ternary).
// Soft / single-agent / empty: region_key_missing stays false.
struct ScopeIsolationObservation {
    serve::parallel_orch::IsolationDecision decision{};
    bool region_key_missing = false;
    std::uint32_t agent_count = 0;
    std::uint32_t mutate_agent_count = 0;
};

inline std::atomic<std::uint64_t> g_agent_scope_bp_seq{1};

[[nodiscard]] inline std::string make_agent_scope_bp_id() {
    const auto n = g_agent_scope_bp_seq.fetch_add(1, std::memory_order_relaxed);
    return "as:" + std::to_string(n);
}

// Soft / AURA_SANDBOX=off: do not inherit (process bucket, zero-cost).
// Production defaults: inherit so sibling scopes cannot cross-poison.
// Body moved to agent_spawn.h (canonical home — see comment block above
// the inline definition there). agent_scope.h includes agent_spawn.h
// (line 43), so this declaration is still visible at the call site at
// the bottom of this header.
[[nodiscard]] inline bool production_scope_bp_inherit() noexcept;

// Issue #2976: per-scope concurrency mode. Default SingleOwner is
// zero-lock (misuse metric / optional abort — unchanged). MutexGuarded
// serializes mutating + directory APIs with a per-scope recursive_mutex.
enum class ScopeConcurrency : std::uint8_t {
    SingleOwner = 0,  // default: misuse metric (+ optional abort)
    MutexGuarded = 1, // recursive_mutex around mutating + directory APIs
};

struct AgentScopeOptions {
    ScopeConcurrency concurrency = ScopeConcurrency::SingleOwner;
};

// Issue #3125: cross-scope directory merge surface. Caller passes an
// explicit span<AgentScope* const> (not a process-global walk). Each
// non-null source scope contributes its AgentDirectorySnapshot; the
// merge applies a single CrossScopeFilter (alive_only / name_prefix /
// source_scope_paths allow-list / dedup_by_name) and labels every entry
// with the source's bp_scope_id() and a stable source_seq. Counters
// mirrored into OrchModuleStats (cross_scope_directory_total /
// entries_total / sources_total) so dashboards can chart fan-out.
// No global registry — caller owns the source list.
inline constexpr int kCrossScopeDirectoryIssue = 3125;

// Issue #2751: one row in a session-scoped agent directory snapshot.
// Best-effort at call time (not transactional with concurrent spawn).
struct AgentDirectoryEntry {
    std::string name;
    std::uint64_t id = 0;
    std::string status;     // "alive" | "done" | "cancelled" | "spawn-failed" |
                            // "unknown" | "reclaimed"
    std::string scope_path; // "" / "root" for root; "0", "0/1" for child indices
    // Issue #3220: production Timeout after auto-wait — reservation /
    // name-table still held. Empty on Soft / reclaimable handles.
    std::string lifecycle; // "" | "reclaimed-pending" | "abandoned"
    bool ok = false;
    // Issue #3527: three-plane Reclaimed sync. Appended at struct END
    // (#2906). Directory / scope-resolve / name-table project the same
    // pending flags so dashboards do not see status=alive while a
    // same-name put is blocked. No new query key.
    bool reclaimed_deferred = false;
    bool must_wait_reclaimed = false;
};

// Issue #2751: read-only directory filter options.
struct AgentDirectoryFilter {
    bool include_descendants = true; // walk child scopes (#2537)
    bool alive_only = false;         // drop done / cancelled / spawn-failed
    std::string name_prefix;         // empty = no name filter
};

// Issue #2751: full snapshot returned by AgentScope::directory_snapshot.
struct AgentDirectorySnapshot {
    std::vector<AgentDirectoryEntry> entries;
    std::size_t scopes_visited = 0; // root + descendants walked
    int schema = kAgentDirectoryIssue;
};

// Issue #3125: one row in a cross-scope merged directory snapshot.
// Augments AgentDirectoryEntry with source_path (the source scope's
// bp_scope_id() — "as:7" etc., session-local, stable) and source_seq
// (0..N-1 index into the input span, stable per call). scope_path
// stays as the per-source relative path ("" / "root" / "0/1") so the
// caller's #2751 path readers keep working after a merge.
struct CrossScopeEntry {
    std::string name;
    std::uint64_t id = 0;
    std::string status;           // "alive" | "done" | "cancelled" | "spawn-failed" | "unknown"
    std::string scope_path;       // per-source relative scope_path
    std::string source_path;      // bp_scope_id() of the source scope
    std::uint64_t source_seq = 0; // input span index (0..N-1)
    std::string lifecycle;        // Issue #3220/#3805: "" | "reclaimed-pending" | "abandoned"
    bool ok = false;
    // Issue #3527: copied from AgentDirectoryEntry (struct END, #2906).
    bool reclaimed_deferred = false;
    bool must_wait_reclaimed = false;
};

// Issue #3125: read-only filter for cross-scope directory merge.
// source_scope_paths allow-list is matched against each source's
// bp_scope_id() (string compare). empty = include all sources.
// dedup_by_name keeps one row per name. An alive row replaces a worse
// row (reclaimed / spawn-failed / unknown / done / cancelled). A worse
// row does not replace alive. Equal rank keeps the earlier source.
struct CrossScopeFilter {
    bool alive_only = false;                     // drop done/cancelled/spawn-failed
    std::string name_prefix;                     // empty = no name filter
    std::vector<std::string> source_scope_paths; // empty = include all sources
    bool dedup_by_name = true;                   // alive wins; equal rank keeps the earlier source
};

// Issue #3125: full snapshot returned by cross_scope_directory().
// scopes_visited sums across all sources (root + descendants per source).
// sources_count == input span size (== 0 means caller passed no sources).
// entries_dropped counts entries filtered out by alive_only / name_prefix
// / dedup — observability for dashboards without exposing filter internals.
struct CrossScopeSnapshot {
    std::vector<CrossScopeEntry> entries;
    std::size_t scopes_visited = 0;
    std::size_t sources_count = 0;
    std::size_t entries_dropped = 0;
    int schema = kCrossScopeDirectoryIssue;
};

// Issue #2399 / #2946: concurrent AgentScope enter policy.
// Priority (mirrors #2838 production-default inject):
//   1. AURA_AGENT_SCOPE_CONCURRENT_ABORT=0 → SoftMetric (opt-out even prod)
//   2. AURA_AGENT_SCOPE_CONCURRENT_ABORT=1 → HardAbort (force even Soft)
//   3. Soft / AURA_SANDBOX=off → SoftMetric
//   4. production_defaults_active → HardDeny (structured fail, #2946)
//   5. else SoftMetric
// HardDeny: second enter does not take ownership and mutators must not
// mutate handles_ (spawn returns a failed handle without push).
// HardAbort: fprintf + std::abort (existing #2399 env path).
enum class AgentScopeConcurrentPolicy : std::uint8_t {
    SoftMetric = 0,
    HardDeny = 1,
    HardAbort = 2,
};

[[nodiscard]] inline AgentScopeConcurrentPolicy resolve_agent_scope_concurrent_policy() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_AGENT_SCOPE_CONCURRENT_ABORT);
    if (e != nullptr && e[0] == '0' && e[1] == '\0')
        return AgentScopeConcurrentPolicy::SoftMetric; // operator opt-out
    if (e != nullptr && e[0] == '1' && e[1] == '\0')
        return AgentScopeConcurrentPolicy::HardAbort; // force abort
    const char* sb = ::aura::config::raw(::aura::config::Key::AURA_SANDBOX);
    const bool dev_off = (sb != nullptr && sb[0] != '\0' && std::string_view(sb) == "off");
    if (dev_off)
        return AgentScopeConcurrentPolicy::SoftMetric;
    if (aura::compiler::typed_audit::production_defaults_active())
        return AgentScopeConcurrentPolicy::HardDeny; // #2946 production default
    return AgentScopeConcurrentPolicy::SoftMetric;
}

// Issue #3208: resolve effective on_join_fail.
//   explicit policy  → honor on_join_fail (including ReportOnly)
//   AURA_JOIN_FAIL_ACTION=report|0 → ReportOnly
//   AURA_JOIN_FAIL_ACTION=cancel|1 → Cancel
//   production_defaults_active + unset → Cancel
//   Soft / Off + unset → ReportOnly (zero extra action)
[[nodiscard]] inline AgentFailureAction
resolve_on_join_fail(const AgentFailurePolicy* explicit_policy) noexcept {
    if (explicit_policy)
        return explicit_policy->on_join_fail;
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_JOIN_FAIL_ACTION);
    if (e != nullptr && e[0] != '\0') {
        const std::string_view sv(e);
        if (sv == "report" || sv == "report-only" || sv == "0" || sv == "off")
            return AgentFailureAction::ReportOnly;
        if (sv == "cancel" || sv == "1" || sv == "on")
            return AgentFailureAction::Cancel;
    }
    if (aura::compiler::typed_audit::production_defaults_active())
        return AgentFailureAction::Cancel;
    return AgentFailureAction::ReportOnly;
}

// Issue #2399: true when concurrent enter hard-aborts (env=1 only).
// Production hard-deny (#2946) is structured fail, not abort — use
// resolve_agent_scope_concurrent_policy() for the full matrix.
[[nodiscard]] inline bool agent_scope_concurrent_abort_enabled() noexcept {
    return resolve_agent_scope_concurrent_policy() == AgentScopeConcurrentPolicy::HardAbort;
}

// Issue #2946: true when concurrent enter is hard-denied (abort or structured).
[[nodiscard]] inline bool agent_scope_concurrent_hard_deny_enabled() noexcept {
    const auto p = resolve_agent_scope_concurrent_policy();
    return p == AgentScopeConcurrentPolicy::HardDeny || p == AgentScopeConcurrentPolicy::HardAbort;
}

// Issue #2161: stall response for scope-level watch_all.
// Restart is out of scope (needs re-spawn + name-table rules).
enum class StallPolicy : std::uint8_t {
    ReportOnly = 0, // aggregate counts only; no cancel
    Cancel = 1,     // cancel_on_stall for Stalled agents only
};

// Issue #2161: aggregated liveness snapshot for one watch_all pass.
// Counts map 1:1 to KeepaliveWatchStatus (+ cancelled when stall cancel fired).
// Issue #2887: bp_* counts are additive from the on_backpressure pass
// (0 when policy.on_backpressure == ReportOnly / BP below threshold).
struct ScopeWatchResult {
    std::size_t alive = 0;
    std::size_t stalled = 0;
    std::size_t done = 0;
    std::size_t closed = 0;
    std::size_t cancelled = 0;    // subset of stalled that got request_cancel
    std::size_t bp_degraded = 0;  // #2887: handles that got a BP action
    std::size_t bp_cancelled = 0; // #2887: subset with request_cancel
    std::size_t bp_throttled = 0; // #2887: subset with helper_stop only
    // Issue #3250: RestartN fuel vs skip (this watch pass). Soft skip
    // stays local (no process atomic).
    std::size_t restart_attempted = 0;
    std::size_t restart_skipped_no_spec = 0;
    std::size_t restart_ok = 0;
    // Issue #4003: RestartN deferred because the stalled body is still live
    // after drain (production). Soft never sets this.
    std::size_t restart_deferred_body_live = 0;
    // Issue #4003: mailbox depth observed on the old handle before replace
    // (Done-path only). Not forwarded; not a query key.
    std::size_t restart_mailbox_dropped = 0;
    // Issue #3954: body vs helper stall (additive this pass; no query keys).
    std::size_t body_stalled = 0;
    std::size_t helper_stalled = 0;
    // Issue #4022: RestartN spawn-admit deny (quota/BP/gate/tenant).
    // Issue #4281: region-key-missing on stored specs_ uses the same
    // field. Appended at struct END — does not burn max_restarts.
    std::size_t restart_denied = 0;
};

// Scoped multi-agent supervision root. Owns its handles via std::vector
// (no global registry). Destructor cancels + best-effort drains + releases
// reservations (#2082 cancel-before-release contract).
//
// Hierarchy (Issue #2537): a scope may own child scopes via unique_ptr.
// parent_ is a non-owning back-pointer. No static/global agent table —
// the tree is built only through spawn_child() on an explicit owner.
//
// Cancel / destroy order (AC2, documented):
//   1. cancel_all: recurse into children first, then request_cancel on
//      this scope's local handles (top-down cancel propagation).
//   2. ~AgentScope: cancel_all, then destroy children_ (each child dtor
//      drains its own handles — bottom-up drain), then join this scope.
// RestartN / watch_all remain scope-local (no cross-scope restart map).
//
// Thread-safety: spawn / spawn_child / join_all / cancel_all / watch_all /
// handles / directory_snapshot / child_at / size are NOT safe to call
// concurrently from multiple threads under SingleOwner (default). The
// owner must serialize access (matches the underlying Scheduler
// single-owner model). Child scopes inherit the same serial model
// (#2399 / #2777).
//
// Issue #2976: opt-in MutexGuarded takes a per-scope recursive_mutex on
// those APIs so multi-thread hosts need not wrap every call. Default
// remains SingleOwner (zero lock). Hierarchy v1: parent-before-child
// when a MutexGuarded parent walks a MutexGuarded child (cancel/find);
// hosts should still treat the tree as root-serialized. No process-global
// registry — mutex is per-scope only.
//
// Issue #2399 / #2777 / #2946: concurrent enter is *detected* (metric
// + production hard deny / optional abort) but not locked under
// SingleOwner — no mutex on that path, no global registry. Soft:
// metric-only (body may still run). Production (#2946): HardDeny —
// mutators skip handle mutation. Env AURA_AGENT_SCOPE_CONCURRENT_ABORT=1
// HardAbort; =0 Soft opt-out. Same-thread re-entry (e.g. ~AgentScope →
// cancel_all → join_all) is allowed via depth. Read APIs (#2777) also
// take ScopeEnterGuard so directory_snapshot / handles / child_at
// concurrent with ~AgentScope are not silent.
class AgentScope {
public:
    // Issue #2782: stores Scheduler* (not a raw reference) and registers
    // as a lifetime observer. If Scheduler is destroyed first, the
    // observer nulls sched_ + fiber pointers so later ops fail-closed
    // instead of UAF. API still takes Scheduler& at construction.
    // Issue #2976: optional AgentScopeOptions selects SingleOwner (default)
    // or MutexGuarded. Existing AgentScope(sched) callers are unchanged.
    explicit AgentScope(serve::Scheduler& sched, AgentScopeOptions opts = {}) noexcept
        : sched_(&sched)
        , mode_(opts.concurrency)
        , bp_scope_id_(make_agent_scope_bp_id()) {
        sched.register_agent_scope_observer(this, &AgentScope::on_scheduler_destroyed_trampoline_);
    }

    // Issue #3015: session-local BP gauge key (not a registry). Stable
    // for this scope's lifetime. Production spawn inherits it when the
    // spec left bp_scope_id empty.
    [[nodiscard]] std::string_view bp_scope_id() const noexcept { return bp_scope_id_; }

    // Issue #2976: construction mode (immutable). No lock.
    [[nodiscard]] ScopeConcurrency concurrency() const noexcept { return mode_; }

    AgentScope(const AgentScope&) = delete;
    AgentScope& operator=(const AgentScope&) = delete;
    AgentScope(AgentScope&&) = delete;
    AgentScope& operator=(AgentScope&&) = delete;

    // Issue #2782: true while the bound Scheduler is still alive.
    [[nodiscard]] bool scheduler_alive() const noexcept { return sched_ != nullptr; }

    // Spawn a new agent under this scope. Pushes the handle to the back
    // (Issue #3842: registers the raw AgentHandle with this Scope's
    // lifetime — handles_ is the only ownership plane; no AgentRegistry).
    // Issue #4590: returns AgentHandle BY VALUE — a value_snapshot copy of
    // the row (all reads faithful; dtor / implicit-release paths inert).
    // The old AgentHandle& return dangled once a later spawn reallocated
    // handles_ (ASan heap-use-after-free, #3497 arm of
    // test_mailbox_fiber_batch). Join / row mutation goes through
    // handles_mut() / find() — re-fetch (Production #3776 compact may also
    // reshuffle live slots on a later spawn / join_all / watch_all).
    //
    // Issue #2229: also stores a copy of the spec in specs_ so
    // watch_all(stall_timeout_ms, AgentFailurePolicy) with
    // on_stall == RestartN can re-spawn the body under the same
    // AgentSpec / name rules. restart_counts_ / consecutive_stall_counts_
    // are parallel vectors for per-handle supervision state.
    // Issue #2782: if Scheduler was destroyed, pushes a failed handle
    // (ok=false, error set) and bumps agent_scope_scheduler_dangling_total.
    AgentHandle spawn(AgentSpec spec) {
        ScopeEnterGuard g(this, "spawn");
        // Issue #2946: production concurrent hard deny — do not mutate
        // handles_ (return a failed handle by value).
        // 2026-09-02: Soft-mode collision (metric-only, #2399) now ALSO
        // skips handles_ mutation. The old Soft behavior ("method body
        // continues") let a concurrent spawn push_back while join_all was
        // iterating std::span(handles_) in join_agents — vector
        // reallocation dangled the span and SIGSEGV'd in
        // join_keepalive_helper (test_orch_agent_batch #2399 AC2). The
        // misuse metric still bumps (inside try_enter); spawn still
        // returns; callers MUST check handle.ok (same contract as #2946).
        if (g.denied_hard() || g.soft_collision) {
            // Issue #3366: HardDeny thread_local handle. NOT pushed to
            // handles_ (so iterators / join_all / cancel_all by index skip
            // it). id stays 0, ok=false, error="...#2946" — callers MUST
            // check handle.ok before any operation; orch:scope-spawn now
            // mirrors the orch:spawn-agent typed reject hash on this path
            // (ok=#f + quota_exceeded + quota_dimension + deny-class + error).
            // Issue #4590: returned by value — callers read .ok / .id /
            // .error / .quota_dimension uniformly with the live-handle arm
            // below. Callers that mistakenly
            // try to join / index this handle will see id=0 and
            // join_one(0) / cancel_one(0) would no-op against the empty
            // handles_ vector.
            AgentHandle failed;
            failed.ok = false;
            failed.error = "AgentScope concurrent hard deny (#2946)";
            failed.name = spec.name;
            return failed;
        }
        if (!sched_) {
            g_orch_module_stats.agent_scope_scheduler_dangling_total.fetch_add(
                1, std::memory_order_relaxed);
            AgentHandle failed;
            failed.ok = false;
            failed.error = "AgentScope: Scheduler destroyed (#2782)";
            failed.name = spec.name;
            handles_.push_back(std::move(failed));
            specs_.push_back(std::move(spec));
            restart_counts_.push_back(0);
            consecutive_stall_counts_.push_back(0);
            return handles_.back().snapshot();
        }
        // Issue #3015: production multi-Scope — fill empty bp_scope_id
        // from this scope's session-local key so a storm in A cannot
        // process-bucket-poison B. Soft / sandbox=off / explicit id
        // (including "-" process-bucket sentinel) are left alone.
        if (spec.bp_scope_id.empty() && production_scope_bp_inherit()) {
            spec.bp_scope_id = bp_scope_id_;
            g_orch_module_stats.spawn_bp_scope_inherited_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        }
        // Issue #3776: production retires Done husks before the #3497
        // pending walk so soak re-spawn does not scan O(history).
        compact_done_husks_unlocked_();
        // Issue #3497: production + same name already in handles_ with
        // Reclaimed-pending flags → typed deny, do not emplace (ghost
        // handle would steal first-match find). Soft / Off: skip the
        // walk (one production_defaults load). Empty name still appends.
        if (aura::compiler::typed_audit::production_defaults_active() && !spec.name.empty()) {
            for (const auto& hp : handles_) {
                if (hp.name == spec.name &&
                    (hp.must_wait_reclaimed || hp.reclaimed_deferred_cleanup)) {
                    AgentHandle failed;
                    failed.ok = false;
                    failed.error = "AgentScope: name-reuse-while-reclaimed-pending (#3497)";
                    failed.name = spec.name;
                    return failed;
                }
                // Issue #4393: still-running same name, not an abandon
                // husk. Deny before spawn_agent_with_mailbox so no second
                // fiber, no agents_active bump, reservation untouched.
                // Pending deny above stays #3497. Soft/Off skips this walk.
                if (hp.name == spec.name && aura::orch::slot_is_live_running(hp)) {
                    g_orch_module_stats.host_forget_reclaimed_risk_total.fetch_add(
                        1, std::memory_order_relaxed);
                    AgentHandle failed;
                    failed.ok = false;
                    failed.error = "AgentScope: name-reuse-while-live (#4393)";
                    failed.name = spec.name;
                    failed.deny_class = AgentDenyClass::Other;
                    failed.quota_dimension = "name-reuse-while-live";
                    return failed;
                }
            }
        }
        // Issue #4238: close the #3803 observation→admit loop for Scope
        // long-run spawn. Production + candidate scope has ≥2 mutate
        // agents with <2 distinct non-zero region_keys → typed spawn deny
        // (same predicate as parallel_intend; env escape
        // AURA_PARALLEL_REQUIRE_REGION_KEYS / explicit 0 off-switch).
        // Keys are never auto-invented; Soft / Off stay observation-only
        // (one production load). RestartN (try_restart_from_spec_)
        // re-checks the same predicate over specs_ as stored (#4281) —
        // the candidate is already in the table, so it is not appended
        // again.
        if (region_key_missing_admit_deny_unlocked_(spec)) {
            serve::parallel_orch::g_parallel_orch_stats.region_key_missing_serialized_total
                .fetch_add(1, std::memory_order_relaxed);
            AgentHandle failed;
            failed.ok = false;
            failed.error = "AgentScope: region-key-missing spawn deny (#4238)";
            failed.name = spec.name;
            failed.deny_class = AgentDenyClass::Other;
            failed.quota_dimension = serve::parallel_orch::kSerializedReasonMissingOrOverlapKeys;
            return failed;
        }
        // Issue #5053: the body must not run before the handle is in
        // handles_ — a scope body that looks itself up by name
        // (orch:agent-recv "<own name>") would race the registration.
        auto publish_gate = std::make_shared<AgentPublishGate>();
        spec.publish_gate = publish_gate;
        handles_.emplace_back(spawn_agent_with_mailbox(*sched_, spec));
        // Issue #5053: the handle is published — the body may run now.
        publish_gate->release(true);
        // Copy the spec for re-spawn. AgentSpec's body is a
        // std::function (cheap to copy; the body closure is shared
        // by handle, so the new spawn reuses the same closure
        // instance). specs_ / restart_counts_ / consecutive_stall_counts_
        // stay aligned with handles_ via push_back in the same order.
        specs_.push_back(spec);
        batch_isolation_specs_.push_back(
            BatchIsolationSpec{spec.region_key, spec.mutation_boundary});
        restart_counts_.push_back(0);
        consecutive_stall_counts_.push_back(0);
        return handles_.back().snapshot();
    }

    // Issue #3250: adopt a bare (name-table) handle without restart
    // fuel. RestartN on this slot is skipped (observable); production
    // degrades to Cancel. Prefer spawn(spec) when RestartN must replay.
    // Tests only — not a second registry / cross-scope restart map.
    AgentHandle adopt_handle_without_spec_for_test(AgentHandle h) {
        ScopeEnterGuard g(this, "adopt_handle_without_spec_for_test");
        if (g.denied_hard()) {
            AgentHandle failed;
            failed.ok = false;
            failed.error = "AgentScope concurrent hard deny (#2946)";
            failed.name = h.name;
            return failed;
        }
        handles_.push_back(std::move(h));
        specs_.push_back(AgentSpec{}); // empty body — not restartable
        batch_isolation_specs_.push_back(BatchIsolationSpec{});
        restart_counts_.push_back(0);
        consecutive_stall_counts_.push_back(0);
        // Issue #4590: by-value snapshot — same dangling-reference fix as
        // spawn (test callers re-fetch rows via handles_mut()).
        return handles_.back().snapshot();
    }

    // Issue #4658: production adopt — an existing Scope takes ownership of
    // a bare spawn_agent_with_mailbox handle it did not spawn, putting the
    // slot on the same handles_ plane as spawn so the #3842 Scope-local
    // Reclaimed-pending drain covers the host-forget edge (a long-lived
    // host that drops the handle before the slot is drained). Same
    // boundary as the test-only entry above: no restart fuel (empty spec —
    // RestartN skips, production degrades to Cancel per #3250), no second
    // registry, no cross-scope map, no process-global state. On success
    // the handle is MOVED into handles_ (#4590 ownership plane): the
    // caller's husk is inert (the move ctor nulls fiber / reservation —
    // no double release) and row mutation goes through find() /
    // handles_mut(). The Scope drain / join_all / cancel_all / compact
    // then treat the adopted row exactly like a scope-spawned one.
    // Returns false without mutating handles_ on: concurrent hard deny
    // (#2946), a failed (ok=false) handle (nothing to own), or —
    // production only, same walk as spawn (#3497/#4393) — a name the
    // scope already holds pending or live-running. Bare spawns that never
    // adopt keep today's release contract (~AgentHandle /
    // ensure_reclaimed_cleanup / #3334 abandon); the no-owner edge is
    // documented at the spawn boundary in agent_spawn.h. Soft / Off:
    // adopt is host-opt-in (a vector push) — nothing on the spawn path
    // probes it, no new atomic, no getenv.
    bool adopt(AgentHandle& h) {
        ScopeEnterGuard g(this, "adopt");
        if (g.denied_hard())
            return false; // #2946: typed deny — do not push under contention
        if (!h.ok)
            return false; // failed spawn stub: no fiber / reservation to own
        // Issue #4923: an import_proxy is an observation view over a
        // source-owned raw Fiber* (#4756: the importer must not dereference
        // it). Putting that row on this supervision plane would let
        // cancel_all / ~AgentScope cancel the SOURCE Evaluator's body, and
        // deref a dangling Fiber* once the source Scheduler is gone. Same
        // boundary as join_agent: refuse before the push, handles_ unchanged.
        if (h.import_proxy)
            return false;
        // Production admit walk mirrors spawn (#3497 pending / #4393
        // live-running): a second row for a name the scope already holds
        // would steal first-match find. Soft / Off: append-only skip.
        if (aura::compiler::typed_audit::production_defaults_active() && !h.name.empty()) {
            for (const auto& hp : handles_) {
                if (hp.name == h.name && (hp.must_wait_reclaimed || hp.reclaimed_deferred_cleanup ||
                                          aura::orch::slot_is_live_running(hp)))
                    return false;
            }
        }
        handles_.push_back(std::move(h));
        specs_.push_back(AgentSpec{}); // empty spec — not restartable (#3250 plane)
        batch_isolation_specs_.push_back(BatchIsolationSpec{});
        restart_counts_.push_back(0);
        consecutive_stall_counts_.push_back(0);
        return true;
    }

    // Issue #2537: create a child AgentScope owned by this scope.
    // Shares the parent Scheduler. Child's parent() returns this.
    // Cancel/destroy on the parent propagates to all descendants.
    // Caller must serialize access (same single-owner model as spawn).
    // Issue #2782: if parent Scheduler is dead, still creates a child
    // bound to a null scheduler (fail-closed ops); bumps dangling total.
    AgentScope& spawn_child() {
        ScopeEnterGuard g(this, "spawn_child");
        // Issue #2946: concurrent hard deny — do not push children_.
        // Return *this as fail-closed stub (caller must not treat as child).
        // Issue #3444: Aura orch:scope-child detects the stub via
        // `&child == &parent` and returns ok=#f (never ok=#t on *this).
        if (g.denied_hard())
            return *this;
        if (!sched_) {
            g_orch_module_stats.agent_scope_scheduler_dangling_total.fetch_add(
                1, std::memory_order_relaxed);
            // Child without a live Scheduler — construct via a temporary
            // path is impossible without a reference; use a detaching
            // ctor that leaves sched_ null (no observer register).
            auto child =
                std::unique_ptr<AgentScope>(new AgentScope(nullptr, AgentScopeOptions{mode_}));
            child->parent_ = this;
            children_.push_back(std::move(child));
            return *children_.back();
        }
        auto child = std::make_unique<AgentScope>(*sched_, AgentScopeOptions{mode_});
        child->parent_ = this;
        children_.push_back(std::move(child));
        return *children_.back();
    }

    // Issue #2777: parent/is_root/child_count/child_at take ScopeEnterGuard
    // so concurrent ~AgentScope / spawn_child is detected (not silent).
    [[nodiscard]] AgentScope* parent() const noexcept {
        ScopeEnterGuard g(this, "parent");
        return parent_;
    }
    [[nodiscard]] bool is_root() const noexcept {
        ScopeEnterGuard g(this, "is_root");
        return parent_ == nullptr;
    }
    [[nodiscard]] std::size_t child_count() const noexcept {
        ScopeEnterGuard g(this, "child_count");
        return children_.size();
    }

    // Indexed child access (throws std::out_of_range if i >= child_count()).
    [[nodiscard]] AgentScope& child_at(std::size_t i) {
        ScopeEnterGuard g(this, "child_at");
        return *children_.at(i);
    }
    [[nodiscard]] const AgentScope& child_at(std::size_t i) const {
        ScopeEnterGuard g(this, "child_at");
        return *children_.at(i);
    }

    // Issue #4444: supervise-batch / run-workflow mark the child they
    // just spawned. orch:scope-child does not. Production retires a
    // marked child once it has no handle left. Soft/Off stays
    // append-only (#3776). A hard-deny stub is *this — do not mark it.
    void mark_ephemeral_batch_child() noexcept {
        ScopeEnterGuard g(this, "mark_ephemeral_batch_child");
        if (g.denied_hard() || g.soft_collision)
            return;
        ephemeral_batch_child_ = true;
    }

    // Drop one direct child when it is a marked batch scope and idle.
    // Caller is the parent. The child guard is released before erase so
    // ~AgentScope can take its own enter. Does not destroy *this.
    void retire_idle_ephemeral_child(AgentScope* child) {
        if (!child || child == this)
            return;
        ScopeEnterGuard g(this, "retire_idle_ephemeral_child");
        if (g.denied_hard() || g.soft_collision)
            return;
        retire_one_idle_ephemeral_unlocked_(child);
    }

    // Issue #3496: this layer + descendants have no live body and no
    // Reclaimed-pending flags. Aura orch:scope-join-all uses this before
    // drop_agent_scope on the root. join_all itself stays local (join the
    // layer you addressed). Soft: two bool loads per handle, no intern.
    [[nodiscard]] bool tree_settled() const noexcept {
        ScopeEnterGuard g(this, "tree_settled");
        if (g.denied_hard())
            return false; // fail-closed: do not drop a contended tree
        return tree_settled_unlocked_();
    }

    // Issue #3444: walk "0" / "0/1" / "root" via child_at. Empty and
    // "root" resolve to *this (omit-path = today's root). Invalid
    // segment or HardDeny → nullptr. Not a second Evaluator map.
    [[nodiscard]] AgentScope* resolve_scope_path(std::string_view path) noexcept {
        ScopeEnterGuard g(this, "resolve_scope_path");
        if (g.denied_hard())
            return nullptr;
        if (path.empty() || path == "root")
            return this;
        AgentScope* cur = this;
        std::size_t pos = 0;
        while (pos < path.size()) {
            if (path[pos] == '/') {
                ++pos;
                continue;
            }
            const auto slash = path.find('/', pos);
            const auto seg = path.substr(
                pos, slash == std::string_view::npos ? std::string_view::npos : slash - pos);
            pos = slash == std::string_view::npos ? path.size() : slash + 1;
            if (seg.empty() || seg == "root")
                continue;
            std::size_t idx = 0;
            bool digits = false;
            for (char c : seg) {
                if (c < '0' || c > '9')
                    return nullptr;
                digits = true;
                const auto next = idx * 10u + static_cast<std::size_t>(c - '0');
                if (next < idx)
                    return nullptr;
                idx = next;
            }
            if (!digits)
                return nullptr;
            if (idx >= cur->child_count())
                return nullptr;
            cur = &cur->child_at(idx);
        }
        return cur;
    }
    [[nodiscard]] const AgentScope* resolve_scope_path(std::string_view path) const noexcept {
        return const_cast<AgentScope*>(this)->resolve_scope_path(path);
    }

    // Join all live handles. Mirrors join_agents (#2082/#2153/#3050):
    // on non-Ok, cancel + secondary drain (default 2s, JoinPolicy.drain_ms)
    // before per-handle reservation release. Release is idempotent (#2009).
    // Issue #3050: returned JoinResult is the batch aggregate; per-handle
    // Reclaimed vs Done cleanup / must_wait_reclaimed is decided inside
    // join_agents (authoritative flags live on AgentHandle; Aura
    // orch:scope-resolve reads them). Issue #2782: Scheduler dead →
    // release reservations only (no fiber join).
    // Issue #3051: C++ join_all does **not** auto-inject a wait deadline
    // (Soft / JoinPolicy default stays #3012). Aura orch:scope-join-all
    // applies kProductionWaitReclaimedMsDefault per must_wait handle.
    // Issue #3052: optional AgentFailurePolicy.on_join_fail after the
    // batch join. Issue #3208: omitting the policy (nullopt) injects
    // Cancel under production; Soft / explicit ReportOnly stay ReportOnly.
    [[nodiscard]] serve::JoinResult join_all(std::optional<std::uint64_t> timeout_ms = {}) {
        return join_all(JoinPolicy{.primary_ms = timeout_ms, .drain_ms = kDefaultJoinDrainMs});
    }

    // Issue #2153: full JoinPolicy (primary + drain_ms).
    // Issue #3052: fail.on_join_fail after per-handle local status
    // is stamped (RestartN / Throttle / Cancel / ReportOnly).
    // Issue #3208: nullopt = unset (production default Cancel);
    // passing AgentFailurePolicy honors on_join_fail even if ReportOnly.
    [[nodiscard]] serve::JoinResult
    join_all(JoinPolicy policy, std::optional<AgentFailurePolicy> fail = std::nullopt) {
        return join_all(policy, fail, /*tree=*/false);
    }

    // Issue #3643: optional tree join. Default (tree=false) is today's
    // local contract (#3496 AC1 — root join leaves descendants live).
    // tree=true joins local handles first, then children_ in the same
    // descendant order as cancel_all / directory_snapshot, folding the
    // worst status (first non-Ok in walk order; Ok only when the whole
    // walked tree is Ok). Each child scope applies its own on_join_fail.
    [[nodiscard]] serve::JoinResult join_all(JoinPolicy policy,
                                             std::optional<AgentFailurePolicy> fail, bool tree) {
        ScopeEnterGuard g(this, "join_all(policy)");
        serve::JoinResult jr;
        bool have = false;
        std::uint64_t wait_us_total = 0;
        auto fold = [&](serve::JoinResult cr) {
            wait_us_total += cr.wait_us;
            if (!have) {
                jr = cr;
                have = true;
            } else if (jr.status == serve::JoinStatus::Ok && cr.status != serve::JoinStatus::Ok) {
                // First non-Ok in walk order wins.
                jr.status = cr.status;
            }
        };
        // Issue #3776: drop already-clean Done husks before join so
        // join_agents cost is not linear in historical Done agents.
        compact_done_husks_unlocked_();
        if (!handles_.empty()) {
            if (!sched_) {
                g_orch_module_stats.agent_scope_scheduler_dangling_total.fetch_add(
                    1, std::memory_order_relaxed);
                release_handles_no_join_();
                jr.status = serve::JoinStatus::Invalid;
                have = true;
            } else {
                // Issue #4858: a RestartN re-spawn makes this batch join
                // recoverable — re-join while a restart replaced a handle
                // (counters accumulate across rounds).
                const auto loop_t0 = std::chrono::steady_clock::now();
                for (std::uint32_t round = 0; round < ::aura::scale::kBits64; ++round) {
                    if (policy.total_budget_ms &&
                        std::chrono::steady_clock::now() - loop_t0 >=
                            std::chrono::milliseconds(*policy.total_budget_ms))
                        break;
                    auto local = join_agents(std::span<AgentHandle>(handles_), policy);
                    // Issue #4861: this pass reports how many restarts produced a
                    // replacement. The loop continues only while a round produced
                    // one; a round that produced none (budget exhausted, no spec,
                    // spawn-admit deny) has nothing to re-join.
                    std::uint32_t restarts_this_round = 0;
                    apply_on_join_fail_unlocked_(fail ? &*fail : nullptr, round == 0,
                                                 &restarts_this_round);
                    fold(std::move(local));
                    compact_done_husks_unlocked_();
                    if (restarts_this_round == 0)
                        break; // this round produced no replacement - nothing to re-join
                }
            }
        }
        if (tree) {
            for (auto& c : children_) {
                if (!c)
                    continue;
                // Same thread: ScopeEnterGuard re-entry is depth-increment
                // only (#2781) — no concurrent-misuse false positive.
                fold(c->join_all(policy, fail, /*tree=*/true));
            }
        }
        // Issue #4115: end-of-join sweep of Scope-owned Reclaimed-pending
        // handles (production only — the sweep itself gates on
        // production_defaults_active(); Soft / Off stay zero-cost, AC2).
        // SSOT ensure_reclaimed_cleanup: bodies that exited since the join
        // Timeout finish Done-path cleanup + compact (#3776); bodies still
        // live stay still_pending with must_wait kept (#2661 no early
        // free; #3841 quota-only recycle never clears must_wait). Children
        // already swept inside their own recursive join_all, so each scope
        // sweeps exactly once per join_all call. Sweep wait folds into the
        // batch wait_us so pending age stays bounded by join cadence.
        last_sweep_reclaimed_pending_ = sweep_reclaimed_pending();
        wait_us_total += last_sweep_reclaimed_pending_.wait_us;
        // Issue #4854: the join settle point. Release the Scheduler Fiber of
        // every settled Done handle in this tree (guards in
        // retire_settled_handle_fiber refuse live / reclaimed-pending /
        // mailbox-attached ones). Done here, not in the Aura caller, so the
        // #3437 source-cite window around the join-all primitive stays put.
        retire_settled_fibers_unlocked_();
        if (!have)
            jr.status = serve::JoinStatus::Ok; // idle empty scope (#5103)
        jr.wait_us = wait_us_total;
        return jr;
    }

    // Issue #5103: settled join must not unregister the per-Evaluator
    // scope. Release finished handles (directory and scope-resolve go
    // empty; ~AgentHandle drops reservations) and leave the scope
    // registered so a later join, watch, or spawn still has one.
    void release_settled_members() noexcept {
        std::vector<AgentHandle> handles;
        std::vector<std::unique_ptr<AgentScope>> children;
        {
            ScopeEnterGuard g(this, "release_settled_members");
            if (g.denied_hard() || g.soft_collision)
                return;
            handles.swap(handles_);
            children.swap(children_);
            specs_.clear();
            batch_isolation_specs_.clear();
            restart_counts_.clear();
            consecutive_stall_counts_.clear();
        }
    }

    // Issue #3208: last join_all effective on_join_fail + count of
    // handles that took a non-ReportOnly action (Cancel/RestartN/Throttle).
    [[nodiscard]] AgentFailureAction last_on_join_fail_effective() const noexcept {
        return last_on_join_fail_effective_;
    }
    [[nodiscard]] std::uint32_t last_join_fail_action_taken() const noexcept {
        return last_join_fail_action_taken_;
    }
    // Issue #3250: last join_all RestartN fuel vs skip (this call).
    [[nodiscard]] std::uint32_t last_restart_attempted() const noexcept {
        return last_restart_attempted_;
    }
    [[nodiscard]] std::uint32_t last_restart_skipped_no_spec() const noexcept {
        return last_restart_skipped_no_spec_;
    }
    [[nodiscard]] std::uint32_t last_restart_ok() const noexcept { return last_restart_ok_; }
    // Issue #4022: last join_all RestartN spawn-admit denials (this call).
    [[nodiscard]] std::uint32_t last_restart_denied() const noexcept {
        return last_restart_denied_;
    }
    // Issue #4858: failures left at/over max_restarts (0 = no fuel).
    [[nodiscard]] std::uint32_t last_restart_exhausted() const noexcept {
        return last_restart_exhausted_;
    }
    [[nodiscard]] AgentDenyClass last_restart_deny_class() const noexcept {
        return last_restart_deny_class_;
    }

    // Issue #3803: observe isolation from stored specs_ region_keys.
    // Agents discover "I am Serialized" without scraping process-global
    // parallel stats. Soft / Off / single-agent: region_key_missing=#f.
    // Production + ≥2 agents + distinct_nonzero < 2 → region_key_missing
    // (existing region_key_missing_serialized predicate). No new query key.
    [[nodiscard]] ScopeIsolationObservation observe_isolation() const noexcept {
        ScopeEnterGuard g(this, "observe_isolation");
        return observe_isolation_unlocked_();
    }

    // Best-effort cancel request on all live fibers. Bounded cost; does
    // NOT wait. Use join_all afterwards to drain. Safe to call multiple
    // times (request_cancel is idempotent).
    //
    // Issue #2537: cancels child scopes first (top-down), then local
    // handles. Does not join/drain — callers (or ~AgentScope) drain.
    //
    // Issue #2781: hierarchy walk uses cancel_all_unlocked_ on children
    // so recursive cancel does NOT re-enter ScopeEnterGuard per child.
    // Calling public cancel_all on each child re-took the guard and could
    // false-positive agent_scope_concurrent_misuse_total (and abort under
    // AURA_AGENT_SCOPE_CONCURRENT_ABORT=1) even on a single-thread tree
    // walk. Caller of the root cancel_all still serializes via this
    // scope's enter; children inherit that serial contract.
    void cancel_all() noexcept {
        ScopeEnterGuard g(this, "cancel_all");
        cancel_all_unlocked_(/*from_hierarchy=*/false);
    }

    // Issue #4851: :on-join-fail "cancel" must act on the first body failure,
    // not after the whole batch join returns. The join caller arms this, the
    // body wrapper cancels its siblings when it records a genuine failure.
    void arm_join_fail_fast() noexcept {
        join_fail_fast_armed_.store(true, std::memory_order_release);
    }
    void disarm_join_fail_fast() noexcept {
        join_fail_fast_armed_.store(false, std::memory_order_release);
    }
    [[nodiscard]] bool join_fail_fast_armed() const noexcept {
        return join_fail_fast_armed_.load(std::memory_order_acquire);
    }
    // Called from a running body fiber (no ScopeEnterGuard: the joiner owns
    // the scope enter window). Only flips each fiber's cancel flag; no handle
    // vector mutation, so the joiner's span stays valid.
    void cancel_bodies_for_join_fail() noexcept {
        for (auto& h : handles_) {
            if (h.fiber && !h.fiber->is_done())
                h.fiber->request_cancel();
        }
    }

    // Issue #2161: batch liveness watch over scope handles.
    // For each handle: watch_agent_liveness (same Closed rules when
    // keepalive_interval_ms==0). No process-global registry.
    // StallPolicy::Cancel cancels only Stalled fibers (Done/Alive untouched).
    [[nodiscard]] ScopeWatchResult watch_all(std::uint32_t stall_timeout_ms = 0,
                                             StallPolicy policy = StallPolicy::Cancel) {
        ScopeEnterGuard g(this, "watch_all");
        // Issue #3776: production compact before walk (AC2 — not O(history)).
        compact_done_husks_unlocked_();
        ScopeWatchResult r;
        const bool cancel_on_stall = (policy == StallPolicy::Cancel);
        for (auto& h : handles_) {
            auto wr = watch_agent_liveness(h, stall_timeout_ms, cancel_on_stall);
            if (wr.body_stalled)
                ++r.body_stalled;
            if (wr.helper_stalled)
                ++r.helper_stalled;
            switch (wr.status) {
                case KeepaliveWatchStatus::Alive:
                    ++r.alive;
                    break;
                case KeepaliveWatchStatus::Stalled:
                    ++r.stalled;
                    if (wr.cancelled)
                        ++r.cancelled;
                    break;
                case KeepaliveWatchStatus::Done:
                    ++r.done;
                    break;
                case KeepaliveWatchStatus::Closed:
                    ++r.closed;
                    break;
            }
        }
        return r;
    }

    // Convenience overload: bool cancel_on_stall maps to StallPolicy.
    [[nodiscard]] ScopeWatchResult watch_all(std::uint32_t stall_timeout_ms, bool cancel_on_stall) {
        return watch_all(stall_timeout_ms,
                         cancel_on_stall ? StallPolicy::Cancel : StallPolicy::ReportOnly);
    }

    // Issue #2229: full supervision policy surface. Replaces the
    // binary StallPolicy with AgentFailureAction (ReportOnly /
    // Cancel / RestartN) and adds a circuit-like consecutive-stall
    // limit + optional restart backoff. RestartN path: stop helper
    // → cancel body → join drain (via #2227 hard-reclaim). Issue #4003:
    // production defers replace while the body is still live (no
    // same-name twin). Soft: historical immediate replace. Then
    // optional backoff → spawn replacement under the same AgentSpec
    // → replace handle in the scope vector → bump restart count.
    // Once restart_counts_[i] >= max_restarts OR
    // consecutive_stall_counts_[i] >= consecutive_stall_limit, the
    // scope force-downgrades to Cancel (request_cancel already
    // invoked by watch_agent_liveness with cancel_on_stall=true)
    // and bumps agent_restart_exhausted_total. Default policy
    // (Cancel / max_restarts=0 / consecutive_stall_limit=3) matches
    // the pre-#2229 StallPolicy::Cancel behaviour for callers
    // adopting AgentFailurePolicy incrementally.
    [[nodiscard]] ScopeWatchResult watch_all(std::uint32_t stall_timeout_ms,
                                             const AgentFailurePolicy& policy) {
        ScopeEnterGuard g(this, "watch_all(policy)");
        // Issue #3776: production compact before RestartN/index walk.
        compact_done_husks_unlocked_();
        ScopeWatchResult r;
        // Map AgentFailureAction::ReportOnly / Cancel to the binary
        // watch_agent_liveness cancel_on_stall flag. RestartN uses
        // Cancel internally too (the re-spawn path runs after the
        // existing cancel completes).
        const bool cancel_on_stall = (policy.on_stall != AgentFailureAction::ReportOnly);
        for (std::size_t i = 0; i < handles_.size(); ++i) {
            auto& h = handles_[i];
            // Issue #4050: the spec owns the "fiber is the body clock" bit
            // (one-shot supervise wrapper). Indexed handles_ / specs_ are
            // kept aligned by compact_done_husks_unlocked_.
            const bool body_clock_from_fiber = i < specs_.size() && specs_[i].body_clock_from_fiber;
            auto wr =
                watch_agent_liveness(h, stall_timeout_ms, cancel_on_stall, body_clock_from_fiber);
            if (wr.body_stalled)
                ++r.body_stalled;
            if (wr.helper_stalled)
                ++r.helper_stalled;
            switch (wr.status) {
                case KeepaliveWatchStatus::Alive:
                    ++r.alive;
                    // Reset consecutive_stall on healthy (fresh heartbeat).
                    consecutive_stall_counts_[i] = 0;
                    break;
                case KeepaliveWatchStatus::Stalled: {
                    ++r.stalled;
                    if (wr.cancelled)
                        ++r.cancelled;
                    ++consecutive_stall_counts_[i];
                    g_orch_module_stats.agent_consecutive_stall_total.fetch_add(
                        1, std::memory_order_relaxed);
                    // Decide between RestartN and the fallback Cancel /
                    // ReportOnly per the policy + circuit-like cap.
                    const bool circuit_open =
                        consecutive_stall_counts_[i] >= policy.consecutive_stall_limit;
                    const bool within_max_restarts = restart_counts_[i] < policy.max_restarts;
                    const bool should_restart = (policy.on_stall == AgentFailureAction::RestartN) &&
                                                !circuit_open && within_max_restarts;
                    if (should_restart) {
                        // Issue #4003: production drain-before-replace.
                        try_restart_n_watch_arm_(i, h, policy, r);
                    } else if ((policy.on_stall == AgentFailureAction::RestartN) &&
                               (!within_max_restarts || circuit_open)) {
                        // Cancel path: request_cancel already invoked
                        // by watch_agent_liveness (cancel_on_stall=true).
                        // Bump exhausted on the max-restarts OR
                        // circuit-open signal so Agent frameworks can
                        // branch on the supervision outcome.
                        g_orch_module_stats.agent_restart_exhausted_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    // ReportOnly path: nothing extra — aggregate count
                    // already bumped via r.stalled.
                    break;
                }
                case KeepaliveWatchStatus::Done:
                    ++r.done;
                    consecutive_stall_counts_[i] = 0;
                    break;
                case KeepaliveWatchStatus::Closed:
                    ++r.closed;
                    // Issue #3730: watch_agent_liveness returns Closed when
                    // keepalive_interval_ms==0, so on_stall=RestartN never
                    // sees Stalled. Production surfaces the existing skip
                    // counter rather than a silent Closed. Soft: note_* is
                    // a production_defaults load only (no extra atomic).
                    // Issue #4050: a one-shot supervise slot whose spec
                    // carries a restartable body is NOT a "no spec" skip
                    // (#3250/#3730 keep that arm). Surface it through the
                    // existing scope_stalled count instead — no cancel, no
                    // replace; the watch-path join in orch:supervise-batch
                    // drains and releases the reservation afterwards.
                    if (policy.on_stall == AgentFailureAction::RestartN &&
                        h.keepalive_interval_ms == 0) {
                        if (body_clock_from_fiber && !restart_spec_missing_(i)) {
                            ++r.stalled;
                        } else {
                            ++r.restart_skipped_no_spec;
                            note_restart_skipped_no_spec_(h, /*cancel=*/false);
                        }
                    }
                    break;
            }
        }

        // Issue #2887 / #2948: after stall pass, optionally degrade BP-hot
        // producers already in this scope. Admit gate still soft-rejects
        // *new* attach_mailbox spawns (#2228/#2535); this path converges
        // existing producers. Default on_backpressure=ReportOnly → no-op
        // (AC1). Scope-local only — no process-global registry (AC4).
        // Threshold via SSOT resolve_bp_threshold: policy 0 → process
        // default (NOT always-reject — that is #2591 spec-only).
        if (policy.on_backpressure != AgentFailureAction::ReportOnly) {
            const auto thr_override = policy.bp_threshold == 0
                                          ? std::optional<std::uint64_t>{}
                                          : std::optional<std::uint64_t>{policy.bp_threshold};
            // scope_id empty at resolve — threshold does not depend on
            // scope; gauges loaded below with load_mailbox_bp_recent.
            const auto thr_d = resolve_bp_threshold(thr_override, /*scope_id=*/{},
                                                    /*policy_zero_means_process_default=*/true);
            g_orch_module_stats.bp_threshold_resolve_total.fetch_add(1, std::memory_order_relaxed);
            const auto thr = thr_d.threshold;
            if (thr > 0) {
                // Issue #4301: degrade is per producer handle, keyed on
                // the handle's admit bp_scope_id (empty id keeps the
                // process-bucket load). Two explicit ids inside one scope
                // no longer cross-fire (scope-wide max removed).
                {
                    for (std::size_t i = 0; i < handles_.size(); ++i) {
                        auto& h = handles_[i];
                        // Only mailbox-holding live handles (producers /
                        // consumers that already admit-passed). Done /
                        // invalid / no-mailbox skip — zero cost.
                        if (!h.ok || !h.mailbox)
                            continue;
                        if (h.fiber && h.fiber->is_done())
                            continue;
                        // Issue #4301: this handle only degrades when
                        // its own admit key is over threshold.
                        if (load_mailbox_bp_recent(h.bp_scope_id) < thr)
                            continue;
                        // Apply action. Throttle is cooperative only
                        // (helper_stop; no request_cancel) per AC3.
                        if (policy.on_backpressure == AgentFailureAction::Throttle) {
                            stop_keepalive_helper(h);
                            g_orch_module_stats.agent_bp_throttle_total.fetch_add(
                                1, std::memory_order_relaxed);
                            g_orch_module_stats.agent_bp_degrade_total.fetch_add(
                                1, std::memory_order_relaxed);
                            ++r.bp_throttled;
                            ++r.bp_degraded;
                            continue;
                        }
                        // Cancel / RestartN: stop helper + request_cancel.
                        stop_keepalive_helper(h);
                        if (h.fiber && !h.fiber->is_done()) {
                            h.fiber->request_cancel();
                            if (auto* sched = h.fiber->owner_sched()) {
                                sched->note_orphan_fiber(
                                    h.fiber,
                                    /*hard_deadline_ms=*/::aura::scale::kFifty);
                            }
                        }
                        g_orch_module_stats.agent_bp_cancel_total.fetch_add(
                            1, std::memory_order_relaxed);
                        g_orch_module_stats.agent_bp_degrade_total.fetch_add(
                            1, std::memory_order_relaxed);
                        ++r.bp_cancelled;
                        ++r.bp_degraded;
                        ++r.cancelled;

                        // Optional RestartN (capped like on_stall path).
                        if (policy.on_backpressure == AgentFailureAction::RestartN) {
                            const bool within_max = restart_counts_[i] < policy.max_restarts;
                            if (within_max) {
                                try_restart_n_watch_arm_(i, h, policy, r);
                            } else {
                                g_orch_module_stats.agent_restart_exhausted_total.fetch_add(
                                    1, std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        }
        return r;
    }

    // Issue #2777: size/empty/handles take ScopeEnterGuard (#2399 incomplete
    // on read path). spans are only valid while the owner serializes further
    // mutate — concurrent spawn may reallocate after return (detect via guard
    // on the call, not a transactional lock).
    // Issue #3776: production size/empty report live count (exclude
    // Done-path-cleaned husks that find/directory already skip). Soft/Off
    // keep raw handles_.size() (append-only contract).
    [[nodiscard]] std::size_t size() const noexcept {
        ScopeEnterGuard g(this, "size");
        return live_handle_count_unlocked_();
    }
    [[nodiscard]] bool empty() const noexcept {
        ScopeEnterGuard g(this, "empty");
        return live_handle_count_unlocked_() == 0;
    }

    // Read-only access (for advanced supervisor logic + tests).
    [[nodiscard]] std::span<const AgentHandle> handles() const noexcept {
        ScopeEnterGuard g(this, "handles");
        return std::span<const AgentHandle>(handles_);
    }

    // Mutable access for tests / advanced supervisors (watch_agent_liveness).
    [[nodiscard]] std::span<AgentHandle> handles_mut() noexcept {
        ScopeEnterGuard g(this, "handles_mut");
        return std::span<AgentHandle>(handles_);
    }

    // Issue #2751: session-scoped agent directory snapshot (read-only,
    // best-effort at call time). Walks this scope's handles_ and,
    // when filter.include_descendants, child scopes (#2537). Never
    // process-wide — only agents owned by this scope tree.
    // Issue #2777: ScopeEnterGuard + copy-local handles under guard so
    // concurrent ~AgentScope / spawn is detected and vector walk is not
    // silent UB. Not a full transaction with concurrent spawn (AC2).
    // Soft / empty scope → empty entries, scopes_visited >= 1 when this
    // scope exists.
    [[nodiscard]] AgentDirectorySnapshot
    directory_snapshot(const AgentDirectoryFilter& filter = {}) const {
        ScopeEnterGuard g(this, "directory_snapshot");
        AgentDirectorySnapshot snap;
        snap.schema = kAgentDirectoryIssue;
        collect_directory_(snap, filter, /*path=*/"");
        return snap;
    }

    // Issue #2926: session-local live resolve by name (no process-global
    // AgentRegistry). Best-effort against current handles_ (+ optional
    // descendant scopes under #2537). Concurrent spawn may race (same
    // serial-owner model as directory_snapshot). Returns nullptr on miss.
    // Issue #3598: after the Done-path cleanup the slot is
    // reclaimable-clean and find retires it — resolve returns not-found
    // (the ghost no longer answers). A done-but-not-yet-joined handle
    // still resolves: the arena reservation pins it until the Done-path
    // join releases it. After the per-Evaluator scope slot is dropped,
    // Aura resolve returns not-found.
    // Issue #3442: orch:agent-send / recv / ask / agent-join fall back
    // to this find after a name-table miss (same Evaluator, no put).
    [[nodiscard]] AgentHandle* find(std::string_view name,
                                    bool include_descendants = true) noexcept {
        ScopeEnterGuard g(this, "find");
        return find_unlocked_(name, include_descendants);
    }
    [[nodiscard]] const AgentHandle* find(std::string_view name,
                                          bool include_descendants = true) const noexcept {
        ScopeEnterGuard g(this, "find");
        return find_unlocked_(name, include_descendants);
    }

    // Issue #4049: resolve the scope-owned handle bound to a running agent
    // body fiber (orch:agent-reply passes the replying agent's handle so
    // mailbox BP charges that handle's bp_scope_id and the producer-throttle
    // arm can run). Mirrors find(): ScopeEnterGuard + handles_ walk +
    // children descent; reclaimed-clean / abandoned-live husks are not live
    // reply sources (same predicate as find_unlocked_). nullptr when no
    // live slot binds fiber_id.
    [[nodiscard]] AgentHandle* find_by_fiber(std::uint64_t fiber_id) noexcept {
        ScopeEnterGuard g(this, "find_by_fiber");
        for (auto& h : handles_) {
            if (h.id != fiber_id)
                continue;
            if (!aura::orch::maybe_force_recycle_reclaimed_slot(h))
                (void)aura::orch::maybe_force_release_reclaimed_quota(h);
            if (aura::orch::slot_is_reclaimable_clean(h) || aura::orch::slot_is_abandoned_live(h))
                continue;
            return &h;
        }
        for (auto& c : children_) {
            if (!c)
                continue;
            ScopeEnterGuard cg(c.get(), "find_by_fiber");
            if (auto* p = c->find_by_fiber(fiber_id))
                return p;
        }
        return nullptr;
    }

    // Issue #3842: drain Scope-owned Reclaimed-pending handles without
    // requiring the host to remember ensure_reclaimed_cleanup / wait /
    // abandon per handle. Long-lived C++ hosts that keep AgentHandle in
    // Scope (spawn registers into handles_; vector of Scope-owned refs)
    // call this after production auto-wait Timeout when bodies may have
    // exited — releases reservation / mailbox (Done-path SSOT via
    // ensure_reclaimed_cleanup) so cleanup does not bottom out at
    // ~AgentHandle. Name-table / find·put recycle (#3564/#3644) still does
    // not run for raw host vectors that never resolve by name; Scope
    // ownership is the closed plane.
    //
    // Soft / Off: one production gate, zero wait, no new force path.
    // Aura orch:* auto-wait unchanged. No process-global AgentRegistry.
    // Timeout while body still live: still_pending++, #2661 no-early-free
    // (ensure SSOT). After successful Done-path cleanup, compact may
    // retire Done husks (#3776).
    struct SweepReclaimedPendingResult {
        std::uint32_t cleaned = 0;       // Done-path cleanup completed
        std::uint32_t still_pending = 0; // must_wait / deferred still owed
        std::uint32_t skipped = 0;       // not reclaimed-pending
        std::uint64_t wait_us = 0;
    };

    [[nodiscard]] SweepReclaimedPendingResult sweep_reclaimed_pending() {
        ScopeEnterGuard g(this, "sweep_reclaimed_pending");
        SweepReclaimedPendingResult out;
        // Soft / Off: zero-cost — no ensure loop, no force path, no
        // getenv. Production hosts that opted into must_wait are the
        // only callers that need the drain.
        if (!aura::compiler::typed_audit::production_defaults_active())
            return out;
        for (auto& h : handles_) {
            if (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup) {
                ++out.skipped;
                continue;
            }
            // SSOT second-wait (#3087/#3245): ensure requires must_wait.
            // When must_wait is set (production Timeout), one ensure arm
            // finishes Done-path cleanup if the body already exited, or
            // returns Timeout while live (#2661). Deferred without
            // must_wait under production is rare; wait_reclaimed_body
            // covers the body-already-done edge without a new force path.
            if (h.must_wait_reclaimed) {
                auto wr = ensure_reclaimed_cleanup(h);
                out.wait_us += wr.wait_us;
                if (wr.cleanup_completed ||
                    (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup)) {
                    ++out.cleaned;
                } else {
                    ++out.still_pending;
                }
            } else if (h.fiber && h.fiber->is_done()) {
                auto wr = wait_reclaimed_body(h, /*timeout_ms=*/std::nullopt);
                out.wait_us += wr.wait_us;
                if (wr.cleanup_completed ||
                    (!h.must_wait_reclaimed && !h.reclaimed_deferred_cleanup)) {
                    ++out.cleaned;
                } else {
                    ++out.still_pending;
                }
            } else {
                ++out.still_pending;
            }
        }
        // Retire Done-path husks so name / slot pressure drops without
        // waiting for the next spawn / join_all (#3776).
        compact_done_husks_unlocked_();
        // Issue #4444: an idle supervise-batch / run-workflow child is
        // dropped here, after compact. This scope stays alive — join_all
        // still stores last_sweep_reclaimed_pending_ on *this. Soft/Off
        // already returned above.
        retire_idle_ephemeral_children_unlocked_();
        return out;
    }

    // Issue #4115: last join_all end-of-join Reclaimed-pending sweep
    // outcome (production; Soft / Off all-zero). Observable without an
    // explicit orch:scope-sweep-reclaimed-pending round-trip. Defined
    // after the result struct so the declared return type resolves.
    [[nodiscard]] SweepReclaimedPendingResult last_sweep_reclaimed_pending() const noexcept {
        return last_sweep_reclaimed_pending_;
    }

    // Issue #4138: single-join compact — the Aura orch:agent-join prim
    // (and C++ hosts joining one Scope-owned handle) calls this once
    // after join_agent's Done-path cleanup so a reclaimable-clean Done
    // husk does not linger in handles_ / specs_ / restart_counts_ /
    // consecutive_stall_counts_ until the next spawn / join_all /
    // watch_all compact site (#3776). Same SSOT compact + ScopeEnterGuard
    // as the join_all / watch_all call sites — no second model, no new
    // registry. Production only (compact_done_husks_unlocked_ gates on
    // production_defaults_active); Soft / Off stay append-only. Pending
    // (must_wait / #2661/#3467) and live slots never match
    // is_done_path_husk_ and are never compacted away.
    void compact_after_single_join() noexcept {
        ScopeEnterGuard g(this, "compact_after_single_join");
        compact_done_husks_unlocked_();
    }

    // Issue #4854: release the Scheduler Fiber objects of settled
    // (Done-path-cleaned) handles in this scope tree. #3905 keeps every
    // spawned Fiber in Scheduler::owned_fibers_ until ~Scheduler, which a
    // long-running orch host paid per scope-spawn child even after
    // join-all dropped the scope. Live / Reclaimed-pending / attached-
    // mailbox handles are refused by retire_settled_handle_fiber (no
    // early free, #2661); only unreachable Done fibers are retired.
    // Walk order: local handles then children (children own their own
    // guards so a concurrent teardown is detected, not raced).
    void retire_settled_fibers() noexcept {
        ScopeEnterGuard g(this, "retire_settled_fibers");
        retire_settled_fibers_unlocked_();
    }

    // Supervision root: cancel + best-effort drain + release before
    // destruction. join_agents handles cancel+drain on non-Ok internally
    // (#2082), and per-handle release_agent_memory_reservation is
    // idempotent so concurrent ~AgentHandle + scope destruction is safe.
    // Issue #2399: same-thread re-entry of cancel_all/join_all under the
    // enter guard is allowed (depth); concurrent ~AgentScope from another
    // thread is detected as misuse.
    //
    // Issue #2537 destroy order (documented AC2):
    //   1. cancel_all — top-down (children, then local handles)
    //   2. children_.clear() — each child dtor drains its tree bottom-up
    //   3. join local handles (default drain_ms, #2153)
    // Issue #2782: unregister observer if Scheduler still alive; if
    // Scheduler already destroyed (sched_ null), skip fiber join and
    // only release reservations (fiber* already nulled by observer).
    ~AgentScope() {
        ScopeEnterGuard g(this, "~AgentScope");
        // Issue #3337: production teardown frees this scope's named BP
        // gauge so sequential tenant churn does not saturate the 256-cap
        // map. Soft / empty / "-" : no extra lock/atomic.
        (void)aura::orch::maybe_erase_scope_bp_gauge_on_teardown(bp_scope_id_);
        if (sched_) {
            sched_->unregister_agent_scope_observer(this);
            // Leave sched_ non-null for cancel/join below; observer
            // unregistered so ~Scheduler will not re-notify this scope.
        }
        cancel_all();
        // Drain descendants before this scope's handles (bottom-up).
        children_.clear();
        if (handles_.empty())
            return;
        if (!sched_) {
            release_handles_no_join_();
            return;
        }
        // Issue #2153: destructor uses default drain_ms (kDefaultJoinDrainMs).
        (void)join_agents(
            std::span<AgentHandle>(handles_),
            JoinPolicy{.primary_ms = kDefaultJoinDrainMs, .drain_ms = kDefaultJoinDrainMs});
    }

private:
    // Issue #2782: construct with null Scheduler (parent already dead).
    // No observer registration.
    explicit AgentScope(std::nullptr_t, AgentScopeOptions opts = {}) noexcept
        : sched_(nullptr)
        , mode_(opts.concurrency)
        , bp_scope_id_(make_agent_scope_bp_id()) {}

    // Issue #2782: Scheduler dtor callback — null sched_ + fiber pointers
    // before owned fibers are destroyed (prevents UAF).
    static void on_scheduler_destroyed_trampoline_(void* cookie) noexcept {
        if (auto* self = static_cast<AgentScope*>(cookie))
            self->on_scheduler_destroyed_();
    }

    void on_scheduler_destroyed_() noexcept {
        // Called from ~Scheduler under no AgentScope enter guard. Null
        // pointers first; metric bump for dashboards / ASan-free tests.
        sched_ = nullptr;
        g_orch_module_stats.agent_scope_scheduler_invalidated_total.fetch_add(
            1, std::memory_order_relaxed);
        for (auto& h : handles_) {
            // Issue #4334 (Chain B): move a still-held agents_active
            // one-shot onto the live Fiber BEFORE the pointer is nulled.
            // ~Scheduler destroys the fibers after notifying observers,
            // and its dtor consume (Chain A fix) reads the Fiber flag —
            // without this transfer the handle could never hand the
            // one-shot over and the gauge would stay elevated for the
            // process lifetime. Idempotent: no-op when not held or the
            // fiber is already gone.
            transfer_agents_active_oneshot_to_fiber(h);
            h.fiber = nullptr;
            h.keepalive_helper = nullptr;
            // Issue #2782 follow-up: Scheduler death freed every Fiber —
            // the mailbox's attachers_ still hold raw Fiber* into that
            // freed storage, and a later close()/notify_all_unlocked()
            // reads AND writes through them (heap-use-after-free →
            // intermittent downstream SIGSEGV). Detach the dead fibers
            // now; the mailbox shared_ptr itself stays (heap-owned).
            if (h.mailbox)
                h.mailbox->on_scheduler_invalidated();
            // Keep mailbox / liveness shared_ptrs (heap-owned, safe).
        }
        // Children registered independently; ~Scheduler notifies each.
    }

    void release_handles_no_join_() noexcept {
        for (auto& h : handles_) {
            h.fiber = nullptr;
            h.keepalive_helper = nullptr;
            release_agent_memory_reservation(h);
        }
    }
    // Issue #2537 / #2781: cancel body without ScopeEnterGuard.
    // from_hierarchy=true when entered via a parent's unlocked walk
    // (bumps agent_scope_hierarchy_cancel_total for dashboards).
    // Recurses into children unlocked — parent cancel_all already holds
    // the root enter; per-child enter was the #2781 false-positive source.
    void cancel_all_unlocked_(bool from_hierarchy) noexcept {
        if (from_hierarchy) {
            g_orch_module_stats.agent_scope_hierarchy_cancel_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        for (auto& c : children_) {
            if (!c)
                continue;
            // Issue #2976: MutexGuarded child — parent-before-child lock
            // (parent already holds its mutex via cancel_all enter).
            // SingleOwner children stay unlocked (#2781 no false-positive).
            if (c->mode_ == ScopeConcurrency::MutexGuarded) {
                ScopeEnterGuard cg(c.get(), "cancel_all_unlocked");
                c->cancel_all_unlocked_(/*from_hierarchy=*/true);
            } else {
                c->cancel_all_unlocked_(/*from_hierarchy=*/true);
            }
        }
        // Issue #2782: null fiber after Scheduler destroy — skip cancel.
        // Issue #4923: defense in depth — a proxy row is a borrowed view of
        // another Evaluator's body, never this scope's cancel authority.
        // adopt rejects import_proxy; a row that predates that guard (or a
        // future caller) must still not cancel/ deref the source fiber.
        for (auto& h : handles_) {
            if (h.import_proxy)
                continue;
            if (h.fiber && !h.fiber->is_done())
                h.fiber->request_cancel();
        }
    }

    // Issue #2399 / #2777 / #2946: RAII enter/leave for concurrent misuse.
    // Same-thread re-entry increments depth (no metric). Concurrent enter
    // from another thread bumps agent_scope_concurrent_misuse_total;
    // production HardDeny (#2946) also bumps hard_deny_total and sets
    // denied_hard so mutators skip handle mutation; Soft continues the
    // method body (metric-only detect, no lock). Env=1 HardAbort aborts.
    // Zero cost beyond one atomic CAS when free. const-friendly:
    // owner_tid_/enter_depth_ are mutable (#2777 reads).
    //
    // Issue #2781: hierarchy cancel does NOT use this guard on children
    // (see cancel_all_unlocked_). Direct cancel_all / ~AgentScope still
    // enter once on the scope being cancelled.
    struct ScopeEnterGuard {
        const AgentScope* self = nullptr;
        std::unique_lock<std::recursive_mutex> lk; // empty unless MutexGuarded
        bool holds = false;
        bool hard_denied = false; // #2946 production concurrent hard deny
        // Soft-mode concurrent collision (try_enter returned false without
        // HardDeny/HardAbort — metric-only detect). Mutators must treat this
        // like denied_hard and skip handles_ mutation: join_all hands
        // std::span(handles_) to join_agents, so a concurrent push_back
        // reallocating the vector is a UAF (2026-09-02 CI: SIGSEGV in
        // join_keepalive_helper via #2399 AC2 concurrent spawn).
        bool soft_collision = false;
        ScopeEnterGuard(const AgentScope* s, const char* site) noexcept
            : self(s) {
            if (!self)
                return;
            // Issue #2976: MutexGuarded serializes via recursive_mutex.
            // SingleOwner stays zero-lock (try_enter misuse detect only).
            if (self->mode_ == ScopeConcurrency::MutexGuarded) {
                try {
                    lk = std::unique_lock<std::recursive_mutex>(self->api_mu_);
                } catch (...) {
                    // [SILENCE-PRIM-#615] lock failure is fail-closed (hard deny).
                    hard_denied = true;
                    return;
                }
                g_orch_module_stats.agent_scope_mutex_guarded_enter_total.fetch_add(
                    1, std::memory_order_relaxed);
                holds = true;
                return;
            }
            holds = self->try_enter(site, &hard_denied);
            soft_collision = !holds && !hard_denied;
        }
        ~ScopeEnterGuard() noexcept {
            if (self && self->mode_ == ScopeConcurrency::MutexGuarded)
                return; // lk unlocks
            if (holds && self)
                self->leave();
        }
        [[nodiscard]] bool denied_hard() const noexcept { return hard_denied; }
        ScopeEnterGuard(const ScopeEnterGuard&) = delete;
        ScopeEnterGuard& operator=(const ScopeEnterGuard&) = delete;
        ScopeEnterGuard(ScopeEnterGuard&&) = delete;
        ScopeEnterGuard& operator=(ScopeEnterGuard&&) = delete;
    };

    // Returns true if this thread holds ownership (caller must leave).
    // Returns false on concurrent misuse. When out_hard_denied is set
    // and policy is HardDeny, *out_hard_denied=true (mutators must not
    // mutate). Soft concurrent: false + hard_denied=false (legacy body
    // may still run). HardAbort: does not return.
    bool try_enter(const char* site, bool* out_hard_denied = nullptr) const noexcept {
        if (out_hard_denied)
            *out_hard_denied = false;
        const auto tid = std::this_thread::get_id();
        std::thread::id expected{}; // default-constructed = unowned
        if (owner_tid_.compare_exchange_strong(expected, tid, std::memory_order_acq_rel,
                                               std::memory_order_acquire)) {
            enter_depth_.store(1, std::memory_order_relaxed);
            return true;
        }
        if (expected == tid) {
            // Same-thread re-entry (~AgentScope → cancel_all → join_all).
            enter_depth_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // Another thread owns the scope — concurrent misuse.
        g_orch_module_stats.agent_scope_concurrent_misuse_total.fetch_add(
            1, std::memory_order_relaxed);
        // Issue #2777: directory_snapshot-specific concurrent metric.
        if (site && std::strcmp(site, "directory_snapshot") == 0) {
            g_orch_module_stats.directory_snapshot_concurrent_total.fetch_add(
                1, std::memory_order_relaxed);
        }
        const auto pol = resolve_agent_scope_concurrent_policy();
        if (pol == AgentScopeConcurrentPolicy::HardAbort) {
            std::fprintf(stderr,
                         "FATAL: AgentScope concurrent misuse at %s "
                         "(AURA_AGENT_SCOPE_CONCURRENT_ABORT=1, #2399/#2777/#2946)\n",
                         site ? site : "?");
            std::abort();
        }
        if (pol == AgentScopeConcurrentPolicy::HardDeny) {
            // Issue #2946: production hard deny — structured fail.
            g_orch_module_stats.agent_scope_concurrent_hard_deny_total.fetch_add(
                1, std::memory_order_relaxed);
            if (out_hard_denied)
                *out_hard_denied = true;
            return false;
        }
        // SoftMetric: detect only; caller may still run method body.
        return false;
    }

    void leave() const noexcept {
        const auto d = enter_depth_.fetch_sub(1, std::memory_order_relaxed);
        if (d == 1) {
            owner_tid_.store(std::thread::id{}, std::memory_order_release);
        }
    }

    // Issue #2926: name walk without taking a second enter on *this*
    // (caller already holds ScopeEnterGuard). Children take their own enter.
    [[nodiscard]] AgentHandle* find_unlocked_(std::string_view name,
                                              bool include_descendants) noexcept {
        for (auto& h : handles_) {
            if (h.name == name) {
                // Issue #3564: non-dtor recycle — Scope holds the handle
                // until tree_settled drop, so #3529 dtor never runs. Quota
                // only — runs before any retire check (#3598 AC2). Issue
                // #3644: the second recycle runs first (done body → full
                // Done-path cleanup; live body → abandon shape once quota
                // is gone); a fresh pending slot returns false and the
                // #3564 quota arm owns the visit.
                if (!aura::orch::maybe_force_recycle_reclaimed_slot(h))
                    (void)aura::orch::maybe_force_release_reclaimed_quota(h);
                // Issue #3598: Done-path-cleaned handle → resolve miss
                // (same-plane retire; the ghost no longer answers find).
                // A fresh same-name handle may sit behind the ghost — keep
                // walking. Pending handles return as before (#3467/#3527);
                // done-but-not-yet-joined stays resolvable (reservation
                // pins it — reserved_memory_bytes > 0 fails the predicate).
                // Issue #3805: abandoned-live husk (force-recycle /
                // abandon_reclaimed cleared name while !is_done) is not a
                // live send/join target — keep walking.
                if (aura::orch::slot_is_reclaimable_clean(h) ||
                    aura::orch::slot_is_abandoned_live(h))
                    continue;
                return &h;
            }
        }
        if (!include_descendants)
            return nullptr;
        for (auto& c : children_) {
            if (!c)
                continue;
            ScopeEnterGuard cg(c.get(), "find");
            if (auto* p = c->find_unlocked_(name, /*include_descendants=*/true))
                return p;
        }
        return nullptr;
    }
    [[nodiscard]] const AgentHandle* find_unlocked_(std::string_view name,
                                                    bool include_descendants) const noexcept {
        for (const auto& h : handles_) {
            if (h.name == name) {
                // Issue #3598: Done-path-cleaned handle → resolve miss
                // (same-plane retire; read-only mirror of the mutable
                // walk — no #3564 recycle on the const path, unchanged).
                // Issue #3805: abandoned-live husk is not a live target.
                if (aura::orch::slot_is_reclaimable_clean(h) ||
                    aura::orch::slot_is_abandoned_live(h))
                    continue;
                return &h;
            }
        }
        if (!include_descendants)
            return nullptr;
        for (const auto& c : children_) {
            if (!c)
                continue;
            ScopeEnterGuard cg(c.get(), "find");
            if (const auto* p = c->find_unlocked_(name, /*include_descendants=*/true))
                return p;
        }
        return nullptr;
    }

    // Issue #2751 / #2777: collect into snap. Caller must hold ScopeEnterGuard
    // on *this*. Local handles are copied to entry rows under the guard
    // (string copies of name/status — not a live span into handles_).
    // Child scopes are walked under their own enter (recursive snapshot).
    void collect_directory_(AgentDirectorySnapshot& snap, const AgentDirectoryFilter& filter,
                            const std::string& path) const {
        ++snap.scopes_visited;
        // Snapshot handle count once; iterate by index (stable under serial
        // owner; concurrent misuse already metered if another thread entered).
        const std::size_t n = handles_.size();
        for (std::size_t hi = 0; hi < n; ++hi) {
            if (hi >= handles_.size())
                break; // concurrent shrink (misuse path) — best-effort stop
            const auto& h = handles_[hi];
            // Issue #3598: Done-path-cleaned ghost → not projected. The row
            // would read done/unknown for the Evaluator lifetime (alive_only
            // already dropped it; the default view now retires it too).
            // Pending rows fall through — #3527 lifecycle projection is
            // intact (the predicate never matches a pending slot).
            // Issue #3805: abandoned-live husk is filtered out of the live
            // directory (not a send/join target once name-table moved on).
            if (aura::orch::slot_is_reclaimable_clean(h))
                continue;
            if (aura::orch::slot_is_abandoned_live(h))
                continue; // filter-out; identity plane consistent
            AgentDirectoryEntry e;
            e.name = h.name;
            e.id = h.id;
            e.ok = h.ok;
            e.scope_path = path.empty() ? std::string("root") : path;
            // Issue #3527: project handle pending flags (always; no intern).
            e.reclaimed_deferred = h.reclaimed_deferred_cleanup;
            e.must_wait_reclaimed = h.must_wait_reclaimed;
            if (!h.ok) {
                e.status = "spawn-failed";
            } else if (!h.fiber) {
                e.status = "unknown";
            } else if (h.reclaimed_deferred_cleanup ||
                       (h.fiber->is_reclaimed() && !h.fiber->is_done())) {
                // Align with orch:scope-resolve (#3050): Reclaimed-but-not-
                // done is not "alive" — name-table put is still blocked.
                e.status = "reclaimed";
            } else if (h.fiber->is_done()) {
                e.status = "done";
            } else if (h.fiber->is_cancel_requested()) {
                e.status = "cancelled";
            } else {
                e.status = "alive";
            }
            // Issue #3220 / #3527: lifecycle whenever pending flags are
            // set under production (not only auto-wait Timeout). Soft:
            // skip string (zero intern). Bools above still populate.
            if ((h.must_wait_reclaimed || h.reclaimed_deferred_cleanup) &&
                aura::compiler::typed_audit::production_defaults_active())
                e.lifecycle = "reclaimed-pending";
            // Issue #4300: the belt reject is committed at body entry and
            // the fiber exits as soon as it is scheduled, so the old
            // e.status == "alive" window was a race. Project the lifecycle
            // even when is_done() already set status = "done" — the
            // reservation (not the status) is what pins the row until join.
            else if (h.body_acquire_rejected() &&
                     aura::compiler::typed_audit::production_defaults_active())
                e.lifecycle = "body-not-run"; // Issue #3251 / #4300
            if (filter.alive_only && e.status != "alive")
                continue;
            if (!filter.name_prefix.empty()) {
                if (e.name.size() < filter.name_prefix.size() ||
                    e.name.compare(0, filter.name_prefix.size(), filter.name_prefix) != 0)
                    continue;
            }
            snap.entries.push_back(std::move(e));
        }
        if (!filter.include_descendants)
            return;
        // Snapshot child count; each child directory_snapshot takes its own
        // ScopeEnterGuard (detect concurrent child teardown).
        const std::size_t cn = children_.size();
        for (std::size_t i = 0; i < cn; ++i) {
            if (i >= children_.size() || !children_[i])
                continue;
            const std::string child_path = path.empty() || path == "root"
                                               ? std::to_string(i)
                                               : (path + "/" + std::to_string(i));
            // Child walk under child's enter: merge into same snap.
            children_[i]->merge_directory_under_guard_(snap, filter, child_path);
        }
    }

    // Issue #3052: honor AgentFailurePolicy::on_join_fail after
    // join_agents stamped last_join_status. Caller holds ScopeEnterGuard.
    // Reclaimed + deferred / still-running is never restart/cancel fuel (#2661).
    // Issue #3208: nullptr = unset → resolve_on_join_fail (production Cancel).
    // Issue #4861: restarts_ok_out reports how many restarts produced a
    // replacement in THIS pass. The join loop continues only while a round
    // produced one - the cumulative last_restart_ok_ never returns to 0 after
    // round 0, so the old `last_restart_ok_ == 0` break spun the loop for all
    // 64 rounds and inflated restart-exhausted (62 for one child with
    // :max-restarts 2).
    void apply_on_join_fail_unlocked_(const AgentFailurePolicy* explicit_policy,
                                      bool reset_counters = true,
                                      std::uint32_t* restarts_ok_out = nullptr) noexcept {
        const auto action = resolve_on_join_fail(explicit_policy);
        last_on_join_fail_effective_ = action;
        // Issue #4858: a restart round re-enters this pass; keep the totals.
        if (reset_counters) {
            last_join_fail_action_taken_ = 0;
            last_restart_attempted_ = 0;
            last_restart_skipped_no_spec_ = 0;
            last_restart_ok_ = 0;
            last_restart_denied_ = 0;
            last_restart_exhausted_ = 0;
        }
        last_restart_deny_class_ = AgentDenyClass::None;
        AgentFailurePolicy policy{};
        if (explicit_policy)
            policy = *explicit_policy;
        const auto n = handles_.size();
        for (std::size_t i = 0; i < n; ++i) {
            auto& h = handles_[i];
            const bool reclaimed_live = h.reclaimed_deferred_cleanup ||
                                        (h.fiber && h.fiber->is_reclaimed() && !h.fiber->is_done());
            if (reclaimed_live)
                continue; // AC2 / #2661
            const auto st = h.last_join_status;
            // Issue #4858: a scope body that raised is failure fuel even when
            // the fiber itself joined Ok (Done). Timeout/Cancelled keep the
            // existing #3052 contract.
            const bool body_raised = h.attempt_failed();
            if (!body_raised && st != serve::JoinStatus::Timeout &&
                st != serve::JoinStatus::Cancelled)
                continue;
            g_orch_module_stats.agent_join_fail_total.fetch_add(1, std::memory_order_relaxed);
            if (action == AgentFailureAction::ReportOnly)
                continue;
            if (action == AgentFailureAction::Cancel) {
                if (h.fiber && !h.fiber->is_done())
                    h.fiber->request_cancel();
                g_orch_module_stats.agent_join_fail_action_cancel_total.fetch_add(
                    1, std::memory_order_relaxed);
                ++last_join_fail_action_taken_;
                continue;
            }
            if (action == AgentFailureAction::Throttle) {
                stop_keepalive_helper(h);
                ++last_join_fail_action_taken_;
                continue;
            }
            if (action != AgentFailureAction::RestartN)
                continue;
            if (i >= restart_counts_.size())
                continue;
            const bool within = restart_counts_[i] < policy.max_restarts;
            if (!within) {
                g_orch_module_stats.agent_restart_exhausted_total.fetch_add(
                    1, std::memory_order_relaxed);
                // Issue #4858: never a silent no-op — the report says the
                // failure had nowhere to go (max_restarts 0 / exhausted).
                ++last_restart_exhausted_;
                continue;
            }
            ++last_restart_attempted_;
            // Issue #3250: no copyable specs_ body → skip (not silent).
            // Production degrades to Cancel; Soft: zero extra.
            if (restart_spec_missing_(i)) {
                ++last_restart_skipped_no_spec_;
                note_restart_skipped_no_spec_(h, /*cancel=*/true);
                if (aura::compiler::typed_audit::production_defaults_active())
                    ++last_join_fail_action_taken_;
                continue;
            }
            // Issue #4858: a fresh attempt starts from zero failures.
            if (h.body_failure_count)
                h.body_failure_count->store(0, std::memory_order_release);
            if (try_restart_from_spec_(i, policy)) {
                ++last_restart_ok_;
                if (restarts_ok_out)
                    ++*restarts_ok_out;
                ++last_join_fail_action_taken_;
            } else {
                // Issue #4022: spawn-admit deny — do not burn max_restarts.
                ++last_restart_denied_;
                // Production #3250 family: degrade to Cancel (Soft: observe only).
                if (aura::compiler::typed_audit::production_defaults_active()) {
                    auto& hh = handles_[i];
                    if (hh.fiber && !hh.fiber->is_done()) {
                        hh.fiber->request_cancel();
                        g_orch_module_stats.agent_join_fail_action_cancel_total.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    ++last_join_fail_action_taken_;
                }
            }
        }
    }

    // Issue #3250: RestartN fuel is AgentScope::spawn specs_ with a
    // copyable body. Missing slot / empty body is not restartable.
    [[nodiscard]] bool restart_spec_missing_(std::size_t i) const noexcept {
        return i >= specs_.size() || !agent_spec_restartable(specs_[i]);
    }

    // Soft: silent skip (zero extra atomics). Production: bump skip
    // + optional Cancel so RestartN is never a silent no-op.
    void note_restart_skipped_no_spec_(AgentHandle& h, bool cancel) noexcept {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        g_orch_module_stats.agent_restart_skipped_no_spec_total.fetch_add(
            1, std::memory_order_relaxed);
        if (cancel && h.fiber && !h.fiber->is_done()) {
            h.fiber->request_cancel();
            g_orch_module_stats.agent_join_fail_action_cancel_total.fetch_add(
                1, std::memory_order_relaxed);
        }
    }

    // Issue #4003: production drain-before-replace for watch RestartN.
    // Soft: historical request_cancel + 50ms orphan + immediate spawn.
    // Body still live after production drain → defer (leave handle).
    void try_restart_n_watch_arm_(std::size_t i, AgentHandle& h, const AgentFailurePolicy& policy,
                                  ScopeWatchResult& r) noexcept {
        ++r.restart_attempted;
        stop_keepalive_helper(h);
        // Issue #4050: one-shot supervise slot — the stall signal is the
        // injected coop window, not a progress contract, and its body was
        // never cancelled (watch_agent_liveness). Do not cancel/drain or
        // replace it: report the deferred replace (the caller sets ok=false)
        // and leave the body to the watch-path join.
        if (i < specs_.size() && specs_[i].body_clock_from_fiber) {
            ++r.restart_deferred_body_live;
            return;
        }
        const bool prod = aura::compiler::typed_audit::production_defaults_active();
        if (h.fiber && !h.fiber->is_done()) {
            if (prod) {
                const auto drain_ms = policy.restart_drain_ms > 0
                                          ? static_cast<std::uint64_t>(policy.restart_drain_ms)
                                          : kDefaultJoinDrainMs;
                cancel_and_drain_fiber(h.fiber, drain_ms);
            } else {
                h.fiber->request_cancel();
                if (auto* sched = h.fiber->owner_sched())
                    sched->note_orphan_fiber(h.fiber, /*hard_deadline_ms=*/::aura::scale::kFifty);
            }
        }
        if (prod && h.fiber && !h.fiber->is_done()) {
            ++r.restart_deferred_body_live;
            return;
        }
        if (restart_spec_missing_(i)) {
            ++r.restart_skipped_no_spec;
            note_restart_skipped_no_spec_(h, /*cancel=*/false);
            return;
        }
        if (h.mailbox)
            r.restart_mailbox_dropped += h.mailbox->size();
        if (try_restart_from_spec_(i, policy))
            ++r.restart_ok;
        else
            ++r.restart_denied; // Issue #4022: spawn-admit deny
    }

    // Spawn replacement under stored spec. Caller already checked
    // within max_restarts and spec present. Returns true on re-spawn.
    // Issue #4022: spawn-admit deny is NOT success — keep husk, do not
    // burn restart_counts_ / do not reset consecutive_stall_counts_.
    // Issue #4281: production re-checks the #4238 predicate over specs_
    // as stored (no-arg overload — the spec is already in the table; a
    // second copy would make a single keyless agent look like two).
    // Deny bumps the existing counters, sets Other, and returns before
    // replace so the live husk stays. Soft / Off: one production load.
    bool try_restart_from_spec_(std::size_t i, const AgentFailurePolicy& policy) noexcept {
        if (!sched_) {
            g_orch_module_stats.agent_scope_scheduler_dangling_total.fetch_add(
                1, std::memory_order_relaxed);
            return false;
        }
        if (region_key_missing_admit_deny_unlocked_()) {
            serve::parallel_orch::g_parallel_orch_stats.region_key_missing_serialized_total
                .fetch_add(1, std::memory_order_relaxed);
            g_orch_module_stats.agent_restart_spawn_denied_total.fetch_add(
                1, std::memory_order_relaxed);
            last_restart_deny_class_ = AgentDenyClass::Other;
            return false; // keep existing husk; do not burn restart_counts_
        }
        if (policy.restart_backoff_ms > 0)
            fiber_sleep_ms(policy.restart_backoff_ms);
        // Issue #5053: same publication gate as the first spawn — the
        // restarted body must not run before the scope holds its handle.
        std::shared_ptr<AgentPublishGate> publish_gate = std::make_shared<AgentPublishGate>();
        specs_[i].publish_gate = publish_gate;
        auto nh = spawn_agent_with_mailbox(*sched_, specs_[i]);
        publish_gate->release(nh.ok);
        if (!nh.ok) {
            g_orch_module_stats.agent_restart_spawn_denied_total.fetch_add(
                1, std::memory_order_relaxed);
            last_restart_deny_class_ = classify_agent_deny(nh);
            handles_[i] = std::move(nh); // spawn-failed husk (#3366)
            return false;
        }
        handles_[i] = std::move(nh);
        if (i < consecutive_stall_counts_.size())
            consecutive_stall_counts_[i] = 0;
        ++restart_counts_[i];
        g_orch_module_stats.agent_restart_total.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Issue #2777: child subtree collect with ScopeEnterGuard on the child.
    void merge_directory_under_guard_(AgentDirectorySnapshot& snap,
                                      const AgentDirectoryFilter& filter,
                                      const std::string& path) const {
        ScopeEnterGuard g(this, "directory_snapshot");
        collect_directory_(snap, filter, path);
    }

    // Issue #3496: caller holds ScopeEnterGuard on *this*.
    [[nodiscard]] bool tree_settled_unlocked_() const noexcept {
        for (const auto& hp : handles_) {
            if ((hp.fiber && !hp.fiber->is_done()) || hp.must_wait_reclaimed ||
                hp.reclaimed_deferred_cleanup)
                return false;
        }
        for (const auto& c : children_) {
            if (!c)
                continue;
            ScopeEnterGuard cg(c.get(), "tree_settled");
            if (cg.denied_hard() || !c->tree_settled_unlocked_())
                return false;
        }
        return true;
    }

    // Issue #3776: Done-path husk = reclaimable-clean (#3598) AND ok.
    // Spawn-failed slots (ok=false) also match slot_is_reclaimable_clean
    // but are not Done-path ghosts — keep them for supervisor observability
    // (#3366 size==1). Soft/Off never compact.
    // Issue #3805: abandoned-live husks compact the same way so a
    // namesake spawn cannot leave an empty-name ghost in handles_ as a
    // directory / find residue once name-table has moved on.
    [[nodiscard]] static bool is_done_path_husk_(const AgentHandle& h) noexcept {
        if (aura::orch::slot_is_abandoned_live(h))
            return true;
        return h.ok && aura::orch::slot_is_reclaimable_clean(h);
    }

    // Issue #3803: decide_isolation over specs_ region_keys (SSOT).
    // Counts all specs_ slots (aligned with handles_); mutate_agent_count
    // tracks mutation_boundary for hosts that filter pure-reasoning agents.
    [[nodiscard]] ScopeIsolationObservation observe_isolation_unlocked_() const noexcept {
        // Issue #6256: production husk compaction (#3776) retires finished
        // handles + specs_ during spawn and join_all. Read from
        // batch_isolation_specs_ (cleared only on release_settled_members)
        // when populated so join reports preserve the batch's region keys.
        const bool use_batch = !batch_isolation_specs_.empty();
        const std::size_t total = use_batch ? batch_isolation_specs_.size() : specs_.size();
        ScopeIsolationObservation out;
        out.agent_count = static_cast<std::uint32_t>(total);
        constexpr std::size_t kCap = 64;
        serve::parallel_orch::TaskSpec stack[kCap]{};
        const std::size_t n = total < kCap ? total : kCap;
        for (std::size_t i = 0; i < total; ++i) {
            const bool mb = use_batch ? batch_isolation_specs_[i].mutation_boundary
                                      : specs_[i].mutation_boundary;
            const std::uint64_t rk =
                use_batch ? batch_isolation_specs_[i].region_key : specs_[i].region_key;
            if (mb)
                ++out.mutate_agent_count;
            if (i < n)
                stack[i].region_key = rk;
        }
        if (total > kCap) {
            std::vector<serve::parallel_orch::TaskSpec> tasks(total);
            for (std::size_t i = 0; i < total; ++i)
                tasks[i].region_key =
                    use_batch ? batch_isolation_specs_[i].region_key : specs_[i].region_key;
            out.decision = serve::parallel_orch::decide_isolation(
                serve::parallel_orch::ParallelPolicy{}, tasks, /*pure_mode=*/false);
        } else {
            out.decision = serve::parallel_orch::decide_isolation(
                serve::parallel_orch::ParallelPolicy{},
                std::span<const serve::parallel_orch::TaskSpec>(stack, n),
                /*pure_mode=*/false);
        }
        const bool production = aura::compiler::typed_audit::production_defaults_active();
        out.region_key_missing = serve::parallel_orch::region_key_missing_serialized(
            out.decision, /*pure_mode=*/false, total, production);
        return out;
    }

    // Issue #4238: candidate-admit face of the #3803 isolation SSOT.
    // decide_isolation over specs_ region_keys, plus `extra` when the
    // caller is a fresh spawn (the candidate is not stored yet). RestartN
    // passes nullptr (#4281): the spec is already in specs_, and appending
    // it again would deny a single keyless agent. Production-only: Soft /
    // Off is one atomic load and out (observation stays zero-cost). Deny
    // needs the issue's ≥2 mutate-agent floor plus the shared #3353 env
    // escape (AURA_PARALLEL_REQUIRE_REGION_KEYS / explicit off). No second
    // isolation model, no key synthesis, no AgentRegistry.
    [[nodiscard]] bool region_key_missing_stored_deny_unlocked_(const AgentSpec* extra) const {
        const bool production = aura::compiler::typed_audit::production_defaults_active();
        if (!production)
            return false;
        constexpr std::size_t kCap = 64;
        const std::size_t n = specs_.size() + (extra != nullptr ? 1u : 0u);
        serve::parallel_orch::IsolationDecision dec;
        if (n <= kCap) {
            serve::parallel_orch::TaskSpec stack[kCap]{};
            for (std::size_t i = 0; i < specs_.size() && i < kCap; ++i)
                stack[i].region_key = specs_[i].region_key;
            if (extra != nullptr && specs_.size() < kCap)
                stack[specs_.size()].region_key = extra->region_key;
            dec = serve::parallel_orch::decide_isolation(
                serve::parallel_orch::ParallelPolicy{},
                std::span<const serve::parallel_orch::TaskSpec>(stack, n),
                /*pure_mode=*/false);
        } else {
            std::vector<serve::parallel_orch::TaskSpec> tasks(n);
            for (std::size_t i = 0; i < specs_.size(); ++i)
                tasks[i].region_key = specs_[i].region_key;
            if (extra != nullptr)
                tasks[specs_.size()].region_key = extra->region_key;
            dec = serve::parallel_orch::decide_isolation(serve::parallel_orch::ParallelPolicy{},
                                                         tasks, /*pure_mode=*/false);
        }
        if (!serve::parallel_orch::region_key_missing_serialized(dec, /*pure_mode=*/false, n,
                                                                 production))
            return false;
        std::size_t mutate_n = 0;
        for (const auto& s : specs_)
            if (s.mutation_boundary)
                ++mutate_n;
        if (extra != nullptr && extra->mutation_boundary)
            ++mutate_n;
        if (mutate_n < 2)
            return false;
        return serve::parallel_orch::parallel_require_region_keys_deny(production,
                                                                       /*mutate_batch=*/true);
    }

    // Fresh spawn: specs_ plus the candidate.
    [[nodiscard]] bool region_key_missing_admit_deny_unlocked_(const AgentSpec& spec) const {
        return region_key_missing_stored_deny_unlocked_(&spec);
    }

    // RestartN: specs_ as stored. Do not append the candidate again.
    [[nodiscard]] bool region_key_missing_admit_deny_unlocked_() const {
        return region_key_missing_stored_deny_unlocked_(nullptr);
    }

    [[nodiscard]] std::size_t live_handle_count_unlocked_() const noexcept {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return handles_.size();
        std::size_t n = 0;
        for (const auto& h : handles_) {
            if (!is_done_path_husk_(h))
                ++n;
        }
        return n;
    }

    // Production: stable-partition erase Done husks from handles_ and the
    // three RestartN parallel vectors. Soft/Off: no-op (one production load).
    // Issue #4854: walk this scope (and descendants) retiring the
    // Scheduler Fiber of every settled handle. Called at the join-all
    // settle point in both faces and from the #3776 compact sweep.
    void retire_settled_fibers_unlocked_() noexcept {
        for (auto& h : handles_)
            (void)aura::orch::retire_settled_handle_fiber(h);
        for (auto& c : children_) {
            if (!c)
                continue;
            ScopeEnterGuard cg(c.get(), "retire_settled_fibers");
            if (cg.denied_hard() || cg.soft_collision)
                continue;
            c->retire_settled_fibers_unlocked_();
        }
    }

    void compact_done_husks_unlocked_() noexcept {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        const std::size_t n = handles_.size();
        if (n == 0)
            return;
        std::size_t w = 0;
        for (std::size_t r = 0; r < n; ++r) {
            if (is_done_path_husk_(handles_[r])) {
                // Issue #4854: the husk is unreachable from every plane;
                // release its Scheduler Fiber object with the slot.
                (void)aura::orch::retire_settled_handle_fiber(handles_[r]);
                continue;
            }
            if (w != r) {
                handles_[w] = std::move(handles_[r]);
                if (r < specs_.size())
                    specs_[w] = std::move(specs_[r]);
                if (r < restart_counts_.size())
                    restart_counts_[w] = restart_counts_[r];
                if (r < consecutive_stall_counts_.size())
                    consecutive_stall_counts_[w] = consecutive_stall_counts_[r];
            }
            ++w;
        }
        if (w == n)
            return;
        handles_.resize(w);
        if (specs_.size() > w)
            specs_.resize(w);
        if (restart_counts_.size() > w)
            restart_counts_.resize(w);
        if (consecutive_stall_counts_.size() > w)
            consecutive_stall_counts_.resize(w);
    }

    // Issue #4444: marked batch child with no nested child and no handle
    // left (must_wait / deferred / live survive compact). Caller holds
    // this scope's enter and has gated on production.
    [[nodiscard]] bool ephemeral_batch_idle_unlocked_() noexcept {
        if (!ephemeral_batch_child_ || !children_.empty())
            return false;
        compact_done_husks_unlocked_();
        for (const auto& h : handles_) {
            // Spawn never committed a body. #3776 still keeps this
            // slot on a long-lived scope (#3366). It must not pin a
            // batch child. must_wait / deferred / live fiber stay.
            if (h.ok || !aura::orch::slot_is_reclaimable_clean(h))
                return false;
        }
        return true;
    }

    void retire_one_idle_ephemeral_unlocked_(AgentScope* child) {
        if (!child || !aura::compiler::typed_audit::production_defaults_active())
            return;
        bool idle = false;
        {
            ScopeEnterGuard cg(child, "retire_idle_ephemeral_child");
            if (cg.denied_hard() || cg.soft_collision)
                return;
            idle = child->ephemeral_batch_idle_unlocked_();
        }
        if (!idle)
            return;
        for (auto it = children_.begin(); it != children_.end(); ++it) {
            if (it->get() != child)
                continue;
            children_.erase(it);
            return;
        }
    }

    void retire_idle_ephemeral_children_unlocked_() {
        if (!aura::compiler::typed_audit::production_defaults_active())
            return;
        std::size_t i = 0;
        while (i < children_.size()) {
            AgentScope* c = children_[i].get();
            bool idle = false;
            if (c) {
                ScopeEnterGuard cg(c, "retire_idle_ephemeral_child");
                if (!cg.denied_hard() && !cg.soft_collision)
                    idle = c->ephemeral_batch_idle_unlocked_();
            }
            if (!idle) {
                ++i;
                continue;
            }
            children_.erase(children_.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }

    // Issue #2782: nullable; nulled by Scheduler observer before fiber teardown.
    serve::Scheduler* sched_ = nullptr;
    struct BatchIsolationSpec {
        std::uint64_t region_key = 0;
        bool mutation_boundary = false;
    };
    std::vector<AgentHandle> handles_;
    // Issue #6256: survives production Done-husk compaction until the batch settles.
    std::vector<BatchIsolationSpec> batch_isolation_specs_;
    // Issue #2229: parallel vectors for the RestartN supervision
    // policy. All three stay aligned with handles_ via push_back in
    // spawn (same order). specs_ preserves the original AgentSpec
    // for re-spawn under the same name / body / mailbox config;
    // restart_counts_ / consecutive_stall_counts_ track per-handle
    // supervision state for the circuit-like consecutive_stall_limit
    // + max_restarts cap.
    std::vector<AgentSpec> specs_;
    std::vector<std::uint32_t> restart_counts_;
    std::vector<std::uint32_t> consecutive_stall_counts_;
    // Issue #2537: explicit tree links — no process-global registry.
    // parent_ is non-owning (set only by parent's spawn_child).
    // children_ owns descendants; cleared in ~AgentScope after cancel.
    AgentScope* parent_ = nullptr;
    std::vector<std::unique_ptr<AgentScope>> children_;
    // Issue #2976: construction mode. SingleOwner = zero lock.
    ScopeConcurrency mode_ = ScopeConcurrency::SingleOwner;
    // Issue #3015: session-local BP admit key (as:<seq>). Not a registry.
    std::string bp_scope_id_{};
    // Issue #3208: last join_all resolve (unset vs explicit).
    AgentFailureAction last_on_join_fail_effective_ = AgentFailureAction::ReportOnly;
    // Issue #4851: armed by orch:scope-join-all when the effective action is
    // Cancel, so the first body failure cancels its siblings immediately.
    std::atomic<bool> join_fail_fast_armed_{false};
    std::uint32_t last_join_fail_action_taken_ = 0;
    // Issue #3250: last join_all RestartN fuel vs skip.
    std::uint32_t last_restart_attempted_ = 0;
    std::uint32_t last_restart_exhausted_ = 0;
    std::uint32_t last_restart_skipped_no_spec_ = 0;
    std::uint32_t last_restart_ok_ = 0;
    // Issue #4022: last join_all RestartN spawn-admit denials + class.
    std::uint32_t last_restart_denied_ = 0;
    AgentDenyClass last_restart_deny_class_ = AgentDenyClass::None;
    // Issue #4115: last join_all end-of-join Reclaimed-pending sweep
    // outcome (production; Soft / Off all-zero).
    SweepReclaimedPendingResult last_sweep_reclaimed_pending_{};
    // Taken only when mode_ == MutexGuarded. recursive so ~AgentScope
    // → cancel_all → join_all same-thread re-entry does not deadlock.
    mutable std::recursive_mutex api_mu_;
    // Issue #2399: single-owner detection (not a mutex).
    // owner_tid_ empty = free; depth tracks same-thread re-entry.
    // Unused on the MutexGuarded path (lock serializes instead).
    mutable std::atomic<std::thread::id> owner_tid_{};
    mutable std::atomic<std::uint32_t> enter_depth_{0};
    // Issue #4444: set only by supervise-batch / run-workflow. Appended
    // so earlier AgentScope offsets stay put.
    bool ephemeral_batch_child_ = false;
};

// Issue #2588: per-Evaluator scope map (Session-local, NOT process-static).
// Lazy-created on first scope-spawn, destroyed when the Evaluator's scope
// is empty (cancel-all / join-all) or the scope is explicitly dropped.
// The map is process-level storage keyed by Evaluator* (typed as void* to
// avoid circular include with compiler/evaluator.h) — the SCOPE itself
// is per-Evaluator; the storage is just a convenience container for
// Aura prims to find / own the lifetime. NOT a global agent registry
// (MVP linter scripts/coverage/modules/orch_mvp_scope.py still guards
// AgentRegistry / global_agent_registry symbols).
// CI red (test_orch_agent_batch / test_agent_name_table_isolation): the map is
// process-global and reachable from scheduler worker threads (agent body
// prims call find/get_or_create), while the session thread can drop or reset
// a scope. unordered_map has no internal synchronization: a concurrent insert
// during clear() corrupts the bucket state, and the next insert throws
// std::bad_array_new_length in _M_insert_unique_node. Container access is
// serialized by g_evaluator_agent_scopes_mtx (declared in agent_spawn.h; this
// header stays on the ScopeEnterGuard design). Scope destruction stays
// outside the lock because ~AgentScope joins fibers that may call back in.

inline std::unordered_map<void*, std::unique_ptr<AgentScope>>& g_evaluator_agent_scopes() noexcept {
    // Issue #4853: the map is LEAKED on purpose. A function-local static is
    // destroyed at process exit, but an agent body fiber can still be
    // running then (the body outlives the main program when the join wait
    // yields inside the soft orch window). The body then calls
    // get_or_create_agent_scope on the destroyed map: heap-use-after-free
    // in _M_insert_unique_node (ASAN). The scopes themselves are still
    // dropped at the session boundary (drop_agent_scope /
    // reset_all_agent_scopes_for_test), so only the empty container leaks.
    static aura::core::immortal<std::unordered_map<void*, std::unique_ptr<AgentScope>>> m;
    return *m;
}

// Issue #2588 / #2782: get or create the scope for the given Evaluator.
// Lazy allocation on first scope-spawn; subsequent calls return the
// existing scope. Scheduler is observed (not owned): if Scheduler is
// destroyed first, AgentScope ops fail-closed (no UAF). Prefer
// destroying AgentScope before Scheduler at session boundaries.
inline AgentScope& get_or_create_agent_scope(void* ev_key, serve::Scheduler& sched) {
    {
        std::scoped_lock lock(g_evaluator_agent_scopes_mtx);
        auto& m = g_evaluator_agent_scopes();
        auto it = m.find(ev_key);
        if (it != m.end())
            return *it->second;
    }
    // Construct outside the lock: the ctor registers with the Scheduler, and
    // holding the registry lock across that is a lock-order hazard against
    // scheduler callbacks.
    auto scope = std::make_unique<AgentScope>(sched);
    std::scoped_lock lock(g_evaluator_agent_scopes_mtx);
    auto& m = g_evaluator_agent_scopes();
    auto it = m.find(ev_key);
    if (it != m.end())
        return *it->second; // lost the create race; the new scope is released here
    auto* raw = scope.get();
    m.emplace(ev_key, std::move(scope));
    return *raw;
}

// Issue #2588: find an existing scope for the given Evaluator (key).
// Returns nullptr if no scope has been created yet.
inline AgentScope* find_agent_scope(void* ev_key) noexcept {
    std::scoped_lock lock(g_evaluator_agent_scopes_mtx);
    auto& m = g_evaluator_agent_scopes();
    auto it = m.find(ev_key);
    return it == m.end() ? nullptr : it->second.get();
}

// Issue #2588: drop the scope for the given Evaluator (key). Returns true
// if a scope was dropped. ~AgentScope is invoked (cancel + drain + reservation
// release), so per-handle no-leak (#2155 / #2009) holds.
inline bool drop_agent_scope(void* ev_key) noexcept {
    // Move the scope out under the lock, then let ~AgentScope run after it is
    // released: the destructor joins fibers that can re-enter the registry.
    std::unique_ptr<AgentScope> dropped;
    {
        std::scoped_lock lock(g_evaluator_agent_scopes_mtx);
        auto& m = g_evaluator_agent_scopes();
        auto it = m.find(ev_key);
        if (it == m.end())
            return false;
        dropped = std::move(it->second);
        m.erase(it);
    }
    return true;
}

// Issue #2588 / #2778: process-wide reset for tests / session boundary
// (cancels + drains every scope, then clears the evaluator scope map).
// Also clears g_scope_bp_map (#2633 residual: gauges were insert-only
// and never freed — long-running multi-tenant hosts hit the 256 cap
// and silently lost scope isolation). Returns the count of AgentScopes
// dropped (BP map clear is side-effect; size available via
// scope_bp_map_size_for_test).
inline std::size_t reset_all_agent_scopes_for_test() noexcept {
    // Swap the container under the lock so a body fiber inserting during the
    // reset targets the fresh map; destroy the old scopes afterwards, outside
    // the lock (~AgentScope joins fibers that re-enter the registry).
    std::unordered_map<void*, std::unique_ptr<AgentScope>> drained;
    {
        std::scoped_lock lock(g_evaluator_agent_scopes_mtx);
        drained.swap(g_evaluator_agent_scopes());
    }
    const auto n = drained.size();
    drained.clear();
    // Issue #2778: free scope-local BP gauges so reset is a true
    // session boundary (not just AgentScope tree).
    (void)reset_scope_bp_map_for_test();
    return n;
}

// Issue #3206: production + explicit Cancel / JoinDrain residual action.
// Soft / Report / Defer: observe-only (one production_defaults load on
// the residual path). Uses existing cancel_all + join_all (#2661 no
// early free). Session-local AgentScope only.
inline const char* apply_residual_reclaim_action(AgentScope& scope,
                                                 const WorkflowFailurePolicy& w) noexcept {
    using P = ResidualReclaimPreference;
    if (w.residual == P::Report || w.residual == P::Defer)
        return "observe";
    if (!aura::compiler::typed_audit::production_defaults_active())
        return "observe";
    JoinPolicy jp;
    jp.primary_ms = 0;
    jp.drain_ms = kResidualJoinDrainMs;
    if (w.residual == P::Cancel) {
        scope.cancel_all();
        (void)scope.join_all(jp);
        g_orch_module_stats.workflow_residual_cancel_total.fetch_add(1, std::memory_order_relaxed);
        return "cancel";
    }
    if (w.residual == P::JoinDrain) {
        (void)scope.join_all(jp);
        g_orch_module_stats.workflow_residual_join_drain_total.fetch_add(1,
                                                                         std::memory_order_relaxed);
        return "join-drain";
    }
    return "observe";
}

// Issue #4050: single projection of a watch pass onto ApplyWorkflowResult
// (scope counts + RestartN outcome). Keeps compose_supervised_batch /
// apply_workflow / run_workflow on one SSOT so the supervise hash cannot
// drift from ScopeWatchResult.
inline void project_scope_watch_(ApplyWorkflowResult& out, const ScopeWatchResult& wres) noexcept {
    out.scope_stalled = static_cast<int>(wres.stalled);
    out.scope_alive = static_cast<int>(wres.alive);
    out.scope_done = static_cast<int>(wres.done);
    out.restart_ok = static_cast<int>(wres.restart_ok);
    out.restart_denied = static_cast<int>(wres.restart_denied);
    out.restart_skipped_no_spec = static_cast<int>(wres.restart_skipped_no_spec);
    out.restart_deferred_body_live = static_cast<int>(wres.restart_deferred_body_live);
}

// Issue #3969: thin FailFast→Scope adapter. Isolation SSOT is
// decide_isolation. Production missing-keys uses the #3353 deny face.
// Batch FailFast/Timeout/QuotaExceeded + explicit on_join_fail !=
// ReportOnly → join_all(drain) then existing apply_on_join_fail_
// (via join_all's fail policy). RestartN still skip+Cancel on bare
// adopted handles (#3250). Soft/unset ReportOnly never enter here.
[[nodiscard]] inline ApplyWorkflowResult
compose_supervised_batch(serve::Scheduler& sched, AgentScope& scope,
                         std::span<const serve::parallel_orch::TaskSpec> tasks,
                         const WorkflowFailurePolicy& w, std::uint32_t stall_timeout_ms,
                         bool watch_scope) noexcept {
    ApplyWorkflowResult out;
    const bool production = aura::compiler::typed_audit::production_defaults_active();
    const auto pp = to_parallel_policy(w);
    const auto iso = serve::parallel_orch::decide_isolation(pp, tasks, w.pure);
    out.batch.isolation_level = iso.level;
    out.batch.region_concurrent_eligible = iso.region_concurrent_eligible;
    out.batch.distinct_nonzero_region_keys = iso.distinct_nonzero_region_keys;
    if (serve::parallel_orch::region_key_missing_serialized(iso, w.pure, tasks.size(),
                                                            production) &&
        serve::parallel_orch::parallel_require_region_keys_deny(production,
                                                                /*mutate_batch=*/true)) {
        out.batch.status = serve::parallel_orch::BatchStatus::Invalid;
        g_orch_module_stats.workflow_apply_total.fetch_add(1, std::memory_order_relaxed);
        return out;
    }
    out.batch = serve::parallel_orch::parallel_intend(sched, tasks, pp);
    const bool batch_fail = out.batch.status == serve::parallel_orch::BatchStatus::FailFast ||
                            out.batch.status == serve::parallel_orch::BatchStatus::Timeout ||
                            out.batch.status == serve::parallel_orch::BatchStatus::QuotaExceeded;
    if (batch_fail && w.agent_policy.on_join_fail != AgentFailureAction::ReportOnly) {
        JoinPolicy jp;
        jp.primary_ms = 0;
        jp.drain_ms = kResidualJoinDrainMs;
        (void)scope.join_all(jp, to_agent_policy(w));
    } else if (watch_scope) {
        out.scope_watch_called = true;
        auto wres = scope.watch_all(stall_timeout_ms, to_agent_policy(w));
        project_scope_watch_(out, wres);
    }
    const bool batch_residual = out.batch.status != serve::parallel_orch::BatchStatus::Ok;
    const bool scope_residual = out.scope_stalled > 0;
    if (batch_residual || scope_residual) {
        note_workflow_residual_reclaim_under_policy(w);
        out.residual_observed = true;
        out.residual_action = apply_residual_reclaim_action(scope, w);
        out.residual_acted = (out.residual_action[0] != 'o');
    }
    g_orch_module_stats.workflow_apply_total.fetch_add(1, std::memory_order_relaxed);
    return out;
}

// Issue #2852: apply_workflow body — defined here (after AgentScope is
// fully defined) so it can call scope.watch_all. Declaration is in
// agent_spawn.h (forward decl + simplified ApplyWorkflowResult to break
// the circular include between agent_spawn.h and agent_scope.h).
//   - Phase A: parallel_intend with to_parallel_policy(w)
//   - Phase B: scope.watch_all with to_agent_policy(w) (when watch_scope)
//   - Phase C: residual observe; production + explicit Cancel/JoinDrain
//              cancel_all / join_all (Issue #3206). Soft/Report observe-only.
//   - additive: workflow_apply_total bumps once per call
// Issue #3969: production + explicit on_join_fail != ReportOnly routes
// through compose_supervised_batch. Soft / unset ReportOnly stay here.
// No #2661 early-free. No AgentRegistry / process-global map.
[[nodiscard]] inline ApplyWorkflowResult
apply_workflow(serve::Scheduler& sched, AgentScope& scope,
               std::span<const serve::parallel_orch::TaskSpec> tasks,
               const WorkflowFailurePolicy& w, std::uint32_t stall_timeout_ms,
               bool watch_scope) noexcept {
    if (aura::compiler::typed_audit::production_defaults_active() &&
        w.agent_policy.on_join_fail != AgentFailureAction::ReportOnly)
        return compose_supervised_batch(sched, scope, tasks, w, stall_timeout_ms, watch_scope);
    ApplyWorkflowResult out;
    // Phase A — batch under composed batch policy.
    out.batch = serve::parallel_orch::parallel_intend(sched, tasks, to_parallel_policy(w));
    // Phase B — scope watch under composed agent policy (optional).
    if (watch_scope) {
        out.scope_watch_called = true;
        auto wres = scope.watch_all(stall_timeout_ms, to_agent_policy(w));
        project_scope_watch_(out, wres);
    }
    // Phase C — residual observe; production + explicit Cancel/JoinDrain
    // act via cancel_all / short join_all (#3206). Soft/Report observe-only.
    const bool batch_residual = out.batch.status != serve::parallel_orch::BatchStatus::Ok;
    const bool scope_residual = out.scope_stalled > 0;
    if (batch_residual || scope_residual) {
        note_workflow_residual_reclaim_under_policy(w);
        out.residual_observed = true;
        out.residual_action = apply_residual_reclaim_action(scope, w);
        out.residual_acted = (out.residual_action[0] != 'o'); // not "observe"
    }
    // Additive apply counter (AC3) — once per call regardless of outcome.
    g_orch_module_stats.workflow_apply_total.fetch_add(1, std::memory_order_relaxed);
    return out;
}

// Issue #2974: multi-stage workflow — ordered stages over parallel_intend
// + optional scope.watch_all + residual observe-only (#2661 unchanged).
//   Stage[i]: parallel_intend(tasks_i, batch_i)
//          → optional watch_all(watch_i)
//          → on non-Ok + stop_on_batch_fail: skip remaining stages
// Additive: workflow_run_total once per call; workflow_stage_fail_total
// per failed stage. No AgentRegistry / saga / WAL.
[[nodiscard]] inline WorkflowRunResult run_workflow(serve::Scheduler& sched, AgentScope& scope,
                                                    std::span<const WorkflowStage> stages,
                                                    ResidualReclaimPreference residual) noexcept {
    WorkflowRunResult out;
    g_orch_module_stats.workflow_run_total.fetch_add(1, std::memory_order_relaxed);
    WorkflowFailurePolicy observe{};
    observe.residual = residual;
    for (std::size_t i = 0; i < stages.size(); ++i) {
        const auto& st = stages[i];
        ApplyWorkflowResult stage;
        // Phase A — batch under the stage ParallelPolicy (preserves
        // max_concurrency / timeout_ms / FailurePolicy fields).
        stage.batch = serve::parallel_orch::parallel_intend(sched, st.tasks, st.batch);
        // Phase B — optional scope watch under the stage AgentFailurePolicy.
        if (st.watch_scope) {
            stage.scope_watch_called = true;
            auto wres = scope.watch_all(st.stall_timeout_ms, st.watch);
            project_scope_watch_(stage, wres);
        }
        // Phase C — residual observe; production + explicit Cancel/JoinDrain
        // act (#3206). Soft/Report still observe-only (#2661).
        const bool batch_fail = workflow_stage_failed(stage.batch.status);
        const bool scope_residual = stage.scope_stalled > 0;
        if (batch_fail || scope_residual) {
            note_workflow_residual_reclaim_under_policy(observe);
            stage.residual_observed = true;
            out.residual_observed = true;
            stage.residual_action = apply_residual_reclaim_action(scope, observe);
            stage.residual_acted = (stage.residual_action[0] != 'o');
            if (stage.residual_acted) {
                out.residual_acted = true;
                out.residual_action = stage.residual_action;
            }
        }
        if (batch_fail) {
            ++out.stages_failed;
            g_orch_module_stats.workflow_stage_fail_total.fetch_add(1, std::memory_order_relaxed);
        } else {
            ++out.stages_ok;
        }
        out.stages.push_back(std::move(stage));
        if (batch_fail && st.stop_on_batch_fail) {
            out.stopped_at = static_cast<std::uint32_t>(i + 1);
            break;
        }
    }
    return out;
}

// Issue #3125: cross-scope directory merge. Walks an explicit span of
// AgentScope* sources (caller-owned list — no global registry walk),
// applies a single CrossScopeFilter, and returns one CrossScopeSnapshot.
// Per source: 1) source_path = s->bp_scope_id() (session-local, stable),
// 2) if filter.source_scope_paths non-empty, drop sources not in list,
// 3) take directory_snapshot({}) (no per-scope filter — merge applies
// after), 4) for each entry apply alive_only / name_prefix /
// dedup_by_name, 5) stamp source_path + source_seq on survivors.
// Bumps OrchModuleStats.cross_scope_directory_total / entries_total /
// sources_total for dashboard adoption tracking. Not transactional —
// best-effort at call time (matches AgentDirectorySnapshot #2751).
// Threading: same single-owner model as #2751 directory_snapshot.
// Each per-source directory_snapshot() takes its own ScopeEnterGuard
// (#2777), so concurrent caller + ~AgentScope on the SAME source is
// detected. Cross-source: caller must serialize access to all sources
// (matches AgentScope's single-owner model per scope).
[[nodiscard]] inline CrossScopeSnapshot cross_scope_directory(std::span<AgentScope* const> sources,
                                                              CrossScopeFilter filter = {}) {
    CrossScopeSnapshot out;
    out.sources_count = sources.size();

    auto source_allowed = [&](const std::string& source_path) {
        if (filter.source_scope_paths.empty())
            return true;
        return std::find(filter.source_scope_paths.begin(), filter.source_scope_paths.end(),
                         source_path) != filter.source_scope_paths.end();
    };

    // Issue #4096: name → index in out.entries. Alive (rank 1) replaces
    // a kept non-alive row. Equal rank keeps the earlier source.
    std::unordered_map<std::string, std::size_t> kept_by_name;
    auto name_rank = [](std::string_view status) noexcept -> int {
        return status == "alive" ? 1 : 0;
    };

    for (std::size_t i = 0; i < sources.size(); ++i) {
        AgentScope* s = sources[i];
        if (s == nullptr)
            continue; // null scope — silently skip (best-effort)
        const std::string source_path(s->bp_scope_id());
        if (!source_allowed(source_path))
            continue; // whole source filtered out by allow-list

        auto snap = s->directory_snapshot({}); // no per-scope filter
        out.scopes_visited += snap.scopes_visited;

        for (const auto& e : snap.entries) {
            if (filter.alive_only && e.status != "alive") {
                ++out.entries_dropped;
                continue;
            }
            if (!filter.name_prefix.empty() &&
                e.name.compare(0, filter.name_prefix.size(), filter.name_prefix) != 0) {
                ++out.entries_dropped;
                continue;
            }
            CrossScopeEntry ce;
            ce.name = e.name;
            ce.id = e.id;
            ce.status = e.status;
            ce.scope_path = e.scope_path;
            ce.source_path = source_path;
            ce.source_seq = i;
            ce.lifecycle = e.lifecycle;
            ce.ok = e.ok;
            ce.reclaimed_deferred = e.reclaimed_deferred;
            ce.must_wait_reclaimed = e.must_wait_reclaimed;
            if (filter.dedup_by_name) {
                auto found = kept_by_name.find(ce.name);
                if (found != kept_by_name.end()) {
                    auto& kept = out.entries[found->second];
                    // Issue #4096: a later alive row replaces a reclaimed /
                    // spawn-failed / unknown row. The worse row is the drop.
                    if (name_rank(ce.status) > name_rank(kept.status))
                        kept = std::move(ce);
                    ++out.entries_dropped;
                    continue;
                }
                kept_by_name.emplace(ce.name, out.entries.size());
            }
            out.entries.push_back(std::move(ce));
        }
    }

    // OrchModuleStats mirrors for query:orch-module-stats facade (#3125).
    auto& os = g_orch_module_stats;
    os.cross_scope_directory_total.fetch_add(1, std::memory_order_relaxed);
    os.cross_scope_directory_entries_total.fetch_add(out.entries.size(), std::memory_order_relaxed);
    os.cross_scope_directory_sources_total.fetch_add(sources.size(), std::memory_order_relaxed);

    return out;
}

} // namespace aura::orch

#endif // AURA_ORCH_AGENT_SCOPE_H