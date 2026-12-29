#include "core/scale_constants.hh"
// offload/offload_pool.h — ownership-safe offload pool (issues #4881/#4882)
//
// A job sees only an immutable SnapshotInput and returns a plain Result. It
// never receives an Evaluator, EvalValue, or session CompilerService: the
// caller is responsible for running the job in a thread-private compiler
// context. Completion is published on Ticket::status (release) after the
// result slot is written; waiters read status with acquire.
#ifndef AURA_OFFLOAD_OFFLOAD_POOL_H
#define AURA_OFFLOAD_OFFLOAD_POOL_H

#include "core/runtime_config.hh"
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "offload_quota.h"

namespace aura::offload {

enum class Status : std::uint8_t { Queued, Running, Done, Failed, Cancelled, Rejected };

// Issue #4886: fixed job classes. Workers pick with a 4:2:1 weighted
// round-robin over non-empty class queues, so Batch floods cannot starve
// Interactive work. The default class is Compile.
enum class OffloadClass : std::uint8_t { Interactive = 0, Compile = 1, Batch = 2 };
inline constexpr std::size_t kOffloadClassCount = 3;
inline constexpr std::array<std::uint32_t, kOffloadClassCount> kOffloadClassWeights{4, 2, 1};

struct Diagnostic {
    std::string message;
};

struct TestSummary {
    std::uint64_t passed = 0;
    std::uint64_t failed = 0;
    std::vector<std::string> failures;
};

struct Timing {
    std::uint64_t queue_us = 0;
    std::uint64_t exec_us = 0;
};

struct Result {
    std::vector<Diagnostic> diagnostics;
    TestSummary tests;
    Timing timing;
    std::string artifact;
};

struct SnapshotInput {
    std::string source;
    std::uint64_t snapshot_id = 0;
};

struct Error {
    std::string message;
};

struct Ticket {
    std::atomic<Status> status{Status::Queued};
    std::stop_source stop;
    std::variant<std::monostate, Result, Error> out;
    std::uint64_t fiber_id = 0;
    std::uint64_t wait_gen = 0;
    OffloadClass klass = OffloadClass::Compile;
    // Issue #4885: tenant captured at submit from the fiber/agent context.
    std::uint64_t tenant = 0;
    std::chrono::steady_clock::time_point queued_at{};
    std::chrono::steady_clock::time_point started_at{};
};

using Job = std::move_only_function<Result(const SnapshotInput&, std::stop_token)>;

// Fixed-bucket latency histogram (microseconds). buckets[i] counts the
// samples <= kLatencyBucketBoundsUs[i]; the final bucket is +Inf.
inline constexpr std::size_t kLatencyBucketCount = 11;
inline constexpr std::array<std::uint64_t, kLatencyBucketCount - 1> kLatencyBucketBoundsUs{
    ::aura::scale::kFifty,
    ::aura::scale::kHundred,
    250,
    ::aura::scale::kFiveHundred,
    ::aura::scale::kThousand,
    2500,
    ::aura::scale::kFiveThousand,
    ::aura::scale::kTenThousand,
    50000,
    250000};

struct LatencyHistogram {
    std::array<std::uint64_t, kLatencyBucketCount> buckets{};
    std::uint64_t count = 0;
    std::uint64_t sum_us = 0;
    std::uint64_t max_us = 0;
};

// Issue #4886: per-class counters. Fixed cardinality (3 classes).
struct ClassStats {
    std::uint64_t submitted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t completed_done = 0;
    std::uint64_t completed_failed = 0;
    std::uint64_t completed_cancelled = 0;
    std::uint64_t queue_depth = 0;
    std::uint64_t queue_depth_peak = 0;
};

// Issue #4885: bounded per-tenant counters (fixed 8 slots; unkeyed tenant 0
// is only visible in the global totals). Keeps label cardinality fixed.
inline constexpr std::size_t kMaxTenantStats = 8;
struct TenantStats {
    std::uint64_t tenant = 0;
    std::uint64_t submitted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t completed_done = 0;
    std::uint64_t completed_failed = 0;
    std::uint64_t completed_cancelled = 0;
    std::uint64_t inflight_peak = 0;
};

// Issue #4884: lock-free observability snapshot. All counters are relaxed
// atomics in the pool; histograms use fixed buckets so recording never
// allocates. Parent layers (orch:metrics / Prometheus) convert this struct.
struct Stats {
    std::uint64_t submitted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t rejected_queue_full = 0;
    std::uint64_t rejected_quota = 0;
    std::uint64_t rejected_shutdown = 0;
    std::uint64_t completed_done = 0;
    std::uint64_t completed_failed = 0;
    std::uint64_t completed_cancelled = 0;
    // #4883: completion dropped because generation/fiber no longer matches.
    std::uint64_t stale_completion_dropped = 0;
    // #4883: non-fiber caller executed the job synchronously.
    std::uint64_t sync_fallback = 0;
    std::uint64_t queue_depth = 0;
    std::uint64_t running = 0;
    std::uint64_t threads = 0;
    std::uint64_t queue_depth_peak = 0;
    // Enqueue -> start, execution duration, and completion -> wake dispatch.
    LatencyHistogram queue_wait_us;
    LatencyHistogram exec_us;
    LatencyHistogram wake_latency_us;
    std::array<ClassStats, kOffloadClassCount> by_class{};
    std::array<TenantStats, kMaxTenantStats> by_tenant{};
    std::size_t by_tenant_count = 0;
};

enum class SubmitStatus : std::uint8_t { Accepted, QueueFull, QuotaExceeded, ShuttingDown };

class CompletionSink {
public:
    CompletionSink() = default;
    virtual ~CompletionSink() = default;
    CompletionSink(const CompletionSink&) = delete;
    CompletionSink& operator=(const CompletionSink&) = delete;
    CompletionSink(CompletionSink&&) = delete;
    CompletionSink& operator=(CompletionSink&&) = delete;
    virtual void on_complete(std::shared_ptr<Ticket> ticket) noexcept = 0;
};

class OffloadPool {
public:
    struct Config {
        // 0 => clamp(hardware_concurrency, 2, 8). Overridden by
        // AURA_OFFLOAD_THREADS.
        std::size_t threads = 0;
        // Bounded total queue; try_submit never blocks. Overridden by
        // AURA_OFFLOAD_QUEUE_CAP.
        std::size_t queue_cap = ::aura::scale::kTwoHundredFiftySix;
        // Per-class subqueue bound. 0 => queue_cap.
        std::size_t class_queue_cap = 0;
        // Issue #4885: optional per-tenant ResourceQuota. nullptr => no quota.
        core::resource_quota::ResourceQuota* quota = nullptr;
        std::chrono::milliseconds shutdown_grace{::aura::scale::kTwoThousand};
        // Issue #5702: start no thread up front; try_submit adds one (up to
        // `threads`) when every started worker is busy. For hosts such as
        // --serve-async-bench that rarely offload.
        bool lazy_workers = false;
    };

