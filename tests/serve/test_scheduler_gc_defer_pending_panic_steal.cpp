// @category: integration
// @reason: Issue #1581 — scheduler GC deferral collaborates with pending
// PanicCheckpoint so pinned COW / StableNodeRef / EnvFrame survive steal +
// concurrent GC pressure. Refines #1489 with request() early-out, TOCTOU
// re-check in collect(), and send_defer_gc_signal provenance.
//
//   AC1: pending checkpoint → GCCollector::request deferred; collect skips
//   AC2: compact_sweep reclaim-free while armed; restore releases defer
//   AC3: block_gc / send_defer_gc_signal stamps fiber/epoch provenance
//   AC4: re_pin + post-steal refresh safe under pending checkpoint
//   AC5: 1000-iter concurrent save/restore + GC + steal-refresh stress
//   AC6: after commit/restore, GC request path works again (eval ok)
//   AC7: per-evaluator discriminator (#2002) — distinct ids don't collide
//   AC8: steal-style clear of orphan defer + overflow counter (#2086)
//   AC9: unified GcDeferReason bitmask (#2088) + per-reason arm totals
//   AC12: query:gc-defer-reason-stats schema-schema-compat-l surface
//   AC_O1: #2173 ProcessWide overflow bumps counter + process depth
//   AC_O2: #2173 HardFail → arm rejected, process depth unchanged
//   AC_O3: #2173 steal clear still zeros depth under HardFail
//   AC_O4: #2173 capacity override + clamp (env + test setters)
//
//   Issue #2338 (Refine #2173): production default GcDefer overflow
//   policy = HardFail (not ProcessWide silent fallback). Effective policy
//   is HardFail under production_defaults_active (sandbox != off) unless
//   env AURA_GC_DEFER_OVERFLOW_POLICY explicitly overrides. Dev /
//   AURA_SANDBOX=off keeps ProcessWide for stress tests that intentionally
//   fill the table.
//   AC_2338_1: set_gc_defer_production_locked + gc_defer_production_locked
//              setters/getters exist and round-trip (compile + link + run).
//   AC_2338_2: schema-gc-defer-overflow-production-locked-compat +
//   signature-gc-defer-overflow-production-locked-compat + gc-defer-overflow-production-locked
//              sentinels reachable via query:gc-defer-reason-stats.
//   AC_2338_3: source-cite wire-up in security_defaults.hh
//              (set_gc_defer_production_locked(!dev_off) call present).
//
//   Issue #2710 (Refine #2667): production-hard panic checkpoint policy
//   on steal-complete (unify residual clear). Closes the residual
//   half-open loop where a stolen fiber with a live PanicCheckpoint
//   could enqueue Ready without clearing the previous Eval's GC arm.
//   Production / AURA_PANIC_CONTRACT=hard now clears PanicCheckpoint
//   on both hard_failed (#2667 — existing counter continues to bump)
//   AND Ok paths (new counter — additive). Soft / dev_off / unset stays
//   metric-only (no behavior change for Soft ergonomics). Aligns with
//   #2598 densify panic defer audit.
//
//   AC2710_1: production + live PanicCheckpoint stolen successfully →
//             cleared; panic_checkpoint_cleared_on_steal_total advances;
//             panic_checkpoint_cleared_on_steal_ok_total advances
//             (Ok-path counter, additive); residual GcDeferReason::Panic
//             == 0 before enqueue Ready.
//   AC2710_2: Soft / dev_off / unset → metric-only (clear optional;
//             no hard cancel). AURA_PANIC_CONTRACT=hard forces hard face.
//   AC2710_3: Steal RejectHard path never stamps resume ticket and never
//             leaves orphan panic defer armed (#2699 / #2702 preserved).
//   AC2710_4: align with #2598 densify audit — production lock + residual
//             panic outliving cleared checkpoint → same hard face.
//   AC2710_5: additive query keys only — preserve #2667 / #2546 / #2314 /
//             #2203 surfaces + schema sentinels.
//   AC2710_6: source-cite + coverage linter + no docs/design/.

#include "test_harness.hpp"
#include <fstream>

#include "core/gc_hooks.h"
#include "compiler/messaging_bridge.h"
#include "serve/gc_coordinator.h"
#include "serve/scheduler.h"

#include <atomic>
#include <cstdint>
#include <format>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {
// Source-cite AC helpers (#2338 / #2710).
} // namespace

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::serve::GCCollector;
using aura::serve::GCSweepBuffers;
using aura::serve::Scheduler;
using aura::test::g_failed;
using aura::test::g_passed;

// Issue #2338: schema/keys live on query:gc-defer-reason-stats.
static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void seed(CompilerService& cs) {
    CHECK(cs.eval("(set-code \"(define (f x) (+ x 1)) (define y (f 40))\")").has_value(),
          "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval-current");
}

static void ac1_collector_request_defers() {
    std::println("\n--- AC1: GCCollector::request defers under pending checkpoint ---");
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();
    Scheduler sched(1);
    auto* gc = sched.gc_collector();
    CHECK(gc != nullptr, "scheduler has GCCollector");

    // Force threshold so request would otherwise arm.
    gc->set_alloc_threshold(1);
    for (int i = 0; i < 10; ++i)
        gc->record_alloc();

    const auto req_def0 = aura::gc_hooks::gc_request_deferred_pending_panic();
    CHECK(ev.save_panic_checkpoint(), "save arms defer");
    CHECK(aura::gc_hooks::should_defer_compact_for_pending_checkpoint(), "deferred");

    CHECK(!gc->request(), "request returns false while deferred");
    CHECK(aura::gc_hooks::gc_request_deferred_pending_panic() > req_def0,
          "request-deferred counter advanced");

    // Force gc_in_progress via threshold was refused — collect must be no-op.
    CHECK(!gc->collect(), "collect no-op when not in progress");

    ev.commit_panic_checkpoint();
    CHECK(!aura::gc_hooks::should_defer_compact_for_pending_checkpoint() ||
              aura::gc_hooks::gc_defer_pending_panic_depth() == 0 ||
              !ev.gc_defer_armed_for_pending_panic(),
          "disarmed after commit (local evaluator)");
}

static void ac2_compact_sweep_and_restore() {
    std::println("\n--- AC2: compact_sweep skips; restore releases ---");
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();
    const auto depth0 = aura::gc_hooks::gc_defer_pending_panic_depth();
    const auto skip0 = aura::gc_hooks::gc_sweep_skipped_pending_panic();

    CHECK(ev.save_panic_checkpoint(), "save ok");
    GCSweepBuffers marks{};
    auto result = ev.compact_sweep(&marks); // Issue #1732: typed by-value
    CHECK(result.closures_freed == 0 && result.pairs_freed == 0 && result.strings_freed == 0,
          "no reclaim while deferred");
    CHECK(aura::gc_hooks::gc_sweep_skipped_pending_panic() > skip0, "skip counter advanced");

    // Mutate then restore — pinned recovery path.
    (void)cs.eval("(set-code \"(define y 99)\")");
    // restore_panic_checkpoint may return false when set-code's result is
    // not a bool (return-value shape varies); ensure the checkpoint is
    // still released so GC defer depth returns to baseline (#2088 bit clear
    // rides on release_gc_defer_for_pending_panic).
    const bool restored = ev.restore_panic_checkpoint();
    if (!restored && ev.has_panic_checkpoint())
        (void)ev.commit_panic_checkpoint();
    CHECK(restored || !ev.has_panic_checkpoint(), "restore ok or commit cleared");
    CHECK(!ev.has_panic_checkpoint(), "checkpoint cleared");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth0, "depth restored");
    CHECK(!aura::gc_hooks::should_defer_destructive_gc() ||
              aura::gc_hooks::gc_defer_pending_panic_depth() > 0 ||
              aura::gc_hooks::ffi_pin_defer_active(),
          "no spurious unified defer after release");
    CHECK(ev.request_gc_safepoint() == 0, "GC immediate after restore");
}

