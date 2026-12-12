// Issue #5915: compact_sweep() must fail closed on a partial pair/string mark
// bitmap.
//
// compact_pairs()/compact_strings() remap ids in pairs_/EnvFrames/cells/
// vector_heap/host slots, but not a tree-walker frame's results/vecs/spans
// roots or the collector's `held` copy. Moving an id under those roots leaves
// a stale value (the x86_64 dist process suite caught it as
// `reverse: corrupted pair`). The production serve-async collector feeds
// compact_sweep a mark bitmap from flush_gc_roots(), which marks every pair
// and string slot, so the mover never runs there. This test pins that
// invariant: a partial or short bitmap keeps every id in place, and only the
// all-live face is accepted.

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "serve/gc_coordinator.h"

#include <cstddef>
#include <print>
#include <string>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::serve::GCSweepBuffers;
using aura::serve::MarkBitVector;

int main() {
    std::println("=== Issue #5915: compact_sweep partial-mark fail-closed ===");

    CompilerService cs;
    for (int i = 0; i < 5; ++i)
        (void)cs.eval("(cons " + std::to_string(i) + " " + std::to_string(i + 1) + ")");
    auto& ev = cs.evaluator();
    auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics());
    CHECK(m != nullptr, "5915: metrics wired");

    const std::size_t n = ev.pairs_size();
    CHECK(n >= 5, "5915: five pairs allocated");

    // AC1: a partial bitmap must not move an id or free a slot.
    MarkBitVector partial(n);
    partial.set(0);
    GCSweepBuffers partial_marks{};
    partial_marks.pair_marks = &partial;
    const auto skips0 =
        m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed);
    const auto r = ev.compact_sweep(&partial_marks);
    CHECK(r.pairs_freed == 0, "AC1: partial marks free no pair");
    CHECK(ev.pairs_size() == n, "AC2: no pair id moved");
    CHECK(ev.pair_remap_size() == 0, "AC3: identity remap");
    CHECK(m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed) ==
              skips0 + 1,
          "AC4: partial-mark skip counted");

    // AC5: a short bitmap (the heap outgrew the mark vector) is the same
    // case; the uncovered tail is newborn and live.
    MarkBitVector short_marks(0);
    GCSweepBuffers short_buffers{};
    short_buffers.pair_marks = &short_marks;
    const auto skips1 =
        m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed);
    const auto r_short = ev.compact_sweep(&short_buffers);
    CHECK(r_short.pairs_freed == 0, "AC5: short marks free no pair");
    CHECK(ev.pairs_size() == n, "AC6: short marks keep the heap size");
    CHECK(m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed) ==
              skips1 + 1,
          "AC7: short-mark skip counted");

    // AC8: the production root-flush face (every slot marked) stays identity
    // and is not counted as a fail-closed skip.
    MarkBitVector all_live(n);
    for (std::size_t i = 0; i < n; ++i)
        all_live.set(i);
    GCSweepBuffers full_marks{};
    full_marks.pair_marks = &all_live;
    const auto skips2 =
        m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed);
    const auto r_full = ev.compact_sweep(&full_marks);
    CHECK(r_full.pairs_freed == 0, "AC8: all-live marks free no pair");
    CHECK(ev.pairs_size() == n, "AC9: all-live keeps the heap size");
    CHECK(ev.pair_remap_size() == 0, "AC10: all-live keeps identity remap");
    CHECK(m->gc_compact_sweep_partial_marks_skips_total.load(std::memory_order_relaxed) == skips2,
          "AC11: all-live does not count a skip");

    std::println("=== #5915 results: {} passed, {} failed ===", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed ? 1 : 0;
}
