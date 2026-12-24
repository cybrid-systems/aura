#include "core/scale_constants.hh"
// serve/metrics.h — Scheduler performance counters and instrumentation
//
// Phase 3: Tuning metrics for the M:N work-stealing fiber scheduler.
//
// Collects:
//   - Fiber lifecycle counters (spawned/completed/waiting)
//   - Steal attempt/success/failure rates
//   - Worker utilization (busy cycles, idle cycles)
//   - Local queue depth samples
//   - Eventfd wake counts
//   - Thread pool job counters
//
// All counters are lock-free atomics. Metrics are indexed per-worker
// and aggregated globally. Dump via metrics::summary() or JSON.
//
#ifndef AURA_SERVE_METRICS_H
#define AURA_SERVE_METRICS_H

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <print>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <chrono>

namespace aura::serve::metrics {

// ── Per-worker metrics ────────────────────────────────
//
struct WorkerMetrics {
    // Fiber lifecycle
    std::atomic<uint64_t> fibers_executed{0};
    std::atomic<uint64_t> fibers_yielded{0};
    std::atomic<uint64_t> fibers_waiting{0};

    // Steal operations
    std::atomic<uint64_t> steal_attempts{0};
    std::atomic<uint64_t> steal_successes{0};
    std::atomic<uint64_t> steal_failures{0};

    // Local queue
    std::atomic<uint64_t> local_pushes{0};
    std::atomic<uint64_t> local_pops{0};

    // Timing (nanosecond accumulators, approximate)
    std::atomic<int64_t> busy_ns{0};
    std::atomic<int64_t> idle_ns{0};

    // Wake events
    std::atomic<uint64_t> wake_events{0};

    // Queue depth samples (for histogram)
    std::atomic<uint64_t> qdepth_max{0};
    std::atomic<uint64_t> qdepth_samples{0};
    std::atomic<uint64_t> qdepth_sum{0};

    // Issue #4827: reset counters in place. Callers must never destroy
    // the object a live worker thread points at. (The Aura spellings that
    // used to call this — (orch:reset-metrics) — were retired with the
    // non-kernel orch: names; the reset is in-process only.)
    void reset() {
        fibers_executed.store(0, std::memory_order_relaxed);
        fibers_yielded.store(0, std::memory_order_relaxed);
        fibers_waiting.store(0, std::memory_order_relaxed);
        steal_attempts.store(0, std::memory_order_relaxed);
        steal_successes.store(0, std::memory_order_relaxed);
        steal_failures.store(0, std::memory_order_relaxed);
        local_pushes.store(0, std::memory_order_relaxed);
        local_pops.store(0, std::memory_order_relaxed);
        busy_ns.store(0, std::memory_order_relaxed);
        idle_ns.store(0, std::memory_order_relaxed);
        wake_events.store(0, std::memory_order_relaxed);
        qdepth_max.store(0, std::memory_order_relaxed);
        qdepth_samples.store(0, std::memory_order_relaxed);
        qdepth_sum.store(0, std::memory_order_relaxed);
    }

    void record_busy(int64_t ns) { busy_ns.fetch_add(ns, std::memory_order_relaxed); }

    void record_idle(int64_t ns) { idle_ns.fetch_add(ns, std::memory_order_relaxed); }

    void record_qdepth(size_t depth) {
        uint64_t d = static_cast<uint64_t>(depth);
        qdepth_sum.fetch_add(d, std::memory_order_relaxed);
        qdepth_samples.fetch_add(1, std::memory_order_relaxed);
        // Update max
        uint64_t cur = qdepth_max.load(std::memory_order_relaxed);
        while (d > cur && !qdepth_max.compare_exchange_weak(cur, d, std::memory_order_relaxed)) {
        }
    }

    double avg_qdepth() const {
        auto samples = qdepth_samples.load(std::memory_order_acquire);
        return samples ? static_cast<double>(qdepth_sum.load(std::memory_order_acquire)) /
                             static_cast<double>(samples)
                       : 0.0;
    }

    double steal_success_rate() const {
        auto attempts = steal_attempts.load(std::memory_order_acquire);
        return attempts ? static_cast<double>(steal_successes.load(std::memory_order_acquire)) *
                              100.0 / static_cast<double>(attempts)
                        : 0.0;
    }

    double utilization() const {
        auto busy = busy_ns.load(std::memory_order_acquire);
        auto idle = idle_ns.load(std::memory_order_acquire);
        auto total = busy + idle;
        return total ? static_cast<double>(busy) * 100.0 / static_cast<double>(total) : 0.0;
    }

