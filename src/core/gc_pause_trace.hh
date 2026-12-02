// gc_pause_trace.hh — Issue #5713: runtime STW GC & >1 ms growth pause tracing.
//
// Records structured pause events across:
//   - serve-mode STW GC (GCCollector::collect: safepoint/roots/mark/sweep/total)
//   - tree-walker STW reclaim (Evaluator::reclaim_tw_unreachable_now: safepoint/mark/sweep/total)
//   - file/IR-mode reclaim (Evaluator::reclaim_file_mode_unreachable: mark/sweep/total)
//   - compaction (Evaluator::compact_sweep / compact_pairs: compact)
//   - arena / SoA array growth exceeding 1 ms (pairs, vectors, strings, env_frames)
//
// Exports:
//   - Process-wide lightweight summary & percentile stats via (engine:metrics
//   "query:gc-pause-stats")
//   - JSONL trace stream when AURA_GC_TRACE=1 (stderr) or AURA_GC_TRACE=<path> (file)
//
// Overhead: trace_enabled() is a single relaxed atomic check; growth timing only
// runs on actual capacity reallocations (size == capacity), keeping off-mode
// overhead well below 1%.
#pragma once
#ifndef AURA_CORE_GC_PAUSE_TRACE_HH
#define AURA_CORE_GC_PAUSE_TRACE_HH

#include "core/perf_obs.hh"
#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace aura::gc_trace {

inline constexpr std::uint64_t kGrowThresholdUs = 1000; // 1 ms (#5713)
inline constexpr std::size_t kPauseRingCap = 4096;

struct PauseSummary {
    std::uint64_t gc_pause_count = 0;
    std::uint64_t gc_pause_total_us = 0;
    std::uint64_t gc_pause_max_us = 0;
    std::uint64_t gc_pause_p50_us = 0;
    std::uint64_t gc_pause_p99_us = 0;
    std::uint64_t gc_pause_p999_us = 0;
    std::uint64_t safepoint_us = 0;
    std::uint64_t roots_us = 0;
    std::uint64_t mark_us = 0;
    std::uint64_t sweep_us = 0;
    std::uint64_t compact_us = 0;
    std::uint64_t grow_events_over_1ms = 0;
    std::uint64_t grow_total_us = 0;
    std::uint64_t grow_max_us = 0;
};

struct State {
    std::atomic<std::uint64_t> gc_pause_count{0};
    std::atomic<std::uint64_t> gc_pause_total_us{0};
    std::atomic<std::uint64_t> gc_pause_max_us{0};
    std::atomic<std::uint64_t> safepoint_us{0};
    std::atomic<std::uint64_t> roots_us{0};
    std::atomic<std::uint64_t> mark_us{0};
    std::atomic<std::uint64_t> sweep_us{0};
    std::atomic<std::uint64_t> compact_us{0};
    std::atomic<std::uint64_t> grow_events_over_1ms{0};
    std::atomic<std::uint64_t> grow_total_us{0};
    std::atomic<std::uint64_t> grow_max_us{0};

    std::mutex ring_mu;
    std::array<std::uint64_t, kPauseRingCap> ring{};
    std::size_t ring_count = 0;
    std::size_t ring_head = 0;

    std::mutex trace_mu;
    std::FILE* trace_fp = nullptr;
    bool trace_owns_fp = false;
    std::string trace_opened_path;
};

inline State& state() noexcept {
    static State s;
    return s;
}

inline std::uint64_t now_steady_us() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

inline std::int64_t now_wall_ms() noexcept {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count());
}

inline void atomic_max_u64(std::atomic<std::uint64_t>& dst, std::uint64_t val) noexcept {
    std::uint64_t cur = dst.load(std::memory_order_relaxed);
    while (val > cur && !dst.compare_exchange_weak(cur, val, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
    }
}

inline bool trace_enabled() noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_TRACE);
    if (!raw || raw[0] == '\0')
        return false;
    const std::string_view v(raw);
    return v != "0" && v != "false" && v != "FALSE" && v != "off" && v != "OFF";
}

