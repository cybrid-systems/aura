#include "core/scale_constants.hh"
// parallel_orch.h — Issue #1586 / #1202: parallel agent orchestration.
// Header form (like multi_fiber_mailbox.h) so serve + tests can include
// without module churn. Spawns fibers under a concurrency cap, joins via
// Fiber::join (#1584), optional MultiFiberMailbox result routing (#1585).
// #1595: join Ok bumps linear enforcement counters; host refresh via
// complete_post_join_linear_enforcement.
// #2007: composable FailurePolicy (FailFast / CollectAll / RetryN / CircuitBreaker).

#ifndef AURA_SERVE_PARALLEL_ORCH_H
#define AURA_SERVE_PARALLEL_ORCH_H

#include "core/runtime_config.hh"
#include "fiber.h"
#include "multi_fiber_mailbox.h"
#include "scheduler.h"
#include "core/resource_quota.hh" // #1600 orchestration fiber quota

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace aura::serve::parallel_orch {

inline constexpr int kParallelOrchPhase = 3; // #1881 observability
inline constexpr int kParallelOrchIssue = 1881;

// Issue #5528: bounded park for the concurrency gate and retry backoff.
// Both waits have no eventfd waker, so the park deadline IS the poll
// interval. One scheduler deadline entry replaces a full yield+resume pair
// per iteration; the fiber sleeps instead of round-robining the ready FIFO.
inline void gate_park_ms(std::uint32_t ms) noexcept {
    if (ms == 0)
        ms = 1;
    auto* self = g_current_fiber;
    if (self == nullptr) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        return;
    }
    if (!self->deadline_park_supported()) {
        // No owner scheduler: no deadline consumer. Hand the worker back.
        Fiber::yield(YieldReason::Explicit);
        return;
    }
    // Arms must not be wasted where Fiber::yield rejects BlockingIO: the
    // soft orch agent-body window (#4721) and any real Guard frame. Those
    // keeps the legacy Explicit hand-off (it always resumes).
    const auto snap = self->mutation_safety_snapshot();
    if (self->orch_agent_boundary_active() || snap.held || snap.depth > 0) {
        Fiber::yield(YieldReason::Explicit);
        return;
    }
    // A task fiber can hold a thread-affine eval/exec mutex when a nested
    // batch parks it; keep it on the same worker across the park.
    int prev_affinity = -1;
    const bool pinned = self->pin_to_running_worker(prev_affinity);
    // State Waiting before arming the deadline (see Scheduler::wait_fd).
    self->set_state(FiberState::Waiting);
    self->set_park_deadline_ms(static_cast<int>(std::clamp<std::uint32_t>(ms, 1, 60000)));
    Fiber::yield(YieldReason::BlockingIO);
    self->clear_park_deadline();
    self->set_state(FiberState::Running);
    if (pinned)
        self->set_affinity(prev_affinity);
}

// ── Failure policy (#2007) ─────────────────────────────
// Composable strategies for body errors under parallel_intend / parallel_run.
// `ParallelPolicy::fail_fast == true` remains a convenience alias for FailFast
// and overrides `failure_policy` when set.
enum class FailurePolicy : std::uint8_t {
    FailFast = 0,      // stop admitting after first body error
    CollectAll = 1,    // default: run all admitted work, keep partial results
    RetryN = 2,        // bounded per-task body retries (+ optional backoff)
    CircuitBreaker = 3 // abort admit after N consecutive body errors
};

// ── Policy ─────────────────────────────────────────────
struct ParallelPolicy {
    std::uint32_t max_concurrency = 8; // 1..1024
    std::uint32_t timeout_ms = 0;      // 0 = no overall deadline
    bool fail_fast = false;            // convenience alias → FailurePolicy::FailFast
    bool collect_errors = true;        // keep err results (vs only ok)
    // #2007: when fail_fast is false, this selects the body-error strategy.
    FailurePolicy failure_policy = FailurePolicy::CollectAll;
    std::uint32_t max_retries = 0;            // RetryN: extra attempts after first try
    std::uint32_t consecutive_fail_limit = 3; // CircuitBreaker open threshold
    std::uint32_t retry_backoff_ms = 0;       // RetryN: yield-spin between attempts
    // Issue #2153: secondary drain after cancel on overall Timeout (ms).
    // Default 2000 preserves #2082; 0 = cancel only (no secondary wait).
    std::uint64_t drain_ms = ::aura::scale::kTwoThousand;
};

// Resolve effective policy: fail_fast flag wins for binary compatibility.
[[nodiscard]] inline FailurePolicy resolved_failure_policy(const ParallelPolicy& p) noexcept {
    if (p.fail_fast)
        return FailurePolicy::FailFast;
    return p.failure_policy;
}

// ── Task I/O ───────────────────────────────────────────
struct TaskResult {
    bool ok = true;
    std::string value; // opaque payload / agent result
    std::string error; // non-empty when !ok
    std::uint64_t task_index = 0;
    std::uint64_t fiber_id = 0;
    std::uint64_t elapsed_us = 0;
};

