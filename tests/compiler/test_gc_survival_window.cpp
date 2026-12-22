// @category: unit
// @reason: Issue #6162 — high-survival build-up reclaim window expansion is
// bounded by heap-budget/RSS/closure guards and preserves burst/normal caps.

#include "core/heap_budget.hh" // Issue #6162: pressure latch guard
#include "test_harness.hpp"

#include <cstdint>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {
using aura::compiler::CompilerService;
using aura::test::g_failed;
using aura::test::g_passed;
} // namespace

int main() {
    // 1. High-survival build-up: live/2 window target, also at millions live.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.note_live_set_for_reclaim_trigger(100000, /*mints_since_mark=*/10000,
                                             /*dead_high_water=*/0);
        const auto trig = ev.file_heap_allocs_trigger_for_test();
        CHECK(trig == 50000,
              "6162: high-survival build-up expands to live/2 (got " + std::to_string(trig) + ")");
        ev.note_live_set_for_reclaim_trigger(100000000, /*mints_since_mark=*/1000,
                                             /*dead_high_water=*/0);
        const auto big = ev.file_heap_allocs_trigger_for_test();
        CHECK(big == 50000000,
              "6162: high-survival ceiling scales to live/2 (got " + std::to_string(big) + ")");
        CHECK(big > 100000000 / 4, "6162: high-survival window exceeds old live/4 burst cap");
    }

    // 2. High dead-slot share keeps the existing live/8 scaling.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.note_live_set_for_reclaim_trigger(100000, 10000, /*dead_high_water=*/30000);
        CHECK(ev.file_heap_allocs_trigger_for_test() == 130000 / 8 + 128,
              "6162: dead ratio >=25% keeps existing window");
    }

    // 3. Low allocation survival (mints > live) does not expand.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.note_live_set_for_reclaim_trigger(100000, /*mints_since_mark=*/150000, 0);
        CHECK(ev.file_heap_allocs_trigger_for_test() == 100000 / 8 + 128,
              "6162: low survival mints keep existing window");
    }

    // 4. Closure churn vetoes high-survival expansion.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        for (int i = 0; i < 256; ++i)
            ev.note_tw_closure_alloc();
        ev.note_live_set_for_reclaim_trigger(100000, 10000, 0);
        CHECK(ev.file_heap_allocs_trigger_for_test() < 50000,
              "6162: closure churn keeps a smaller window");
    }

    // 5. Allocation-failure / pressure latch restores existing policy.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        aura::heap_budget::note_allocation_failure();
        ev.note_live_set_for_reclaim_trigger(100000, 10000, 0);
        const auto trig = ev.file_heap_allocs_trigger_for_test();
        aura::heap_budget::clear_allocation_failure_latch();
        CHECK(trig < 50000, "6162: allocation pressure prevents high-survival expansion (got " +
                                std::to_string(trig) + ")");
        CHECK(trig >= 128, "6162: floor contract holds under pressure");
    }

    std::println("test_gc_survival_window_6162: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
