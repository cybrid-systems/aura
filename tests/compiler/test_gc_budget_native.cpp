// @category: unit
// @reason: Issue #5927 — the #5742 heap budget used whole-process RSS, so
// native (ONNX / extension / client) memory counted as Aura heap: pressure
// fired early, forced STWs reclaimed nothing, and a healthy heap could latch
// OutOfMemory. Budget sampling also only ran on the tree-walker visit
// back-edge, so IR/JIT hot loops never fed it. The #5922 forced reclaim set
// `t_budget_force_reclaim` without RAII, so a bad_alloc left the thread
// permanently unable to force the next one.
//
//   AC1: registered native bytes are subtracted from RSS; a reservation that
//        covers RSS yields zero Aura RSS and no pressure/exceeded.
//   AC2: AURA_HEAP_NATIVE_RESERVED feeds the same reservation.
//   AC3: the shared sample method records limit/budget/native/aura RSS, and
//        the IR + scheduler call sites exist.
//   AC4: a bad_alloc escaping the forced reclaim leaves the force flag
//        reset (RAII), and the next forced reclaim runs.

#include "test_harness.hpp"

#include "core/heap_budget.hh"

#include <cstdlib>
#include <fstream>
#include <new>
#include <print>
#include <string>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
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

void ac5927_native_reservation_is_subtracted() {
    std::println("\n--- #5927 AC1: native memory is outside the Aura budget ---");
    namespace hb = aura::heap_budget;
    hb::reset_native_reserved_for_test();
    const auto rss = hb::rss_bytes();
    constexpr std::uint64_t kReserve = 512ull << 20U;
    hb::note_native_reserved(rss + kReserve);
    const auto snap = hb::snapshot();
    std::println("5927 rss={} native={} aura={} budget={}", snap.rss, snap.native_reserved,
                 snap.aura_rss, snap.budget);
    CHECK(snap.native_reserved >= rss + kReserve,
          "5927: the registered native reservation is reported");
    CHECK(snap.aura_rss == 0, "5927: a reservation covering RSS leaves no Aura heap");
    CHECK(!snap.pressure, "5927: native memory alone does not raise pressure");
    CHECK(!snap.exceeded, "5927: native memory alone does not exceed the budget");
    hb::release_native_reserved(rss + kReserve);
    CHECK(hb::native_reserved_bytes() == 0,
          "5927: releasing the registration clears the reservation");
}

void ac5927_env_reservation_feeds_the_budget() {
    std::println("\n--- #5927 AC2: AURA_HEAP_NATIVE_RESERVED ---");
    namespace hb = aura::heap_budget;
    hb::reset_native_reserved_for_test();
    (void)::setenv("AURA_HEAP_NATIVE_RESERVED", "64M", 1);
    aura::config::reload();
    CHECK(hb::native_reserved_bytes() == (64ull << 20U),
          "5927: the configured reservation is parsed");
    (void)::unsetenv("AURA_HEAP_NATIVE_RESERVED");
    aura::config::reload();
    CHECK(hb::native_reserved_bytes() == 0, "5927: unsetting removes the reservation");
}

void ac5927_sample_records_native_and_aura() {
    std::println("\n--- #5927 AC3: one shared sample feeds every path ---");
    namespace hb = aura::heap_budget;
    CompilerService cs;
    auto& ev = cs.evaluator();
    hb::reset_native_reserved_for_test();
    hb::note_native_reserved(32ull << 20U);
    // A non-forced call samples once per 1024 ticks; one of these lands.
    for (int i = 0; i < 1024; ++i)
        ev.sample_heap_budget();
    CHECK(ev.gc_heap_budget_bytes() != 0 || ev.gc_heap_limit_bytes() != 0,
          "5927: the shared sample publishes the budget/limit");
    CHECK(ev.gc_heap_native_bytes() >= (32ull << 20U),
          "5927: the sample records native reservations");
    CHECK(ev.gc_heap_aura_rss_bytes() <= ev.gc_heap_rss_bytes(),
          "5927: aura RSS is the resident set minus native");

    const auto ir = read_source("src/compiler/ir_executor_impl.cpp");
    CHECK(ir.find("ev->sample_heap_budget()") != std::string::npos,
          "5927: the IR executor samples the budget");
    const auto flat = read_source("src/compiler/evaluator_eval_flat.cpp");
    CHECK(flat.find("sample_heap_budget(/*force=*/true)") != std::string::npos,
          "5927: the scheduler yield/idle slice samples the budget");
    hb::reset_native_reserved_for_test();
}

void ac5927_force_flag_resets_on_throw() {
    std::println("\n--- #5927 AC4: the force-reclaim flag survives an exception ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    ev.arm_reclaim_badalloc_for_test();
    bool threw = false;
    try {
        ev.run_budget_force_reclaim_for_test(std::uint64_t{1} << 62U, 0);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    CHECK(threw, "5927: the injected bad_alloc escapes the forced reclaim");
    CHECK(!ev.tw_budget_force_reclaim_probe_for_test(),
          "5927: the RAII guard reset the force flag on unwind");

    // The next forced reclaim must actually run (no stuck flag).
    ev.run_budget_force_reclaim_for_test(std::uint64_t{1} << 62U, 0);
    CHECK(!ev.tw_budget_force_reclaim_probe_for_test(),
          "5927: the next forced reclaim runs and leaves the thread clean");
}

} // namespace

int run_test_gc_budget_native() {
    std::println("=== Issue #5927: native-aware heap budget ===");
    ac5927_native_reservation_is_subtracted();
    ac5927_env_reservation_feeds_the_budget();
    ac5927_sample_records_native_and_aura();
    ac5927_force_flag_resets_on_throw();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_budget_native();
}
#endif
