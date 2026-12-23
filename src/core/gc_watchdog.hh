#include "core/scale_constants.hh"
// gc_watchdog.hh - Issue #6139: bounded progress watchdog for safepoint and
// incremental GC stalls (#6097 class). Tracking is a few relaxed atomics on
// cold/wait paths; poll() only formats/prints once per stall episode and can
// fail-close under AURA_GC_WATCHDOG_FAIL=1 for test builds.
#pragma once
#include "core/runtime_config.hh"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <print>

#if defined(__GNUC__) || defined(__clang__)
extern "C" void aura_dump_fiber_states() __attribute__((weak));
#endif

namespace aura::gc_watchdog {

struct WatchdogCounters {
    std::uint64_t allocs_since_reclaim = 0;
    std::uint64_t cycles_total = 0;
};

inline std::atomic<std::uint64_t>& last_safepoint_us() noexcept {
    static std::atomic<std::uint64_t> value{0};
    return value;
}

inline std::atomic<std::uint64_t>& last_progress_us() noexcept {
    static std::atomic<std::uint64_t> value{0};
    return value;
}

inline std::atomic<std::uint64_t>& active_cycle_id() noexcept {
    static std::atomic<std::uint64_t> value{0};
    return value;
}

inline std::atomic<std::uint64_t>& stalls_total() noexcept {
    static std::atomic<std::uint64_t> value{0};
    return value;
}

inline std::atomic<bool>& dump_emitted() noexcept {
    static std::atomic<bool> value{false};
    return value;
}

[[nodiscard]] inline std::uint64_t now_us() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                          std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

[[nodiscard]] inline std::uint64_t threshold_us() noexcept {
    const auto configured = ::aura::config::size(::aura::config::Key::AURA_GC_WATCHDOG_MS);
    const std::uint64_t threshold_millis =
        configured != 0 ? configured : ::aura::scale::kTwoThousand;
    return threshold_millis * ::aura::scale::kThousand;
}

[[nodiscard]] inline bool fail_on_stall() noexcept {
    return ::aura::config::flag(::aura::config::Key::AURA_GC_WATCHDOG_FAIL);
}

inline void note_safepoint(std::uint64_t now_us_value = 0) noexcept {
    const auto timestamp = now_us_value != 0 ? now_us_value : now_us();
    last_safepoint_us().store(timestamp, std::memory_order_relaxed);
}

inline void note_cycle_start(std::uint64_t cycle_id) noexcept {
    const auto timestamp = now_us();
    active_cycle_id().store(cycle_id != 0 ? cycle_id : 1, std::memory_order_release);
    last_progress_us().store(timestamp, std::memory_order_release);
    dump_emitted().store(false, std::memory_order_release);
}

inline void note_progress(std::uint64_t now_us_value = 0) noexcept {
    const auto timestamp = now_us_value != 0 ? now_us_value : now_us();
    last_progress_us().store(timestamp, std::memory_order_relaxed);
    dump_emitted().store(false, std::memory_order_release);
}

inline void note_cycle_end() noexcept {
    active_cycle_id().store(0, std::memory_order_release);
    dump_emitted().store(false, std::memory_order_release);
}

// Returns true exactly when a new stall diagnostic was emitted. The caller
// passes its last observed phase/allocation/cycle counters for attribution.
inline bool poll(std::uint8_t phase, const WatchdogCounters& counters,
                 std::uint64_t now_us_override = 0) noexcept {
    const std::uint64_t now_timestamp = now_us_override != 0 ? now_us_override : now_us();
    const std::uint64_t last_safepoint = last_safepoint_us().load(std::memory_order_relaxed);
    const std::uint64_t last_progress = last_progress_us().load(std::memory_order_relaxed);
    const std::uint64_t cycle = active_cycle_id().load(std::memory_order_acquire);
    if (cycle == 0 || last_progress == 0)
        return false;
    const std::uint64_t limit = threshold_us();
    if (now_timestamp <= last_progress || now_timestamp - last_progress < limit)
        return false;
    if (dump_emitted().exchange(true, std::memory_order_acq_rel))
        return false;
    stalls_total().fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t safepoint_age =
        last_safepoint != 0 && now_timestamp >= last_safepoint ? now_timestamp - last_safepoint : 0;
    std::println(stderr,
                 "GC_WATCHDOG: no GC progress for {} us (threshold {} us): cycle={} phase={} "
                 "allocs_since_reclaim={} cycles={} last_safepoint_ago_us={}",
                 now_timestamp - last_progress, limit, cycle, static_cast<unsigned>(phase),
                 counters.allocs_since_reclaim, counters.cycles_total, safepoint_age);
#if defined(__GNUC__) || defined(__clang__)
    if (aura_dump_fiber_states != nullptr)
        aura_dump_fiber_states();
#endif
    if (fail_on_stall())
        std::_Exit(86);
    return true;
}

inline void reset_for_test() noexcept {
    last_safepoint_us().store(0, std::memory_order_relaxed);
    last_progress_us().store(0, std::memory_order_relaxed);
    active_cycle_id().store(0, std::memory_order_release);
    stalls_total().store(0, std::memory_order_relaxed);
    dump_emitted().store(false, std::memory_order_release);
}

} // namespace aura::gc_watchdog
