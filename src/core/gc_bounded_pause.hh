#pragma once

// Issue #6294: Bosque-inspired bounded-pause / constant-overhead targets for
// Aura's incremental collector. Aura cannot adopt Bosque's language
// restrictions; it *can* keep slice budgets and barrier buffers explicitly
// capped so an incremental cycle cannot silently become an unbounded STW.

#include "core/runtime_config.hh"
#include "core/scale_constants.hh"

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace aura::gc_bounded {

// Soft grace: debug/contract builds may flag a slice that exceeds
// AURA_GC_SLICE_US * kSliceGraceNumer / kSliceGraceDenom. Production never
// aborts the mutator on the hot path for an overrun; it records an anomaly.
inline constexpr std::uint64_t kSliceGraceNumer = 3;
inline constexpr std::uint64_t kSliceGraceDenom = 2; // 1.5x

// Absolute floor/ceiling mirrored from the slice env clamp used by the
// incremental driver (keep in sync with evaluator_gc.cpp).
inline constexpr std::uint64_t kSliceFloorUs = 200;
inline constexpr std::uint64_t kSliceCeilUs = 10000;

[[nodiscard]] inline std::uint64_t clamp_slice_us(std::uint64_t raw) noexcept {
    return std::clamp(raw, kSliceFloorUs, kSliceCeilUs);
}

[[nodiscard]] inline std::uint64_t slice_grace_deadline_us(std::uint64_t budget_us) noexcept {
    const std::uint64_t budget = clamp_slice_us(budget_us == 0 ? 8000 : budget_us);
    return (budget * kSliceGraceNumer) / kSliceGraceDenom;
}

[[nodiscard]] inline bool slice_over_grace(std::uint64_t elapsed_us,
                                           std::uint64_t budget_us) noexcept {
    return elapsed_us > slice_grace_deadline_us(budget_us);
}

// Count of incremental slices whose collector CPU time exceeded
// budget * 1.5 (#6294). Observability only; never aborts.
inline std::atomic<std::uint64_t>& slice_grace_anomalies() noexcept {
    static std::atomic<std::uint64_t> counter{0};
    return counter;
}

} // namespace aura::gc_bounded