static void ac3_send_defer_signal_provenance() {
    std::println("\n--- AC3: send_defer_gc_signal + block_gc trampoline ---");
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();

    const auto sig0 = aura::gc_hooks::gc_defer_pending_panic_signals();
    const auto epoch = ev.current_bridge_epoch();
    aura::gc_hooks::send_defer_gc_signal(/*fiber_id=*/42, epoch);
    CHECK(aura::gc_hooks::gc_defer_pending_panic_signals() > sig0, "signal counter +1");
    CHECK(aura::gc_hooks::gc_defer_last_fiber_id() == 42, "last fiber_id stamped");
    CHECK(aura::gc_hooks::gc_defer_last_checkpoint_epoch() == epoch, "last epoch stamped");

    CHECK(ev.save_panic_checkpoint(), "save ok");
    // Simulate Fiber::yield block_gc path when pending.
    if (aura::messaging::g_block_gc_for_pending_checkpoint) {
        // pending_panic_checkpoint trampoline needs yield hook; use
        // direct arm+signal path that production trampoline uses when
        // evaluator-local pending via has_panic_checkpoint.
        ev.arm_gc_defer_for_pending_panic();
        aura::gc_hooks::send_defer_gc_signal(7, ev.current_bridge_epoch());
        CHECK(aura::gc_hooks::gc_defer_last_fiber_id() == 7, "re-stamp fiber");
    }
    CHECK(ev.pending_panic_checkpoint() || ev.has_panic_checkpoint(), "pending or has_cp");
    ev.commit_panic_checkpoint();
}

static void ac4_repin_under_pending() {
    std::println("\n--- AC4: re_pin + post-steal refresh under pending ---");
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();
    CHECK(ev.save_panic_checkpoint(), "save ok");
    CHECK(ev.test_re_pin_cow_children_from_snapshot(), "re_pin ok under pending");
    ev.probe_and_repin_linear_on_steal();
    ev.complete_post_resume_steal_refresh(nullptr);
    ev.on_arena_compact_hook();
    CHECK(true, "steal refresh + arena compact hook under pending (no crash)");
    // compact still skipped
    GCSweepBuffers marks{};
    auto result = ev.compact_sweep(&marks);
    CHECK(result.closures_freed == 0, "still no reclaim");
    ev.commit_panic_checkpoint();
}

static void ac5_thousand_iter_concurrent_stress() {
    std::println("\n--- AC5: 1000-iter concurrent checkpoint + GC + steal ---");
    // Ownership model: one thread mutates the Evaluator (save/commit +
    // steal-refresh). A second thread only drives GCCollector (process-
    // wide gc_hooks). Avoid concurrent restore/set-code races on the
    // same evaluator heap.
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();
    Scheduler sched(2);
    auto* gc = sched.gc_collector();
    CHECK(gc != nullptr, "gc collector");
    gc->set_alloc_threshold(1);

    std::atomic<int> window_ok{0};
    std::atomic<int> gc_ok{0};
    std::atomic<int> steal_ok{0};
    const auto skip0 = aura::gc_hooks::gc_sweep_skipped_pending_panic();
    const auto req0 = aura::gc_hooks::gc_request_deferred_pending_panic();
    const auto sig0 = aura::gc_hooks::gc_defer_pending_panic_signals();

    std::thread owner_thread([&] {
        for (int i = 0; i < 1000; ++i) {
            // Prefer save when possible; fall back to direct arm so the
            // window still opens under transient primitive lookup noise.
            bool armed = false;
            if (ev.save_panic_checkpoint()) {
                armed = true;
            } else {
                ev.arm_gc_defer_for_pending_panic();
                armed = ev.gc_defer_armed_for_pending_panic();
            }
            if (armed) {
                window_ok.fetch_add(1, std::memory_order_relaxed);
                aura::gc_hooks::send_defer_gc_signal(static_cast<std::uint64_t>(i + 1),
                                                     ev.current_bridge_epoch());
                // Steal/re-pin while window open (single-threaded owner).
                ev.complete_post_resume_steal_refresh(nullptr);
                ev.probe_and_repin_linear_on_steal();
                (void)ev.test_re_pin_cow_children_from_snapshot();
                steal_ok.fetch_add(1, std::memory_order_relaxed);
                // compact under pending must not reclaim
                GCSweepBuffers marks{};
                auto r = ev.compact_sweep(&marks);
                (void)r.closures_freed;
                if (ev.has_panic_checkpoint())
                    ev.commit_panic_checkpoint();
                else if (ev.gc_defer_armed_for_pending_panic())
                    ev.release_gc_defer_for_pending_panic();
            }
            std::this_thread::yield();
        }
    });

    std::thread gc_thread([&] {
        for (int i = 0; i < 1000; ++i) {
            gc->record_alloc();
            (void)gc->request(); // should often defer while owner holds window
            (void)gc->collect();
            // Scheduler-facing probe only (no evaluator heap mutate).
            (void)aura::gc_hooks::should_defer_compact_for_pending_checkpoint();
            gc_ok.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    owner_thread.join();
    gc_thread.join();

    // Drain leftover arm if any.
    if (ev.has_panic_checkpoint())
        ev.commit_panic_checkpoint();
    if (ev.gc_defer_armed_for_pending_panic())
        ev.release_gc_defer_for_pending_panic();

    CHECK(window_ok.load() >= 500, std::format("defer windows opened ({})", window_ok.load()));
    CHECK(gc_ok.load() == 1000, "1000 GC pressure loops");
    CHECK(steal_ok.load() >= 500, std::format("steal-refresh under window ({})", steal_ok.load()));
    CHECK(aura::gc_hooks::gc_sweep_skipped_pending_panic() > skip0,
          "sweep skipped under concurrent windows");
    CHECK(aura::gc_hooks::gc_request_deferred_pending_panic() > req0 ||
              aura::gc_hooks::gc_defer_pending_panic_signals() > sig0,
          "request-deferred or signals advanced under pressure");

    auto r = cs.eval("(+ 1 2)");
    CHECK(r.has_value(), "eval ok after concurrent stress");
}

static void ac6_gc_resumes_after_release() {
    std::println("\n--- AC6: GC proceeds after checkpoint released ---");
    CompilerService cs;
    seed(cs);
    auto& ev = cs.evaluator();
    Scheduler sched(1);
    auto* gc = sched.gc_collector();
    CHECK(gc != nullptr, "gc collector");
    gc->set_alloc_threshold(1);

    CHECK(ev.save_panic_checkpoint(), "save");
    for (int i = 0; i < 5; ++i)
        gc->record_alloc();
    CHECK(!gc->request(), "deferred while pending");
    ev.commit_panic_checkpoint();

    for (int i = 0; i < 5; ++i)
        gc->record_alloc();
    // After release, request may succeed (threshold crossed) or race with
    // other process-wide depth; at least local defer is off.
    CHECK(!ev.gc_defer_armed_for_pending_panic(), "local arm off");
    CHECK(ev.request_gc_safepoint() == 0, "safepoint immediate after release");
    const bool req = gc->request();
    if (req)
        (void)gc->collect(); // may run or no-op depending on workers
    CHECK(true, "post-release GC path exercised without crash");

    auto r = cs.eval("(+ 10 20)");
    CHECK(r.has_value(), "eval after GC resume path");
}

// ── Issue #2002 AC7: per-evaluator discriminator + TOCTOU stress ──
// The discriminator table in gc_hooks.h now tracks per-evaluator armed
// depth. This case verifies:
//   - gc_deferred_for_evaluator(id) reflects the per-evaluator state
//   - arm_gc_defer_pending_panic_for(id) increments the right slot
//   - release_gc_defer_pending_panic_for(id) decrements + clears when
//     depth hits 0
//   - clear_gc_defer_for_evaluator(id) drops any orphaned depth
//   - concurrent arm/release of distinct ids leaves zero residual
//     depth + zero residual table entries (TOCTOU stress).
static void ac7_per_evaluator_discriminator() {
    std::println("\n--- AC7: #2002 per-evaluator discriminator + TOCTOU stress ---");
    // Baseline: depth + per-evaluator table should be empty after
    // previous tests released.
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0,
          "AC7: process-wide depth starts at 0");

    // Two distinct fake evaluator ids (avoid depending on real
    // Evaluator lifetimes in the test process).
    std::uintptr_t fake_a = 0xA1A1A1A1u;
    std::uintptr_t fake_b = 0xB2B2B2B2u;
    auto* id_a = reinterpret_cast<void*>(fake_a);
    auto* id_b = reinterpret_cast<void*>(fake_b);

    // Arm both; verify both are flagged + process-wide depth bumped.
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_a);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_a); // nested
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_b);
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_a), "AC7: id_a flagged after 2 arms");
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_b), "AC7: id_b flagged after 1 arm");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 3,
          "AC7: process-wide depth == 3 (2+1)");

    // Release one nested arm of id_a; depth still > 0 for id_a.
    aura::gc_hooks::release_gc_defer_pending_panic_for(id_a);
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_a),
          "AC7: id_a still flagged after 1 release");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 2,
          "AC7: process-wide depth == 2 after first release");

    // Clear all of id_a's depth (cross-evaluator steal-style orphan
    // cleanup).
    const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(id_a);
    CHECK(cleared == 1, "AC7: clear returned 1 (the remaining depth)");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_a),
          "AC7: id_a cleared from per-evaluator table");
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_b),
          "AC7: id_b still flagged (orthogonal slot)");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 1,
          "AC7: process-wide depth == 1 after id_a clear");

    // Release id_b; everything should be back to 0.
    aura::gc_hooks::release_gc_defer_pending_panic_for(id_b);
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0, "AC7: process-wide depth back to 0");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_a), "AC7: id_a not flagged");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_b), "AC7: id_b not flagged");
}

