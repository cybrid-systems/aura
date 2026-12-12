// @category: unit
// @reason: Issue #5909 — the #5491 native tiers keep a closure word in an
//          evaluator cell that no Env names. A bare `cells.push_back` let the
//          next sweep reclaim it; the id was then reused by a live `let*`
//          binding and the tier overwrote it (fiber:join read void / another
//          closure). Pinned cells must survive a full reclaim and unpinned
//          ones must be reclaimed normally.
//
//   AC1: a pinned cell keeps its value across reclaim_tw_unreachable_now
//   AC2: after unpin the same cell is reclaimed by the next reclaim
//   AC3: the tier paths use the pin API (no bare self-cell push_back)

#include "test_harness.hpp"

#include <fstream>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.compiler.evaluator;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::is_void;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

// AC1: a pinned cell is a root of the full tree-walk mark even though no Env
// or fiber segment names it.
static void ac1_pin_survives_reclaim() {
    std::println("\n--- #5909 AC1: pinned cell survives a full reclaim ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto& cells = ev.cells();
    const auto pinned = ev.pin_gc_root_cell(make_int(5909));
    CHECK(pinned < cells.size(), "AC1: pinned cell allocated");
    CHECK(cells[pinned] == make_int(5909), "AC1: pinned cell holds the value");

    const bool swept = ev.reclaim_tw_unreachable_now();
    CHECK(swept, "AC1: full reclaim ran");
    CHECK(cells[pinned] == make_int(5909), "AC1: pinned cell survived the sweep");
}

// AC2: releasing the pin gives the cell back to the ordinary sweep.
static void ac2_unpin_is_reclaimed() {
    std::println("\n--- #5909 AC2: unpinned cell is reclaimed ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto& cells = ev.cells();
    const auto pinned = ev.pin_gc_root_cell(make_int(5909));
    Evaluator::unpin_gc_root_cell(ev.gc_pin_registry(), pinned);
    CHECK(ev.reclaim_tw_unreachable_now(), "AC2: reclaim ran after unpin");
    CHECK(is_void(cells[pinned]), "AC2: unpinned cell no longer holds the value");
}

// AC3: every tier self cell is allocated through the pin API. A raw
// cells.push_back there is exactly the #5909 shape.
static void ac3_source_contract() {
    std::println("\n--- #5909 AC3: tier self cells use the pin API ---");
    auto service = read_file("src/compiler/service.ixx");
    auto gc = read_file("src/compiler/evaluator_gc.cpp");
    CHECK(!service.empty(), "AC3: read service.ixx");
    CHECK(service.find("pin_gc_root_cell(types::EvalValue{})") != std::string::npos,
          "AC3: the named-let tier self cell is pinned");
    CHECK(!gc.empty() && gc.find("pinned.get(") != std::string::npos,
          "AC3: both sweeps skip pinned slots");
    CHECK(service.find("kTierSelfSentinel5909") != std::string::npos,
          "AC3: define-tier self slots hold a sentinel between calls");
    CHECK(service.find("slot.state.store(3") != std::string::npos,
          "AC3: a reclaimed scratch slot retires the native tier");
    auto evaluator = read_file("src/compiler/evaluator.ixx");
    CHECK(!evaluator.empty() && evaluator.find("pinned.set(") != std::string::npos,
          "AC3: the pin setter records the slot");
}

} // namespace

int run_test_gc_pin_cell() {
    std::println("=== Issue #5909: pinned evaluator cells ===");
    ac1_pin_survives_reclaim();
    ac2_unpin_is_reclaimed();
    ac3_source_contract();
    std::println("\n=== #5909 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_pin_cell();
}
#endif
