// @category: unit
// @reason: Issue #5926 — an active incremental cycle advanced only on object
// counts (and closures). A workload of a few very large values (>= 256 KiB
// each) never reaches the 4096-object stride, so the cycle stalls while RSS
// climbs; the IR executor's trigger also ignored allocated bytes and the
// budget-pressure sample.
//
//   AC1: after one bounded slice leaves the cycle open, a 512 KiB vector
//        allocation makes the next slice due (tw_reclaim_due) and the next
//        safepoint actually steps it.
//   AC2: the same window with only small pair allocations stays below the
//        stride, so slice frequency does not rise for small-object churn.
//   AC3: the IR executor consults file_heap_bytes_since_reclaim() and the
//        budget-pressure pending flag (source cite; the trigger has no
//        observable step counter of its own).

#include "test_harness.hpp"

#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::EvalValue;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #6015: ::setenv alone does not refresh the config cache
// (aura::config::raw reads a build-time slot). Set the env var, reload the
// cache, and restore the previous setting on scope exit.
struct ScopedGcSliceBudget {
    bool had_previous = false;
    std::string previous;

    explicit ScopedGcSliceBudget(const char* microseconds) {
        const char* current = std::getenv("AURA_GC_SLICE_US");
        had_previous = current != nullptr;
        if (had_previous)
            previous = current;
        (void)::setenv("AURA_GC_SLICE_US", microseconds, 1);
        aura::config::reload();
    }
    ~ScopedGcSliceBudget() {
        if (had_previous)
            (void)::setenv("AURA_GC_SLICE_US", previous.c_str(), 1);
        else
            (void)::unsetenv("AURA_GC_SLICE_US");
        aura::config::reload();
    }
    ScopedGcSliceBudget(const ScopedGcSliceBudget&) = delete;
    ScopedGcSliceBudget& operator=(const ScopedGcSliceBudget&) = delete;
};

std::string read_source(const char* rel) {
    const std::string rels(rel);
#ifdef AURA_SOURCE_DIR
    {
        std::ifstream in(std::string(AURA_SOURCE_DIR) + "/" + rels);
        if (in)
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
    }
#endif
    std::ifstream in(rels);
    if (!in)
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A spine large enough that one 8 ms slice cannot finish the mark. The pin
// keeps it reachable for the mark (TwVecPin is the #4480 host-root).
std::vector<EvalValue> make_live_spine(Evaluator& ev, int n) {
    std::vector<EvalValue> head{make_void()};
    for (int i = 0; i < n; ++i) {
        const auto id = ev.mint_pair(make_int(i), head[0], false);
        head[0] = make_pair(id);
    }
    return head;
}

void ac5926_bytes_pace_an_open_cycle() {
    std::println("\n--- #5926 AC1: bytes advance an open incremental cycle ---");
    // 200 us is the floor the config accepts: too short to finish marking the
    // live spine, so the cycle stays open exactly as it does on a load.
    ScopedGcSliceBudget slice_budget("200");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);

    // Start the cycle and take one bounded slice; 500k live pairs keep it open.
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5926: the bounded slice leaves the cycle open");
    const auto slices_before = ev.inc_gc_slices_total();
    const auto next_bytes = ev.inc_next_slice_bytes_probe();
    CHECK(next_bytes != 0, "5926: an open cycle records the next byte stride");

    // Four 32768-element vectors = ~2 MiB, far below the 4096-object stride.
    const auto allocs_before = ev.file_heap_allocs_since_reclaim();
    for (int i = 0; i < 4; ++i) {
        std::vector<EvalValue> elems(32768, make_int(i));
        (void)ev.mint_vector(std::move(elems), false);
    }
    const auto allocs_after = ev.file_heap_allocs_since_reclaim();
    std::println("5926 allocs {} -> {}, bytes {} -> next {}", allocs_before, allocs_after,
                 ev.file_heap_bytes_since_reclaim(), next_bytes);
    CHECK(allocs_after - allocs_before < 4096, "5926: the object stride was not reached");
    CHECK(ev.tw_reclaim_due(), "5926: allocated bytes make the next slice due");

    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_slices_total() > slices_before,
          "5926: the safepoint steps the byte-paced slice");
}

void ac5926_small_objects_keep_the_stride() {
    std::println("\n--- #5926 AC2: small-object churn keeps the object stride ---");
    ScopedGcSliceBudget slice_budget("200");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);

    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5926: the bounded slice leaves the cycle open");
    const auto slices_before = ev.inc_gc_slices_total();

    // A handful of pairs adds ~hundreds of bytes, far under any byte stride.
    for (int i = 0; i < 8; ++i)
        (void)ev.mint_pair(make_int(i), make_int(0), false);
    CHECK(!ev.tw_reclaim_due(), "5926: small allocations stay below the stride");
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_slices_total() == slices_before,
          "5926: a sub-stride safepoint takes no extra slice");
}

void ac5926_ir_trigger_watches_bytes_and_pressure() {
    std::println("\n--- #5926 AC3: IR trigger watches bytes and budget pressure ---");
    const auto ir = read_source("src/compiler/ir_executor_impl.cpp");
    CHECK(!ir.empty(), "5926: ir_executor_impl.cpp is readable");
    CHECK(ir.find("file_heap_bytes_since_reclaim() >= ev->file_heap_bytes_trigger()") !=
              std::string::npos,
          "5926: the IR trigger compares allocated bytes with the byte trigger");
    CHECK(ir.find("ev->gc_budget_pressure_pending()") != std::string::npos,
          "5926: the IR trigger consumes the budget-pressure request");
}

} // namespace

int run_test_gc_byte_paced_slices() {
    std::println("=== Issue #5926: byte-paced incremental slices ===");
    ac5926_bytes_pace_an_open_cycle();
    ac5926_small_objects_keep_the_stride();
    ac5926_ir_trigger_watches_bytes_and_pressure();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_byte_paced_slices();
}
#endif