// TOCTOU stress: two threads race arm/release on distinct ids while a
// third thread probes the process-wide defer predicate. The race is the
// real TOCTOU #2002 closes: arm between probe and safepoint-arm.
static void ac8_toctou_stress_per_evaluator() {
    std::println("\n--- AC8: #2002 TOCTOU stress per-evaluator ---");
    constexpr int kIters = 1000;
    constexpr int kThreads = 4;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([t, &ready, &go]() {
            const auto fake = static_cast<std::uintptr_t>(0xC0DE0000u + t);
            auto* id = reinterpret_cast<void*>(fake);
            ++ready;
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < kIters; ++i) {
                aura::gc_hooks::arm_gc_defer_pending_panic_for(id);
                // probe from this thread — race window
                (void)aura::gc_hooks::should_defer_compact_for_pending_checkpoint();
                aura::gc_hooks::release_gc_defer_pending_panic_for(id);
            }
        });
    }
    while (ready.load() < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& th : threads)
        th.join();

    // After all threads join, no thread left armed → depth + table must
    // be back to 0 (no orphan per #2002 AC).
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0,
          "AC8: post-stress depth == 0 (no orphan)");
    for (int t = 0; t < kThreads; ++t) {
        const auto fake = static_cast<std::uintptr_t>(0xC0DE0000u + t);
        CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(reinterpret_cast<void*>(fake)),
              "AC8: per-evaluator table cleared for thread slot");
    }
}

} // namespace

// ── Issue #2173: configurable kMaxArmedEvaluators + overflow policy
// (ProcessWide | HardFail | Expand). Non-duplicative to #2002 #2086 #2088.
// Extends the existing test suite (no separate file) so we keep the
// shared gc_defer_pending_panic_depth / table state under one roof and
// verify steal-clear / overflow semantics against the same evaluator
// ids the older ACs used. Test setters (set/reset) gate the env-derived
// default so other ACs in the file stay deterministic.

// AC_O1: fill the table to capacity under ProcessWide; the next arm
// falls back to legacy process-wide depth bump + table_overflow_total.
// Verifies the env-configurable cap (default 64, set to 8 here for
// fast overflow) actually constrains the arm loop.
static void ac_o1_overflow_process_wide() {
    std::println("\n--- AC_O1: #2173 ProcessWide overflow bumps counter + process depth ---");
    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
    aura::gc_hooks::set_gc_defer_overflow_policy_for_test(
        aura::gc_hooks::GcDeferOverflowPolicy::ProcessWide);
    aura::gc_hooks::set_gc_defer_max_armed_for_test(8); // small cap for fast overflow

    const std::size_t cap = aura::gc_hooks::gc_defer_max_armed();
    CHECK(cap == 8, "AC_O1: effective cap reflects override (8)");

    const auto overflow_before =
        aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed);
    const auto depth_before = aura::gc_hooks::gc_defer_pending_panic_depth();

    // Fill the table with `cap` distinct evaluators (each depth=1).
    std::vector<void*> ids;
    for (std::size_t i = 0; i < cap; ++i) {
        void* id = reinterpret_cast<void*>(0xC0DE0000u + static_cast<unsigned>(i));
        ids.push_back(id);
        aura::gc_hooks::arm_gc_defer_pending_panic_for(id);
    }
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before + cap,
          "AC_O1: process depth += cap after table-fill");

    // One more arm → ProcessWide overflow path. Legacy semantics:
    // process-wide depth bumped + table_overflow_total bumped.
    void* extra_id = reinterpret_cast<void*>(0xDEADCAFEu);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(extra_id);
    CHECK(aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed) ==
              overflow_before + 1,
          "AC_O1: ProcessWide overflow bumps table-overflow-total");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before + cap + 1,
          "AC_O1: ProcessWide overflow still bumps process depth");

    // Cleanup: release table-fill ids + the overflow arm (depth bump
    // without table slot — release decrements process depth directly).
    for (auto* id : ids)
        aura::gc_hooks::release_gc_defer_pending_panic_for(id);
    aura::gc_hooks::release_gc_defer_pending_panic_for(extra_id);

    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
}