    OffloadPool();
    explicit OffloadPool(Config cfg);
    ~OffloadPool();

    OffloadPool(const OffloadPool&) = delete;
    OffloadPool& operator=(const OffloadPool&) = delete;
    OffloadPool(OffloadPool&&) = delete;
    OffloadPool& operator=(OffloadPool&&) = delete;

    [[nodiscard]] SubmitStatus try_submit(Job job, std::shared_ptr<const SnapshotInput> input,
                                          std::shared_ptr<Ticket> ticket, CompletionSink* sink,
                                          OffloadClass klass = OffloadClass::Compile);

    void shutdown();

    // Issue #6342: stop accepting work, execute every queued job, and let the
    // workers exit. Non-blocking; the destructor still joins the threads.
    void drain_and_exit() noexcept;

    [[nodiscard]] Stats stats() const;

    // Issue #4884: integration hooks for #4883 callers. Both are cheap
    // relaxed increments and safe to call from any thread.
    void note_stale_completion_dropped() noexcept;
    void note_sync_fallback() noexcept;

private:
    struct Task {
        Job job;
        std::shared_ptr<const SnapshotInput> input;
        std::shared_ptr<Ticket> ticket;
        CompletionSink* sink = nullptr;
        OffloadClass klass = OffloadClass::Compile;
    };

