// @category: unit
// @reason: Issue #6292 — Iso-style zero-promote request-arena isolation predicate.

#include "test_harness.hpp"

#include "core/request_arena.hh"

#include <print>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.compiler.evaluator;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::EvalValue;
using aura::compiler::types::make_float;
using aura::compiler::types::make_int;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

void force_completed_cycle(Evaluator& ev) {
    const auto before = ev.inc_gc_cycles_total();
    for (int step = 0; step < 50000; ++step) {
        (void)ev.reclaim_tw_step_incremental(-1, 0);
        if (ev.inc_gc_cycles_total() > before)
            return;
    }
    CHECK(false, "forced incremental cycle did not complete");
}

// #6292 isolation invariant: once a zero-promote request frame has been
// popped, none of its bump slots may be kept alive by the global mark.
void ac_zero_promote_request_leaves_no_global_roots() {
    std::println("\n--- zero-promote request leaves no global roots ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    force_completed_cycle(ev);
    force_completed_cycle(ev);
    const auto isolated_before = aura::req_arena::snapshot_stats().arena_isolated_reclaims;

    auto* frame = ev.enter_request_arena();
    CHECK(frame != nullptr, "request arena frame entered");
    if (frame == nullptr)
        return;
    std::vector<std::size_t> ids;
    bool owned = true;
    for (int i = 0; i < 64; ++i) {
        const auto pid = ev.mint_pair(make_int(i), make_float(100.0 + i), false);
        ids.push_back(pid);
        owned = owned && ev.arena_owner_for_pair(pid) != 0;
    }
    CHECK(owned, "request pairs are arena-owned while the frame is live");
    (void)ev.exit_request_arena(frame, make_void());
    const auto isolated_after = aura::req_arena::snapshot_stats().arena_isolated_reclaims;
    CHECK(isolated_after == isolated_before + 1,
          "zero-promote request exit counts one isolated reclaim");

    std::size_t still_owned = 0;
    for (const auto id : ids)
        still_owned += ev.arena_owner_for_pair(id) != 0 ? 1 : 0;
    CHECK(still_owned == 0, "popped zero-promote frame leaves no arena-owned slots");

    force_completed_cycle(ev);
    std::size_t resurrected = 0;
    for (const auto id : ids) {
        // Reclaimed: either on the pair freelist or dropped by tail trim.
        const bool freed = id >= ev.pairs().size() || ev.pairs().slot_on_freelist(id);
        resurrected += freed ? 0 : 1;
    }
    std::println("  zero-promote slots retained after GC: {}", resurrected);
    CHECK(resurrected == 0, "global GC does not keep popped zero-promote slots alive");
}

// A promoted result stays reachable through the global heap after exit.
void ac_promoted_request_result_survives() {
    std::println("\n--- promoted request result survives ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    force_completed_cycle(ev);
    auto* frame = ev.enter_request_arena();
    CHECK(frame != nullptr, "request arena frame entered");
    if (frame == nullptr)
        return;
    const auto pid = ev.mint_pair(make_int(6292), make_int(6293), false);
    std::vector<EvalValue> roots;
    roots.push_back(ev.exit_request_arena(frame, aura::compiler::types::make_pair(pid)));
    const Evaluator::TwVecPin pin(roots);
    force_completed_cycle(ev);
    CHECK(aura::compiler::types::is_pair(roots[0]), "promoted result is a pair");
    const auto rid = static_cast<std::size_t>(static_cast<std::uint64_t>(roots[0].val) >> 6);
    CHECK(rid < ev.pairs().size() && !ev.pairs().slot_on_freelist(rid),
          "promoted pair survives the global GC");
    CHECK(ev.arena_owner_for_pair(rid) == 0, "promoted pair moved to the shared heap");
}

void ac_isolation_predicate() {
    std::println("\n--- isolation predicate ---");
    CHECK(aura::req_arena::frame_was_isolated_reclaim(10, 0), "alloc>0 promote==0 is isolated");
    CHECK(!aura::req_arena::frame_was_isolated_reclaim(0, 0),
          "empty frame is not isolated reclaim");
    CHECK(!aura::req_arena::frame_was_isolated_reclaim(10, 1), "any promote breaks isolation");
}

void ac_isolated_counter_on_pop() {
    std::println("\n--- isolated reclaim counter on zero-promote pop ---");
    const auto before = aura::req_arena::snapshot_stats().arena_isolated_reclaims;
    auto* frame = aura::req_arena::push_frame();
    CHECK(frame != nullptr, "push_frame succeeds");
    frame->alloc_objs = 32;
    frame->alloc_bytes = 256;
    frame->promoted_objs = 0;
    aura::req_arena::finish_and_pop_frame(frame, /*reclaimed_objs=*/32, /*promote_dur_us=*/0);
    const auto after = aura::req_arena::snapshot_stats().arena_isolated_reclaims;
    CHECK(after == before + 1, "zero-promote pop increments arena_isolated_reclaims");

    const auto before2 = after;
    auto* frame2 = aura::req_arena::push_frame();
    CHECK(frame2 != nullptr, "second push_frame succeeds");
    frame2->alloc_objs = 16;
    frame2->promoted_objs = 2;
    aura::req_arena::finish_and_pop_frame(frame2, /*reclaimed_objs=*/14, /*promote_dur_us=*/1);
    const auto after2 = aura::req_arena::snapshot_stats().arena_isolated_reclaims;
    CHECK(after2 == before2, "promote>0 pop does not increment isolated reclaim");
}

} // namespace

int run_test_request_arena_isolation() {
    std::println("=== Issue #6292: request-arena Iso isolation ===");
    ac_isolation_predicate();
    ac_isolated_counter_on_pop();
    ac_zero_promote_request_leaves_no_global_roots();
    ac_promoted_request_result_survives();
    std::println("=== Passed: {}, Failed: {} ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_request_arena_isolation();
}
#endif
