// @category: unit
// @reason: Issue #5928 — the process-global codec_inflight_roots::active()
// made every collector stand down while any thread decoded a payload, so 50
// concurrent WS/JSON decodes starved the whole process's GC. The same gate
// ran after the budget-pressure sample was consumed, so a stood-down pass
// dropped the pressure signal (lost wake-up). The hash-slot protection table
// was a fixed 1 << 20 atomic array that silently reported out-of-range slots
// unprotected.
//
//   AC1: a Registered codec frame (every mint pushed under CreationGuard)
//        does not block the collector: an open incremental cycle advances
//        under a live decode frame.
//   AC2: a Deferred frame ((eval ...) / batched aura_ext) still blocks.
//   AC3: a consumed budget-pressure sample survives a stand-down return.
//   AC4: hash-slot protection covers slots beyond the old 1 << 20 bound and
//        is replaced wholesale by the next publish.
//   AC5: the #5294 / #4758 stand-down contract still holds for a Deferred
//        frame (reclaim returns false and keeps the request pending).

#include "test_harness.hpp"

#include "compiler/codec_inflight_roots.hh"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <print>
#include <thread>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" bool aura_gc_pending_reclaim() noexcept;
extern "C" void aura_gc_clear_pending_reclaim() noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::codec_inflight_roots::FrameRooting;
using aura::compiler::codec_inflight_roots::ScopedFrame;
using aura::compiler::types::EvalValue;
using aura::compiler::types::make_int;
using aura::compiler::types::make_pair;
using aura::compiler::types::make_void;
using aura::test::g_failed;
using aura::test::g_passed;

// A spine large enough that one 200 us slice cannot finish the mark.
std::vector<EvalValue> make_live_spine(Evaluator& ev, int n) {
    std::vector<EvalValue> head{make_void()};
    for (int i = 0; i < n; ++i) {
        const auto id = ev.mint_pair(make_int(i), head[0], false);
        head[0] = make_pair(id);
    }
    return head;
}

void ac5928_registered_frame_does_not_starve() {
    std::println("\n--- #5928 AC1: a registered codec frame lets the collector run ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 200'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    std::atomic<bool> ready{false};
    std::atomic<bool> stop{false};
    std::thread decoder([&] {
        ScopedFrame frame(FrameRooting::Registered);
        aura::compiler::codec_inflight_roots::push(frame.id(), make_int(7).val);
        aura::compiler::codec_inflight_roots::push_hash_slot(frame.id(), 42);
        ready.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    while (!ready.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    CHECK(aura::compiler::codec_inflight_roots::active(),
          "5928: the decode frame is visible process-wide");
    CHECK(!aura::compiler::codec_inflight_roots::collection_blocked(),
          "5928: a registered frame does not block the collector");

    // The due window opens a cycle: before the fix the non-incremental gate
    // saw active() and returned without a slice.
    const auto slices_before = ev.inc_gc_slices_total();
    for (int i = 0; i < 4; ++i) {
        std::vector<EvalValue> elems(32768, make_int(i));
        (void)ev.mint_vector(std::move(elems), false);
    }
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_slices_total() > slices_before,
          "5928: a registered decode no longer starves the collector");

    // A full mark under the same live decode frame must also run.
    CHECK(ev.reclaim_tw_unreachable_now(), "5928: the full reclaim runs under a registered decode");

    stop.store(true, std::memory_order_release);
    decoder.join();
}

void ac5928_deferred_frame_still_blocks() {
    std::println("\n--- #5928 AC2/AC5: a deferred frame stands the collector down ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 200'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    ScopedFrame deferred; // default: (eval ...) / batched aura_ext
    CHECK(aura::compiler::codec_inflight_roots::collection_blocked(),
          "5928: a deferred frame blocks the collector");
    const auto before = ev.inc_gc_slices_total();
    const bool ran = ev.reclaim_tw_unreachable_now();
    CHECK(!ran, "5928: the full reclaim stands down under a deferred frame");
    CHECK(ev.inc_gc_slices_total() == before, "5928: no slice runs under a deferred frame");
    CHECK(aura_gc_pending_reclaim(),
          "5928: the stand-down leaves the #5729 request for the next walker");
    aura_gc_clear_pending_reclaim();
}

void ac5928_consumed_pressure_survives_standdown() {
    std::println("\n--- #5928 AC3: a consumed pressure sample is re-armed ---");
    (void)::setenv("AURA_GC_SLICE_US", "200", 1);
    CompilerService cs;
    auto& ev = cs.evaluator();
    std::vector<EvalValue> head = make_live_spine(ev, 1'000'000);
    const Evaluator::TwVecPin pin(head);
    aura_gc_clear_pending_reclaim();

    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.inc_gc_active_probe(), "5928: cycle open before the pressure sample");

    ScopedFrame deferred;
    ev.arm_gc_budget_pressure_for_test();
    ev.maybe_reclaim_tw_unreachable();
    CHECK(ev.gc_budget_pressure_pending(),
          "5928: the pressure sample survives the deferred stand-down");
    aura_gc_clear_pending_reclaim();
}

void ac5928_growable_hash_protection() {
    std::println("\n--- #5928 AC4: hash-slot protection is not bounded by 1 << 20 ---");
    using namespace aura::compiler::codec_inflight_roots;
    constexpr std::uint64_t kHigh = (std::uint64_t{1} << 20U) + 12345U;
    {
        ScopedFrame frame(FrameRooting::Registered);
        push_hash_slot(frame.id(), kHigh);
        publish_frame(frame.id());
    }
    CHECK(is_hash_slot_protected(kHigh), "5928: a slot above the old table bound is protected");
    CHECK(!is_hash_slot_protected(kHigh + 1), "5928: an unnamed high slot is not protected");

    // The next publish replaces the whole set: the previous payload stops
    // being protected only now.
    {
        ScopedFrame frame(FrameRooting::Registered);
        push_hash_slot(frame.id(), 7);
        publish_frame(frame.id());
    }
    CHECK(is_hash_slot_protected(7), "5928: the new payload's slot is protected");
    CHECK(!is_hash_slot_protected(kHigh),
          "5928: the previous payload's high slot is released by the swap");
}

} // namespace

int run_test_gc_codec_inflight() {
    std::println("=== Issue #5928: codec in-flight frames and GC ===");
    ac5928_registered_frame_does_not_starve();
    ac5928_deferred_frame_still_blocks();
    ac5928_consumed_pressure_survives_standdown();
    ac5928_growable_hash_protection();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_gc_codec_inflight();
}
#endif
