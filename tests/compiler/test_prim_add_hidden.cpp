// @category: unit
// @reason: Issue #5141 — add_hidden is the Batch 0 seam for #5138: the verb
//          reaches the body, the public surface does not.
//
//   AC1: lookup() finds a hidden body, so (query :op) / (mutate :op) still work
//   AC2: the hidden name gets no slot and no documented meta, so a direct
//        (mw:op) call stays unbound and api-reference cannot list it
//   AC3: a public add() next to it still takes a slot and stays enumerable

#include "core/sandbox.hh"

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

int g_failed = 0;

void expect(bool ok, const char* label) {
    if (!ok) {
        std::println(std::cerr, "FAIL {}", label);
        ++g_failed;
    } else {
        std::println("PASS {}", label);
    }
}

} // namespace

int main() {
    aura::compiler::CompilerService cs;
    auto& prims = cs.evaluator().primitives();

    const auto slots_before = prims.slot_count();
    const auto documented_before = prims.documented_meta_count();

    prims.add_hidden("__test_hidden_5141", [](std::span<const aura::compiler::types::EvalValue>) {
        return aura::compiler::types::make_int(7);
    });
    expect(prims.slot_count() == slots_before, "hidden registration adds no slot");
    expect(prims.documented_meta_count() == documented_before,
           "hidden registration adds no documented meta");
    expect(prims.slot_for_name("__test_hidden_5141") >= prims.slot_count(),
           "hidden name has no slot (a direct call stays unbound)");

    auto fn = prims.lookup("__test_hidden_5141");
    expect(fn.has_value(), "hidden body is reachable through lookup (verb dispatch)");
    if (fn) {
        const auto v = (*fn)({});
        expect(aura::compiler::types::is_int(v) && aura::compiler::types::as_int(v) == 7,
               "hidden body runs through lookup");
    }

    prims.add("__test_public_5141", [](std::span<const aura::compiler::types::EvalValue>) {
        return aura::compiler::types::make_int(9);
    });
    expect(prims.slot_count() == slots_before + 1, "public registration still takes a slot");
    expect(prims.slot_for_name("__test_public_5141") < prims.slot_count(),
           "public name is addressable by slot");

    // Issue #6041: runtime primitive registration must never move published
    // slot storage. Adding 4096 public primitives after finalize_hot_table
    // used to reallocate fn_slots_/ordered_names_/meta_ and leave cached
    // PrimFn pointers dangling for concurrent fiber bodies.
    const auto stable_slot = prims.slot_for_name("+");
    expect(stable_slot < prims.slot_count(), "6041: + slot exists");
    const auto* const stable_fn = prims.slot_ptr_fast(stable_slot);
    const auto* const stable_name = &prims.name_for_slot(stable_slot);
    const auto* const stable_meta = &prims.meta_for_slot(stable_slot);
    const auto before_bulk = prims.slot_count();
    for (int i = 0; i < 4096; ++i) {
        prims.add("__test_6041_slot_" + std::to_string(i),
                  [i](std::span<const aura::compiler::types::EvalValue>) {
                      return aura::compiler::types::make_int(i);
                  });
    }
    expect(prims.slot_count() == before_bulk + 4096, "6041: 4096 public slots appended");
    expect(prims.slot_ptr_fast(stable_slot) == stable_fn, "6041: PrimFn slot pointer stable");
    expect(&prims.name_for_slot(stable_slot) == stable_name, "6041: slot name ref stable");
    expect(&prims.meta_for_slot(stable_slot) == stable_meta, "6041: slot meta ref stable");
    expect(prims.slot_for_name("__test_6041_slot_4095") == before_bulk + 4095,
           "6041: runtime slot_for_name finds appended primitive");
    auto last_added = prims.lookup("__test_6041_slot_4095");
    expect(last_added.has_value(), "6041: runtime lookup finds appended primitive");
    if (last_added) {
        const auto v = (*last_added)({});
        expect(aura::compiler::types::is_int(v) && aura::compiler::types::as_int(v) == 4095,
               "6041: appended primitive invokes");
    }

    // Issue #6041: sealed runtime add() of an existing base name shadows the
    // frozen hot/table maps. #3593 AC3/AC4 replaces vector-ref/vector-set!
    // bodies after CompilerService startup; lookup/lookup_cstr/slot dispatch
    // must reach the new body, not the startup one.
    {
        const auto base_slot = prims.slot_for_name("vector-ref");
        auto base_fn = prims.lookup_cstr("vector-ref");
        expect(base_slot < prims.slot_count() && base_fn.has_value(),
               "6041: base vector-ref slot and body exist");
        const auto slots_before_override = prims.slot_count();
        prims.add("vector-ref", [](std::span<const aura::compiler::types::EvalValue>) {
            return aura::compiler::types::make_int(424242);
        });
        const auto new_slot = prims.slot_for_name("vector-ref");
        expect(new_slot == slots_before_override && new_slot != base_slot,
               "6041: sealed override publishes a new shadow slot");
        auto by_name = prims.lookup("vector-ref");
        auto by_cstr = prims.lookup_cstr("vector-ref");
        expect(by_name.has_value() && by_cstr.has_value(), "6041: override lookup resolves");
        expect(by_name.has_value() && aura::compiler::types::is_int((*by_name)({})) &&
                   aura::compiler::types::as_int((*by_name)({})) == 424242,
               "6041: lookup returns overridden vector-ref body");
        expect(by_cstr.has_value() && aura::compiler::types::is_int((*by_cstr)({})) &&
                   aura::compiler::types::as_int((*by_cstr)({})) == 424242,
               "6041: lookup_cstr returns overridden vector-ref body");
        const auto* new_ptr = prims.slot_ptr_fast(new_slot);
        expect(new_ptr != nullptr && aura::compiler::types::is_int((*new_ptr)({})) &&
                   aura::compiler::types::as_int((*new_ptr)({})) == 424242,
               "6041: slot dispatch reaches overridden vector-ref body");
        expect(prims.slot_for_name("+") == stable_slot,
               "6041: override of one name leaves other base slots intact");
    }

    // Issue #6041: readers racing runtime add()/ensure_std_host_prims must
    // always see stable addresses and a callable "+" slot.
    {
        aura::compiler::CompilerService cs2;
        cs2.evaluator().set_sandbox_mode(false);
        cs2.evaluator().set_effect_sandbox_mode(0);
        auto& prims2 = cs2.evaluator().primitives();
        const auto plus_slot = prims2.slot_for_name("+");
        const auto* const plus_fn = prims2.slot_ptr_fast(plus_slot);
        const auto slots0 = prims2.slot_count();
        std::atomic<bool> go{false};
        std::atomic<bool> stop{false};
        std::atomic<int> bad{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; ++t) {
            readers.emplace_back([&] {
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                while (!stop.load(std::memory_order_relaxed)) {
                    if (prims2.slot_ptr_fast(plus_slot) != plus_fn)
                        bad.fetch_add(1, std::memory_order_relaxed);
                    if (!prims2.lookup("+").has_value() || !prims2.lookup_cstr("+").has_value())
                        bad.fetch_add(1, std::memory_order_relaxed);
                    if (prims2.slot_for_name("+") != plus_slot)
                        bad.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        std::vector<std::thread> writers;
        writers.emplace_back([&] {
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < 1200; ++i) {
                prims2.add("__test_6041_conc_" + std::to_string(i),
                           [i](std::span<const aura::compiler::types::EvalValue>) {
                               return aura::compiler::types::make_int(i);
                           });
            }
            (void)cs2.evaluator().ensure_std_host_prims("std/net");
            (void)cs2.evaluator().ensure_std_host_prims("std/process");
        });
        go.store(true, std::memory_order_release);
        for (auto& writer : writers)
            writer.join();
        stop.store(true, std::memory_order_relaxed);
        for (auto& reader : readers)
            reader.join();
        expect(bad.load() == 0, "6041: concurrent lookups and pointer checks stay valid");
        expect(prims2.slot_ptr_fast(plus_slot) == plus_fn,
               "6041: + PrimFn pointer stable under concurrent add");
        expect(prims2.lookup("__test_6041_conc_1199").has_value(),
               "6041: concurrent append is visible after writer join");
        expect(prims2.slot_count() > slots0 + 1199,
               "6041: deferred host prims installed alongside runtime adds");
    }

    // Issue #6041: concurrent installs of the same std host surface publish
    // each deferred primitive exactly once.
    {
        aura::compiler::CompilerService single;
        single.evaluator().set_sandbox_mode(false);
        single.evaluator().set_effect_sandbox_mode(0);
        const auto single0 = single.evaluator().primitives().slot_count();
        (void)single.evaluator().ensure_std_host_prims("std/net");
        const auto expected = single.evaluator().primitives().slot_count() - single0;

        aura::compiler::CompilerService concurrent;
        concurrent.evaluator().set_sandbox_mode(false);
        concurrent.evaluator().set_effect_sandbox_mode(0);
        auto& ev = concurrent.evaluator();
        const auto before = ev.primitives().slot_count();
        std::atomic<bool> go{false};
        std::vector<std::thread> installers;
        for (int t = 0; t < 8; ++t) {
            installers.emplace_back([&] {
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                (void)ev.ensure_std_host_prims("std/net");
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& installer : installers)
            installer.join();
        const auto after = ev.primitives().slot_count();
        expect(after - before == expected, "6041: concurrent std/net install adds each slot once");
        expect(ev.primitives().lookup("http-post").has_value(),
               "6041: installed deferred prim is resolvable");
    }

    if (g_failed != 0)
        std::println(std::cerr, "{} failed", g_failed);
    return g_failed == 0 ? 0 : 1;
}