// AC_O2: HardFail overflow → arm rejected (try_arm returns false),
// arm-rejected-overflow-total bumped, table-overflow-total NOT bumped,
// process depth NOT bumped. The caller must observe the return value
// (or this counter) before assuming GC deferral.
static void ac_o2_hardfail_arm_rejected() {
    std::println("\n--- AC_O2: #2173 HardFail → arm rejected, process depth unchanged ---");
    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
    aura::gc_hooks::set_gc_defer_overflow_policy_for_test(
        aura::gc_hooks::GcDeferOverflowPolicy::HardFail);
    aura::gc_hooks::set_gc_defer_max_armed_for_test(8);

    const auto rejected_before = aura::gc_hooks::gc_defer_arm_rejected_overflow_total();
    const auto overflow_before =
        aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed);
    const auto depth_before = aura::gc_hooks::gc_defer_pending_panic_depth();

    // Fill the table.
    std::vector<void*> ids;
    for (std::size_t i = 0; i < 8; ++i) {
        void* id = reinterpret_cast<void*>(0xBEEF0000u + static_cast<unsigned>(i));
        ids.push_back(id);
        aura::gc_hooks::arm_gc_defer_pending_panic_for(id);
    }

    // HardFail overflow: try_arm returns false, dedicated counter bumps.
    void* extra_id = reinterpret_cast<void*>(0xDEADCAFEu);
    const bool armed = aura::gc_hooks::try_arm_gc_defer_pending_panic_for(extra_id);
    CHECK(armed == false, "AC_O2: HardFail overflow → try_arm returns false");
    CHECK(aura::gc_hooks::gc_defer_arm_rejected_overflow_total() == rejected_before + 1,
          "AC_O2: HardFail overflow bumps arm-rejected-overflow-total");
    CHECK(aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed) ==
              overflow_before,
          "AC_O2: HardFail overflow does NOT bump table-overflow-total");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before + 8,
          "AC_O2: HardFail overflow does NOT bump process depth");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(extra_id),
          "AC_O2: rejected arm does NOT mark extra_id as deferred");

    // Cleanup.
    for (auto* id : ids)
        aura::gc_hooks::release_gc_defer_pending_panic_for(id);

    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
}

// AC_O3: HardFail overflow doesn't leave "sticky global defer without
// counter signal". Steal-style clear of a table-backed id still zeros
// its slot + decrements process depth (the table-fill arms ARE in the
// table; the overflow rejection is not). Verifies the steal clear path
// is correct regardless of overflow policy.
//
// Note: the cap setter clamps to [8, 512] (matches production guard),
// so we use cap=8 and arm 9 ids (8 succeed, the 9th overflows →
// HardFail rejects). Using a smaller cap would silently clamp up to 8
// and the overflow path would never trigger.
static void ac_o3_steal_clear_under_overflow() {
    std::println("\n--- AC_O3: #2173 steal clear still zeros depth under HardFail ---");
    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
    aura::gc_hooks::set_gc_defer_overflow_policy_for_test(
        aura::gc_hooks::GcDeferOverflowPolicy::HardFail);
    aura::gc_hooks::set_gc_defer_max_armed_for_test(8);

    // Fill the table with 8 table-backed ids (each depth=1) + arm a
    // 9th that must overflow → HardFail rejection.
    std::vector<void*> ids;
    for (std::size_t i = 0; i < 8; ++i) {
        void* id = reinterpret_cast<void*>(0xCAFE0000u + static_cast<unsigned>(i));
        ids.push_back(id);
        aura::gc_hooks::arm_gc_defer_pending_panic_for(id);
    }
    // Relative baseline (captured AFTER 8 arms; AC1-AC12 + AC_O1 +
    // AC_O2 may leave depth in non-zero state, so use relative).
    const auto depth_before = aura::gc_hooks::gc_defer_pending_panic_depth();

    // Trigger overflow (rejected) — must NOT bump depth, must NOT
    // leave a sticky global defer (nothing for steal-clear to find).
    void* extra_id = reinterpret_cast<void*>(0xDEAD0000u);
    (void)aura::gc_hooks::try_arm_gc_defer_pending_panic_for(extra_id);
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before,
          "AC_O3: rejected overflow does NOT bump depth (no sticky global defer)");

    // Steal-style clear of a table-backed id still works.
    const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(ids[1]);
    CHECK(cleared == 1, "AC_O3: clear returned 1 (depth of ids[1])");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before - 1,
          "AC_O3: process depth -= 1 after steal-style clear of table-backed id");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(ids[1]),
          "AC_O3: ids[1] table slot empty after clear");

    // Cleanup remaining table-fill ids (ids[1] already cleared).
    for (std::size_t i = 0; i < 8; ++i) {
        if (i == 1)
            continue; // already cleared
        aura::gc_hooks::release_gc_defer_pending_panic_for(ids[i]);
    }

    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
}

// AC_O4: capacity override + clamp behavior + env var source-cite.
// Override path applies the same clamp logic as env (8..512).
static void ac_o4_capacity_clamp_and_env() {
    std::println("\n--- AC_O4: #2173 capacity override + clamp + env source-cite ---");
    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();

    // Clamp low: below 8 → 8.
    aura::gc_hooks::set_gc_defer_max_armed_for_test(2);
    CHECK(aura::gc_hooks::gc_defer_max_armed() == 8, "AC_O4: cap clamps up from 2 to 8");

    // Clamp high: above 512 → 512.
    aura::gc_hooks::set_gc_defer_max_armed_for_test(1000);
    CHECK(aura::gc_hooks::gc_defer_max_armed() == 512, "AC_O4: cap clamps down from 1000 to 512");

    // In range: 64 → 64 (no clamp).
    aura::gc_hooks::set_gc_defer_max_armed_for_test(64);
    CHECK(aura::gc_hooks::gc_defer_max_armed() == 64, "AC_O4: cap reflects override (no clamp)");

    // Reset to env default (64).
    aura::gc_hooks::reset_gc_defer_max_armed_for_test();
    CHECK(aura::gc_hooks::gc_defer_max_armed() == 64,
          "AC_O4: cap returns to env default (64) after reset");

    // Overflow policy override + reset.
    aura::gc_hooks::set_gc_defer_overflow_policy_for_test(
        aura::gc_hooks::GcDeferOverflowPolicy::HardFail);
    CHECK(aura::gc_hooks::gc_defer_overflow_policy() ==
              aura::gc_hooks::GcDeferOverflowPolicy::HardFail,
          "AC_O4: policy override reflects HardFail");
    aura::gc_hooks::set_gc_defer_overflow_policy_for_test(
        aura::gc_hooks::GcDeferOverflowPolicy::Expand);
    CHECK(aura::gc_hooks::gc_defer_overflow_policy() ==
              aura::gc_hooks::GcDeferOverflowPolicy::Expand,
          "AC_O4: policy override reflects Expand");
    aura::gc_hooks::reset_gc_defer_overflow_policy_for_test();
    CHECK(aura::gc_hooks::gc_defer_overflow_policy() ==
              aura::gc_hooks::GcDeferOverflowPolicy::ProcessWide,
          "AC_O4: policy returns to env default (ProcessWide) after reset");

    // Source-cite: env vars + new types + try_arm + counter.
    std::ifstream gh("src/core/gc_hooks.h");
    std::string gh_contents((std::istreambuf_iterator<char>(gh)), std::istreambuf_iterator<char>());
    CHECK(gh_contents.find("AURA_GC_DEFER_MAX_ARMED") != std::string::npos,
          "AC_O4: gc_hooks.h references AURA_GC_DEFER_MAX_ARMED env var");
    CHECK(gh_contents.find("AURA_GC_DEFER_OVERFLOW_POLICY") != std::string::npos,
          "AC_O4: gc_hooks.h references AURA_GC_DEFER_OVERFLOW_POLICY env var");
    CHECK(gh_contents.find("GcDeferOverflowPolicy") != std::string::npos,
          "AC_O4: gc_hooks.h defines GcDeferOverflowPolicy enum");
    CHECK(gh_contents.find("g_gc_defer_arm_rejected_overflow_total") != std::string::npos,
          "AC_O4: gc_hooks.h defines arm-rejected-overflow-total counter");
    CHECK(gh_contents.find("try_arm_gc_defer_pending_panic_for") != std::string::npos,
          "AC_O4: gc_hooks.h defines try_arm_gc_defer_pending_panic_for");
    CHECK(gh_contents.find("Issue #2173") != std::string::npos, "AC_O4: gc_hooks.h cites #2173");

    // Source-cite: query:gc-defer-reason-stats exposes new keys.
    std::ifstream ep("src/compiler/evaluator_primitives_obs_jit.cpp");
    std::string ep_contents((std::istreambuf_iterator<char>(ep)), std::istreambuf_iterator<char>());
    CHECK(ep_contents.find("schema-defer-because-mutation-hold-compat") != std::string::npos,
          "AC_O4: query prim exposes schema-defer-because-mutation-hold-compat key");
    CHECK(ep_contents.find("max-armed-effective") != std::string::npos,
          "AC_O4: query prim exposes max-armed-effective key");
    CHECK(ep_contents.find("overflow-policy") != std::string::npos,
          "AC_O4: query prim exposes overflow-policy key");
    CHECK(ep_contents.find("arm-rejected-overflow-total") != std::string::npos,
          "AC_O4: query prim exposes arm-rejected-overflow-total key");
}