struct TaskSpec {
    std::function<TaskResult()> body; // required
    std::string name;                 // optional label
    // Issue #2746: optional mutation region key for disjoint multi-agent
    // concurrent mutate under #2724 try_acquire_for_region. 0 = none
    // (GlobalExclusive default). Non-zero keys with region concurrency
    // enabled allow parallel tasks targeting disjoint keys to admit
    // RegionExclusive Guards without full workspace exclusive.
    std::uint64_t region_key = 0;
    // Issue #2760: optional ImpactScope / dirty-bit cone mask for #2754/
    // #2757 mask-AND concurrent admit when keys collide or are zero.
    // 0 = unknown (conservative equality-only under equal keys). Agents
    // pack offline via impact_block_to_region_mask_bit / compute_impact_scope.
    std::uint64_t cone_mask = 0;
};

// ── Isolation level (Issue #2923 / #2400 / #2886) ───────────────
// Authoritative pure decision for multi-agent batch admit. Shared by C++
// hosts and Aura (orch:parallel-intend). Do not re-derive the ternary in
// the Aura surface — call decide_isolation only.
//
//   Serialized        — default :pure #f, zero/overlap/single region keys
//   BestEffortPure    — pure_mode=true (never transactional isolation)
//   RegionConcurrent  — pure_mode=false + ≥2 distinct non-zero region_keys
//   None              — C++ TaskSpec-only path that never touches Evaluator
//                       (not emitted by the Aura primitive)
enum class IsolationLevel : std::uint8_t {
    Serialized = 0,
    BestEffortPure = 1,
    RegionConcurrent = 2,
    None = 3,
};

struct IsolationDecision {
    IsolationLevel level = IsolationLevel::Serialized;
    bool region_concurrent_eligible = false;
    std::uint32_t distinct_nonzero_region_keys = 0;
};

// Accurate distinct non-zero region_key count (O(n²), no allocation).
// Zero keys and empty spans → 0. Overlapping keys count once.
[[nodiscard]] inline std::uint32_t
count_distinct_nonzero_region_keys(std::span<const TaskSpec> tasks) noexcept {
    std::uint32_t distinct = 0;
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        const auto k = tasks[i].region_key;
        if (k == 0)
            continue;
        bool first = true;
        for (std::size_t j = 0; j < i; ++j) {
            if (tasks[j].region_key == k) {
                first = false;
                break;
            }
        }
        if (first)
            ++distinct;
    }
    return distinct;
}

// Pure SSOT: isolation level for a batch before admit.
// `policy` reserved for future host knobs; decision today is pure_mode +
// region-key distinctness only (matches historical Aura ternary).
[[nodiscard]] inline IsolationDecision decide_isolation(const ParallelPolicy& /*policy*/,
                                                        std::span<const TaskSpec> tasks,
                                                        bool pure_mode) noexcept {
    IsolationDecision d;
    d.distinct_nonzero_region_keys = count_distinct_nonzero_region_keys(tasks);
    d.region_concurrent_eligible = d.distinct_nonzero_region_keys >= 2;
    if (pure_mode) {
        // AC2: pure never claims transactional / region isolation.
        d.level = IsolationLevel::BestEffortPure;
    } else if (d.region_concurrent_eligible) {
        // AC1: two+ disjoint non-zero keys → region-concurrent.
        d.level = IsolationLevel::RegionConcurrent;
    } else {
        // AC3: zero / overlap / single key → serialized (no false concurrent).
        d.level = IsolationLevel::Serialized;
    }
    return d;
}

// Aura hash / query string for IsolationLevel (stable schema-2400 / #2886 names).
[[nodiscard]] inline const char* isolation_level_cstr(IsolationLevel level) noexcept {
    switch (level) {
        case IsolationLevel::Serialized:
            return "serialized";
        case IsolationLevel::BestEffortPure:
            return "best-effort-pure";
        case IsolationLevel::RegionConcurrent:
            return "region-concurrent";
        case IsolationLevel::None:
            return "none";
    }
    return "serialized";
}

// Issue #3243: production + !pure + ≥2 tasks + distinct_nonzero < 2.
// Pure predicate — no side effects. Soft callers pass production=false.
// Issue #3803: same predicate reused by AgentScope::observe_isolation for
// join/workflow hash region-key-missing (N scope agents ≠ concurrent mutate).
[[nodiscard]] inline bool region_key_missing_serialized(const IsolationDecision& d, bool pure_mode,
                                                        std::size_t n_tasks,
                                                        bool production) noexcept {
    return production && !pure_mode && n_tasks >= 2 && d.distinct_nonzero_region_keys < 2;
}

// Issue #3243: optional host deny (default off). Read each call — only
// on the production missing-keys path (Soft never getenv).
[[nodiscard]] inline bool parallel_require_region_keys_env() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARALLEL_REQUIRE_REGION_KEYS);
    if (e == nullptr || e[0] == '\0')
        return false;
    if (e[0] == '0' && e[1] == '\0')
        return false;
    if (e[0] == '1' && e[1] == '\0')
        return true;
    if (e[0] == 't' || e[0] == 'T' || e[0] == 'y' || e[0] == 'Y')
        return true;
    if ((e[0] == 'o' || e[0] == 'O') && (e[1] == 'n' || e[1] == 'N'))
        return true;
    return false;
}