    void dump(int id, FILE* out = stdout) const {
        std::print(out,
                   "  [W-{}] fibers={} yields={} waits={}\n"
                   "         steals={}/{} ({:.1f}%) pushes={} pops={}\n"
                   "         util={:.1f}% busy={}ms idle={}ms\n"
                   "         wakups={} avg_qd={:.1f} max_qd={}\n",
                   id, fibers_executed.load(std::memory_order_acquire),
                   fibers_yielded.load(std::memory_order_acquire),
                   fibers_waiting.load(std::memory_order_acquire),
                   steal_successes.load(std::memory_order_acquire),
                   steal_attempts.load(std::memory_order_acquire), steal_success_rate(),
                   local_pushes.load(std::memory_order_acquire),
                   local_pops.load(std::memory_order_acquire), utilization(),
                   busy_ns.load(std::memory_order_acquire) / ::aura::scale::kOneMillion,
                   idle_ns.load(std::memory_order_acquire) / ::aura::scale::kOneMillion,
                   wake_events.load(std::memory_order_acquire), avg_qdepth(),
                   qdepth_max.load(std::memory_order_acquire));
    }
};

// ── Global scheduler metrics ──────────────────────────
//
struct GlobalMetrics {
    // Aggregate
    std::atomic<uint64_t> fibers_spawned{0};
    std::atomic<uint64_t> fibers_completed{0};
    std::atomic<uint64_t> fibers_waiting_peak{0};

    // IO events
    std::atomic<uint64_t> io_events_processed{0};
    std::atomic<uint64_t> io_stdin_events{0};

    // Errors
    std::atomic<uint64_t> schedule_errors{0};

    // Per-worker metrics (stored as unique_ptr to avoid atomic copy issues)
    std::vector<std::unique_ptr<WorkerMetrics>> workers;

    explicit GlobalMetrics(size_t num_workers = 0) { resize_workers(num_workers); }

    // Issue #4827: preserve existing WorkerMetrics objects. Worker
    // threads hold raw pointers into these, so resizing must never
    // destroy an object that is still referenced.
    void resize_workers(size_t n) {
        if (n <= workers.size()) {
            workers.resize(n);
            return;
        }
        workers.reserve(n);
        while (workers.size() < n) {
            workers.push_back(std::make_unique<WorkerMetrics>());
        }
    }

    // Zero every counter without replacing the objects, so worker
    // threads keep valid pointers. In-process callers only (the Aura
    // (orch:reset-metrics) spelling is retired).
    void reset_workers() {
        for (auto& w : workers) {
            if (w)
                w->reset();
        }
    }

    WorkerMetrics& worker(size_t id) { return *workers[id]; }

    const WorkerMetrics& worker(size_t id) const { return *workers[id]; }

    size_t num_workers() const { return workers.size(); }

    // ── Summary dump ─────────────────────────────────
    void dump(FILE* out = stdout) const {
        auto spawned = fibers_spawned.load(std::memory_order_acquire);
        auto completed = fibers_completed.load(std::memory_order_acquire);
        auto io_events = io_events_processed.load(std::memory_order_acquire);
        auto io_stdin = io_stdin_events.load(std::memory_order_acquire);
        auto errors = schedule_errors.load(std::memory_order_acquire);

        // Aggregate steal stats
        uint64_t total_steal_attempts = 0;
        uint64_t total_steal_successes = 0;
        for (const auto& w : workers) {
            total_steal_attempts += w->steal_attempts.load(std::memory_order_acquire);
            total_steal_successes += w->steal_successes.load(std::memory_order_acquire);
        }

        std::print(out,
                   "\n═══ Scheduler Metrics ═══\n"
                   "  fibers: {} spawned, {} completed\n"
                   "  steal:  {}/{} ({:.1f}% success)\n"
                   "  IO:     {} events ({} stdin)\n"
                   "  errors: {}\n",
                   spawned, completed, total_steal_successes, total_steal_attempts,
                   total_steal_attempts ? static_cast<double>(total_steal_successes) * 100.0 /
                                              static_cast<double>(total_steal_attempts)
                                        : 0.0,
                   io_events, io_stdin, errors);

        for (size_t i = 0; i < workers.size(); ++i) {
            workers[i]->dump(static_cast<int>(i), out);
        }
    }