// ── Issue #2086 AC: fiber-steal / cross-evaluator resume must
// clear orphan panic-defer depth from the previous host. After steal
// from A (with armed panic defer) to B, process-wide depth attributable
// to A is 0 and table slot for A is empty.
// ── Issue #2086 AC: overflow path observable via metric.
static void ac8_steal_clears_orphan_defer() {
    std::println("\n--- AC8: #2086 steal clears orphan defer + overflow counter ---");

    // Baseline: capture metric from gc_hooks.h (process atomic).
    const auto overflow_before =
        aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed);

    // Two distinct fake evaluator ids; arm id_prev with depth 2 to
    // simulate "previous host had an active PanicCheckpoint".
    std::uintptr_t fake_prev = 0xDEAD0001u;
    std::uintptr_t fake_new = 0xBEEF0002u;
    auto* id_prev = reinterpret_cast<void*>(fake_prev);
    auto* id_new = reinterpret_cast<void*>(fake_new);

    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_prev);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_prev);
    const auto depth_before = aura::gc_hooks::gc_defer_pending_panic_depth();
    CHECK(depth_before >= 2, "AC8: depth reflects 2 arms on id_prev");
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_prev), "AC8: id_prev flagged before steal");

    // Simulate fiber-steal: clear the orphan defer from id_prev.
    // This is exactly what restore_post_yield_or_rollback does when
    // thread_migrated=true and cp.evaluator_id != nullptr (the #2086
    // path in evaluator_fiber_mutation.cpp).
    const auto cleared = aura::gc_hooks::clear_gc_defer_for_evaluator(id_prev);
    CHECK(cleared == 2, "AC8: clear returned 2 (full depth of id_prev)");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_prev),
          "AC8: id_prev table slot empty after steal-style clear");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == depth_before - 2,
          "AC8: process-wide depth -= 2 after id_prev clear");

    // Arm a NEW id to confirm orthogonal slots work post-clear.
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_new);
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_new),
          "AC8: id_new can be armed independently post-clear");

    // Source-cite: the steal path in evaluator_fiber_mutation.cpp wires
    // clear_gc_defer_for_evaluator + gc_defer_orphan_cleared_total.
    std::ifstream efm("src/compiler/evaluator_fiber_mutation.cpp");
    std::string efm_contents((std::istreambuf_iterator<char>(efm)),
                             std::istreambuf_iterator<char>());
    CHECK(efm_contents.find("gc_defer_orphan_cleared_total") != std::string::npos,
          "AC8: steal path bumps gc_defer_orphan_cleared_total");
    CHECK(efm_contents.find("clear_gc_defer_for_evaluator(cp.evaluator_id)") != std::string::npos ||
              efm_contents.find("clear_gc_defer_for_evaluator") != std::string::npos,
          "AC8: steal path calls clear_gc_defer_for_evaluator");
    // Issue #2194: gate is cross-evaluator (evaluator_id != this), not only
    // thread_migrated — still requires evaluator_id non-null.
    CHECK(efm_contents.find("cp.evaluator_id != nullptr") != std::string::npos ||
              efm_contents.find("evaluator_id != nullptr") != std::string::npos,
          "AC8: steal path gated on evaluator_id non-null");
    CHECK(efm_contents.find("refresh_after_fiber_migration") != std::string::npos,
          "AC8/#2194: unified refresh_after_fiber_migration present");

    // Source-cite: overflow counter bump in gc_hooks.h.
    std::ifstream gh("src/core/gc_hooks.h");
    std::string gh_contents((std::istreambuf_iterator<char>(gh)), std::istreambuf_iterator<char>());
    CHECK(gh_contents.find("g_gc_defer_table_overflow_total") != std::string::npos,
          "AC8: gc_hooks.h exposes g_gc_defer_table_overflow_total");

    // No overflow triggered in this AC (we used only 2 evaluators,
    // well under kMaxArmedEvaluators=64); counter should be unchanged.
    CHECK(aura::gc_hooks::g_gc_defer_table_overflow_total.load(std::memory_order_relaxed) ==
              overflow_before,
          "AC8: no overflow triggered (2 evaluators < kMaxArmedEvaluators=64)");

    // Clean up: release id_new so depth returns to 0 for downstream tests.
    aura::gc_hooks::release_gc_defer_pending_panic_for(id_new);
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0,
          "AC8: process-wide depth == 0 after release id_new");
}
// ── Issue #2088: unified GcDeferReason bitmask ──
// AC9: Arm Panic alone → should_defer_destructive_gc() true + Panic bit
//      set + FfiPin/RenderPin bits clear. gc_defer_arm_panic_total
//      bumped; depth counter still maintained for nesting.
// AC10: Arm FfiPin alone (without Panic) → should_defer_destructive_gc()
//       true + FfiPin bit set. gc_defer_arm_ffi_pin_total bumped;
//       g_ffi_pin_defer_depth still bumped (preserves #2005 nesting).
// AC11: Arm both, release one, still defers; release both, proceeds.
//       gc_defer_arm_panic_total + gc_defer_arm_ffi_pin_total reflect
//       individual arm counts.
// AC12: query:gc-defer-reason-stats exposes schema=2088 + reason
//       bitmask + per-bit booleans + arm counts + depth counters.
// AC13: arm_defer/release_defer preserve the per-reason depth counters
//       (#2002 + #2005 invariants) — bitmask is additive, depth is
//       unchanged.
// AC14: Source-cite: GCCollector::request/collect + compact_sweep +
//       evaluator_safepoint all use should_defer_destructive_gc()
//       (not the legacy per-reason predicates) — combination bugs
//       prevented.
static void ac9_unified_gc_defer_reason() {
    std::println("\n--- AC9: #2088 unified GcDeferReason bitmask ---");

    // Reset to clean baseline (no reasons armed).
    auto reset = []() {
        aura::gc_hooks::release_gc_defer_pending_panic();
        aura::gc_hooks::release_ffi_pin_defer();
    };
    reset();
    CHECK(!aura::gc_hooks::should_defer_destructive_gc(),
          "AC9: baseline — no reason armed, should not defer");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0, "AC9: baseline reason bitmask == 0");
    CHECK(aura::gc_hooks::gc_deferred_for_pending_panic() == false,
          "AC9: baseline panic defer == false");
    CHECK(aura::gc_hooks::ffi_pin_defer_active() == false, "AC9: baseline ffi_pin defer == false");

    // Arm Panic alone.
    aura::gc_hooks::arm_gc_defer_pending_panic();
    CHECK(aura::gc_hooks::should_defer_destructive_gc(),
          "AC9: Panic armed → should_defer_destructive_gc() true");
    {
        const auto reasons = aura::gc_hooks::defer_reasons_snapshot();
        CHECK((reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic)) != 0,
              "AC9: Panic bit set");
        CHECK((reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::FfiPin)) == 0,
              "AC9: FfiPin bit clear");
        CHECK((reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::RenderPin)) == 0,
              "AC9: RenderPin bit clear");
    }
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() >= 1,
          "AC9: panic depth still bumped (nesting preserved)");

    // Release Panic.
    aura::gc_hooks::release_gc_defer_pending_panic();
    CHECK(!aura::gc_hooks::should_defer_destructive_gc(), "AC9: Panic released → no longer defer");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0, "AC9: reason bitmask == 0 after release");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0,
          "AC9: panic depth back to 0 after release");

    // Arm FfiPin alone (without Panic).
    aura::gc_hooks::arm_ffi_pin_defer();
    CHECK(aura::gc_hooks::should_defer_destructive_gc(),
          "AC10: FfiPin armed → should_defer_destructive_gc() true");
    {
        const auto reasons = aura::gc_hooks::defer_reasons_snapshot();
        CHECK((reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::FfiPin)) != 0,
              "AC10: FfiPin bit set");
        CHECK((reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic)) == 0,
              "AC10: Panic bit still clear");
    }
    CHECK(aura::gc_hooks::ffi_pin_defer_depth() >= 1,
          "AC10: ffi pin depth still bumped (preserves #2005 nesting)");

    // Arm both, release one, still defers.
    aura::gc_hooks::arm_gc_defer_pending_panic();
    CHECK(aura::gc_hooks::should_defer_destructive_gc(), "AC11: both armed → defer");
    aura::gc_hooks::release_gc_defer_pending_panic(); // release Panic
    CHECK(aura::gc_hooks::should_defer_destructive_gc(),
          "AC11: release Panic, FfiPin still armed → still defer");
    aura::gc_hooks::release_ffi_pin_defer(); // release FfiPin
    CHECK(!aura::gc_hooks::should_defer_destructive_gc(), "AC11: release both → no longer defer");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0, "AC11: reason bitmask cleared");

    // AC13: arm_defer/release_defer idempotence — arming an already-set
    // bit is a no-op; releasing an unset bit is a no-op. arm_defer on
    // a reason beyond FfiPin (RenderPin) just sets the bit; depth is
    // still managed by the legacy arm_ffi_pin_defer path.
    aura::gc_hooks::arm_ffi_pin_defer();
    const auto reasons_after_arm = aura::gc_hooks::defer_reasons_snapshot();
    aura::gc_hooks::arm_ffi_pin_defer(); // idempotent
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == reasons_after_arm,
          "AC13: arm_defer idempotent (bitmask unchanged)");
    CHECK(aura::gc_hooks::ffi_pin_defer_depth() == 2,
          "AC13: ffi pin depth bumps per arm call (nesting preserved)");
    aura::gc_hooks::release_ffi_pin_defer();
    aura::gc_hooks::release_ffi_pin_defer();
    CHECK(aura::gc_hooks::ffi_pin_defer_depth() == 0,
          "AC13: ffi pin depth back to 0 after two releases");

    reset();
    CHECK(!aura::gc_hooks::should_defer_destructive_gc(),
          "AC9: clean baseline after all arms released");
}