// Issue #3353: explicit soak/debug escape. Unset is not Off — production
// mutate missing-keys deny when the env is absent.
[[nodiscard]] inline bool parallel_require_region_keys_explicit_off() noexcept {
    const char* e = ::aura::config::raw(::aura::config::Key::AURA_PARALLEL_REQUIRE_REGION_KEYS);
    return e != nullptr && e[0] == '0' && e[1] == '\0';
}

// Issue #3353: production_defaults + !pure missing-keys → structured
// deny (eval_mu is mutate-capable; same face as env=1). Soft / :pure
// stay Serialized (#3243). env=0 remains the soak/debug escape.
[[nodiscard]] inline bool parallel_require_region_keys_deny(bool production,
                                                            bool mutate_batch) noexcept {
    if (parallel_require_region_keys_explicit_off())
        return false;
    if (parallel_require_region_keys_env())
        return true;
    return production && mutate_batch;
}

enum class BatchStatus : std::uint8_t {
    Ok = 0,            // all tasks succeeded
    Partial = 1,       // some errors, completed without fail-fast abort
    Timeout = 2,       // overall join deadline hit
    FailFast = 3,      // aborted remaining after first error
    Invalid = 4,       // bad policy / empty / null scheduler
    QuotaExceeded = 5, // Issue #1600: ResourceQuota fibers dimension exhausted
};

struct BatchResult {
    BatchStatus status = BatchStatus::Invalid;
    std::vector<TaskResult> results;
    std::uint64_t wait_us = 0;
    std::uint32_t ok_count = 0;
    std::uint32_t err_count = 0;
    std::uint32_t aborted_count = 0;
    JoinStatus join_status = JoinStatus::Ok;
    // Issue #2007: policy outcome surfaces.
    std::uint32_t retries_performed = 0;
    bool circuit_opened = false;
    // Issue #3528: per-batch isolation observation (struct END, #2906).
    // Populated from decide_isolation so C++ hosts do not scrape
    // process-global region_concurrent_batches_total. No new query key.
    IsolationLevel isolation_level = IsolationLevel::Serialized;
    bool region_concurrent_eligible = false;
    std::uint32_t distinct_nonzero_region_keys = 0;
};

// ── Process-wide stats ─────────────────────────────────
struct ParallelOrchStats {
    std::atomic<std::uint64_t> intend_batches{0};
    std::atomic<std::uint64_t> tasks_spawned{0};
    std::atomic<std::uint64_t> tasks_joined{0};
    std::atomic<std::uint64_t> tasks_ok{0};
    std::atomic<std::uint64_t> tasks_err{0};
    std::atomic<std::uint64_t> fail_fast_aborts{0};
    std::atomic<std::uint64_t> timeouts{0};
    std::atomic<std::uint64_t> invalid_batches{0};
    std::atomic<std::uint64_t> mailbox_posts{0};
    std::atomic<std::uint64_t> sequential_baseline_us{0};
    std::atomic<std::uint64_t> parallel_elapsed_us{0};
    // Issue #1600: ResourceQuota orchestration rejects.
    std::atomic<std::uint64_t> quota_rejects{0};
    std::atomic<std::uint64_t> spawn_rejected_quota{0};
    // Issue #1881: batch outcome + join latency for health dashboards.
    std::atomic<std::uint64_t> batch_ok_total{0};
    std::atomic<std::uint64_t> batch_partial_total{0};
    std::atomic<std::uint64_t> batch_fail_fast_total{0};
    std::atomic<std::uint64_t> join_wait_us_total{0};
    // Issue #2007: FailurePolicy counters.
    std::atomic<std::uint64_t> retries_performed{0};
    std::atomic<std::uint64_t> circuit_opened_total{0};
    // Issue #2153: secondary drain after Timeout cancel.
    std::atomic<std::uint64_t> join_drain_residual_total{0};
    // Issue #2227: hard-reclaim counter — mirrors
    // OrchModuleStats.join_drain_residual_reclaim_total for the
    // parallel_orch Timeout residual path (per AC4: parallel
    // timeout shares the same reclaim protocol).
    std::atomic<std::uint64_t> join_drain_residual_reclaim_total{0};
    std::atomic<std::uint64_t> join_drain_us_total{0};
    // Issue #2746: batches that supplied ≥2 distinct non-zero region_keys
    // (region-concurrent eligible under #2724).
    std::atomic<std::uint64_t> region_concurrent_batches_total{0};
    std::atomic<std::uint64_t> region_keys_supplied_total{0};
    // Issue #3243: production multi-task !pure batch admitted Serialized
    // because distinct non-zero region_keys < 2 (all-zero / overlap / single).
    // Soft / single-task / pure: never bumps (AC1). Struct end.
    std::atomic<std::uint64_t> region_key_missing_serialized_total{0};
};

inline constexpr int kParallelRegionKeyMissingIssue = 3243;
inline constexpr int kParallelMutateRegionKeysProductionDenyIssue = 3353;
inline constexpr const char* kSerializedReasonMissingOrOverlapKeys = "missing-or-overlap-keys";

inline ParallelOrchStats g_parallel_orch_stats{};

[[nodiscard]] inline bool validate_policy(const ParallelPolicy& p) noexcept {
    if (p.max_concurrency == 0 || p.max_concurrency > ::aura::scale::kOneK)
        return false;
    // CircuitBreaker requires a positive consecutive-fail threshold.
    if (resolved_failure_policy(p) == FailurePolicy::CircuitBreaker &&
        p.consecutive_fail_limit == 0)
        return false;
    // RetryN: max_retries is free-form (0 means no extra attempts = single try).
    return true;
}

