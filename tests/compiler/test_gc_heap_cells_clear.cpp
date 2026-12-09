// @category: unit
// @reason: Issue #2486 — gc-heap fallback clears ev.cells_ (stale cell
//          data must not survive a "stronger" heap reset).
//
//   AC1: after seeding cells + gc-heap, cells().size() == 0
//   AC2: pairs/string also reset; cells stay 0 after second seed path
//   AC3: source cites #2486 + cells_.clear in fallback
//   AC4: gate wiring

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
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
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

// Seed cells via public cells() mutator (no top-level (cell) prim).
static void seed_cells(CompilerService& cs, std::size_t n) {
    auto& cells = cs.evaluator().cells();
    for (std::size_t i = 0; i < n; ++i)
        cells.push_back(make_int(static_cast<std::int64_t>(i + 1)));
}

// AC1: seed cells then gc-heap → cells empty
static void ac1_cells_cleared() {
    std::println("\n--- #2486 AC1: cells_ cleared after gc-heap ---");
    CompilerService cs;
    seed_cells(cs, 3);
    CHECK(cs.evaluator().cells().size() == 3, "AC1: cells seeded");
    auto r = cs.eval("(gc-heap-reset!)");
    CHECK(r.has_value() && is_bool(*r) && as_bool(*r), "AC1: gc-heap returns #t");
    CHECK(cs.evaluator().cells().size() == 0, "AC1: cells().size() == 0 after gc-heap");
    CHECK(cs.evaluator().pairs().empty(), "AC1: pairs empty after gc-heap");
}

// AC2: re-seed after gc-heap starts at empty; second gc-heap zeros again
static void ac2_fresh_after_reset() {
    std::println("\n--- #2486 AC2: post-gc reseed is fresh ---");
    CompilerService cs;
    seed_cells(cs, 5);
    CHECK(cs.evaluator().cells().size() == 5, "AC2: pre-gc cells");
    (void)cs.eval("(gc-heap-reset!)");
    CHECK(cs.evaluator().cells().size() == 0, "AC2: cells:0 after first gc-heap");
    seed_cells(cs, 2);
    CHECK(cs.evaluator().cells().size() == 2, "AC2: reseed 2 cells (no stale tail)");
    (void)cs.eval("(gc-heap-reset!)");
    CHECK(cs.evaluator().cells().size() == 0, "AC2: cells:0 after second gc-heap");
}

// AC3: source
static void ac3_source() {
    std::println("\n--- #2486 AC3: source contracts ---");
    auto src = read_file("src/compiler/evaluator_primitives_memory.cpp");
    CHECK(!src.empty(), "AC3: read memory primitives");
    CHECK(src.find("Issue #2486") != std::string::npos, "AC3: cites #2486");
    // Issue #4816: the clear lives in gc_heap_reset_impl ((gc-heap-reset!)).
    auto pos = src.find("auto gc_heap_reset_impl");
    auto end = src.find("add(\"gc-heap-reset!\"", pos);
    CHECK(pos != std::string::npos && end != std::string::npos, "AC3: gc-heap-reset! present");
    if (pos != std::string::npos && end != std::string::npos) {
        auto win = src.substr(pos, end - pos);
        CHECK(win.find("cells_.clear()") != std::string::npos, "AC3: cells_.clear()");
        CHECK(win.find("cells_.shrink_to_fit()") != std::string::npos,
              "AC3: cells_.shrink_to_fit()");
        CHECK(win.find("string_heap_.clear()") != std::string::npos, "AC3: string_heap clear");
        CHECK(win.find("pairs_.clear()") != std::string::npos, "AC3: pairs clear");
        CHECK(win.find("vector_heap_.clear()") != std::string::npos, "AC3: vector_heap clear");
        CHECK(win.find("opaque_heap_.clear()") != std::string::npos, "AC3: opaque_heap clear");
    }
}