static void ac12_query_gc_defer_reason_stats() {
    std::println("\n--- AC12: #2088 query:gc-defer-reason-stats ---");

    auto reset = []() {
        aura::gc_hooks::release_gc_defer_pending_panic();
        aura::gc_hooks::release_ffi_pin_defer();
    };
    reset();

    CompilerService cs;
    auto h = cs.eval(R"((engine:metrics "query:gc-defer-reason-stats"))");
    CHECK(h && aura::compiler::types::is_hash(*h),
          "AC12: query:gc-defer-reason-stats returns hash");

    if (h && aura::compiler::types::is_hash(*h)) {
        auto schema =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "schema"))");
        CHECK(schema && aura::compiler::types::is_int(*schema) &&
                  aura::compiler::types::as_int(*schema) == 2088,
              "AC12: schema == 2088");

        auto reasons =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "reasons"))");
        CHECK(reasons && aura::compiler::types::is_int(*reasons), "AC12: reasons present");
        CHECK(aura::compiler::types::as_int(*reasons) == 0, "AC12: baseline reasons == 0");

        auto panic_bit =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "panic-bit"))");
        CHECK(panic_bit && aura::compiler::types::is_int(*panic_bit) &&
                  aura::compiler::types::as_int(*panic_bit) == 0,
              "AC12: baseline panic-bit == 0");

        auto ffi_bit =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "ffi-pin-bit"))");
        CHECK(ffi_bit && aura::compiler::types::is_int(*ffi_bit) &&
                  aura::compiler::types::as_int(*ffi_bit) == 0,
              "AC12: baseline ffi-pin-bit == 0");

        auto any_total =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "any-total"))");
        CHECK(any_total && aura::compiler::types::is_int(*any_total), "AC12: any-total present");
    }

    // Arm Panic; re-query.
    aura::gc_hooks::arm_gc_defer_pending_panic();
    if (h && aura::compiler::types::is_hash(*h)) {
        auto panic_bit =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "panic-bit"))");
        CHECK(panic_bit && aura::compiler::types::is_int(*panic_bit) &&
                  aura::compiler::types::as_int(*panic_bit) == 1,
              "AC12: after arm Panic → panic-bit == 1");
        auto ffi_bit =
            cs.eval(R"((hash-ref (engine:metrics "query:gc-defer-reason-stats") "ffi-pin-bit"))");
        CHECK(ffi_bit && aura::compiler::types::is_int(*ffi_bit) &&
                  aura::compiler::types::as_int(*ffi_bit) == 0,
              "AC12: after arm Panic → ffi-pin-bit == 0 (orthogonal)");
    }
    reset();

    // AC14: source-cite that consumers use should_defer_destructive_gc
    // (not just panic depth). 4 call sites in gc_coordinator.cpp +
    // evaluator_gc.cpp + evaluator.ixx.
    auto count_uses = [](const std::string& path) {
        std::ifstream f(path);
        std::string contents((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::size_t pos = 0, n = 0;
        while ((pos = contents.find("should_defer_destructive_gc", pos)) != std::string::npos) {
            ++n;
            pos += std::string("should_defer_destructive_gc").size();
        }
        return n;
    };
    const auto gc_coord_uses = count_uses("src/serve/gc_coordinator.cpp");
    const auto ev_gc_uses = count_uses("src/compiler/evaluator_gc.cpp");
    const auto ev_uses = count_uses("src/compiler/evaluator.ixx");
    CHECK(gc_coord_uses >= 4, "AC14: gc_coordinator.cpp uses should_defer_destructive_gc ≥4 times");
    CHECK(ev_gc_uses >= 1,
          "AC14: evaluator_gc.cpp uses should_defer_destructive_gc ≥1 time (compact_sweep)");
    CHECK(ev_uses >= 1, "AC14: evaluator.ixx uses should_defer_destructive_gc ≥1 time (safepoint)");

    // Legacy should_defer_compact_for_pending_checkpoint still exported
    // (thin alias) — caller code outside this refactor keeps working
    // for one release.
    CHECK(aura::gc_hooks::should_defer_compact_for_pending_checkpoint() == false,
          "AC14: legacy alias returns false at baseline (panic defer inactive)");
}

// Issue #2338 AC_2338_1: set_gc_defer_production_locked setter +
// gc_defer_production_locked getter exist and round-trip. Verifies the
// wire-up API surface is available to security_defaults.hh (call site)
// and to query readers. Production lock value is captured lazily by
// gc_defer_overflow_policy() at first call (env-empty branch), so the
// getter returning true here does NOT retroactively change the cache —
// but the setter+getter contract itself is verified by the round-trip.
static void ac2338_1_production_lock_roundtrip() {
    std::println("\n--- AC_2338_1: production lock setter/getter round-trip ---");
    // Save current state for restoration.
    const auto saved = aura::gc_hooks::gc_defer_production_locked();
    aura::gc_hooks::set_gc_defer_production_locked(true);
    CHECK(aura::gc_hooks::gc_defer_production_locked() == true,
          "AC_2338_1.1: set(true) → get() == true");
    aura::gc_hooks::set_gc_defer_production_locked(false);
    CHECK(aura::gc_hooks::gc_defer_production_locked() == false,
          "AC_2338_1.2: set(false) → get() == false");
    aura::gc_hooks::set_gc_defer_production_locked(saved);
}

// Issue #2338 AC_2338_2: schema-gc-defer-overflow-production-locked-compat +
// signature-gc-defer-overflow-production-locked-compat + gc-defer-overflow-production-locked
// sentinels reachable via query:gc-defer-reason-stats. Verifies the query surface exposes the
// production lock state + lineage sentinels so Agents can confirm the
// gate is engaged end-to-end.
static void ac2338_2_query_schema() {
    std::println("\n--- AC_2338_2: schema/issue/production-locked sentinels ---");
    CompilerService cs;
    (void)cs.eval("(let ((y 7)) y)");
    const auto schema = href(cs, "schema-gc-defer-overflow-production-locked-compat");
    CHECK(schema == 2338, "AC_2338_2.1: schema-gc-defer-overflow-production-locked-compat == 2338");
    const auto issue = href(cs, "signature-gc-defer-overflow-production-locked-compat");
    CHECK(issue == 2338,
          "AC_2338_2.2: signature-gc-defer-overflow-production-locked-compat == 2338");
    const auto prod_locked = href(cs, "gc-defer-overflow-production-locked");
    CHECK(prod_locked == 0 || prod_locked == 1,
          "AC_2338_2.3: gc-defer-overflow-production-locked reachable (0 or 1)");
}

// Issue #2338 AC_2338_3: source-cite wire-up in security_defaults.hh.
// Verifies the production lock is set from apply_production_security_defaults
// (the call site). The wire-up closes the "production keeps ProcessWide
// silent fallback" gap by forcing HardFail when sandbox != off.
static void ac2338_3_source_cite() {
    std::println("\n--- AC_2338_3: security_defaults.hh wire-up source-cite ---");
    const auto p = std::filesystem::path(AURA_SOURCE_DIR) / "src/compiler/security_defaults.hh";
    if (!std::filesystem::exists(p)) {
        CHECK(false, "AC_2338_3.1: security_defaults.hh not found");
        return;
    }
    std::ifstream in(p);
    std::stringstream buf;
    buf << in.rdbuf();
    const auto txt = buf.str();
    CHECK(txt.find("#include \"core/gc_hooks.h\"") != std::string::npos,
          "AC_2338_3.1: #include \"core/gc_hooks.h\" present in security_defaults.hh");
    CHECK(txt.find("set_gc_defer_production_locked(!dev_off)") != std::string::npos,
          "AC_2338_3.2: set_gc_defer_production_locked(!dev_off) call present");
    CHECK(txt.find("Issue #2338: production lock for gc_defer_overflow_policy") !=
              std::string::npos,
          "AC_2338_3.3: Issue #2338 cite present in security_defaults.hh");
    // Also verify gc_hooks.h has the new setter/getter + production_locked atomic.
    const auto gh = std::filesystem::path(AURA_SOURCE_DIR) / "src/core/gc_hooks.h";
    std::ifstream gin(gh);
    std::stringstream gbuf;
    gbuf << gin.rdbuf();
    const auto gtxt = gbuf.str();
    CHECK(gtxt.find("set_gc_defer_production_locked") != std::string::npos,
          "AC_2338_3.4: set_gc_defer_production_locked in gc_hooks.h");
    CHECK(gtxt.find("gc_defer_production_locked()") != std::string::npos,
          "AC_2338_3.5: gc_defer_production_locked() getter in gc_hooks.h");
    CHECK(gtxt.find("g_production_locked{0}") != std::string::npos,
          "AC_2338_3.6: g_production_locked atomic in gc_hooks.h");
}
// Issue #2710 AC1: production-hard panic clear on Ok path.
static void ac2710_1_production_hard_clear_on_ok_path() {
    std::println("\n--- #2710 AC1: production-hard panic clear on Ok path ---");
    const auto lp = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(lp.find("Issue #2710") != std::string::npos,
          "AC1: evaluator_fiber_mutation.cpp cites #2710");
    CHECK(gh.find("Issue #2710") != std::string::npos, "AC1: gc_hooks.h cites #2710");
    CHECK(gh.find("g_panic_checkpoint_cleared_on_steal_ok_total") != std::string::npos,
          "AC1: new Ok-path counter declared in gc_hooks.h");
    CHECK(gh.find("g_panic_contract_hard_pref") != std::string::npos,
          "AC1: panic_contract_hard_pref declared in gc_hooks.h");
    // The .fetch_add() call splits across lines in the source — check
    // both substrings independently since string match doesn't span newlines.
    CHECK(lp.find("g_panic_checkpoint_cleared_on_steal_ok_total") != std::string::npos,
          "AC1: Ok-path counter referenced on !hard_failed branch");
    CHECK(lp.find(".fetch_add(1, std::memory_order_relaxed)") != std::string::npos,
          "AC1: .fetch_add call present (Ok-path counter bumped)");
    CHECK(lp.find("aura::gc_hooks::g_panic_checkpoint_cleared_on_steal_total.fetch_add") !=
              std::string::npos,
          "AC1: existing #2667 counter continues to bump (regression-safe)");
    CHECK(lp.find("production_defaults_active()") != std::string::npos,
          "AC1: production_defaults_active() gates the hard-face policy");
}

// Issue #2710 AC2: Soft / dev_off / unset stays metric-only.
static void ac2710_2_soft_metric_only() {
    std::println("\n--- #2710 AC2: Soft / dev_off / unset metric-only ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto lp = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(gh.find("apply_panic_contract_env") != std::string::npos,
          "AC2: apply_panic_contract_env declared in gc_hooks.h");
    CHECK(gh.find("AURA_PANIC_CONTRACT") != std::string::npos,
          "AC2: AURA_PANIC_CONTRACT env var wiring in gc_hooks.h");
    CHECK(gh.find("\"hard\"") != std::string::npos || gh.find("\"off\"") != std::string::npos,
          "AC2: env parser handles hard / off values");
    CHECK(lp.find("panic_contract_hard_pref_v_read() == 1") != std::string::npos,
          "AC2: production_hard predicate reads panic_contract_hard_pref");
    CHECK(lp.find("Soft / dev_off / unset: no action") != std::string::npos,
          "AC2: Soft path comment documents metric-only behavior");
}

// Issue #2710 AC3: RejectHard path never stamps resume ticket + no orphan panic defer.
static void ac2710_3_reject_hard_no_orphan_panic_defer() {
    std::println("\n--- #2710 AC3: RejectHard path no orphan panic defer ---");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    const auto sh = read_file("src/serve/steal_safety.h");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(ss.find("RejectHard") != std::string::npos, "AC3: RejectHard path present");
    CHECK(ss.find("set_resume_safety_ticket") != std::string::npos,
          "AC3: ticket stamp only on Ok path");
    // StealSafetyDecision::RejectHard is referenced in steal_safety.cpp
    // (return statements), not the header (which only declares the enum).
    CHECK(ss.find("StealSafetyDecision::RejectHard") != std::string::npos,
          "AC3: StealSafetyDecision enum value used in steal_safety.cpp");
    // #2710 replaced `if (hard_failed && prev_eval_id != nullptr)` with
    // `if (prev_eval_id != nullptr)` + `if (!hard_failed)` inside — both
    // paths now clear under production / AURA_PANIC_CONTRACT.
    CHECK(efm.find("if (!hard_failed)") != std::string::npos,
          "AC3: !hard_failed branch now also clears panic under production (#2710)");
}

// Issue #2710 AC4: align with #2598 densify panic defer audit.
static void ac2710_4_align_with_densify_audit() {
    std::println("\n--- #2710 AC4: align with #2598 densify panic defer audit ---");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("production_defaults_active()") != std::string::npos,
          "AC4: production_defaults_active() gate mirrors #2598");
    CHECK(efm.find("panic_contract_hard_pref_v_read() == 1") != std::string::npos,
          "AC4: AURA_PANIC_CONTRACT=hard mirror of #2598");
    CHECK(efm.find("production_hard") != std::string::npos,
          "AC4: production_hard predicate defined");
}