// Issue #1600: preflight fiber capacity for parallel_intend (check only).
// Returns nullopt when OK; QuotaError with ResourceQuotaExceeded semantics when not.
[[nodiscard]] inline std::optional<aura::core::resource_quota::QuotaError>
check_orchestration_fiber_quota(std::uint64_t estimated_fibers) noexcept {
    auto tenant = aura::core::resource_quota::current_quota_tenant();
    return aura::core::resource_quota::process_resource_quota().check_orchestration_fibers(
        estimated_fibers, tenant);
}

inline void snapshot_global(std::uint64_t& batches, std::uint64_t& spawned, std::uint64_t& joined,
                            std::uint64_t& ok, std::uint64_t& err, std::uint64_t& fail_fast,
                            std::uint64_t& timeouts, std::uint64_t& mailbox_posts) noexcept {
    batches = g_parallel_orch_stats.intend_batches.load(std::memory_order_relaxed);
    spawned = g_parallel_orch_stats.tasks_spawned.load(std::memory_order_relaxed);
    joined = g_parallel_orch_stats.tasks_joined.load(std::memory_order_relaxed);
    ok = g_parallel_orch_stats.tasks_ok.load(std::memory_order_relaxed);
    err = g_parallel_orch_stats.tasks_err.load(std::memory_order_relaxed);
    fail_fast = g_parallel_orch_stats.fail_fast_aborts.load(std::memory_order_relaxed);
    timeouts = g_parallel_orch_stats.timeouts.load(std::memory_order_relaxed);
    mailbox_posts = g_parallel_orch_stats.mailbox_posts.load(std::memory_order_relaxed);
}

// Issue #1881: extended snapshot for health dashboards.
// Issue #2007: optional out-params retries / circuit (pass nullptr to skip).
inline void snapshot_global_ext(std::uint64_t& batches, std::uint64_t& spawned,
                                std::uint64_t& joined, std::uint64_t& ok, std::uint64_t& err,
                                std::uint64_t& fail_fast, std::uint64_t& timeouts,
                                std::uint64_t& mailbox_posts, std::uint64_t& quota_rejects,
                                std::uint64_t& invalid, std::uint64_t& batch_ok,
                                std::uint64_t& batch_partial, std::uint64_t& join_wait_us,
                                std::uint64_t& elapsed_us, std::uint64_t* retries = nullptr,
                                std::uint64_t* circuit_opened = nullptr) noexcept {
    snapshot_global(batches, spawned, joined, ok, err, fail_fast, timeouts, mailbox_posts);
    quota_rejects = g_parallel_orch_stats.quota_rejects.load(std::memory_order_relaxed);
    invalid = g_parallel_orch_stats.invalid_batches.load(std::memory_order_relaxed);
    batch_ok = g_parallel_orch_stats.batch_ok_total.load(std::memory_order_relaxed);
    batch_partial = g_parallel_orch_stats.batch_partial_total.load(std::memory_order_relaxed);
    join_wait_us = g_parallel_orch_stats.join_wait_us_total.load(std::memory_order_relaxed);
    elapsed_us = g_parallel_orch_stats.parallel_elapsed_us.load(std::memory_order_relaxed);
    if (retries)
        *retries = g_parallel_orch_stats.retries_performed.load(std::memory_order_relaxed);
    if (circuit_opened)
        *circuit_opened =
            g_parallel_orch_stats.circuit_opened_total.load(std::memory_order_relaxed);
}

