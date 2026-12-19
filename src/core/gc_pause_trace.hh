// gc_pause_trace.hh — Issue #5713 & #6086 (G2): runtime STW GC & >1 ms growth
// pause tracing, fixed-bucket lock-free histograms, per-cycle attribution, and
// non-STW after-STW sweep accounting.
//
// Records structured pause events across:
//   - serve-mode STW GC (GCCollector::collect: safepoint/roots/mark/sweep/total)
//   - tree-walker STW reclaim (Evaluator::reclaim_tw_unreachable_now)
//   - incremental tree-walker GC (Evaluator::reclaim_tw_step_incremental)
//   - file/IR-mode reclaim (Evaluator::reclaim_file_mode_unreachable)
//   - compaction (Evaluator::compact_sweep: compact)
//   - arena / SoA array growth exceeding 1 ms (pairs, vectors, strings, env_frames)
//
// Exports:
//   - Process-wide lightweight summary & percentile stats via
//     (engine:metrics "query:gc-pause-stats")
//   - JSONL trace stream when AURA_GC_TRACE=1 (stderr) or AURA_GC_TRACE=<path>
//
// Overhead: hot-path recording uses relaxed atomics and fixed-bucket
// lock-free histograms (no mutexes on pause recording); trace_enabled() is a
// single config check; growth timing only runs on actual reallocations.
#pragma once
#ifndef AURA_CORE_GC_PAUSE_TRACE_HH
#define AURA_CORE_GC_PAUSE_TRACE_HH

#include "core/perf_obs.hh"
#include "core/runtime_config.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace aura::gc_trace {

inline constexpr std::uint64_t kGrowThresholdUs = 1000; // 1 ms (#5713)

// Fixed-bucket log-linear histogram (#6086 G2):
//   - [0, 63] us: 64 exact 1 us buckets
//   - [64 << e, 128 << e) us for e in [0, 17]: 64 sub-buckets per octave
//     (covers 64 us .. 16,777,215 us ~= 16.78 s with <= 1.56% bucket width;
//      linear interpolation inside the bucket yields <= 1% percentile error)
//   - overflow bucket for >= 16,777,216 us
inline constexpr std::size_t kHistLinearBuckets = 64;
inline constexpr std::size_t kHistOctaves = 18;
inline constexpr std::size_t kHistSubBuckets = 64;
inline constexpr std::size_t kHistBuckets = kHistLinearBuckets + kHistOctaves * kHistSubBuckets + 1;

class PauseHistogram {
public:
    static constexpr std::size_t bucket_index(std::uint64_t val_us) noexcept {
        if (val_us < kHistLinearBuckets)
            return static_cast<std::size_t>(val_us);
        // val_us >= 64 -> bit_width(val_us) >= 7.
        const auto bit_width = static_cast<unsigned>(std::bit_width(val_us));
        const auto octave = static_cast<std::size_t>(bit_width - 7u);
        if (octave >= kHistOctaves)
            return kHistBuckets - 1;
        const std::uint64_t base = std::uint64_t{kHistLinearBuckets} << octave;
        const auto sub = static_cast<std::size_t>((val_us - base) >> octave);
        return kHistLinearBuckets + octave * kHistSubBuckets + sub;
    }

    static constexpr std::uint64_t bucket_lo(std::size_t idx) noexcept {
        if (idx < kHistLinearBuckets)
            return static_cast<std::uint64_t>(idx);
        const std::size_t rel = idx - kHistLinearBuckets;
        const std::size_t octave = rel / kHistSubBuckets;
        if (octave >= kHistOctaves)
            return std::uint64_t{kHistLinearBuckets} << kHistOctaves;
        const std::size_t sub = rel % kHistSubBuckets;
        const std::uint64_t base = std::uint64_t{kHistLinearBuckets} << octave;
        const std::uint64_t step = std::uint64_t{1} << octave;
        return base + static_cast<std::uint64_t>(sub) * step;
    }

    static constexpr std::uint64_t bucket_hi(std::size_t idx) noexcept {
        if (idx < kHistLinearBuckets)
            return static_cast<std::uint64_t>(idx);
        const std::size_t rel = idx - kHistLinearBuckets;
        const std::size_t octave = rel / kHistSubBuckets;
        if (octave >= kHistOctaves)
            return std::uint64_t{kHistLinearBuckets} << kHistOctaves;
        const std::uint64_t step = std::uint64_t{1} << octave;
        return bucket_lo(idx) + step - 1;
    }