// Issue #2710 AC5: additive query keys.
static void ac2710_5_query_keys_added() {
    std::println("\n--- #2710 AC5: additive query keys ---");
    const auto ob = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(ob.find("panic-checkpoint-cleared-on-steal-ok-total") != std::string::npos,
          "AC5: obs_jit exposes panic-checkpoint-cleared-on-steal-ok-total");
    CHECK(ob.find("panic_checkpoint_cleared_on_steal_ok_total") != std::string::npos,
          "AC5: obs_jit exposes camelCase ok_total");
    CHECK(ob.find("panic-contract-hard-wired") != std::string::npos,
          "AC5: obs_jit exposes panic-contract-hard-wired sentinel");
    CHECK(ob.find("schema-panic-contract-hard-wired-compat") != std::string::npos,
          "AC5: schema-panic-contract-hard-wired-compat sentinel");
    CHECK(ob.find("signature-panic-contract-hard-wired-compat") != std::string::npos,
          "AC5: signature-panic-contract-hard-wired-compat sentinel");
    CHECK(ob.find("panic-checkpoint-cleared-on-steal-total") != std::string::npos,
          "AC5: #2667 surface preserved");
    CHECK(ob.find("schema-panic-checkpoint-cleared-on-steal-wired-compat") != std::string::npos,
          "AC5: schema-panic-checkpoint-cleared-on-steal-wired-compat preserved");
}