inline std::FILE* trace_stream_locked(State& s) noexcept {
    const char* raw = ::aura::config::raw(::aura::config::Key::AURA_GC_TRACE);
    if (!raw || raw[0] == '\0')
        return nullptr;
    const std::string_view v(raw);
    if (v == "0" || v == "false" || v == "FALSE" || v == "off" || v == "OFF")
        return nullptr;
    if (v == "1" || v == "true" || v == "TRUE" || v == "stderr")
        return stderr;
    if (s.trace_fp && s.trace_owns_fp && s.trace_opened_path == v)
        return s.trace_fp;
    if (s.trace_fp && s.trace_owns_fp) {
        std::fclose(s.trace_fp);
        s.trace_fp = nullptr;
        s.trace_owns_fp = false;
        s.trace_opened_path.clear();
    }
    std::FILE* fp = std::fopen(raw, "a");
    if (!fp)
        return stderr;
    s.trace_fp = fp;
    s.trace_owns_fp = true;
    s.trace_opened_path = std::string(v);
    return fp;
}

inline void emit_jsonl(const char* event, const char* phase, const char* source,
                       std::uint64_t start_us, std::uint64_t end_us, std::int64_t wall_start_ms,
                       std::int64_t wall_end_ms, std::uint64_t detail_a = 0,
                       std::uint64_t detail_b = 0) noexcept {
    if (!trace_enabled())
        return;
    auto& s = state();
    const std::uint64_t dur_us = end_us >= start_us ? (end_us - start_us) : 0;
    std::scoped_lock lock(s.trace_mu);
    std::FILE* fp = trace_stream_locked(s);
    if (!fp)
        return;
    if (std::strcmp(event, "grow") == 0) {
        std::fprintf(fp,
                     "{\"event\":\"grow\",\"phase\":\"%s\",\"source\":\"%s\",\"start_us\":%llu,"
                     "\"end_us\":%llu,\"dur_us\":%llu,\"wall_start_ms\":%lld,\"wall_end_ms\":%lld,"
                     "\"old_cap\":%llu,\"new_cap\":%llu}\n",
                     phase, source, static_cast<unsigned long long>(start_us),
                     static_cast<unsigned long long>(end_us),
                     static_cast<unsigned long long>(dur_us), static_cast<long long>(wall_start_ms),
                     static_cast<long long>(wall_end_ms), static_cast<unsigned long long>(detail_a),
                     static_cast<unsigned long long>(detail_b));
    } else {
        std::fprintf(fp,
                     "{\"event\":\"%s\",\"phase\":\"%s\",\"source\":\"%s\",\"start_us\":%llu,"
                     "\"end_us\":%llu,\"dur_us\":%llu,\"wall_start_ms\":%lld,\"wall_end_ms\":%lld,"
                     "\"live\":%llu,\"freed\":%llu}\n",
                     event, phase, source, static_cast<unsigned long long>(start_us),
                     static_cast<unsigned long long>(end_us),
                     static_cast<unsigned long long>(dur_us), static_cast<long long>(wall_start_ms),
                     static_cast<long long>(wall_end_ms), static_cast<unsigned long long>(detail_a),
                     static_cast<unsigned long long>(detail_b));
    }
    std::fflush(fp);
}