    void record(std::uint64_t val_us) noexcept {
        buckets_.at(bucket_index(val_us)).fetch_add(1, std::memory_order_relaxed);
    }

    [[nodiscard]] std::array<std::uint64_t, kHistBuckets> snapshot() const noexcept {
        std::array<std::uint64_t, kHistBuckets> out{};
        for (std::size_t idx = 0; idx < kHistBuckets; ++idx)
            out.at(idx) = buckets_.at(idx).load(std::memory_order_relaxed);
        return out;
    }

    static std::uint64_t percentile_from(double quantile,
                                         const std::array<std::uint64_t, kHistBuckets>& snap,
                                         std::uint64_t max_us) noexcept {
        std::uint64_t total = 0;
        for (const auto count : snap)
            total += count;
        if (total == 0)
            return 0;
        // 0-based target rank matching sorted-array index floor(quantile * (total - 1)).
        const double rank = quantile * static_cast<double>(total - 1);
        std::uint64_t cum = 0;
        for (std::size_t idx = 0; idx < kHistBuckets; ++idx) {
            const std::uint64_t bucket_count = snap.at(idx);
            if (bucket_count == 0)
                continue;
            const std::uint64_t next_cum = cum + bucket_count;
            if (rank < static_cast<double>(next_cum)) {
                const std::uint64_t low_us = bucket_lo(idx);
                const std::uint64_t high_us =
                    (idx == kHistBuckets - 1) ? max_us : std::min(bucket_hi(idx), max_us);
                if (high_us <= low_us || bucket_count <= 1)
                    return std::min(low_us, max_us);
                const double frac =
                    (rank - static_cast<double>(cum)) / static_cast<double>(bucket_count - 1);
                const double clamped = std::clamp(frac, 0.0, 1.0);
                const auto delta = static_cast<std::uint64_t>(
                    std::llround(clamped * static_cast<double>(high_us - low_us)));
                return std::min(low_us + delta, max_us);
            }
            cum = next_cum;
        }
        return max_us;
    }

private:
    std::array<std::atomic<std::uint64_t>, kHistBuckets> buckets_{};
};

struct CycleContext {
    std::uint64_t cycle_id = 0;
    bool is_minor = false;
    bool active = false;
};

inline CycleContext& current_cycle_context() noexcept {
    thread_local CycleContext ctx{};
    return ctx;
}

inline void set_current_cycle_context(std::uint64_t cycle_id, bool is_minor) noexcept {
    auto& ctx = current_cycle_context();
    ctx.cycle_id = cycle_id;
    ctx.is_minor = is_minor;
    ctx.active = (cycle_id != 0);
}

class ScopedCycleContext {
public:
    explicit ScopedCycleContext(CycleContext next = {}) noexcept
        : prev_(current_cycle_context()) {
        auto& ctx = current_cycle_context();
        ctx.cycle_id = next.cycle_id;
        ctx.is_minor = next.is_minor;
        ctx.active = next.active && (next.cycle_id != 0);
    }
    ~ScopedCycleContext() noexcept { current_cycle_context() = prev_; }
    ScopedCycleContext(const ScopedCycleContext&) = delete;
    ScopedCycleContext& operator=(const ScopedCycleContext&) = delete;

private:
    CycleContext prev_;
};

struct PauseSummary {
    // phase == "total" pause metrics (backward compatible with #5713).
    std::uint64_t gc_pause_count = 0;
    std::uint64_t gc_pause_total_us = 0;
    std::uint64_t gc_pause_max_us = 0;
    std::uint64_t gc_pause_p50_us = 0;
    std::uint64_t gc_pause_p95_us = 0;
    std::uint64_t gc_pause_p99_us = 0;
    std::uint64_t gc_pause_p999_us = 0;

    // Combined STW metrics (phase == "total" + phase == "safepoint_timeout", #6086).
    std::uint64_t stw_count = 0;
    std::uint64_t stw_total_us = 0;
    std::uint64_t stw_max_us = 0;
    std::uint64_t stw_p50_us = 0;
    std::uint64_t stw_p95_us = 0;
    std::uint64_t stw_p99_us = 0;
    std::uint64_t stw_p999_us = 0;
    std::uint64_t stw_window_us = 0;
    std::uint64_t stw_ratio_bps = 0;

