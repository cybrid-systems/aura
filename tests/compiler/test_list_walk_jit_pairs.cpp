// @category: unit
// @reason: Issue #5916 — list primitives must read a JIT-table pair list.
//
// A hot named-let loop compiled by the tier JIT / OSR conses through
// aura_alloc_pair, so the list it returns lives in the shared JIT pair
// table above the evaluator's pairs_ index space (#5631). car/cdr/list?/
// length/list-ref already followed that cdr (#4567/#5175); reverse, append,
// member/memv/assv, map/for-each, filter, take, drop and foldl used
// `idx >= pairs.size()` as their validity test. On a real LLM run the tick
// fiber stalled behind the reply, the page's ticks queued up, and
// take-batch's reverse over the batched lines answered "reverse: corrupted
// pair"; the returned error value then made every later tick die on
// "car: not a pair" (state stuck at one entry, 51 drops in 15 s).
//
//   AC1: reverse/append flat-walk a JIT list and mint an evaluator result
//   AC2: member/memv/assv find an entry in a JIT spine (and alist)
//   AC3: map/filter/foldl drive a primitive over a JIT list
//   AC4: take/drop walk a JIT list instead of reporting it empty
//   AC5: the same calls still answer for an evaluator list (no regression)

#include "test_harness.hpp"

#include "compiler/runtime_shared.h" // #5916: aura_alloc_pair (JIT pair table)

#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_void;
using aura::compiler::types::make_int;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

// Build a JIT-table list (last argument is the spine head). The ids are
// above pair_jit_base, which is exactly the range the walkers missed.
static EvalValue jit_list(std::initializer_list<std::int64_t> xs) {
    EvalValue out = make_void();
    std::vector<std::int64_t> rev(xs);
    for (auto it = rev.rbegin(); it != rev.rend(); ++it)
        out = EvalValue{aura_alloc_pair(make_int(*it).val, out.val)};
    return out;
}

static EvalValue call_prim(Evaluator& ev, const char* name, std::initializer_list<EvalValue> args) {
    auto pfn = ev.primitives().lookup(name);
    if (!pfn)
        return make_void();
    const std::vector<EvalValue> v(args);
    return (*pfn)(v);
}

// Walk a result through the public car/cdr primitives and return its ints.
// The walk itself is heap-agnostic, which is the point: whatever face the
// primitive answered, a program can read it with car/cdr.
static std::vector<std::int64_t> result_ints(Evaluator& ev, EvalValue v, bool* ok) {
    std::vector<std::int64_t> out;
    *ok = true;
    auto car_fn = ev.primitives().lookup("car");
    auto cdr_fn = ev.primitives().lookup("cdr");
    if (!car_fn || !cdr_fn) {
        *ok = false;
        return out;
    }
    while (is_pair(v)) {
        const auto car = (*car_fn)({v});
        if (!is_int(car)) {
            *ok = false;
            return out;
        }
        out.push_back(as_int(car));
        v = (*cdr_fn)({v});
    }
    if (!is_void(v))
        *ok = false;
    return out;
}