    // ── JSON dump ────────────────────────────────────
    std::string to_json() const {
        std::string json = "{\n";
        auto append = [&](const char* key, auto val) {
            json.append("  \"");
            json.append(key);
            json.append("\": ");
            json.append(std::to_string(val));
            json.append(",\n");
        };

        append("fibers_spawned", fibers_spawned.load(std::memory_order_acquire));
        append("fibers_completed", fibers_completed.load(std::memory_order_acquire));
        append("io_events", io_events_processed.load(std::memory_order_acquire));
        append("io_stdin", io_stdin_events.load(std::memory_order_acquire));
        append("schedule_errors", schedule_errors.load(std::memory_order_acquire));

        // Aggregate steal
        uint64_t steal_a = 0, steal_s = 0;
        for (const auto& w : workers) {
            steal_a += w->steal_attempts.load(std::memory_order_acquire);
            steal_s += w->steal_successes.load(std::memory_order_acquire);
        }
        append("steal_attempts", steal_a);
        append("steal_successes", steal_s);

        json += "  \"workers\": [\n";
        for (size_t i = 0; i < workers.size(); ++i) {
            const auto& w = workers[i];
            json += "    {\n";
            auto wj = [&](const char* k, auto v) {
                json.append("      \"");
                json.append(k);
                json.append("\": ");
                json.append(std::to_string(v));
                json.append(",\n");
            };
            wj("id", i);
            wj("fibers_executed", w->fibers_executed.load(std::memory_order_acquire));
            wj("fibers_yielded", w->fibers_yielded.load(std::memory_order_acquire));
            wj("fibers_waiting", w->fibers_waiting.load(std::memory_order_acquire));
            wj("steal_attempts", w->steal_attempts.load(std::memory_order_acquire));
            wj("steal_successes", w->steal_successes.load(std::memory_order_acquire));
            wj("local_pushes", w->local_pushes.load(std::memory_order_acquire));
            wj("local_pops", w->local_pops.load(std::memory_order_acquire));
            wj("busy_ns", w->busy_ns.load(std::memory_order_acquire));
            wj("idle_ns", w->idle_ns.load(std::memory_order_acquire));
            wj("wake_events", w->wake_events.load(std::memory_order_acquire));
            wj("qdepth_max", w->qdepth_max.load(std::memory_order_acquire));
            wj("qdepth_samples", w->qdepth_samples.load(std::memory_order_acquire));
            wj("qdepth_sum", w->qdepth_sum.load(std::memory_order_acquire));
            // Remove trailing comma
            json.pop_back();
            json.pop_back();
            json += "\n    }";
            if (i + 1 < workers.size())
                json += ",";
            json += "\n";
        }
        json += "  ]\n}\n";
        return json;
    }

    // Issue #677: Prometheus text exposition for /metrics scrape.
    std::string to_prometheus() const {
        std::string out;
        auto append_counter = [&](std::string_view name, std::uint64_t val) {
            out.append("# TYPE ");
            out.append(name);
            out.append(" counter\n");
            out.append(name);
            out.push_back(' ');
            out.append(std::to_string(val));
            out.push_back('\n');
        };
        append_counter("aura_fibers_spawned", fibers_spawned.load(std::memory_order_acquire));
        append_counter("aura_fibers_completed", fibers_completed.load(std::memory_order_acquire));
        append_counter("aura_io_events_processed",
                       io_events_processed.load(std::memory_order_acquire));
        append_counter("aura_io_stdin_events", io_stdin_events.load(std::memory_order_acquire));
        append_counter("aura_schedule_errors", schedule_errors.load(std::memory_order_acquire));
        std::uint64_t steal_a = 0, steal_s = 0;
        for (const auto& w : workers) {
            steal_a += w->steal_attempts.load(std::memory_order_acquire);
            steal_s += w->steal_successes.load(std::memory_order_acquire);
        }
        append_counter("aura_steal_attempts", steal_a);
        append_counter("aura_steal_successes", steal_s);
        for (std::size_t i = 0; i < workers.size(); ++i) {
            const auto& w = workers[i];
            std::string prefix = "aura_worker_";
            prefix.append(std::to_string(i));
            prefix.push_back('_');
            append_counter(prefix + "fibers_executed",
                           w->fibers_executed.load(std::memory_order_acquire));
            append_counter(prefix + "fibers_yielded",
                           w->fibers_yielded.load(std::memory_order_acquire));
        }
        return out;
    }
};

// ── Per-fiber trace events (lightweight, compile-time opt-in) ──
//
// When AURA_FIBER_TRACE is defined, each fiber records its
// lifecycle as a ring buffer of trace events for post-mortem
// debugging. Disabled by default to avoid overhead.
//
#ifdef AURA_FIBER_TRACE

struct TraceEvent {
    enum Type : uint8_t {
        Spawn,
        Resume,
        Yield,
        Wait,
        Done,
    };
    Type type;
    uint64_t fiber_id;
    int64_t timestamp_ns; // steady_clock
};

// Ring buffer per fiber (global pool managed by scheduler)
struct TraceBuffer {
    static constexpr size_t CAPACITY = 256;
    TraceEvent events[CAPACITY];
    std::atomic<uint32_t> head{0}; // write cursor