    // Per-phase breakdown.
    std::uint64_t safepoint_us = 0;
    std::uint64_t safepoint_count = 0;
    std::uint64_t safepoint_max_us = 0;
    std::uint64_t safepoint_timeout_us = 0;
    std::uint64_t safepoint_timeout_count = 0;
    std::uint64_t safepoint_timeout_max_us = 0;
    std::uint64_t roots_us = 0;
    std::uint64_t roots_count = 0;
    std::uint64_t roots_max_us = 0;
    // Issue #6089 (G5): roots sub-phase breakdown & parked-fiber skip/cache stats.
    std::uint64_t roots_init_us = 0;
    std::uint64_t roots_init_count = 0;
    std::uint64_t roots_init_max_us = 0;
    std::uint64_t roots_scan_us = 0;
    std::uint64_t roots_scan_count = 0;
    std::uint64_t roots_scan_max_us = 0;
    std::uint64_t roots_remark_us = 0;
    std::uint64_t roots_remark_count = 0;
    std::uint64_t roots_remark_max_us = 0;
    std::uint64_t roots_segments_scanned = 0;
    std::uint64_t roots_segments_skipped_clean = 0;
    std::uint64_t roots_segments_cached_reused = 0;
    std::uint64_t roots_verify_mismatch = 0;
    std::uint64_t mark_us = 0;
    std::uint64_t mark_count = 0;
    std::uint64_t mark_max_us = 0;
    std::uint64_t sweep_us = 0;
    std::uint64_t sweep_count = 0;
    std::uint64_t sweep_max_us = 0;
    std::uint64_t compact_us = 0;
    std::uint64_t compact_count = 0;
    std::uint64_t malloc_trim_us = 0;
    std::uint64_t malloc_trim_count = 0;
    std::uint64_t malloc_trim_max_us = 0;

    // Non-STW GC-related after-STW sweep metrics (#6086).
    std::uint64_t after_stw_closures_us = 0;
    std::uint64_t after_stw_closures_count = 0;
    std::uint64_t after_stw_closures_max_us = 0;
    std::uint64_t after_stw_envframes_us = 0;
    std::uint64_t after_stw_envframes_count = 0;
    std::uint64_t after_stw_envframes_max_us = 0;
    std::uint64_t after_stw_lock_us = 0;

    // Per-cycle attribution (#6086).
    std::uint64_t cycles_full = 0;
    std::uint64_t cycles_minor = 0;
    std::uint64_t cycle_slices_total = 0;
    std::uint64_t cycle_slices_max = 0;
    std::uint64_t last_cycle_id = 0;
    std::uint64_t last_cycle_slices = 0;

    std::uint64_t grow_events_over_1ms = 0;
    std::uint64_t grow_total_us = 0;
    std::uint64_t grow_max_us = 0;
};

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

struct State {
    std::atomic<std::uint64_t> gc_pause_count{0};
    std::atomic<std::uint64_t> gc_pause_total_us{0};
    std::atomic<std::uint64_t> gc_pause_max_us{0};

    std::atomic<std::uint64_t> stw_count{0};
    std::atomic<std::uint64_t> stw_total_us{0};
    std::atomic<std::uint64_t> stw_max_us{0};

