// @category: unit
// @reason: Issue #6289 / #6297 — PEP 848-style sticky young/old duty-cycle decisions.

#include "test_harness.hpp"

#include "compiler/sticky_duty_cycle.hh"

#include <cstring>
#include <print>

namespace {

using aura::gc_sticky::CycleKind;
using aura::gc_sticky::decide_cycle;
using aura::gc_sticky::DutyCycleInput;
using aura::gc_sticky::kClosureFullThreshold;
using aura::gc_sticky::kDutyMaxMinorStreak;
using aura::gc_sticky::kHighCardDirtyBps;
using aura::gc_sticky::kLegacyMaxMinorStreak;
using aura::test::g_failed;
using aura::test::g_passed;

DutyCycleInput base_ok() {
    DutyCycleInput in;
    in.sticky_valid = true;
    in.minor_streak = 0;
    in.new_live_pairs = 8000;
    in.old_live_pairs = 1000;
    return in;
}

void ac_forced_and_pressure() {
    std::println("\n--- forced / pressure gates ---");
    {
        auto in = base_ok();
        in.sticky_valid = false;
        CHECK(decide_cycle(in).kind == CycleKind::Major, "invalid sticky -> major");
    }
    {
        auto in = base_ok();
        in.force_full = true;
        CHECK(decide_cycle(in).kind == CycleKind::Major, "force_full -> major");
    }
    {
        auto in = base_ok();
        in.verify_mode = true;
        CHECK(decide_cycle(in).kind == CycleKind::Major, "verify_mode -> major");
    }
    {
        auto in = base_ok();
        in.card_overflow = true;
        const auto d = decide_cycle(in);
        CHECK(d.kind == CycleKind::Major, "card_overflow -> major");
        CHECK(std::strcmp(d.reason, "card-overflow") == 0, "overflow reason");
    }
    {
        auto in = base_ok();
        in.closure_allocs = kClosureFullThreshold;
        CHECK(decide_cycle(in).kind == CycleKind::Major, "closure pressure -> major");
    }
    {
        auto in = base_ok();
        in.card_dirty_bps = kHighCardDirtyBps;
        CHECK(decide_cycle(in).kind == CycleKind::Major, "dirty saturated -> major");
    }
}

void ac_young_heavy_minor() {
    std::println("\n--- young-heavy prefers minor ---");
    auto in = base_ok();
    in.minor_streak = 3;
    const auto d = decide_cycle(in);
    CHECK(d.kind == CycleKind::Minor, "young-heavy streak 3 still minor");
}

void ac_old_dominated_major() {
    std::println("\n--- old-dominated adapts major interval by reclaim feedback (#6297) ---");
    // Unknown or zero old-gen reclaim stretches toward legacy streak cap (8).
    {
        auto in = base_ok();
        in.new_live_pairs = 1000;
        in.old_live_pairs = 9000; // old > new * 3
        in.minor_streak = 1;
        CHECK(decide_cycle(in).kind == CycleKind::Minor,
              "old-dominated with unknown reclaim stays minor at streak 1");
        in.last_major_old_reclaim_known = true;
        in.last_major_old_reclaim_bps = 0;
        in.minor_streak = kLegacyMaxMinorStreak - 1;
        CHECK(decide_cycle(in).kind == CycleKind::Minor,
              "old-dominated with 0 reclaim stays minor below legacy streak");
        in.minor_streak = kLegacyMaxMinorStreak;
        const auto d = decide_cycle(in);
        CHECK(d.kind == CycleKind::Major,
              "old-dominated with 0 reclaim triggers major at legacy streak");
        CHECK(std::strcmp(d.reason, "old-dominated") == 0, "old-dominated reason");
    }
    // High reclaim (>= 18%) allows major after one minor.
    {
        auto in = base_ok();
        in.new_live_pairs = 1000;
        in.old_live_pairs = 9000; // old > new * 3
        in.last_major_old_reclaim_known = true;
        in.last_major_old_reclaim_bps = 2000;
        in.minor_streak = 0;
        CHECK(decide_cycle(in).kind == CycleKind::Minor, "first cycle still minor");
        in.minor_streak = 1;
        const auto d = decide_cycle(in);
        CHECK(d.kind == CycleKind::Major,
              "old-dominated with high reclaim after one minor -> major");
        CHECK(std::strcmp(d.reason, "old-dominated") == 0, "old-dominated reason");
    }
}

void ac_duty_streak_cap() {
    std::println("\n--- duty streak cap ---");
    auto in = base_ok();
    in.minor_streak = kDutyMaxMinorStreak;
    CHECK(decide_cycle(in).kind == CycleKind::Major, "duty streak cap -> major");
}

} // namespace

int run_test_sticky_duty_cycle() {
    std::println("=== Issue #6289: sticky young/old duty-cycle ===");
    ac_forced_and_pressure();
    ac_young_heavy_minor();
    ac_old_dominated_major();
    ac_duty_streak_cap();
    std::println("=== Passed: {}, Failed: {} ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_sticky_duty_cycle();
}
#endif