    void record(TraceEvent::Type type, uint64_t fiber_id) {
        auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
        uint32_t pos = head.fetch_add(1, std::memory_order_relaxed) % CAPACITY;
        events[pos] = {type, fiber_id, now};
    }
};

inline const char* trace_type_name(TraceEvent::Type t) {
    switch (t) {
        case TraceEvent::Spawn:
            return "spawn";
        case TraceEvent::Resume:
            return "resume";
        case TraceEvent::Yield:
            return "yield";
        case TraceEvent::Wait:
            return "wait";
        case TraceEvent::Done:
            return "done";
    }
    return "?";
}

#endif // AURA_FIBER_TRACE

// Issue #706: adaptive StealBudget + work-stealing bias observability.
struct AdaptiveStealStats {
    std::atomic<std::uint64_t> mutation_bias_hits{0};
    std::atomic<std::uint64_t> outermost_preferred{0};
    std::atomic<std::uint64_t> llm_tail_reductions{0};
    std::atomic<std::uint64_t> deferred_pressure_boosts{0};
    std::atomic<std::uint64_t> global_deferred_mutation_total{0};
    // Issue #500: ring-neighbor steal attempts (before random victim).
    std::atomic<std::uint64_t> ring_steal_attempts{0};
    std::atomic<std::uint64_t> ring_steal_successes{0};
    // Issue #1254: steals deferred because victim is at an inner
    // MutationBoundaryGuard (depth > 0) — not outermost-safe.
    std::atomic<std::uint64_t> steal_deferred_inner_boundary{0};
    // Issue #1270: starvation mitigation boosts after repeated defers.
    std::atomic<std::uint64_t> starvation_priority_boosts{0};
    // Issue #1445: dedicated counters for the threshold-based boost path.
    // steal_priority_boost_triggered: bumped every time the inner-boundary
    //   deferred_count crosses the threshold (default 3) — direct measure
    //   of how often a fiber has been boosted.
    // starvation_mitigated_count: bumped when a long-mutation hook
    //   (Scheduler::on_long_mutation_held) signals a long-holder and
    //   waiters get a priority lift. Distinct from starvation_priority_boosts
    //   which tracks inner-defer boosts.
    std::atomic<std::uint64_t> steal_priority_boost_triggered{0};
    std::atomic<std::uint64_t> starvation_mitigated_count{0};
    // Issue #1492: inner MutationBoundary (depth>0) steal defer +
    // starvation mitigation applications (apply_starvation_mitigation).
    // Distinct from steal_deferred_inner_boundary (raw defer count) —
    // this counts times mitigation actually ran (priority boost +
    // pressure) for fairness under nested long mutations.
    std::atomic<std::uint64_t> steal_inner_deferred_starvation_mitigated_count{0};
    // Issue #2115 / #2549: steal attempts skipped because the victim is not
    // depth-safe at a MutationBoundary (depth > 0). Bumped in the
    // worker steal loop when is_steal_candidate() &&
    // !is_at_mutation_boundary_safe() for YieldReason::MutationBoundary
    // (reason class alone is only a candidate filter; enqueue uses
    // is_stealable(snap)). Query surface: query:orchestration-steal-stats
    // schema-2115.
    std::atomic<std::uint64_t> steal_skipped_mutation_boundary_total{0};
    // Issue #2119: MutationBoundary yield frequency + hold time + pressure.
    //   yield_mutation_boundary_total: process-wide MB yield count
    //   yield_mutation_boundary_hold_ns_total: sum of (resume - yield) ns
    //   steal_starvation_boundary_pressure: sliding-window proxy =
    //     min(10000, skips * 10000 / max(1, attempts)) basis points of
    //     recent skip density (updated on each skip)
    // Adaptive (default OFF): when pressure_bp >= threshold, prefer
    // non-boundary victims in fiber_steal_priority (lower MB base).
    std::atomic<std::uint64_t> yield_mutation_boundary_total{0};
    std::atomic<std::uint64_t> yield_mutation_boundary_hold_ns_total{0};
    std::atomic<std::uint64_t> steal_starvation_boundary_pressure{0}; // basis points 0..10000
    std::atomic<std::uint64_t> steal_attempt_sample_total{0};         // for pressure ratio
    std::atomic<std::uint64_t> adaptive_prefer_non_boundary_total{0};
    // Issue #2253: hold-aware work-steal scoring. Selected-score
    // counter + 5-bucket histogram of scores selected (e.g.
    // 0-49 / 50-99 / 100-149 / 150+ for the AC1 scoring scheme).
    //   - steal_score_selected_total: every successful steal bumps
    //     this with the score (sanity-check that scoring runs on
    //     every success path — not a sample).
    //   - steal_score_bucket_0_49 / 50_99 / 100_149 / 150_199 / 200p:
    //     distribution of selected scores so Agents can observe
    //     whether the scorer is preferring the highest-quality
    //     candidates or clustering in the middle.
    std::atomic<std::uint64_t> steal_score_selected_total{0};
    std::atomic<std::uint64_t> steal_score_bucket_0_49{0};
    std::atomic<std::uint64_t> steal_score_bucket_50_99{0};
    std::atomic<std::uint64_t> steal_score_bucket_100_149{0};
    std::atomic<std::uint64_t> steal_score_bucket{0};
    std::atomic<std::uint64_t> steal_score_bucket_200p{0};
    std::atomic<int> adaptive_boundary_policy_enabled{0}; // 0=off (default AC3)
    std::atomic<std::uint64_t> adaptive_boundary_pressure_threshold_bp{
        ::aura::scale::kFiveThousand}; // 50%
    // Issue #2200: production hard-block Fiber::yield while MutationBoundary
    // held / depth>0 (no swapcontext). Process-wide reject counter + last
    // reject reason (1=held, 2=depth) for Agent dashboards.
    std::atomic<std::uint64_t> yield_while_mutation_held_total{0}; // #2200
    std::atomic<std::uint8_t> last_yield_rejected_reason{0};       // #2200
    // Issue #2203: successful try_steal_from → on_steal_complete entry.
    // Mirrors gc_hooks::g_steal_complete_total for orchestration dashboards.
    std::atomic<std::uint64_t> steal_complete_total{0}; // #2203
};

inline AdaptiveStealStats& adaptive_steal_stats() {
    static AdaptiveStealStats stats;
    return stats;
}

// Issue #652 / #707: bounded per-fiber MutationStack / YieldCheckpoint pool.
struct PerFiberStackPoolStats {
    std::atomic<std::uint64_t> pool_hits{0};
    std::atomic<std::uint64_t> lazy_allocs{0};
    std::atomic<std::uint64_t> max_depth{0};
    std::atomic<std::uint64_t> churn_reductions{0};
    std::atomic<std::uint64_t> size_mismatches_caught{0};
    std::atomic<std::uint64_t> growth_warnings{0};
    std::atomic<std::uint64_t> restamps{0};
    // Issue #4890: stacks currently handed out to fibers (acquire - release).
    // Gauge, not a counter: a Done fiber must not keep one.
    std::atomic<std::int64_t> live_stacks{0};
};

inline PerFiberStackPoolStats& per_fiber_stack_pool_stats() {
    static PerFiberStackPoolStats stats;
    return stats;
}

} // namespace aura::serve::metrics