    std::atomic<std::uint64_t> safepoint_us{0};
    std::atomic<std::uint64_t> safepoint_count{0};
    std::atomic<std::uint64_t> safepoint_max_us{0};
    std::atomic<std::uint64_t> safepoint_timeout_us{0};
    std::atomic<std::uint64_t> safepoint_timeout_count{0};
    std::atomic<std::uint64_t> safepoint_timeout_max_us{0};
    std::atomic<std::uint64_t> roots_us{0};
    std::atomic<std::uint64_t> roots_count{0};
    std::atomic<std::uint64_t> roots_max_us{0};
    std::atomic<std::uint64_t> roots_init_us{0};
    std::atomic<std::uint64_t> roots_init_count{0};
    std::atomic<std::uint64_t> roots_init_max_us{0};
    std::atomic<std::uint64_t> roots_scan_us{0};
    std::atomic<std::uint64_t> roots_scan_count{0};
    std::atomic<std::uint64_t> roots_scan_max_us{0};
    std::atomic<std::uint64_t> roots_remark_us{0};
    std::atomic<std::uint64_t> roots_remark_count{0};
    std::atomic<std::uint64_t> roots_remark_max_us{0};
    std::atomic<std::uint64_t> roots_segments_scanned{0};
    std::atomic<std::uint64_t> roots_segments_skipped_clean{0};
    std::atomic<std::uint64_t> roots_segments_cached_reused{0};
    std::atomic<std::uint64_t> roots_verify_mismatch{0};
    std::atomic<std::uint64_t> mark_us{0};
    std::atomic<std::uint64_t> mark_count{0};
    std::atomic<std::uint64_t> mark_max_us{0};
    std::atomic<std::uint64_t> sweep_us{0};
    std::atomic<std::uint64_t> sweep_count{0};
    std::atomic<std::uint64_t> sweep_max_us{0};
    std::atomic<std::uint64_t> compact_us{0};
    std::atomic<std::uint64_t> compact_count{0};
    std::atomic<std::uint64_t> malloc_trim_us{0};
    std::atomic<std::uint64_t> malloc_trim_count{0};
    std::atomic<std::uint64_t> malloc_trim_max_us{0};

    std::atomic<std::uint64_t> after_stw_closures_us{0};
    std::atomic<std::uint64_t> after_stw_closures_count{0};
    std::atomic<std::uint64_t> after_stw_closures_max_us{0};
    std::atomic<std::uint64_t> after_stw_envframes_us{0};
    std::atomic<std::uint64_t> after_stw_envframes_count{0};
    std::atomic<std::uint64_t> after_stw_envframes_max_us{0};
    std::atomic<std::uint64_t> after_stw_lock_us{0};

    std::atomic<std::uint64_t> cycle_seq{0};
    std::atomic<std::uint64_t> cycles_full{0};
    std::atomic<std::uint64_t> cycles_minor{0};
    std::atomic<std::uint64_t> cycle_slices_total{0};
    std::atomic<std::uint64_t> cycle_slices_max{0};
    std::atomic<std::uint64_t> last_cycle_id{0};
    std::atomic<std::uint64_t> last_cycle_slices{0};

    std::atomic<std::uint64_t> first_event_steady_us{0};
    std::atomic<std::uint64_t> last_event_steady_us{0};
    std::uint64_t process_start_steady_us = now_steady_us();

    std::atomic<std::uint64_t> grow_events_over_1ms{0};
    std::atomic<std::uint64_t> grow_total_us{0};
    std::atomic<std::uint64_t> grow_max_us{0};

    PauseHistogram pause_hist{};
    PauseHistogram stw_hist{};

    std::mutex trace_mu;
    std::FILE* trace_fp = nullptr;
    bool trace_owns_fp = false;
    std::string trace_opened_path;
};

inline State& state() noexcept {
    static State s;
    return s;
}

inline void atomic_max_u64(std::atomic<std::uint64_t>& dst, std::uint64_t val) noexcept {
    std::uint64_t cur = dst.load(std::memory_order_relaxed);
    while (val > cur && !dst.compare_exchange_weak(cur, val, std::memory_order_relaxed,
                                                   std::memory_order_relaxed)) {
    }
}