// ── Core: parallel_run ─────────────────────────────────
// Spawns one fiber per task under max_concurrency (internal permit gate).
// Joins all via Fiber::join(span). Optionally posts each result to `mb`
// for multi-agent consumers (MultiFiberMailbox integration).
//
// Task bodies must not throw across the fiber boundary in production; any
// exception is caught and turned into TaskResult{ok=false,error=...}.
[[nodiscard]] inline BatchResult parallel_run(Scheduler& sched, std::span<const TaskSpec> tasks,
                                              ParallelPolicy policy = {},
                                              mf_mailbox::MultiFiberMailbox* mb = nullptr) {
    BatchResult out;
    // Issue #3528: stamp isolation from SSOT before any early return so
    // Invalid / empty / quota hosts still see the decision. C++ path is
    // not :pure (Aura stamps BestEffortPure on its own hash).
    {
        const auto iso = decide_isolation(policy, tasks, /*pure_mode=*/false);
        out.isolation_level = iso.level;
        out.region_concurrent_eligible = iso.region_concurrent_eligible;
        out.distinct_nonzero_region_keys = iso.distinct_nonzero_region_keys;
    }
    if (!validate_policy(policy)) {
        g_parallel_orch_stats.invalid_batches.fetch_add(1, std::memory_order_relaxed);
        out.status = BatchStatus::Invalid;
        return out;
    }
    if (tasks.empty()) {
        out.status = BatchStatus::Ok;
        return out;
    }

    const auto t0 = std::chrono::steady_clock::now();
    g_parallel_orch_stats.intend_batches.fetch_add(1, std::memory_order_relaxed);

    // Issue #2746: count region-key supply + region-concurrent-eligible batches
    // (≥2 distinct non-zero keys). Actual admit still goes through #2724
    // try_acquire_for_region when task bodies mutate under TLS region context.
    {
        std::uint64_t supplied = 0;
        std::uint64_t distinct = 0;
        std::uint64_t seen[8] = {};
        std::size_t n_seen = 0;
        for (const auto& t : tasks) {
            if (t.region_key == 0)
                continue;
            ++supplied;
            bool already = false;
            for (std::size_t i = 0; i < n_seen; ++i) {
                if (seen[i] == t.region_key) {
                    already = true;
                    break;
                }
            }
            if (!already && n_seen < 8)
                seen[n_seen++] = t.region_key;
            if (!already)
                ++distinct;
        }
        if (supplied > 0)
            g_parallel_orch_stats.region_keys_supplied_total.fetch_add(supplied,
                                                                       std::memory_order_relaxed);
        if (distinct >= 2)
            g_parallel_orch_stats.region_concurrent_batches_total.fetch_add(
                1, std::memory_order_relaxed);
    }

    // Issue #1600: preflight when process fiber quota cannot admit any more work.
    // Full-batch precheck: if remaining < 1, refuse whole batch with typed quota error.
    // Partial capacity still admits until Scheduler::spawn returns nullptr.
    if (auto pre = check_orchestration_fiber_quota(/*estimated=*/1)) {
        g_parallel_orch_stats.quota_rejects.fetch_add(1, std::memory_order_relaxed);
        g_parallel_orch_stats.invalid_batches.fetch_add(1, std::memory_order_relaxed);
        out.status = BatchStatus::QuotaExceeded;
        out.results.resize(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            out.results[i].task_index = i;
            out.results[i].ok = false;
            out.results[i].error = "ResourceQuotaExceeded: " + pre->message;
        }
        out.err_count = static_cast<std::uint32_t>(tasks.size());
        return out;
    }

    // Issue #1880: preflight estimated arena memory for all tasks (typed, no panic).
    {
        auto& pq = aura::core::resource_quota::process_resource_quota();
        constexpr std::uint64_t kTaskArena = 4096;
        const auto mem_need = static_cast<std::uint64_t>(tasks.size()) * kTaskArena +
                              (mb ? static_cast<std::uint64_t>(tasks.size()) * 64u : 0u);
        if (auto merr = pq.check(aura::core::resource_quota::Dimension::Memory, mem_need)) {
            pq.orch_resource_quota_rejects_total.fetch_add(1, std::memory_order_relaxed);
            pq.orchestration_quota_exceeded_total.fetch_add(1, std::memory_order_relaxed);
            g_parallel_orch_stats.quota_rejects.fetch_add(1, std::memory_order_relaxed);
            g_parallel_orch_stats.invalid_batches.fetch_add(1, std::memory_order_relaxed);
            out.status = BatchStatus::QuotaExceeded;
            out.results.resize(tasks.size());
            for (std::size_t i = 0; i < tasks.size(); ++i) {
                out.results[i].task_index = i;
                out.results[i].ok = false;
                out.results[i].error =
                    "ResourceQuotaExceeded: " +
                    aura::core::resource_quota::ResourceQuotaManager::format_reason(*merr);
            }
            out.err_count = static_cast<std::uint32_t>(tasks.size());
            return out;
        }
    }

    g_parallel_orch_stats.tasks_spawned.fetch_add(tasks.size(), std::memory_order_relaxed);

    // Shared so timed-out join does not leave fibers writing into stack out.
    struct Shared {
        std::mutex results_mu;
        std::vector<TaskResult> results;
        std::atomic<std::uint32_t> active{0};
        std::atomic<bool> abort_admit{false};
        std::atomic<std::uint32_t> ok_n{0};
        std::atomic<std::uint32_t> err_n{0};
        std::atomic<std::uint32_t> aborted_n{0};
        // #2007 FailurePolicy shared state
        std::atomic<std::uint32_t> consecutive_fails{0};
        std::atomic<std::uint32_t> retries_n{0};
        std::atomic<bool> circuit_opened{false};
    };
    auto sh = std::make_shared<Shared>();
    sh->results.resize(tasks.size());
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        sh->results[i].task_index = i;
        sh->results[i].ok = false;
        sh->results[i].error = "not-started";
    }

    std::vector<Fiber*> fibers;
    fibers.reserve(tasks.size());
    const auto max_c = policy.max_concurrency;
    const FailurePolicy fp = resolved_failure_policy(policy);
    const bool use_fail_fast = (fp == FailurePolicy::FailFast);
    const bool use_retry = (fp == FailurePolicy::RetryN);
    const bool use_circuit = (fp == FailurePolicy::CircuitBreaker);
    const std::uint32_t max_retries = policy.max_retries;
    const std::uint32_t consecutive_fail_limit = policy.consecutive_fail_limit;
    const std::uint32_t retry_backoff_ms = policy.retry_backoff_ms;
    bool hit_quota = false;

    for (std::size_t i = 0; i < tasks.size(); ++i) {
        auto body = tasks[i].body;
        const std::string name = tasks[i].name;
        Fiber::Func task([sh, i, body = std::move(body), name, max_c, use_fail_fast, use_retry,
                          use_circuit, max_retries, consecutive_fail_limit, retry_backoff_ms,
                          mb]() mutable {
            // Fiber identity is invariant across migration; a cached TLS address is not.
            Fiber* const migration_fiber = g_current_fiber;
            // Concurrency gate: yield until a permit is free (steal-friendly).
            for (;;) {
                if (sh->abort_admit.load(std::memory_order_acquire) ||
                    (migration_fiber && migration_fiber->is_cancel_requested())) {
                    TaskResult aborted;
                    aborted.ok = false;
                    aborted.error = sh->circuit_opened.load(std::memory_order_relaxed)
                                        ? "aborted:circuit-open"
                                        : "aborted:fail-fast";
                    aborted.task_index = i;
                    if (migration_fiber)
                        aborted.fiber_id = migration_fiber->id();
                    {
                        std::scoped_lock lock(sh->results_mu);
                        if (i < sh->results.size())
                            sh->results[i] = std::move(aborted);
                    }
                    sh->aborted_n.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                auto cur = sh->active.load(std::memory_order_relaxed);
                if (cur < max_c) {
                    if (sh->active.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed))
                        break;
                } else {
                    // Issue #5528: park instead of an unthrottled Explicit
                    // yield loop. 1 ms keeps permit handoff snappy while a
                    // 4x-oversubscribed gate no longer pins a worker.
                    gate_park_ms(1);
                }
            }

            std::uint64_t fiber_id = 0;
            if (migration_fiber)
                fiber_id = migration_fiber->id();

            const auto t_task = std::chrono::steady_clock::now();
            TaskResult r;
            // #2007 RetryN: re-invoke body up to max_retries extra times on failure.
            const std::uint32_t max_attempts = use_retry ? (max_retries + 1u) : 1u;
            for (std::uint32_t attempt = 0; attempt < max_attempts; ++attempt) {
                if (attempt > 0) {
                    sh->retries_n.fetch_add(1, std::memory_order_relaxed);
                    g_parallel_orch_stats.retries_performed.fetch_add(1, std::memory_order_relaxed);
                    // Optional backoff: cooperative yield until deadline.
                    if (retry_backoff_ms > 0) {
                        const auto deadline = std::chrono::steady_clock::now() +
                                              std::chrono::milliseconds(retry_backoff_ms);
                        while (std::chrono::steady_clock::now() < deadline) {
                            if (migration_fiber && migration_fiber->is_cancel_requested())
                                break;
                            // Issue #5528: park for the remaining backoff.
                            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                  deadline - std::chrono::steady_clock::now())
                                                  .count();
                            gate_park_ms(static_cast<std::uint32_t>(std::max<long long>(left, 1)));
                        }
                    } else {
                        Fiber::yield(YieldReason::Explicit);
                    }
                    if (sh->abort_admit.load(std::memory_order_acquire) ||
                        (migration_fiber && migration_fiber->is_cancel_requested())) {
                        r.ok = false;
                        r.error = "aborted:during-retry";
                        break;
                    }
                }
                try {
                    if (body)
                        r = body();
                    else {
                        r.ok = false;
                        r.error = "empty-body";
                    }
                } catch (const std::exception& ex) {
                    r.ok = false;
                    r.error = ex.what();
                } catch (...) {
                    r.ok = false;
                    r.error = "unknown-exception";
                }
                if (r.ok)
                    break;
            }
            r.task_index = i;
            r.fiber_id = fiber_id;
            r.elapsed_us =
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                               std::chrono::steady_clock::now() - t_task)
                                               .count());
            if (!r.ok && r.error.empty())
                r.error = name.empty() ? "task-failed" : ("task-failed:" + name);

            const bool ok = r.ok;
            // The result slot owns r. Copy a mailbox payload only when a
            // mailbox is attached; the view of r dies at the move below.
            std::string mailbox_payload;
            if (mb)
                mailbox_payload = ok ? r.value : (std::string("err:") + r.error);
            {
                std::scoped_lock lock(sh->results_mu);
                if (i < sh->results.size())
                    sh->results[i] = std::move(r);
            }

            if (ok) {
                sh->ok_n.fetch_add(1, std::memory_order_relaxed);
                g_parallel_orch_stats.tasks_ok.fetch_add(1, std::memory_order_relaxed);
                // Success resets CircuitBreaker consecutive-error streak.
                if (use_circuit)
                    sh->consecutive_fails.store(0, std::memory_order_release);
            } else {
                sh->err_n.fetch_add(1, std::memory_order_relaxed);
                g_parallel_orch_stats.tasks_err.fetch_add(1, std::memory_order_relaxed);
                if (use_fail_fast) {
                    sh->abort_admit.store(true, std::memory_order_release);
                    g_parallel_orch_stats.fail_fast_aborts.fetch_add(1, std::memory_order_relaxed);
                } else if (use_circuit) {
                    const auto n =
                        sh->consecutive_fails.fetch_add(1, std::memory_order_acq_rel) + 1;
                    if (n >= consecutive_fail_limit) {
                        bool expected = false;
                        if (sh->circuit_opened.compare_exchange_strong(expected, true,
                                                                       std::memory_order_acq_rel)) {
                            sh->abort_admit.store(true, std::memory_order_release);
                            g_parallel_orch_stats.circuit_opened_total.fetch_add(
                                1, std::memory_order_relaxed);
                        } else {
                            // Already opened by a peer; still stop admitting.
                            sh->abort_admit.store(true, std::memory_order_release);
                        }
                    }
                }
                // CollectAll / exhausted RetryN: keep going (no abort).
            }

            if (mb) {
                mf_mailbox::MailMessage msg;
                msg.from_fiber = fiber_id;
                msg.to_fiber = 0;
                msg.priority =
                    ok ? mf_mailbox::MailPriority::Normal : mf_mailbox::MailPriority::High;
                msg.payload = std::move(mailbox_payload);
                if (mb->push(std::move(msg)) == mf_mailbox::PushStatus::Ok)
                    g_parallel_orch_stats.mailbox_posts.fetch_add(1, std::memory_order_relaxed);
            }

            sh->active.fetch_sub(1, std::memory_order_acq_rel);
        });
        // Issue #4424: the caller fiber joins these tasks on this same
        // scheduler. The deadline join requeues that joiner LIFO, and a
        // never-started peer is not stealable, so a task left on the
        // joiner's worker never runs. Place it on another worker. Host
        // and nested-scheduler callers are not on this scheduler and
        // keep round-robin spawn.
        Fiber* f = nullptr;
        const int caller_w = sched.caller_worker_index();
        const int nworkers = sched.num_workers();
        if (caller_w >= 0 && nworkers > 1) {
            const int slot = static_cast<int>(i % static_cast<std::size_t>(nworkers - 1));
            int wid = caller_w + 1 + slot;
            if (wid >= nworkers)
                wid -= nworkers;
            f = sched.spawn_with_affinity(std::move(task), wid);
        } else {
            f = sched.spawn(std::move(task));
        }
        // Issue #1600: spawn returns nullptr when fiber ResourceQuota is exhausted.
        if (!f) {
            hit_quota = true;
            g_parallel_orch_stats.spawn_rejected_quota.fetch_add(1, std::memory_order_relaxed);
            g_parallel_orch_stats.quota_rejects.fetch_add(1, std::memory_order_relaxed);
            {
                std::scoped_lock lock(sh->results_mu);
                if (i < sh->results.size()) {
                    sh->results[i].ok = false;
                    sh->results[i].error = "ResourceQuotaExceeded: fibers quota exceeded";
                    sh->results[i].task_index = i;
                }
            }
            sh->err_n.fetch_add(1, std::memory_order_relaxed);
            g_parallel_orch_stats.tasks_err.fetch_add(1, std::memory_order_relaxed);
            // Mark remaining not-started tasks as quota-exceeded (no fiber allocated).
            for (std::size_t j = i + 1; j < tasks.size(); ++j) {
                std::scoped_lock lock(sh->results_mu);
                if (j < sh->results.size() && sh->results[j].error == "not-started") {
                    sh->results[j].ok = false;
                    sh->results[j].error = "ResourceQuotaExceeded: fibers quota exceeded";
                    sh->err_n.fetch_add(1, std::memory_order_relaxed);
                    g_parallel_orch_stats.tasks_err.fetch_add(1, std::memory_order_relaxed);
                }
            }
            break;
        }
        fibers.push_back(f);
    }

    std::optional<std::uint64_t> join_timeout;
    if (policy.timeout_ms > 0)
        join_timeout = static_cast<std::uint64_t>(policy.timeout_ms);

    // Fiber::join Ok path bumps join_linear_enforcement_total per target (#1595).
    // Filter nulls (should not be present); join span is only successful spawns.
    JoinResult jr = Fiber::join(std::span<Fiber* const>(fibers), join_timeout);
    out.join_status = jr.status;
    out.wait_us = jr.wait_us;
    g_parallel_orch_stats.tasks_joined.fetch_add(fibers.size(), std::memory_order_relaxed);
    // Issue #1881: always accumulate join wait (was missing → dead join latency).
    g_parallel_orch_stats.join_wait_us_total.fetch_add(jr.wait_us, std::memory_order_relaxed);

    // On overall timeout: stop admitting + request cancel, then best-effort
    // drain (Issue #2153: ParallelPolicy.drain_ms, default 2000).
    // Task bodies should check Fiber::is_cancel_requested() / not spin forever.
    if (jr.status == JoinStatus::Timeout) {
        g_parallel_orch_stats.timeouts.fetch_add(1, std::memory_order_relaxed);
        sh->abort_admit.store(true, std::memory_order_release);
        for (auto* f : fibers) {
            if (f && !f->is_done())
                f->request_cancel();
        }
        std::vector<Fiber*> not_done;
        not_done.reserve(fibers.size());
        for (auto* f : fibers) {
            if (f && !f->is_done())
                not_done.push_back(f);
        }
        if (!not_done.empty()) {
            if (policy.drain_ms > 0) {
                const auto t0_drain = std::chrono::steady_clock::now();
                (void)Fiber::join(std::span<Fiber* const>(not_done),
                                  std::optional<std::uint64_t>{policy.drain_ms});
                const auto us = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0_drain)
                        .count());
                g_parallel_orch_stats.join_drain_us_total.fetch_add(us, std::memory_order_relaxed);
            }
            std::uint64_t residual = 0;
            for (auto* f : not_done) {
                if (f && !f->is_done())
                    ++residual;
            }
            if (residual > 0) {
                g_parallel_orch_stats.join_drain_residual_total.fetch_add(
                    residual, std::memory_order_relaxed);
                // Issue #2227: parallel Timeout residual shares the
                // hard-reclaim protocol (per AC4). Per-fiber
                // note_orphan_fiber with the same drain_ms*8 / 30s
                // cap used by the orch layer. Best-effort: fibers
                // without an owner Scheduler (test / host-thread)
                // are skipped; the counter still increments.
                // Issue #2661: the orch join path (join_agent / join_agents
                // in src/orch/agent_spawn.h) applies the unified
                // complete_agent_join_cleanup helper when the
                // parallel-joined AgentHandle is collected. No divergent
                // cleanup — both paths share the same #2467
                // JoinStatus::Reclaimed contract.
                const std::uint64_t hard_ms = std::min<std::uint64_t>(
                    policy.drain_ms > 0 ? policy.drain_ms * 8 : 30000, 30000);
                for (auto* f : not_done) {
                    if (!f || f->is_done())
                        continue;
                    if (auto* sched = f->owner_sched()) {
                        sched->note_orphan_fiber(f, hard_ms);
                    }
                    g_parallel_orch_stats.join_drain_residual_reclaim_total.fetch_add(
                        1, std::memory_order_relaxed);
                }
            }
        }
    }

    // Mutex-protected snapshot; shared_ptr keeps storage alive for any late fiber.
    {
        std::scoped_lock lock(sh->results_mu);
        out.results = sh->results;
    }
    out.ok_count = sh->ok_n.load(std::memory_order_relaxed);
    out.err_count = sh->err_n.load(std::memory_order_relaxed);
    out.aborted_count = sh->aborted_n.load(std::memory_order_relaxed);
    out.retries_performed = sh->retries_n.load(std::memory_order_relaxed);
    out.circuit_opened = sh->circuit_opened.load(std::memory_order_relaxed);

    if (!policy.collect_errors) {
        for (auto& r : out.results) {
            if (!r.ok) {
                r.error.clear();
                r.value.clear();
            }
        }
    }

    if (hit_quota) {
        out.status = BatchStatus::QuotaExceeded;
    } else if (jr.status == JoinStatus::Timeout) {
        out.status = BatchStatus::Timeout;
    } else if (out.aborted_count > 0 || out.circuit_opened ||
               (use_fail_fast && out.err_count > 0)) {
        out.status = BatchStatus::FailFast;
        // Issue #1881: ensure fail-fast batch outcomes always bump counter
        // (body path may have already incremented fail_fast_aborts).
        g_parallel_orch_stats.batch_fail_fast_total.fetch_add(1, std::memory_order_relaxed);
    } else if (out.err_count > 0) {
        out.status = BatchStatus::Partial;
        g_parallel_orch_stats.batch_partial_total.fetch_add(1, std::memory_order_relaxed);
    } else {
        out.status = BatchStatus::Ok;
        g_parallel_orch_stats.batch_ok_total.fetch_add(1, std::memory_order_relaxed);
    }

    const auto elapsed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    g_parallel_orch_stats.parallel_elapsed_us.fetch_add(elapsed, std::memory_order_relaxed);
    return out;
}