// AC5 (2026-12-09 review): a stale / foreign pair slot must fail closed
// instead of indexing the block directory out of bounds and dereferencing a
// null block. PairHeap::operator[] / load_car_relaxed / load_cdr_relaxed /
// block_entries_at used to have no range or null check; PairOwnerHeap::get
// and CellBitmap::get already returned a safe value for the same case.
static void ac5_pair_slot_bounds() {
    std::println("\n--- review: PairHeap out-of-range slot fails closed ---");
    CompilerService cs;
    auto& pairs = cs.evaluator().pairs();
    const auto far = aura::compiler::PairHeap::kMaxSlots + 7;

    auto& slot = pairs[far];
    CHECK(is_void(slot.car) && is_void(slot.cdr), "AC5: OOB pair slot is void");

    const auto& cslot = static_cast<const aura::compiler::PairHeap&>(pairs)[far];
    CHECK(is_void(cslot.car), "AC5: const OOB pair slot is void");

    CHECK(is_void(pairs.load_car_relaxed(far)), "AC5: OOB car load is void");
    CHECK(is_void(pairs.load_cdr_relaxed(far)), "AC5: OOB cdr load is void");
    CHECK(pairs.block_entries_at(far) == nullptr, "AC5: OOB block_entries_at is null");
}

// AC6 (2026-12-09 review): the typed pair reads (load_car / load_cdr) are the
// only path the interpreter uses now. Exercise cons/car/cdr end to end so a
// bad slot conversion fails here, not only in the recovery tests.
static void ac6_pair_read_path() {
    std::println("\n--- review: cons/car/cdr through the typed read path ---");
    CompilerService cs;
    auto car = cs.eval("(car (cons 41 42))");
    CHECK(car.has_value() && as_int(*car) == 41, "AC6: car");
    auto cdr = cs.eval("(cdr (cons 41 42))");
    CHECK(cdr.has_value() && as_int(*cdr) == 42, "AC6: cdr");
    auto nested = cs.eval("(car (cdr (cons 1 (cons 2 3))))");
    CHECK(nested.has_value() && as_int(*nested) == 2, "AC6: nested cdr/car");
    // List walkers exercise the whole-slot load path that replaced the
    // `auto& p = pairs_[i]` aliases.
    auto len = cs.eval("(length (list 1 2 3 4))");
    CHECK(len.has_value() && as_int(*len) == 4, "AC6: length over a walked list");
    auto rev = cs.eval("(car (reverse (list 7 8 9)))");
    CHECK(rev.has_value() && as_int(*rev) == 9, "AC6: reverse/ car");
    // set-car! / set-cdr! are the only in-place pair mutations; they now write
    // through store_car / store_cdr under the same barrier check.
    auto sc = cs.eval("(let ((p (cons 1 2))) (set-car! p 9) (car p))");
    CHECK(sc.has_value() && as_int(*sc) == 9, "AC6: set-car! typed store");
    auto sd = cs.eval("(let ((p (cons 1 2))) (set-cdr! p 8) (cdr p))");
    CHECK(sd.has_value() && as_int(*sd) == 8, "AC6: set-cdr! typed store");
    // Vector slots have their own kind now; exercise ref/set! through it.
    auto vr = cs.eval("(vector-ref (vector 10 20 30) 1)");
    CHECK(vr.has_value() && as_int(*vr) == 20, "AC6: vector-ref");
    auto vset = cs.eval("(let ((v (vector 1 2))) (vector-set! v 0 9) (vector-ref v 0))");
    CHECK(vset.has_value() && as_int(*vset) == 9, "AC6: vector-set! typed slot");
    // String slots keep their payload/space tag; the heap accessor is fail-closed.
    auto slen = cs.eval("(string-length \"abcd\")");
    CHECK(slen.has_value() && as_int(*slen) == 4, "AC6: string-length read door");
}

// AC4: gate
static void ac4_gate() {
    std::println("\n--- #2486 AC4: gate wiring ---");
    auto build = read_file("build.py");
    auto cmake = read_file("CMakeLists.txt");
    CHECK(build.find("check_gc_heap_cells_clear_2486") != std::string::npos,
          "AC4: check script in build.py");
    CHECK(build.find("cmd_gc_heap_cells_clear_coverage") != std::string::npos, "AC4: coverage cmd");
    CHECK(cmake.find("test_gc_heap_cells_clear") != std::string::npos, "AC4: cmake test");
    CHECK(!read_file("scripts/coverage/checks/check_gc_heap_cells_clear_2486.py").empty(),
          "AC4: check script exists");
}

} // namespace

int run_test_gc_heap_cells_clear() {
    std::println("=== Issue #2486: gc-heap clears cells_ ===");
    ac1_cells_cleared();
    ac2_fresh_after_reset();
    ac3_source();
    ac4_gate();
    ac5_pair_slot_bounds();
    ac6_pair_read_path();
    std::println("\n=== #2486 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_heap_cells_clear();
}
#endif