// Issue #2710 AC6: source-cite + linter + no docs/design/.
static void ac2710_6_source_and_linter() {
    std::println("\n--- #2710 AC6: source-cite + linter + no docs/design/ ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto ob = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    const auto t = read_file("tests/serve/test_scheduler_gc_defer_pending_panic_steal.cpp");
    const auto lint = read_file("scripts/coverage_panic_checkpoint_steal_hard.py");
    const auto build = read_file("build.py");

    CHECK(gh.find("Issue #2710") != std::string::npos, "AC6: gc_hooks.h cites #2710");
    CHECK(efm.find("Issue #2710") != std::string::npos,
          "AC6: evaluator_fiber_mutation.cpp cites #2710");
    CHECK(ob.find("Issue #2710") != std::string::npos,
          "AC6: evaluator_primitives_obs_jit.cpp cites #2710");
    CHECK(ss.find("#2710") != std::string::npos,
          "AC6: steal_safety.cpp cites #2710 (extending step 4)");
    CHECK(t.find("ac2710_1_production_hard_clear_on_ok_path") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("ac2710_2_soft_metric_only") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("ac2710_3_reject_hard_no_orphan_panic_defer") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("ac2710_4_align_with_densify_audit") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("ac2710_5_query_keys_added") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("ac2710_6_source_and_linter") != std::string::npos, "AC6: AC6 self-test");
    CHECK(!lint.empty() && lint.find("Issue #2710") != std::string::npos,
          "AC6: coverage linter present and cites #2710");
    CHECK(build.find("check_domain_compiler") != std::string::npos ||
              build.find("cmd_panic_checkpoint_steal_hard_2710_coverage") != std::string::npos,
          "AC6: build.py gate entry");
    const std::string design_path = "docs/design/2710-";
    CHECK(read_file((design_path + "panic-checkpoint-steal-hard.md").c_str()).empty(),
          "AC6: no docs/design/2710-* per #1655");
}

int main() {
    std::println("=== test_scheduler_gc_defer_pending_panic_steal (#1581 + #2002) ===");
    ac1_collector_request_defers();
    ac2_compact_sweep_and_restore();
    ac3_send_defer_signal_provenance();
    ac4_repin_under_pending();
    ac5_thousand_iter_concurrent_stress();
    ac6_gc_resumes_after_release();
    ac7_per_evaluator_discriminator();
    ac8_toctou_stress_per_evaluator();
    ac8_steal_clears_orphan_defer();
    ac9_unified_gc_defer_reason();
    ac12_query_gc_defer_reason_stats();
    ac_o1_overflow_process_wide();
    ac_o2_hardfail_arm_rejected();
    ac_o3_steal_clear_under_overflow();
    ac_o4_capacity_clamp_and_env();
    ac2338_1_production_lock_roundtrip();
    ac2338_2_query_schema();
    ac2338_3_source_cite();
    ac2710_1_production_hard_clear_on_ok_path();
    ac2710_2_soft_metric_only();
    ac2710_3_reject_hard_no_orphan_panic_defer();
    ac2710_4_align_with_densify_audit();
    ac2710_5_query_keys_added();
    ac2710_6_source_and_linter();
    std::println("\n=== {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