    class HistogramState {
    public:
        void record(std::uint64_t micros) noexcept;
        [[nodiscard]] LatencyHistogram snapshot() const noexcept;

    private:
        std::array<std::atomic<std::uint64_t>, kLatencyBucketCount> buckets_{};
        std::atomic<std::uint64_t> count_{0};
        std::atomic<std::uint64_t> sum_us_{0};
        std::atomic<std::uint64_t> max_us_{0};
    };

    struct TenantCounter {
        std::uint64_t tenant = 0;
        std::uint64_t inflight = 0; // guarded by mutex_
        std::atomic<std::uint64_t> submitted{0};
        std::atomic<std::uint64_t> rejected{0};
        std::atomic<std::uint64_t> completed_done{0};
        std::atomic<std::uint64_t> completed_failed{0};
        std::atomic<std::uint64_t> completed_cancelled{0};
        std::atomic<std::uint64_t> inflight_peak{0};
    };

    TenantCounter* tenant_counter_locked(std::uint64_t tenant, bool create) noexcept;
    void note_tenant_submit_locked(std::uint64_t tenant) noexcept;
    void note_tenant_reject_locked(std::uint64_t tenant) noexcept;
    void note_tenant_finish_locked(std::uint64_t tenant, Status status) noexcept;

    void worker_loop(std::stop_token token);
    bool pick_task_locked(Task& out);
    void finish(const Task& task, Status status, std::string error);
    static std::size_t default_threads();
    static std::size_t read_env_size(::aura::config::Key name, std::size_t fallback);

    Config cfg_;
    std::vector<std::jthread> workers_;
    std::array<std::deque<Task>, kOffloadClassCount> queues_;
    std::size_t queued_total_ = 0;
    std::size_t rr_pos_ = 0;
    std::vector<std::shared_ptr<Ticket>> running_tickets_;
    mutable std::mutex mutex_;
    std::condition_variable_any cv_;
    bool accepting_ = true;
    bool stopping_ = false;
    bool draining_ = false;
    std::size_t running_ = 0;

    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> rejected_queue_full_{0};
    std::atomic<std::uint64_t> rejected_quota_{0};
    std::atomic<std::uint64_t> rejected_shutdown_{0};
    std::atomic<std::uint64_t> completed_done_{0};
    std::atomic<std::uint64_t> completed_failed_{0};
    std::atomic<std::uint64_t> completed_cancelled_{0};
    std::atomic<std::uint64_t> stale_completion_dropped_{0};
    std::atomic<std::uint64_t> sync_fallback_{0};
    std::atomic<std::uint64_t> queue_depth_{0};
    std::atomic<std::uint64_t> running_stat_{0};
    std::atomic<std::uint64_t> queue_depth_peak_{0};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_submitted_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_rejected_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_completed_done_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_completed_failed_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_completed_cancelled_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_queue_depth_{};
    std::array<std::atomic<std::uint64_t>, kOffloadClassCount> class_queue_depth_peak_{};
    HistogramState queue_wait_hist_;
    HistogramState exec_hist_;
    HistogramState wake_hist_;
    OffloadQuota quota_;
    std::array<TenantCounter, kMaxTenantStats> tenant_counters_{};
    std::size_t tenant_counter_count_ = 0;
};

} // namespace aura::offload

#endif // AURA_OFFLOAD_OFFLOAD_POOL_H