extern "C" {
std::uint64_t aura_adaptive_steal_mutation_bias_hits();
std::uint64_t aura_adaptive_steal_outermost_preferred();
std::uint64_t aura_adaptive_steal_llm_tail_reductions();
std::uint64_t aura_adaptive_steal_deferred_pressure_boosts();
std::uint64_t aura_adaptive_steal_global_deferred_total();
std::uint64_t aura_adaptive_steal_ring_attempts();
std::uint64_t aura_adaptive_steal_ring_successes();
std::uint64_t aura_work_steal_attempts_total();
std::uint64_t aura_work_steal_successes_total();
std::uint64_t aura_per_fiber_stack_pool_hits();
std::uint64_t aura_per_fiber_stack_pool_lazy_allocs();
std::uint64_t aura_per_fiber_stack_pool_max_depth();
std::uint64_t aura_per_fiber_stack_pool_churn_reductions();
std::uint64_t aura_per_fiber_stack_pool_size_mismatches();
std::uint64_t aura_per_fiber_stack_pool_growth_warnings();
std::uint64_t aura_per_fiber_stack_pool_restamps();
std::int64_t aura_per_fiber_stack_pool_live_stacks();
std::uint64_t aura_fiber_stack_pool_tls_hits();
std::uint64_t aura_fiber_stack_pool_global_hits();
std::uint64_t aura_fiber_stack_pool_mmaps();
std::uint64_t aura_fiber_stack_pool_reuses();
}

#endif // AURA_SERVE_METRICS_H
