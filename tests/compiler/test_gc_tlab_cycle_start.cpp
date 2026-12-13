// @category: unit
// @reason: Issue #5929 — pair allocation's TLAB fast path checked only
// inc_gc_active_, while the incremental cycle drains every TLAB and then
// switches the flag later in the root-scan phase. The roots/mark work all
// runs inside the same STW, so no other thread can refill in between, but
// nothing in the code enforced that: a later edit that released the STW
// early could let a refill take a freelist slot below n_pairs without
// inc_gc_note_pair_reuse and the sweep would free a live pair.
//
//   AC1: while the new inc_gc_starting_ window is open, mint_pair does not
//        touch the TLAB fast path (no hits/refills), and still allocates.
//   AC2: after the window closes the fast path resumes.
//   AC3: aborting a cycle clears the start window.
//   AC4: the drain asserts the window invariant (source cite).

#include "test_harness.hpp"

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
using aura::compiler::types::EvalValue;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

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

void ac5929_start_window_disables_tlab() {
    std::println("\n--- #5929 AC1/AC2: the cycle-start window disables TLAB ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    ev.set_inc_gc_starting_for_test(true);
    CHECK(ev.inc_gc_starting_probe(), "5929: the start window is visible");
    const auto hits_open = ev.gc_tlab_hits_total();
    const auto refills_open = ev.gc_tlab_refills_total();
    const auto pairs_open = ev.pairs_size();
    for (int i = 0; i < 600; ++i)
        (void)ev.mint_pair(make_int(i), make_int(0), false);
    CHECK(ev.pairs_size() == pairs_open + 600, "5929: slow-path allocation still works");
    CHECK(ev.gc_tlab_hits_total() == hits_open, "5929: no TLAB hit while the cycle is starting");
    CHECK(ev.gc_tlab_refills_total() == refills_open,
          "5929: no TLAB refill while the cycle is starting");

    ev.set_inc_gc_starting_for_test(false);
    const auto hits_closed = ev.gc_tlab_hits_total();
    for (int i = 0; i < 600; ++i)
        (void)ev.mint_pair(make_int(i), make_int(0), false);
    CHECK(ev.gc_tlab_hits_total() > hits_closed,
          "5929: the TLAB fast path resumes after the window");
}

void ac5929_abort_clears_the_window() {
    std::println("\n--- #5929 AC3: abort clears the start window ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.set_inc_gc_starting_for_test(true);
    CHECK(ev.inc_gc_starting_probe(), "5929: window armed");
    ev.inc_gc_abort();
    CHECK(!ev.inc_gc_starting_probe(), "5929: abort clears the start window");
}

void ac5929_drain_asserts_the_window() {
    std::println("\n--- #5929 AC4: the drain asserts the invariant ---");
    const auto gc = read_source("src/compiler/evaluator_gc.cpp");
    CHECK(!gc.empty(), "5929: evaluator_gc.cpp is readable");
    CHECK(gc.find("IncGcStartingGuard starting_guard(inc_gc_starting_)") != std::string::npos,
          "5929: the root snapshot opens the cycle-start window");
    CHECK(gc.find("contract_assert(inc_gc_starting_.load(std::memory_order_relaxed))") !=
              std::string::npos,
          "5929: the window is asserted before the drain");
}

} // namespace

int run_test_gc_tlab_cycle_start() {
    std::println("=== Issue #5929: TLAB and the incremental cycle-start window ===");
    ac5929_start_window_disables_tlab();
    ac5929_abort_clears_the_window();
    ac5929_drain_asserts_the_window();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_tlab_cycle_start();
}
#endif