inline void record_stw_phase(const char* phase, const char* source, std::uint64_t start_us,
                             std::uint64_t end_us, std::int64_t wall_start_ms,
                             std::int64_t wall_end_ms, std::uint64_t live = 0,
                             std::uint64_t freed = 0) noexcept {
    const std::uint64_t dur_us = end_us >= start_us ? (end_us - start_us) : 0;
    aura::perf_obs::record_gc_pause_phase(phase, dur_us);
    auto& s = state();
    if (std::strcmp(phase, "safepoint") == 0)
        s.safepoint_us.fetch_add(dur_us, std::memory_order_relaxed);
    else if (std::strcmp(phase, "roots") == 0)
        s.roots_us.fetch_add(dur_us, std::memory_order_relaxed);
    else if (std::strcmp(phase, "mark") == 0)
        s.mark_us.fetch_add(dur_us, std::memory_order_relaxed);
    else if (std::strcmp(phase, "sweep") == 0)
        s.sweep_us.fetch_add(dur_us, std::memory_order_relaxed);
    else if (std::strcmp(phase, "compact") == 0)
        s.compact_us.fetch_add(dur_us, std::memory_order_relaxed);
    else if (std::strcmp(phase, "total") == 0) {
        s.gc_pause_count.fetch_add(1, std::memory_order_relaxed);
        s.gc_pause_total_us.fetch_add(dur_us, std::memory_order_relaxed);
        atomic_max_u64(s.gc_pause_max_us, dur_us);
        {
            std::scoped_lock lock(s.ring_mu);
            s.ring[s.ring_head] = dur_us;
            s.ring_head = (s.ring_head + 1) % kPauseRingCap;
            if (s.ring_count < kPauseRingCap)
                ++s.ring_count;
        }
    }
    emit_jsonl("gc_stw", phase, source, start_us, end_us, wall_start_ms, wall_end_ms, live, freed);
}

inline void record_grow_if_over_1ms(const char* phase, const char* source, std::uint64_t start_us,
                                    std::int64_t wall_start_ms, std::size_t old_cap,
                                    std::size_t new_cap) noexcept {
    const std::uint64_t end_us = now_steady_us();
    const std::uint64_t dur_us = end_us >= start_us ? (end_us - start_us) : 0;
    if (dur_us < kGrowThresholdUs)
        return;
    const std::int64_t wall_end_ms = now_wall_ms();
    auto& s = state();
    s.grow_events_over_1ms.fetch_add(1, std::memory_order_relaxed);
    s.grow_total_us.fetch_add(dur_us, std::memory_order_relaxed);
    atomic_max_u64(s.grow_max_us, dur_us);
    emit_jsonl("grow", phase, source, start_us, end_us, wall_start_ms, wall_end_ms,
               static_cast<std::uint64_t>(old_cap), static_cast<std::uint64_t>(new_cap));
}

inline PauseSummary snapshot_summary() noexcept {
    auto& s = state();
    PauseSummary out;
    out.gc_pause_count = s.gc_pause_count.load(std::memory_order_relaxed);
    out.gc_pause_total_us = s.gc_pause_total_us.load(std::memory_order_relaxed);
    out.gc_pause_max_us = s.gc_pause_max_us.load(std::memory_order_relaxed);
    out.safepoint_us = s.safepoint_us.load(std::memory_order_relaxed);
    out.roots_us = s.roots_us.load(std::memory_order_relaxed);
    out.mark_us = s.mark_us.load(std::memory_order_relaxed);
    out.sweep_us = s.sweep_us.load(std::memory_order_relaxed);
    out.compact_us = s.compact_us.load(std::memory_order_relaxed);
    out.grow_events_over_1ms = s.grow_events_over_1ms.load(std::memory_order_relaxed);
    out.grow_total_us = s.grow_total_us.load(std::memory_order_relaxed);
    out.grow_max_us = s.grow_max_us.load(std::memory_order_relaxed);
    std::vector<std::uint64_t> samples;
    {
        std::scoped_lock lock(s.ring_mu);
        samples.assign(s.ring.begin(), s.ring.begin() + static_cast<std::ptrdiff_t>(s.ring_count));
    }
    if (!samples.empty()) {
        std::sort(samples.begin(), samples.end());
        auto pct = [&](double p) -> std::uint64_t {
            const std::size_t idx = std::min<std::size_t>(
                samples.size() - 1,
                static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1)));
            return samples[idx];
        };
        out.gc_pause_p50_us = pct(0.50);
        out.gc_pause_p99_us = pct(0.99);
        out.gc_pause_p999_us = pct(0.999);
    }
    return out;
}

} // namespace aura::gc_trace

#endif
