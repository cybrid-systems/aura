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

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <vector>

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

// Issue #6000: concurrent alloc_scratch_cell and alloc_cell/append_scratch_cell
// must synchronize cell_arena_owner_ and cell_on_freelist_eval_ under
// alloc_storage_lock_ so vector resizes cannot race with scratch allocation.
static void ac4_concurrent_alloc_scratch_and_alloc_cell() {
    std::println("\n--- #6000: concurrent alloc_scratch_cell vs alloc_cell resize ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    constexpr int kScratchThreads = 4;
    constexpr int kResizeThreads = 4;
    constexpr int kIters = 1500;

    // Phase 1: concurrent alloc_scratch_cell vs append_scratch_cell with no GC
    // sweep — forces repeated vector resizes of cells_, cell_arena_owner_, and
    // cell_on_freelist_eval_ while verifying every allocated scratch cell keeps
    // its exact value.
    {
        std::atomic<bool> start{false};
        std::vector<std::vector<std::pair<std::size_t, std::int64_t>>> scratch_records(
            kScratchThreads);
        std::vector<std::thread> workers;
        workers.reserve(kScratchThreads + kResizeThreads);

        for (int t = 0; t < kScratchThreads; ++t) {
            workers.emplace_back([&, t] {
                auto& out = scratch_records[t];
                out.reserve(kIters);
                while (!start.load(std::memory_order_acquire)) {
                }
                for (int i = 0; i < kIters; ++i) {
                    const auto val = static_cast<std::int64_t>(t * 100000 + i + 1);
                    const auto id = ev.alloc_scratch_cell(make_int(val));
                    out.emplace_back(id, val);
                }
            });
        }

        for (int t = 0; t < kResizeThreads; ++t) {
            workers.emplace_back([&, t] {
                while (!start.load(std::memory_order_acquire)) {
                }
                for (int i = 0; i < kIters; ++i) {
                    const auto val = static_cast<std::int64_t>((t + 10) * 100000 + i + 1);
                    (void)ev.append_scratch_cell(make_int(val));
                }
            });
        }

        start.store(true, std::memory_order_release);
        for (auto& w : workers)
            w.join();

        auto& cells = ev.cells();
        std::size_t mismatches = 0;
        for (const auto& vec : scratch_records) {
            for (const auto& [id, expected] : vec) {
                if (id >= cells.size() || cells[id] != make_int(expected))
                    ++mismatches;
            }
        }
        CHECK(mismatches == 0,
              "#6000: all concurrently allocated scratch cells preserved their values");
    }

    // Phase 2: concurrent alloc_scratch_cell vs eval_flat_on_let_letrec ->
    // alloc_cell (matches the TSan repro shape in #6000).
    {
        std::atomic<bool> stop{false};
        std::atomic<std::size_t> scratch_allocs{0};
        std::vector<std::thread> workers;
        workers.reserve(kScratchThreads);
        for (int t = 0; t < kScratchThreads; ++t) {
            workers.emplace_back([&, t] {
                std::int64_t seq = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    (void)ev.alloc_scratch_cell(make_int(t * 1000000 + (++seq)));
                    scratch_allocs.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        bool eval_ok = true;
        for (int i = 0; i < 64; ++i) {
            auto res = cs.eval("(let ((a 1) (b 2) (c 3) (d 4)) (+ a b c d))");
            if (!res.has_value() || *res != make_int(10))
                eval_ok = false;
        }
        stop.store(true, std::memory_order_relaxed);
        for (auto& w : workers)
            w.join();

        CHECK(eval_ok, "#6000: concurrent let eval (alloc_cell) succeeded");
        CHECK(scratch_allocs.load() > 0, "#6000: concurrent alloc_scratch_cell ran alongside eval");
    }

    // Source contract: alloc_scratch_cell delegates inside alloc_cell's lock.
    const auto evaluator = read_file("src/compiler/evaluator.ixx");
    const auto fn_pos = evaluator.find("alloc_scratch_cell(const types::EvalValue& value)");
    CHECK(fn_pos != std::string::npos, "#6000: alloc_scratch_cell found in evaluator.ixx");
    if (fn_pos != std::string::npos) {
        const auto fn_body = evaluator.substr(fn_pos, 700);
        CHECK(fn_body.find("alloc_cell(value, /*attach_request_arena=*/false)") !=
                  std::string::npos,
              "#6000: alloc_scratch_cell detaches inside alloc_cell's lock");
    }
}

} // namespace

int run_test_gc_pin_cell() {
    std::println("=== Issue #5909 / #6000: pinned & scratch evaluator cells ===");
    ac1_pin_survives_reclaim();
    ac2_unpin_is_reclaimed();
    ac3_source_contract();
    ac4_concurrent_alloc_scratch_and_alloc_cell();
    std::println("\n=== #5909 / #6000 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_pin_cell();
}
#endif