static void ac1_flat_walk() {
    std::println("\n--- #5916 AC1: reverse/append over a JIT list ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    bool ok = false;
    const auto rev = call_prim(ev, "reverse", {jit_list({1, 2, 3})});
    const auto rev_ints = result_ints(ev, rev, &ok);
    CHECK(ok && rev_ints == std::vector<std::int64_t>({3, 2, 1}),
          "AC1: reverse of a JIT list is (3 2 1)");

    const auto app = call_prim(ev, "append", {jit_list({1, 2}), jit_list({3, 4})});
    const auto app_ints = result_ints(ev, app, &ok);
    CHECK(ok && app_ints == std::vector<std::int64_t>({1, 2, 3, 4}),
          "AC1: append over JIT lists is (1 2 3 4)");

    // The old face answered an error value here; make sure the shape is a
    // real list, not "()" (the silent-stop face).
    CHECK(is_pair(rev), "AC1: reverse answered a pair, not void/error");
}

static void ac2_queries() {
    std::println("\n--- #5916 AC2: member/memv/assv over a JIT list ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto car_fn = ev.primitives().lookup("car");
    CHECK(car_fn.has_value(), "AC2: car primitive present");
    if (!car_fn)
        return;

    const auto found = call_prim(ev, "member", {make_int(2), jit_list({1, 2, 3})});
    CHECK(is_pair(found) && as_int((*car_fn)({found})) == 2, "AC2: member finds 2 in a JIT list");

    const auto found_v = call_prim(ev, "memv", {make_int(2), jit_list({1, 2, 3})});
    CHECK(is_pair(found_v) && as_int((*car_fn)({found_v})) == 2, "AC2: memv finds 2 in a JIT list");

    // (list (list 1 a) (list 2 b)) as JIT pairs: the spine and the entry
    // pair both live in the JIT table.
    const auto entry1 = EvalValue{
        aura_alloc_pair(make_int(1).val, aura_alloc_pair(make_int(97).val, make_void().val))};
    const auto entry2 = EvalValue{
        aura_alloc_pair(make_int(2).val, aura_alloc_pair(make_int(98).val, make_void().val))};
    const auto alist =
        EvalValue{aura_alloc_pair(entry1.val, aura_alloc_pair(entry2.val, make_void().val))};
    const auto pair2 = call_prim(ev, "assv", {make_int(2), alist});
    CHECK(is_pair(pair2) && as_int((*car_fn)({pair2})) == 2,
          "AC2: assv finds key 2 in a JIT alist");
    const auto pair_miss = call_prim(ev, "assv", {make_int(9), alist});
    CHECK(!is_pair(pair_miss), "AC2: assv miss answers #f");
}

static void ac3_higher_order() {
    std::println("\n--- #5916 AC3: map/filter/foldl over a JIT list ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto car_val = cs.eval("car");
    auto plus_val = cs.eval("+");
    CHECK(car_val.has_value() && plus_val.has_value(), "AC3: car / + resolve");
    if (!(car_val && plus_val))
        return;

    // ((1) (2)) as JIT pairs; car of each element is a JIT pair.
    const auto e1 = EvalValue{aura_alloc_pair(make_int(1).val, make_void().val)};
    const auto e2 = EvalValue{aura_alloc_pair(make_int(2).val, make_void().val)};
    const auto rows = EvalValue{aura_alloc_pair(e1.val, aura_alloc_pair(e2.val, make_void().val))};

    bool ok = false;
    const auto mapped = call_prim(ev, "map", {*car_val, rows});
    const auto mapped_ints = result_ints(ev, mapped, &ok);
    CHECK(ok && mapped_ints == std::vector<std::int64_t>({1, 2}),
          "AC3: map car over a JIT list is (1 2)");

    auto len_fn = ev.primitives().lookup("length");
    const auto kept = call_prim(ev, "filter", {*car_val, rows});
    CHECK(len_fn && is_pair(kept) && as_int((*len_fn)({kept})) == 2,
          "AC3: filter car keeps both JIT-list elements");

    const auto folded = call_prim(ev, "foldl", {*plus_val, make_int(0), jit_list({1, 2, 3})});
    CHECK(is_int(folded) && as_int(folded) == 6, "AC3: foldl + over a JIT list is 6");
}

static void ac4_prefix_suffix() {
    std::println("\n--- #5916 AC4: take/drop a JIT list ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    bool ok = false;
    const auto taken = call_prim(ev, "take", {jit_list({1, 2, 3, 4}), make_int(2)});
    const auto taken_ints = result_ints(ev, taken, &ok);
    CHECK(ok && taken_ints == std::vector<std::int64_t>({1, 2}),
          "AC4: take 2 of a JIT list is (1 2)");

    // drop returns the surviving spine, which is still JIT-pair coordinates;
    // read it through car/cdr the way a program does.
    const auto dropped = call_prim(ev, "drop", {jit_list({1, 2, 3, 4}), make_int(2)});
    auto car_fn = ev.primitives().lookup("car");
    auto cdr_fn = ev.primitives().lookup("cdr");
    CHECK(is_pair(dropped) && car_fn && cdr_fn && as_int((*car_fn)({dropped})) == 3 &&
              as_int((*car_fn)({(*cdr_fn)({dropped})})) == 4,
          "AC4: drop 2 of a JIT list leaves (3 4)");
}

static void ac5_evaluator_list_unchanged() {
    std::println("\n--- #5916 AC5: evaluator lists still answer ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto xs = cs.eval("(list 1 2 3)");
    CHECK(xs.has_value() && is_pair(*xs), "AC5: evaluator list built");
    if (!(xs && is_pair(*xs)))
        return;

    bool ok = false;
    const auto rev = call_prim(ev, "reverse", {*xs});
    const auto ints = result_ints(ev, rev, &ok);
    CHECK(ok && ints == std::vector<std::int64_t>({3, 2, 1}),
          "AC5: reverse of an evaluator list is (3 2 1)");
    const auto taken = call_prim(ev, "take", {*xs, make_int(2)});
    const auto taken_ints = result_ints(ev, taken, &ok);
    CHECK(ok && taken_ints == std::vector<std::int64_t>({1, 2}),
          "AC5: take 2 of an evaluator list is (1 2)");
}

} // namespace

int run_test_list_walk_jit_pairs() {
    std::println("=== Issue #5916: list walkers read the JIT pair table ===");
    ac1_flat_walk();
    ac2_queries();
    ac3_higher_order();
    ac4_prefix_suffix();
    ac5_evaluator_list_unchanged();
    std::println("\n=== #5916 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_list_walk_jit_pairs();
}
#endif