inline std::uint64_t next_cycle_id() noexcept {
    return state().cycle_seq.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline void record_cycle_completed(std::uint64_t cycle_id, bool is_minor,
                                   std::uint32_t slices) noexcept {
    auto& trace_state = state();
    if (is_minor)
        trace_state.cycles_minor.fetch_add(1, std::memory_order_relaxed);
    else
        trace_state.cycles_full.fetch_add(1, std::memory_order_relaxed);
    trace_state.cycle_slices_total.fetch_add(slices, std::memory_order_relaxed);
    atomic_max_u64(trace_state.cycle_slices_max, slices);
    trace_state.last_cycle_id.store(cycle_id, std::memory_order_relaxed);
    trace_state.last_cycle_slices.store(slices, std::memory_order_relaxed);
}

inline void record_after_stw_lock_us(std::uint64_t dur_us) noexcept {
    state().after_stw_lock_us.fetch_add(dur_us, std::memory_order_relaxed);
}

// Issue #6089 (G5): attribute roots STW time across initial snapshot,
// chunked RootScan continuation, and Remark, plus segment skip/cache stats.
enum class RootsSubPhase : std::uint8_t {
    Init = 0,
    Scan = 1,
    Remark = 2,
};

inline void record_roots_subphase(RootsSubPhase subphase, std::uint64_t dur_us) noexcept {
    auto& trace_state = state();
    if (subphase == RootsSubPhase::Init) {
        trace_state.roots_init_us.fetch_add(dur_us, std::memory_order_relaxed);
        trace_state.roots_init_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(trace_state.roots_init_max_us, dur_us);
    } else if (subphase == RootsSubPhase::Scan) {
        trace_state.roots_scan_us.fetch_add(dur_us, std::memory_order_relaxed);
        trace_state.roots_scan_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(trace_state.roots_scan_max_us, dur_us);
    } else {
        trace_state.roots_remark_us.fetch_add(dur_us, std::memory_order_relaxed);
        trace_state.roots_remark_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(trace_state.roots_remark_max_us, dur_us);
    }
}

inline void record_root_segment_stats(std::uint64_t scanned, std::uint64_t skipped_clean,
                                      std::uint64_t cached_reused) noexcept {
    auto& trace_state = state();
    if (scanned != 0)
        trace_state.roots_segments_scanned.fetch_add(scanned, std::memory_order_relaxed);
    if (skipped_clean != 0)
        trace_state.roots_segments_skipped_clean.fetch_add(skipped_clean,
                                                           std::memory_order_relaxed);
    if (cached_reused != 0)
        trace_state.roots_segments_cached_reused.fetch_add(cached_reused,
                                                           std::memory_order_relaxed);
}

inline void record_root_verify_mismatch(std::uint64_t count = 1) noexcept {
    if (count != 0)
        state().roots_verify_mismatch.fetch_add(count, std::memory_order_relaxed);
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
    const CycleContext ctx = current_cycle_context();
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
    } else if (ctx.active) {
        std::fprintf(
            fp,
            "{\"event\":\"%s\",\"phase\":\"%s\",\"source\":\"%s\",\"start_us\":%llu,"
            "\"end_us\":%llu,\"dur_us\":%llu,\"wall_start_ms\":%lld,\"wall_end_ms\":%lld,"
            "\"live\":%llu,\"freed\":%llu,\"cycle_id\":%llu,\"cycle_type\":\"%s\"}\n",
            event, phase, source, static_cast<unsigned long long>(start_us),
            static_cast<unsigned long long>(end_us), static_cast<unsigned long long>(dur_us),
            static_cast<long long>(wall_start_ms), static_cast<long long>(wall_end_ms),
            static_cast<unsigned long long>(detail_a), static_cast<unsigned long long>(detail_b),
            static_cast<unsigned long long>(ctx.cycle_id), ctx.is_minor ? "minor" : "full");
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

struct EventWindow {
    std::uint64_t start_us = 0;
    std::uint64_t end_us = 0;
};

inline void note_event_window(State& trace_state, EventWindow window) noexcept {
    if (window.start_us > 0) {
        std::uint64_t expected = 0;
        if (trace_state.first_event_steady_us.load(std::memory_order_relaxed) == 0)
            trace_state.first_event_steady_us.compare_exchange_strong(expected, window.start_us,
                                                                      std::memory_order_relaxed);
    }
    if (window.end_us > 0)
        atomic_max_u64(trace_state.last_event_steady_us, window.end_us);
}

inline void record_stw_phase(const char* phase, const char* source, std::uint64_t start_us,
                             std::uint64_t end_us, std::int64_t wall_start_ms,
                             std::int64_t wall_end_ms, std::uint64_t live = 0,
                             std::uint64_t freed = 0) noexcept {
    const std::uint64_t dur_us = end_us >= start_us ? (end_us - start_us) : 0;
    aura::perf_obs::record_gc_pause_phase(phase, dur_us);
    auto& s = state();
    note_event_window(s, EventWindow{start_us, end_us});
    if (std::strcmp(phase, "safepoint") == 0) {
        s.safepoint_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.safepoint_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.safepoint_max_us, dur_us);
    } else if (std::strcmp(phase, "safepoint_timeout") == 0) {
        s.safepoint_timeout_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.safepoint_timeout_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.safepoint_timeout_max_us, dur_us);
        s.stw_count.fetch_add(1, std::memory_order_relaxed);
        s.stw_total_us.fetch_add(dur_us, std::memory_order_relaxed);
        atomic_max_u64(s.stw_max_us, dur_us);
        s.stw_hist.record(dur_us);
    } else if (std::strcmp(phase, "roots") == 0) {
        s.roots_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.roots_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.roots_max_us, dur_us);
    } else if (std::strcmp(phase, "mark") == 0) {
        s.mark_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.mark_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.mark_max_us, dur_us);
    } else if (std::strcmp(phase, "sweep") == 0) {
        s.sweep_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.sweep_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.sweep_max_us, dur_us);
    } else if (std::strcmp(phase, "compact") == 0) {
        s.compact_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.compact_count.fetch_add(1, std::memory_order_relaxed);
    } else if (std::strcmp(phase, "malloc_trim") == 0) {
        s.malloc_trim_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.malloc_trim_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.malloc_trim_max_us, dur_us);
    } else if (std::strcmp(phase, "closures_after_stw") == 0) {
        s.after_stw_closures_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.after_stw_closures_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.after_stw_closures_max_us, dur_us);
    } else if (std::strcmp(phase, "envframes_after_stw") == 0) {
        s.after_stw_envframes_us.fetch_add(dur_us, std::memory_order_relaxed);
        s.after_stw_envframes_count.fetch_add(1, std::memory_order_relaxed);
        atomic_max_u64(s.after_stw_envframes_max_us, dur_us);
    } else if (std::strcmp(phase, "total") == 0) {
        s.gc_pause_count.fetch_add(1, std::memory_order_relaxed);
        s.gc_pause_total_us.fetch_add(dur_us, std::memory_order_relaxed);
        atomic_max_u64(s.gc_pause_max_us, dur_us);
        s.pause_hist.record(dur_us);
        s.stw_count.fetch_add(1, std::memory_order_relaxed);
        s.stw_total_us.fetch_add(dur_us, std::memory_order_relaxed);
        atomic_max_u64(s.stw_max_us, dur_us);
        s.stw_hist.record(dur_us);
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
    out.stw_count = s.stw_count.load(std::memory_order_relaxed);
    out.stw_total_us = s.stw_total_us.load(std::memory_order_relaxed);
    out.stw_max_us = s.stw_max_us.load(std::memory_order_relaxed);

    out.safepoint_us = s.safepoint_us.load(std::memory_order_relaxed);
    out.safepoint_count = s.safepoint_count.load(std::memory_order_relaxed);
    out.safepoint_max_us = s.safepoint_max_us.load(std::memory_order_relaxed);
    out.safepoint_timeout_us = s.safepoint_timeout_us.load(std::memory_order_relaxed);
    out.safepoint_timeout_count = s.safepoint_timeout_count.load(std::memory_order_relaxed);
    out.safepoint_timeout_max_us = s.safepoint_timeout_max_us.load(std::memory_order_relaxed);
    out.roots_us = s.roots_us.load(std::memory_order_relaxed);
    out.roots_count = s.roots_count.load(std::memory_order_relaxed);
    out.roots_max_us = s.roots_max_us.load(std::memory_order_relaxed);
    out.roots_init_us = s.roots_init_us.load(std::memory_order_relaxed);
    out.roots_init_count = s.roots_init_count.load(std::memory_order_relaxed);
    out.roots_init_max_us = s.roots_init_max_us.load(std::memory_order_relaxed);
    out.roots_scan_us = s.roots_scan_us.load(std::memory_order_relaxed);
    out.roots_scan_count = s.roots_scan_count.load(std::memory_order_relaxed);
    out.roots_scan_max_us = s.roots_scan_max_us.load(std::memory_order_relaxed);
    out.roots_remark_us = s.roots_remark_us.load(std::memory_order_relaxed);
    out.roots_remark_count = s.roots_remark_count.load(std::memory_order_relaxed);
    out.roots_remark_max_us = s.roots_remark_max_us.load(std::memory_order_relaxed);
    out.roots_segments_scanned = s.roots_segments_scanned.load(std::memory_order_relaxed);
    out.roots_segments_skipped_clean =
        s.roots_segments_skipped_clean.load(std::memory_order_relaxed);
    out.roots_segments_cached_reused =
        s.roots_segments_cached_reused.load(std::memory_order_relaxed);
    out.roots_verify_mismatch = s.roots_verify_mismatch.load(std::memory_order_relaxed);
    out.mark_us = s.mark_us.load(std::memory_order_relaxed);
    out.mark_count = s.mark_count.load(std::memory_order_relaxed);
    out.mark_max_us = s.mark_max_us.load(std::memory_order_relaxed);
    out.sweep_us = s.sweep_us.load(std::memory_order_relaxed);
    out.sweep_count = s.sweep_count.load(std::memory_order_relaxed);
    out.sweep_max_us = s.sweep_max_us.load(std::memory_order_relaxed);
    out.compact_us = s.compact_us.load(std::memory_order_relaxed);
    out.compact_count = s.compact_count.load(std::memory_order_relaxed);
    out.malloc_trim_us = s.malloc_trim_us.load(std::memory_order_relaxed);
    out.malloc_trim_count = s.malloc_trim_count.load(std::memory_order_relaxed);
    out.malloc_trim_max_us = s.malloc_trim_max_us.load(std::memory_order_relaxed);

    out.after_stw_closures_us = s.after_stw_closures_us.load(std::memory_order_relaxed);
    out.after_stw_closures_count = s.after_stw_closures_count.load(std::memory_order_relaxed);
    out.after_stw_closures_max_us = s.after_stw_closures_max_us.load(std::memory_order_relaxed);
    out.after_stw_envframes_us = s.after_stw_envframes_us.load(std::memory_order_relaxed);
    out.after_stw_envframes_count = s.after_stw_envframes_count.load(std::memory_order_relaxed);
    out.after_stw_envframes_max_us = s.after_stw_envframes_max_us.load(std::memory_order_relaxed);
    out.after_stw_lock_us = s.after_stw_lock_us.load(std::memory_order_relaxed);

    out.cycles_full = s.cycles_full.load(std::memory_order_relaxed);
    out.cycles_minor = s.cycles_minor.load(std::memory_order_relaxed);
    out.cycle_slices_total = s.cycle_slices_total.load(std::memory_order_relaxed);
    out.cycle_slices_max = s.cycle_slices_max.load(std::memory_order_relaxed);
    out.last_cycle_id = s.last_cycle_id.load(std::memory_order_relaxed);
    out.last_cycle_slices = s.last_cycle_slices.load(std::memory_order_relaxed);

    out.grow_events_over_1ms = s.grow_events_over_1ms.load(std::memory_order_relaxed);
    out.grow_total_us = s.grow_total_us.load(std::memory_order_relaxed);
    out.grow_max_us = s.grow_max_us.load(std::memory_order_relaxed);

    const std::uint64_t first_us = s.first_event_steady_us.load(std::memory_order_relaxed);
    const std::uint64_t last_us = s.last_event_steady_us.load(std::memory_order_relaxed);
    const std::uint64_t now_us = now_steady_us();
    if (first_us > 0 && last_us > first_us) {
        out.stw_window_us = last_us - first_us;
    } else if (now_us > s.process_start_steady_us) {
        out.stw_window_us = now_us - s.process_start_steady_us;
    }
    if (out.stw_window_us > 0) {
        out.stw_ratio_bps = (out.stw_total_us * 10000ull) / out.stw_window_us;
    }

    const auto p_snap = s.pause_hist.snapshot();
    out.gc_pause_p50_us = PauseHistogram::percentile_from(0.50, p_snap, out.gc_pause_max_us);
    out.gc_pause_p95_us = PauseHistogram::percentile_from(0.95, p_snap, out.gc_pause_max_us);
    out.gc_pause_p99_us = PauseHistogram::percentile_from(0.99, p_snap, out.gc_pause_max_us);
    out.gc_pause_p999_us = PauseHistogram::percentile_from(0.999, p_snap, out.gc_pause_max_us);

    const auto stw_snap = s.stw_hist.snapshot();
    out.stw_p50_us = PauseHistogram::percentile_from(0.50, stw_snap, out.stw_max_us);
    out.stw_p95_us = PauseHistogram::percentile_from(0.95, stw_snap, out.stw_max_us);
    out.stw_p99_us = PauseHistogram::percentile_from(0.99, stw_snap, out.stw_max_us);
    out.stw_p999_us = PauseHistogram::percentile_from(0.999, stw_snap, out.stw_max_us);

    return out;
}

} // namespace aura::gc_trace

#endif
