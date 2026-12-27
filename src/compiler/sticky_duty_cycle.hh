#pragma once

// Issue #6289: PEP 848-style young/old duty-cycle for sticky minor vs incremental
// major. Replaces the hard `kStickyMaxMinorStreak = 8` gate with a budget that
// alternates young-focused minor cycles and incremental majors based on live
// mix and remembered-set pressure. Object ids stay stable (non-moving).

#include "core/runtime_config.hh"
#include "core/scale_constants.hh"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace aura::gc_sticky {

enum class CycleKind : std::uint8_t { Minor = 0, Major = 1 };

struct DutyCycleInput {
    std::uint32_t minor_streak = 0;
    std::uint64_t new_live_pairs = 0;
    std::uint64_t old_live_pairs = 0;
    std::uint64_t card_dirty_bps = 0; // dirty_cards * 10000 / total_cards
    std::uint64_t closure_allocs = 0;
    bool sticky_valid = false;
    bool card_overflow = false;
    bool force_full = false;
    bool verify_mode = false;
    // Issue #6297: fraction of the old generation the previous major actually
    // reclaimed, in basis points. Unknown until the first major completes.
    std::uint64_t last_major_old_reclaim_bps = 0;
    bool last_major_old_reclaim_known = false;
};

struct DutyCycleDecision {
    CycleKind kind = CycleKind::Major;
    const char* reason = "default-major";
};

[[nodiscard]] inline bool duty_cycle_enabled() noexcept {
    static const bool armed = []() -> bool {
        const char* raw_val = ::aura::config::raw(::aura::config::Key::AURA_GC_DUTY_CYCLE);
        if (raw_val == nullptr || raw_val[0] == '\0')
            return true;
        const std::string_view setting(raw_val);
        return setting != "0" && setting != "off" && setting != "OFF" && setting != "false" &&
               setting != "FALSE";
    }();
    return armed;
}

// Legacy hard gates kept for AURA_GC_DUTY_CYCLE=0 and as absolute safety caps.
inline constexpr std::uint32_t kLegacyMaxMinorStreak = 8;
inline constexpr std::uint32_t kClosureFullThreshold = 2048;
inline constexpr std::uint64_t kHighCardDirtyBps = 2500; // 25%
// After this many minors, require a major even under low dirty (PEP 848
// "do not postpone old collection forever").
inline constexpr std::uint32_t kDutyMaxMinorStreak = 12;
// Target: majors should claim at least ~1/(1+kYoungBias) of cycles when the
// old live set dominates. young_bias=3 => prefer ~75% minor when young-heavy.
inline constexpr std::uint32_t kYoungBias = 3;

[[nodiscard]] inline DutyCycleDecision decide_cycle(const DutyCycleInput& in) noexcept {
    if (!in.sticky_valid || in.verify_mode || in.force_full) {
        return {CycleKind::Major, "forced-or-invalid"};
    }
    if (in.card_overflow) {
        return {CycleKind::Major, "card-overflow"};
    }
    if (in.closure_allocs >= kClosureFullThreshold) {
        return {CycleKind::Major, "closure-pressure"};
    }
    if (in.card_dirty_bps >= kHighCardDirtyBps) {
        return {CycleKind::Major, "card-dirty-saturated"};
    }

    if (!duty_cycle_enabled()) {
        if (in.minor_streak >= kLegacyMaxMinorStreak)
            return {CycleKind::Major, "legacy-streak-cap"};
        return {CycleKind::Minor, "legacy-minor"};
    }

    if (in.minor_streak >= kDutyMaxMinorStreak) {
        return {CycleKind::Major, "duty-streak-cap"};
    }

    const std::uint64_t total_live = in.new_live_pairs + in.old_live_pairs;
    if (total_live > 0 && in.old_live_pairs > in.new_live_pairs * kYoungBias) {
        // Issue #6297: an old-dominated heap is not necessarily an old heap
        // with garbage. Sticky workloads keep a long-lived old generation, so
        // "major after every minor" rescans it for almost no reclaim.
        // Space majors by how much old data the previous major actually freed:
        // little reclaim stretches the gap toward the legacy streak of 8;
        // reclaim of >= 18% allows a major after one minor.
        // Card-dirty, closure pressure and the streak cap of 12 still apply.
        std::uint32_t need = kLegacyMaxMinorStreak;
        if (!in.last_major_old_reclaim_known) {
            // No major has measured this old-gen scale yet; probe once after
            // kYoungBias + 1 minors so duty-cycle feedback calibrates promptly.
            need = kYoungBias + 1;
        } else if (in.last_major_old_reclaim_bps > 0) {
            constexpr std::uint64_t kHighOldReclaimBps = 1800;
            const std::uint64_t bps = std::min(in.last_major_old_reclaim_bps, kHighOldReclaimBps);
            const std::uint32_t span = kLegacyMaxMinorStreak - 1;
            need = kLegacyMaxMinorStreak -
                   static_cast<std::uint32_t>((bps * span) / kHighOldReclaimBps);
            if (need < 1)
                need = 1;
        }
        if (in.minor_streak >= need)
            return {CycleKind::Major, "old-dominated"};
    }

    // Young-heavy or unknown mix: allow minor until streak / dirty gates fire.
    return {CycleKind::Minor, "duty-minor"};
}

[[nodiscard]] inline bool prefer_minor(const DutyCycleInput& in) noexcept {
    return decide_cycle(in).kind == CycleKind::Minor;
}

} // namespace aura::gc_sticky
