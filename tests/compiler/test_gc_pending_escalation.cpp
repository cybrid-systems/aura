// @category: unit
// @reason: Issue #5930 — while an incremental cycle is active, a stood-down
// collector's process-global pending request was served with exactly one
// bounded slice per safepoint. A sibling body that keeps running makes every
// slice stand down or leaves the cycle open, so the request can be pinned at
// one slice forever and the cycle never finishes. There was no escalation
// path from "one slice" to a bounded burst.
//
//   AC1: consecutive pending attempts past the threshold run a bounded burst
//        of slices in the same safepoint (still slices, not a full tw_reclaim).
//   AC2: the burst is bounded and the cycle completes.
//   AC3: the streak (and its byte origin) resets once the cycle is inactive.
//   AC4: byte growth while the request waits also escalates.

#include "test_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <print>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" void aura_gc_note_pending_reclaim() noexcept;
extern "C" void aura_gc_clear_pending_reclaim() noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::EvalValue;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

std::vector<EvalValue> make_live_spine(Evaluator& ev, int n) {
    std::vector<EvalValue> head{make_void()};
    for (int i = 0; i < n; ++i) {
        const auto id = ev.mint_pair(make_int(i), head[0], false);
        head[0] = make_pair(id);
    }
    return head;
}

void ac5930_pending_escalates_to_a_burst() {
    std::println("\n--- #5930 AC1/AC2: a waiting request escalates to a burst ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    aura::config::reload();
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 900'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    // Start an incremental cycle; the live spine keeps it open.
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5930: the cycle is open");
    std::uint64_t first_delta = 0;
    std::uint64_t burst_delta = 0;
    int calls = 0;
    // #5930: bound the loop by wall time, not by a fixed call count. Each
    // slice is a fixed 200us budget, so a slower/loaded runner scans fewer
    // pairs per slice and needs more slices (and therefore calls) to finish
    // the same 900k-pair cycle; the old 12-call cap flaked on the CI runner
    // (idle box: 5 calls / 64 slices).
    constexpr auto kDeadline = std::chrono::seconds(30);
    const auto start = std::chrono::steady_clock::now();
    while (ev.inc_gc_active_probe() && std::chrono::steady_clock::now() - start < kDeadline) {
        aura_gc_note_pending_reclaim();
        const auto before = ev.inc_gc_slices_total();
        ev.maybe_reclaim_tw_unreachable();
        const auto delta = ev.inc_gc_slices_total() - before;
        ++calls;
        if (calls == 1)
            first_delta = delta;
        if (calls == 4)
            burst_delta = delta;
        std::println("5930 call {} delta={} streak={} open={}", calls, delta,
                     ev.inc_pending_slice_streak_probe(), ev.inc_gc_active_probe() ? 1 : 0);
    }
    CHECK(calls >= 4, "5930: the request was retried at least four times");
    CHECK(burst_delta > first_delta,
          "5930: the escalation attempt advances more slices than the first");
    CHECK(burst_delta >= 4, "5930: the burst is more than a single slice");
    CHECK(!ev.inc_gc_active_probe(), "5930: the cycle eventually completes");
    CHECK(ev.inc_pending_slice_streak_probe() == 0,
          "5930: the streak resets once the cycle is inactive");
    CHECK(!aura_gc_pending_reclaim(), "5930: the served request is cleared");
    aura_gc_clear_pending_reclaim();
}

void ac5930_byte_growth_escalates() {
    std::println("\n--- #5930 AC4: 8 MiB growth escalates a waiting request ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    aura::config::reload();
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 900'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5930: the cycle is open");

    // First pending attempt records the origin and takes one slice.
    aura_gc_note_pending_reclaim();
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_pending_slice_streak_probe() == 1, "5930: the first attempt starts the streak");

    // Grow the window by > 8 MiB without reaching the streak threshold.
    for (int i = 0; i < 40; ++i) {
        std::vector<EvalValue> elems(32768, make_int(i)); // ~512 KiB each
        (void)ev.mint_vector(std::move(elems), false);
    }
    aura_gc_note_pending_reclaim();
    const auto before = ev.inc_gc_slices_total();
    ev.maybe_reclaim_tw_unreachable();
    const auto delta = ev.inc_gc_slices_total() - before;
    std::println("5930 byte-growth delta={} streak={}", delta, ev.inc_pending_slice_streak_probe());
    CHECK(delta >= 4, "5930: byte growth alone triggers the bounded burst");
    aura_gc_clear_pending_reclaim();
}

} // namespace

int run_test_gc_pending_escalation() {
    std::println("=== Issue #5930: pending reclaim escalation ===");
    ac5930_pending_escalates_to_a_burst();
    ac5930_byte_growth_escalates();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_pending_escalation();
}
#endif