// Agent-facing alias (issue title: parallel_intend).
[[nodiscard]] inline BatchResult parallel_intend(Scheduler& sched, std::span<const TaskSpec> tasks,
                                                 ParallelPolicy policy = {},
                                                 mf_mailbox::MultiFiberMailbox* mb = nullptr) {
    return parallel_run(sched, tasks, policy, mb);
}

// Sequential baseline for throughput comparisons (same TaskSpec bodies).
[[nodiscard]] inline BatchResult sequential_run(std::span<const TaskSpec> tasks) {
    BatchResult out;
    {
        const auto iso = decide_isolation(ParallelPolicy{}, tasks, /*pure_mode=*/false);
        out.isolation_level = iso.level;
        out.region_concurrent_eligible = iso.region_concurrent_eligible;
        out.distinct_nonzero_region_keys = iso.distinct_nonzero_region_keys;
    }
    out.results.resize(tasks.size());
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < tasks.size(); ++i) {
        TaskResult r;
        try {
            if (tasks[i].body)
                r = tasks[i].body();
            else {
                r.ok = false;
                r.error = "empty-body";
            }
        } catch (const std::exception& ex) {
            r.ok = false;
            r.error = ex.what();
        } catch (...) {
            r.ok = false;
            r.error = "unknown-exception";
        }
        r.task_index = i;
        out.results[i] = std::move(r);
        if (out.results[i].ok)
            ++out.ok_count;
        else
            ++out.err_count;
    }
    out.wait_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    g_parallel_orch_stats.sequential_baseline_us.fetch_add(out.wait_us, std::memory_order_relaxed);
    out.status = out.err_count == 0 ? BatchStatus::Ok : BatchStatus::Partial;
    out.join_status = JoinStatus::Ok;
    return out;
}

} // namespace aura::serve::parallel_orch

#endif // AURA_SERVE_PARALLEL_ORCH_H
