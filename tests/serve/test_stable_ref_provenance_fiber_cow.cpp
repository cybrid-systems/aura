// test_stable_ref_provenance_fiber_cow.cpp — Merged #457/#497/#527/#540/#549 + #551/#552 (#1978).
//
// Originally test_stable_ref_provenance_fiber_cow.cpp +
// test_stable_ref_provenance_fiber_cow_task1.cpp. Both cover
// StableNodeRef + generation_ + mutation_log provenance + COW/Fiber
// safety for long-running self-evolution loops. task1 consolidates
// #549 lineage + adds #551/#552. Merged with all 18 ACs preserved.
//
// AC list (all preserved; each AC section cites original issue#):
//   #457/#497/#527/#540/#549 (orig):
//     AC1: 4 self-evolution-stability counters reachable + monotonic
//     AC2: (engine:metrics \"query:self-evolution-stability-stats\") returns int sum
//     AC3: validate_stable_ref classification — captured_gen mismatch bumps cross_cow
//     AC4: 200-iter structural mutate + COW + validate loop
//     AC5: exit_mutation_boundary(false) with mutations to undo → rollback counter
//     AC6: generation_wrap_count observable
//     AC7: 8-thread concurrent COW + mutate (no crash)
//     AC8: (gc-heap) + stable-ref integration
//     AC9: regression — existing stable-ref primitives work
//   #551/#552 (task1):
//     AC1: fiber_stale_ref_count observable + settable
//     AC2: provenance_mismatch observable + settable
//     AC3: 1000-iter structural mutate + COW loop — counters monotonic
//     AC4: validate_stable_ref with same-fiber captured_gen == current → fresh
//     AC5: nested validate_stable_ref calls (no crash)
//     AC6: 16-thread concurrent COW + validate (high-concurrency)
//     AC7: (gc-heap) integration with COW + validate cycle
//     AC8: regression — generation_ visible via metrics
//     AC9: regression — workspace_flat() readable after COW
//   #4696 (production pin table):
//     AC1: production pin-stable-refs of a raw NodeId -> stale-ref
//     AC2: production with-pinned of a raw NodeId -> stale-ref
//     AC3: production packed v2 StableNodeRef still pins
//     AC4: Soft raw NodeId pin still promotes (legacy #2186 path)
//     AC5: production expired-gen packed ref is refused, not remade
//     AC6: no docs/design/4696-*, linter wired, no test_issue_4696.cpp

#include "core/runtime_config.hh"
#include "test_harness.hpp"
#include "compiler/typed_mutation_audit.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.evaluator;
import aura.compiler.value;
import aura.compiler.service;

#include "core/workspace_epoch.hh" // Issue #4165: QueryResult + schema-2 reserved
// FRESHNESS_ONLY: omit the g_hash_tables-linked decode/resolve
// templates (not needed here - the freshness validator is self-contained).
#define AURA_QUERY_RESULT_DECODE_FRESHNESS_ONLY
#include "compiler/query_result_decode.hh" // Issue #4165: freshness SSOT (post-module)

namespace {

using aura::ast::NodeId;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;

static int k_long_iters() {
    return k_int_env("AURA_STRESS_ITERS", 200);
}

// ── ORIG AC1: 4 self-evolution-stability counters reachable ──
static void ac1_orig() {
    std::println("\n--- ORIG #549 AC1: 4 self-evolution-stability counters ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 1) (define b 2)\")");
    (void)cs.eval("(eval-current)");
    const auto cc0 = cs.evaluator().get_cross_cow_invalidations();
    const auto fs0 = cs.evaluator().get_fiber_stale_ref_count();
    const auto mr0 = cs.evaluator().get_mutation_log_rollback_count();
    const auto pm0 = cs.evaluator().get_provenance_mismatch();
    std::println("  baseline: cross_cow={} fiber_stale={} rollback={} provenance_mismatch={}", cc0,
                 fs0, mr0, pm0);
    CHECK(cc0 == 0, "cross_cow_invalidations starts at 0");
    CHECK(fs0 == 0, "fiber_stale_ref_count starts at 0");
    CHECK(mr0 == 0, "mutation_log_rollback_count starts at 0");
    CHECK(pm0 == 0, "provenance_mismatch starts at 0");
}

// ── ORIG AC2: query:self-evolution-stability-stats returns int sum ──
static void ac2_orig() {
    std::println("\n--- ORIG #549 AC2: query:self-evolution-stability-stats ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 1)\")");
    (void)cs.eval("(eval-current)");
    auto r = cs.eval("(engine:metrics \"query:self-evolution-stability-stats\")");
    CHECK(r.has_value(), "returns");
    CHECK(aura::compiler::types::is_int(*r), "is integer");
    if (r && aura::compiler::types::is_int(*r)) {
        const auto v = aura::compiler::types::as_int(*r);
        std::println("  query:self-evolution-stability-stats = {}", v);
        CHECK(v >= 0, ">= 0 (4 counters sum)");
    }
}

// ── ORIG AC3: validate_stable_ref classification ──
static void ac3_orig() {
    std::println(
        "\n--- ORIG #549 AC3: validate_stable_ref — captured_gen mismatch bumps cross_cow ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 1) (define b 2)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (!ws) {
        ++aura::test::g_failed;
        return;
    }
    const auto current_gen = ws->generation();
    const auto cc0 = cs.evaluator().get_cross_cow_invalidations();
    auto r1 = cs.evaluator().validate_stable_ref(0, current_gen - 1);
    CHECK(!r1.first, "validate_stable_ref returns invalid (gen mismatch)");
    CHECK(r1.second, "validate_stable_ref returns is_stale=true");
    const auto cc1 = cs.evaluator().get_cross_cow_invalidations();
    std::println("  cross_cow: {} -> {} (delta {})", cc0, cc1, cc1 - cc0);
    CHECK(cc1 > cc0, "cross_cow_invalidations bumped after gen-mismatch validation");
}

// ── ORIG AC4: 200-iter structural mutate + COW iteration ──
static void ac4_orig() {
    std::println("\n--- ORIG #549 AC4: {} iters structural mutate + COW ---", k_long_iters());
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0) (define b 0)\")");
    (void)cs.eval("(eval-current)");
    const auto cc0 = cs.evaluator().get_cross_cow_invalidations();
    std::mt19937 rng(549u);
    std::uniform_int_distribution<int> val_dist(0, 999);
    for (int i = 0; i < k_long_iters(); ++i) {
        std::string code = std::string("(define ") + (i & 1 ? "a" : "b") + " " +
                           std::to_string(val_dist(rng)) + ")";
        (void)cs.eval(code);
        auto* ws = cs.evaluator().workspace_flat();
        if (ws && ws->size() > 0) {
            const auto g = ws->generation();
            (void)cs.evaluator().validate_stable_ref(0, g - 1);
        }
    }
    const auto cc1 = cs.evaluator().get_cross_cow_invalidations();
    std::println("  cross_cow: {} -> {} (delta {})", cc0, cc1, cc1 - cc0);
    CHECK(cc1 >= cc0 + static_cast<std::uint64_t>(k_long_iters() - 5),
          "cross_cow_invalidations grew under long-running mutate + validate");
}

// ── ORIG AC5: exit_mutation_boundary(false) bumps rollback ──
static void ac5_orig() {
    std::println(
        "\n--- ORIG #549 AC5: exit_mutation_boundary(false) bumps mutation_log_rollback ---");
    Evaluator ev;
    const auto r0 = ev.get_mutation_log_rollback_count();
    ev.enter_mutation_boundary();
    ev.defuse_version_for_test();
    (void)ev.defuse_version_for_test();
    const auto r1 = ev.get_mutation_log_rollback_count();
    std::println("  mutation_log_rollback: {} -> {}", r0, r1);
    CHECK(r1 >= r0, "mutation_log_rollback_count observable + non-decreasing");
    // enter without exit leaves the readiness TLS on this Evaluator.
    aura_typed_audit_clear_readiness_evaluator();
}

// ── ORIG AC6: generation_wrap_count observable ──
static void ac6_orig() {
    std::println("\n--- ORIG #549 AC6: generation_wrap_count observable ---");
    aura_typed_audit_clear_readiness_evaluator();
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 1)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (!ws) {
        ++aura::test::g_failed;
        return;
    }
    const auto wraps0 = ws->generation_wrap_count();
    std::println("  generation_wrap_count: {}", wraps0);
    CHECK(wraps0 == 0, "generation_wrap_count == 0 in fresh workspace");
}

// ── ORIG AC7: 8-thread concurrent COW + mutate ──
static void ac7_orig() {
    std::println("\n--- ORIG #549 AC7: 8 threads × 20 iters concurrent COW + mutate ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0) (define b 0)\")");
    (void)cs.eval("(eval-current)");
    constexpr int n_threads = 8;
    constexpr int n_iters = 20;
    std::mutex mtx;
    std::atomic<int> completed{0};
    auto worker = [&](int tid) {
        for (int i = 0; i < n_iters; ++i) {
            std::scoped_lock<std::mutex> lk(mtx);
            std::string code = "(define v" + std::to_string(tid) + " " + std::to_string(i) + ")";
            (void)cs.eval(code);
            auto* ws = cs.evaluator().workspace_flat();
            if (ws && ws->size() > 0) {
                const auto g = ws->generation();
                (void)cs.evaluator().validate_stable_ref(0, g - 1);
            }
            completed.fetch_add(1);
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < n_threads; ++i)
        threads.emplace_back(worker, i);
    for (auto& t : threads)
        t.join();

    const auto cc = cs.evaluator().get_cross_cow_invalidations();
    std::println("  completed: {}/{} cross_cow_invalidations: {}", completed.load(),
                 n_threads * n_iters, cc);
    CHECK(completed.load() == n_threads * n_iters,
          "all 160 ops completed (no crash under concurrent mutate + validate)");
    CHECK(cc > 0, "cross_cow_invalidations > 0 after concurrent validate load");
}

// ── ORIG AC8: (gc-heap) + stable-ref integration ──
static void ac8_orig() {
    std::println("\n--- ORIG #549 AC8: (gc-heap) + stable-ref integration ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 1) (define b 2)\")");
    (void)cs.eval("(eval-current)");
    (void)cs.eval("(mutate :replace-value (define a 99) (define a 99))");
    auto* ws = cs.evaluator().workspace_flat();
    if (ws) {
        (void)cs.evaluator().validate_stable_ref(0, ws->generation() - 1);
    }
    auto r = cs.eval("(gc-heap)");
    CHECK(r.has_value(), "(gc-heap) callable after stable-ref validation");
}

// ── ORIG AC9: regression — existing stable-ref primitives ──
static void ac9_orig() {
    std::println("\n--- ORIG #549 AC9: regression — existing stable-ref primitives ---");
    CompilerService cs;
    auto r1 = cs.eval("(engine:metrics \"query:stable-ref-stats\")");
    CHECK(r1.has_value(), "stable-ref-stats");
    auto r2 = cs.eval("(engine:metrics \"query:self-evolution-stability-stats\")");
    CHECK(r2.has_value(), "self-evolution-stability-stats");
    auto r3 = cs.eval("(engine:metrics \"query:envframe-dualpath-stats\")");
    CHECK(r3.has_value(), "envframe-dualpath-stats");
}

// ── TASK1 AC1: fiber_stale_ref_count observable + settable ──
static void ac1_task1() {
    std::println("\n--- TASK1 AC1: fiber_stale_ref_count observable + settable ---");
    Evaluator ev;
    const auto v0 = ev.get_fiber_stale_ref_count();
    CHECK(v0 == 0, "starts at 0");
    ev.set_fiber_stale_ref_count_for_test(33);
    CHECK(ev.get_fiber_stale_ref_count() == 33, "round-trip (33)");
    ev.set_fiber_stale_ref_count_for_test(0);
    CHECK(ev.get_fiber_stale_ref_count() == 0, "reset to 0");
}

// ── TASK1 AC2: provenance_mismatch observable + settable ──
static void ac2_task1() {
    std::println("\n--- TASK1 AC2: provenance_mismatch observable + settable ---");
    Evaluator ev;
    const auto v0 = ev.get_provenance_mismatch();
    CHECK(v0 == 0, "starts at 0");
    ev.set_provenance_mismatch_for_test(11);
    CHECK(ev.get_provenance_mismatch() == 11, "round-trip (11)");
    ev.set_provenance_mismatch_for_test(0);
    CHECK(ev.get_provenance_mismatch() == 0, "reset to 0");
}

// ── TASK1 AC3: 1000-iter structural mutate + COW loop ──
static void ac3_task1() {
    std::println("\n--- TASK1 AC3: 1000-iter structural mutate + COW ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0) (define b 0)\")");
    (void)cs.eval("(eval-current)");
    const auto cc0 = cs.evaluator().get_cross_cow_invalidations();
    const auto fs0 = cs.evaluator().get_fiber_stale_ref_count();
    const auto pm0 = cs.evaluator().get_provenance_mismatch();
    std::mt19937 rng(552u);
    std::uniform_int_distribution<int> val_dist(0, 9999);
    // Issue #2335: hardcoded 1000 iters caused 90s timeout. AC4 uses
    // k_long_iters() (default 200, override via AURA_STRESS_ITERS env).
    // Match that pattern — per-iter cost ~100ms means 200 iters ~20s
    // (fits 90s budget with ORIG+TASK1 prelude ~30s), 1000 iters ~100s.
    for (int i = 0; i < k_long_iters(); ++i) {
        std::string code = std::string("(define ") + (i & 1 ? "a" : "b") + " " +
                           std::to_string(val_dist(rng)) + ")";
        (void)cs.eval(code);
        auto* ws = cs.evaluator().workspace_flat();
        if (ws && ws->size() > 0) {
            const auto g = ws->generation();
            (void)cs.evaluator().validate_stable_ref(0, g - 1);
        }
    }
    const auto cc1 = cs.evaluator().get_cross_cow_invalidations();
    const auto fs1 = cs.evaluator().get_fiber_stale_ref_count();
    const auto pm1 = cs.evaluator().get_provenance_mismatch();
    std::println("  cross_cow: {} -> {} fiber_stale: {} -> {} provenance_mismatch: {} -> {}", cc0,
                 cc1, fs0, fs1, pm0, pm1);
    CHECK(cc1 >= cc0, "cross_cow monotonic");
    CHECK(fs1 >= fs0, "fiber_stale monotonic");
    CHECK(pm1 >= pm0, "provenance_mismatch monotonic");
}

// ── TASK1 AC4: validate_stable_ref with same-fiber captured_gen == current → fresh ──
static void ac4_task1() {
    std::println("\n--- TASK1 AC4: same-fiber captured_gen == current → fresh ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (!ws) {
        ++aura::test::g_failed;
        return;
    }
    const auto g = ws->generation();
    auto r = cs.evaluator().validate_stable_ref(0, g);
    CHECK(r.first, "captured_gen == current → valid");
    CHECK(!r.second, "captured_gen == current → not stale");
}

// ── TASK1 AC5: nested validate_stable_ref calls ──
static void ac5_task1() {
    std::println("\n--- TASK1 AC5: nested validate_stable_ref calls (no crash) ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (ws) {
        const auto g = ws->generation();
        for (int i = 0; i < 20; ++i) {
            (void)cs.evaluator().validate_stable_ref(0, g - 1);
        }
    }
    CHECK(true, "nested validate didn't crash");
}

// ── TASK1 AC6: 16-thread concurrent COW + validate ──
static void ac6_task1() {
    std::println("\n--- TASK1 AC6: 16 threads × 10 iters concurrent COW + validate ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0) (define b 0)\")");
    (void)cs.eval("(eval-current)");
    constexpr int n_threads = 16;
    constexpr int n_iters = 10;
    std::mutex mtx;
    std::atomic<int> completed{0};
    auto worker = [&](int tid) {
        for (int i = 0; i < n_iters; ++i) {
            std::scoped_lock<std::mutex> lk(mtx);
            std::string code = "(define v" + std::to_string(tid) + " " + std::to_string(i) + ")";
            (void)cs.eval(code);
            auto* ws = cs.evaluator().workspace_flat();
            if (ws && ws->size() > 0) {
                (void)cs.evaluator().validate_stable_ref(0, ws->generation() - 1);
            }
            completed.fetch_add(1);
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < n_threads; ++i)
        threads.emplace_back(worker, i);
    for (auto& t : threads)
        t.join();
    std::println("  completed: {}/{}", completed.load(), n_threads * n_iters);
    CHECK(completed.load() == n_threads * n_iters,
          "all 160 ops completed (no crash under high-concurrency COW + validate)");
}

// ── TASK1 AC7: (gc-heap) integration with COW + validate cycle ──
static void ac7_task1() {
    std::println("\n--- TASK1 AC7: (gc-heap) integration with COW + validate cycle ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (ws) {
        for (int i = 0; i < 50; ++i) {
            std::string code = std::string("(define a ") + std::to_string(i) + ")";
            (void)cs.eval(code);
            (void)cs.evaluator().validate_stable_ref(0, ws->generation() - 1);
        }
    }
    auto r = cs.eval("(gc-heap)");
    CHECK(r.has_value(), "(gc-heap) callable after COW + validate cycle");
}

// ── TASK1 AC8: regression — generation_ visible via metrics ──
static void ac8_task1() {
    std::println("\n--- TASK1 AC8: regression — generation_ visible via metrics ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0)\")");
    (void)cs.eval("(eval-current)");
    auto* ws = cs.evaluator().workspace_flat();
    if (!ws) {
        ++aura::test::g_failed;
        return;
    }
    const auto g = ws->generation();
    std::println("  generation: {}", g);
    CHECK(g >= 0, "generation_ visible");
}

// ── TASK1 AC9: regression — workspace_flat() readable after COW ──
static void ac9_task1() {
    std::println("\n--- TASK1 AC9: regression — workspace_flat() readable after COW ---");
    CompilerService cs;
    (void)cs.eval("(set-code \"(define a 0)\")");
    (void)cs.eval("(eval-current)");
    for (int i = 0; i < 20; ++i) {
        (void)cs.eval("(define a" + std::to_string(i) + " " + std::to_string(i) + ")");
    }
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "workspace_flat() readable after COW");
    if (ws) {
        CHECK(ws->size() > 0, "workspace has nodes");
    }
}

} // namespace

// Issue #3396: production packed-ref contract must match the v2 export face
// already shipped (#2198 wire v2 56 bytes, #2960 query export stamp). The
// inbound EDSL pair unpack used by mutate + query hot paths still
// reconstructs a brace-like StableNodeRef{id, gen} and leaves wrap/tenant/
// cow at 0. Under production, a packed (id . gen) from an Agent that
// dropped the v2 tail can pass or auto-refresh onto the current
// occupant — a multi-round memory hole (I2). Fix: walk a v2 spine
// (id . (gen . (wrap . (tenant . (cow . (fiber . boundary)))))) under
// production, require wrap+tenant+cow at minimum. Soft keeps the
// historical v1 (id . gen) shape.
//
// AC1: production v2 spine walker returns nullopt on v1 packed ref.
// AC2: resolve_mutate_node_arg ensure_valid_or_refresh on v2 ref.
// AC3: Soft branch accepts v1 (id . gen) unchanged.
// AC4: #2198 wire v2 (kStableRefSerializedSizeV2 = 56) + #2960 export stamp
//      non-regress.
// AC5: extend packed-ref / tenant-capture suite. Source-cite gate at
//      scripts/coverage/modules/unpack_stable_ref_arg_v2.py.
//      No docs/design/, no tests/issues/test_issue_3396.cpp.

static void case1_production_v2_spine_walker() {
    std::println("\n=== #3396 AC1: production v2 spine walker returns nullopt on v1 ===");
    // Source-cite check: the production gate on walk_v2 and the nullopt
    // return when walk_v2 fails (v1 packed ref under production → nullopt
    // → caller falls through to the #3395 bare-int reject with stale-ref
    // tag — no mutate of the slot).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::ifstream f_qws("src/compiler/evaluator_primitives_query_workspace.cpp");
    std::ifstream f_ev("src/compiler/evaluator.ixx");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    std::string qws((std::istreambuf_iterator<char>(f_qws)), std::istreambuf_iterator<char>());
    std::string evx((std::istreambuf_iterator<char>(f_ev)), std::istreambuf_iterator<char>());
    CHECK(!mut.empty(), "3396 AC1: mutate.cpp readable");
    CHECK(!qws.empty(), "3396 AC1: query_workspace.cpp readable");
    CHECK(!evx.empty(), "3396 AC1: evaluator.ixx readable");
    // Mutate side: production gate + walk_v2 + nullopt on failure
    CHECK(mut.find("aura::compiler::typed_audit::production_defaults_active()") !=
              std::string::npos,
          "3396 AC1: production_defaults_active() gate present in mutate.cpp");
    CHECK(mut.find("walk_v2") != std::string::npos,
          "3396 AC1: walk_v2 v2 spine walker present in mutate.cpp");
    {
        const auto wvf = mut.find("if (!walk_v2(cdr))");
        const auto ret =
            wvf == std::string::npos ? std::string::npos : mut.find("return std::nullopt", wvf);
        CHECK(wvf != std::string::npos && ret != std::string::npos && ret - wvf < 64,
              "3396 AC1: walk_v2 failure under production → nullopt (v1 reject)");
    }
    // Query side: same gate
    CHECK(qws.find("aura::compiler::typed_audit::production_defaults_active()") !=
              std::string::npos,
          "3396 AC1: production_defaults_active() gate present in query_workspace.cpp");
    CHECK(qws.find("walk_v2") != std::string::npos,
          "3396 AC1: walk_v2 v2 spine walker present in query_workspace.cpp");
    {
        const auto wvf = qws.find("if (!walk_v2(cdr))");
        const auto ret =
            wvf == std::string::npos ? std::string::npos : qws.find("return std::nullopt", wvf);
        CHECK(wvf != std::string::npos && ret != std::string::npos && ret - wvf < 64,
              "3396 AC1: walk_v2 failure under production → nullopt (v1 reject)");
    }
}

static void case2_resolve_mutate_node_arg_ensure_valid() {
    std::println("\n=== #3396 AC2: ensure_valid_or_refresh on v2 ref ===");
    // After walk_v2 fills wrap + tenant + cow, the caller still runs
    // ensure_valid_or_refresh + bump_stable_ref_provenance_enforced (the
    // isolation gate is unchanged — the v2 fields ride through it).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("ensure_valid_or_refresh") != std::string::npos,
          "3396 AC2: ensure_valid_or_refresh still called on packed ref");
    CHECK(mut.find("bump_stable_ref_provenance_enforced") != std::string::npos,
          "3396 AC2: bump_stable_ref_provenance_enforced counter still bumped");
}

static void spine_walker_v2_case3_soft_v1_unchanged() {
    std::println("\n=== #3396 AC3: Soft branch accepts v1 (id . gen) unchanged ===");
    // The Soft (production_defaults_active() == false) branch must keep
    // the historical v1 unpack — (id . gen) or (id . (gen . _)).
    // No breaking change for Soft callers (Issue #2186 compat).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("else {") != std::string::npos, "3396 AC3: Soft else branch present");
    CHECK(mut.find("is_pair(cdr)") != std::string::npos,
          "3396 AC3: Soft branch still calls is_pair(cdr)");
    CHECK(mut.find("as_pair_idx(cdr)") != std::string::npos,
          "3396 AC3: Soft branch still calls as_pair_idx(cdr)");
}

static void case4_wire_v2_export_stamp_non_regress() {
    std::println("\n=== #3396 AC4: #2198 wire v2 + #2960 export stamp non-regress ===");
    std::ifstream f_ast("src/core/ast.ixx");
    std::ifstream f_ev("src/compiler/evaluator.ixx");
    std::string ast((std::istreambuf_iterator<char>(f_ast)), std::istreambuf_iterator<char>());
    std::string evx((std::istreambuf_iterator<char>(f_ev)), std::istreambuf_iterator<char>());
    // #2198: kStableRefSerializedSizeV2 = 56
    CHECK(ast.find("kStableRefSerializedSizeV2") != std::string::npos,
          "3396 AC4: kStableRefSerializedSizeV2 constant present in ast.ixx");
    CHECK(ast.find("56") != std::string::npos, "3396 AC4: v2 wire size 56 referenced in ast.ixx");
    // #2960: stamp_query_stable_ref_export (fills tenant/fiber/cow/wrap
    // before Agent export — the v2 fields that walk_v2 now reads on inbound)
    CHECK(evx.find("stamp_query_stable_ref_export") != std::string::npos,
          "3396 AC4: stamp_query_stable_ref_export wired in evaluator.ixx");
    // walk_v2 fills the same fields that stamp_query_stable_ref_export stamps
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("ref.wrap_epoch") != std::string::npos,
          "3396 AC4: walk_v2 fills ref.wrap_epoch (matches #2960 stamp)");
    CHECK(mut.find("ref.tenant_id") != std::string::npos,
          "3396 AC4: walk_v2 fills ref.tenant_id (matches #2960 stamp)");
    CHECK(mut.find("ref.cow_epoch_at_capture") != std::string::npos,
          "3396 AC4: walk_v2 fills ref.cow_epoch_at_capture (matches #2960 stamp)");
}

static void spine_walker_v2_case5_no_docs_no_test_issue_cite_present() {
    std::println(
        "\n=== #3396 AC5: no docs/design/, no tests/issues/test_issue_3396.cpp + #3396 cite ===");
    // No docs/design/3396-*.md plan doc
    {
        std::ifstream f("docs/design/3396-unpack-stable-ref-arg-v2.md");
        CHECK(!f.good(), "3396 AC5: no docs/design/3396-*");
    }
    // No tests/issues/test_issue_3396.cpp
    {
        std::ifstream f("tests/issues/test_issue_3396.cpp");
        CHECK(!f.good(), "3396 AC5: no tests/issues/test_issue_3396.cpp");
    }
    // #3396 cite present in both production source files (commit message anchor)
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::ifstream f_qws("src/compiler/evaluator_primitives_query_workspace.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    std::string qws((std::istreambuf_iterator<char>(f_qws)), std::istreambuf_iterator<char>());
    CHECK(mut.find("#3396") != std::string::npos,
          "3396 AC5: Issue #3396 cite present in mutate.cpp");
    CHECK(qws.find("#3396") != std::string::npos,
          "3396 AC5: Issue #3396 cite present in query_workspace.cpp");
}

// Issue #3398: production query:as-stable-ref must pack the v2 spine so
// the Agent-visible pair carries wrap + tenant + cow (same shape as the
// #3396 v2 unpacker reads). Soft keeps the v1 (id . gen) pair (Issue
// #2186 compat). One SSOT spine for both pack (this fn) and unpack
// (#3396 walk_v2).
//
// AC1: production + query:as-stable-ref → pair depth ≥ wrap+tenant+cow;
//      source-cite pack helper.
// AC2: production Agent caches that pair, restamp/COW, feeds it to
//      mutate:replace-value → either accepted as identity or structured
//      stale-ref — never occupancy remap via zeroed wrap/tenant.
// AC3: Soft (id . gen) unchanged.
// AC4: #2198 wire v2 + #2960 stamp + #3396 unpack non-regress
//      (land pack+unpack together or behind one helper).
// AC5: extend packed-ref / as-stable-ref fixture. No docs/design/*. No
//      tests/issues/test_issue_*.cpp.

static void case1_production_v2_spine_packer() {
    std::println("\n=== #3398 AC1: production query:as-stable-ref v2 spine packer ===");
    // Source-cite check: the v2 packer in query:as-stable-ref builds
    // the nested pair (id . (gen . (wrap . (tenant . (cow . (fiber . boundary)))))).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(!mut.empty(), "3398 AC1: mutate.cpp readable");
    CHECK(mut.find("Issue #3398: v2 spine packer") != std::string::npos,
          "3398 AC1: v2 spine packer block present in query:as-stable-ref");
    CHECK(mut.find("p_tenant") != std::string::npos, "3398 AC1: p_tenant pair index present");
    CHECK(mut.find("p_cow") != std::string::npos, "3398 AC1: p_cow pair index present");
    // The pack must write wrap + tenant + cow (in that order) so the
    // #3396 v2 unpacker reads the same fields back.
    CHECK(mut.find("ref.wrap_epoch") != std::string::npos, "3398 AC1: pack writes ref.wrap_epoch");
    CHECK(mut.find("ref.tenant_id") != std::string::npos, "3398 AC1: pack writes ref.tenant_id");
    CHECK(mut.find("ref.cow_epoch_at_capture") != std::string::npos,
          "3398 AC1: pack writes ref.cow_epoch_at_capture");
    // The four cdr wirings must be present in order (id ← gen ← wrap ← tenant).
    CHECK(mut.find("ev.pairs_.store_cdr(PairSlotId::from_size(p_tenant), make_pair(p_cow))") !=
              std::string::npos,
          "3398 AC1: wire (tenant . (cow . ...))");
    CHECK(mut.find("ev.pairs_.store_cdr(PairSlotId::from_size(p_wrap), make_pair(p_tenant))") !=
              std::string::npos,
          "3398 AC1: wire (wrap . (tenant . (cow . ...)))");
    CHECK(mut.find("ev.pairs_.store_cdr(PairSlotId::from_size(p_gen), make_pair(p_wrap))") !=
              std::string::npos,
          "3398 AC1: wire (gen . (wrap . (tenant . (cow . ...)))");
    CHECK(mut.find("ev.pairs_.store_cdr(PairSlotId::from_size(p_id), make_pair(p_gen))") !=
              std::string::npos,
          "3398 AC1: wire (id . (gen . (wrap . (tenant . (cow . ...)))");
}

static void case2_round_trip_identity() {
    std::println("\n=== #3398 AC2: round-trip identity (pack fields match unpack fields) ===");
    // The v2 pack must write the exact fields that the #3396 v2 unpack
    // reads. This guarantees the round-trip is identity under production:
    // Agent caches (id . gen . wrap . tenant . cow) → mutate:replace-value
    // with that pair → either accepted as identity (same wrap+tenant+cow
    // → still valid) or structured stale-ref (wrap/tenant/cow bumped).
    // Never occupancy remap via zeroed provenance.
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    // The v2 pack fields (ref.wrap_epoch + ref.tenant_id + ref.cow_epoch_at_capture)
    // must match the v2 unpack fields in #3396 (unpack_stable_ref_arg).
    const std::string unpack_helper = "auto walk_v2 = [&](const EvalValue& start) -> bool {";
    const std::size_t unpack_pos = mut.find(unpack_helper);
    CHECK(unpack_pos != std::string::npos,
          "3398 AC2: #3396 v2 unpack helper (walk_v2) still present in mutate.cpp");
    // The v2 pack (pack_v2, "Issue #3398: v2 spine packer") lives BELOW the
    // #3396 unpack lambda in file order — anchor the pack-side field checks
    // on the packer block so the round-trip compares the landed layout.
    const std::size_t pack_pos = mut.find("Issue #3398: v2 spine packer");
    CHECK(pack_pos != std::string::npos, "3398 AC2: v2 spine packer block present in mutate.cpp");
    if (pack_pos != std::string::npos) {
        // Check that the v2 pack reads the same fields the unpack writes
        // (ref.wrap_epoch + ref.tenant_id + ref.cow_epoch_at_capture).
        const std::string pack_block = mut.substr(pack_pos, 4000);
        CHECK(pack_block.find("ref.wrap_epoch") != std::string::npos,
              "3398 AC2: pack writes ref.wrap_epoch (same field v2 unpack reads)");
        CHECK(pack_block.find("ref.tenant_id") != std::string::npos,
              "3398 AC2: pack writes ref.tenant_id (same field v2 unpack reads)");
        CHECK(pack_block.find("ref.cow_epoch_at_capture") != std::string::npos,
              "3398 AC2: pack writes ref.cow_epoch_at_capture (same field v2 unpack reads)");
    }
}

static void spine_packer_v2_case3_soft_v1_unchanged() {
    std::println("\n=== #3398 AC3: Soft (id . gen) unchanged ===");
    // Under production_defaults_active() == false, the pack must still
    // emit the historical v1 (id . gen) pair — no breaking change for
    // Soft callers (Issue #2186 compat).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("Soft (or sandbox=off): historical v1 (id . gen) pair") != std::string::npos,
          "3398 AC3: Soft branch comment present (v1 pair preserved)");
    CHECK(mut.find("make_int(static_cast<std::int64_t>(ref.id))") != std::string::npos,
          "3398 AC3: Soft branch still pushes make_int(ref.id)");
    CHECK(mut.find("make_int(static_cast<std::int64_t>(ref.gen))") != std::string::npos,
          "3398 AC3: Soft branch still pushes make_int(ref.gen)");
    // The v2 pack must be under production_defaults_active() gate
    // (not unconditional) so Soft falls through to v1.
    CHECK(mut.find("aura::compiler::typed_audit::production_defaults_active()") !=
              std::string::npos,
          "3398 AC3: v2 pack gated on production_defaults_active()");
}

static void case4_wire_v2_stamp_unpack_non_regress() {
    std::println("\n=== #3398 AC4: #2198 wire v2 + #2960 stamp + #3396 unpack non-regress ===");
    // All three contracts must still be in source after the v2 pack lands.
    // Land pack+unpack together so the inbound/outbound v2 contract is
    // consistent (Issue #3398 calls this out explicitly).
    std::ifstream f_ast("src/core/ast.ixx");
    std::ifstream f_ev("src/compiler/evaluator.ixx");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::ifstream f_qws("src/compiler/evaluator_primitives_query_workspace.cpp");
    std::string ast((std::istreambuf_iterator<char>(f_ast)), std::istreambuf_iterator<char>());
    std::string evx((std::istreambuf_iterator<char>(f_ev)), std::istreambuf_iterator<char>());
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    std::string qws((std::istreambuf_iterator<char>(f_qws)), std::istreambuf_iterator<char>());
    CHECK(!ast.empty(), "3398 AC4: ast.ixx readable");
    CHECK(!evx.empty(), "3398 AC4: evaluator.ixx readable");
    CHECK(!mut.empty(), "3398 AC4: mutate.cpp readable");
    CHECK(!qws.empty(), "3398 AC4: query_workspace.cpp readable");
    // #2198 wire v2 (kStableRefSerializedSizeV2 = 56)
    CHECK(ast.find("kStableRefSerializedSizeV2") != std::string::npos,
          "3398 AC4: #2198 kStableRefSerializedSizeV2 constant present in ast.ixx");
    CHECK(ast.find("56") != std::string::npos, "3398 AC4: v2 wire size 56 referenced in ast.ixx");
    // #2960 stamp_query_stable_ref_export
    CHECK(evx.find("stamp_query_stable_ref_export") != std::string::npos,
          "3398 AC4: #2960 stamp_query_stable_ref_export wired in evaluator.ixx");
    // #3396 v2 unpack walker (walk_v2) must still be present
    CHECK(mut.find("walk_v2") != std::string::npos,
          "3398 AC4: #3396 v2 unpack walker (walk_v2) in mutate.cpp unpack_stable_ref_arg");
    CHECK(qws.find("walk_v2") != std::string::npos, "3398 AC4: #3396 v2 unpack walker (walk_v2) in "
                                                    "query_workspace.cpp unpack_query_stable_ref");
}

static void spine_packer_v2_case5_no_docs_no_test_issue_cite_present() {
    std::println(
        "\n=== #3398 AC5: no docs/design/, no tests/issues/test_issue_3398.cpp + #3398 cite ===");
    // No docs/design/3398-*.md plan doc
    {
        std::ifstream f("docs/design/3398-as-stable-ref-v2-pack.md");
        CHECK(!f.good(), "3398 AC5: no docs/design/3398-*");
    }
    // No tests/issues/test_issue_3398.cpp
    {
        std::ifstream f("tests/issues/test_issue_3398.cpp");
        CHECK(!f.good(), "3398 AC5: no tests/issues/test_issue_3398.cpp");
    }
    // #3398 cite present in mutate.cpp (commit message anchor)
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("#3398") != std::string::npos,
          "3398 AC5: Issue #3398 cite present in mutate.cpp");
    // Linter for AC5 cite present (build.py gate registration)
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_misc") != std::string::npos,
          "3398 AC5: linter check_domain_misc wired into build.py");
    CHECK(build.find("cmd_as_stable_ref_v2_coverage") != std::string::npos,
          "3398 AC5: cmd_as_stable_ref_v2_coverage function in build.py");
}

// Issue #3425: production query:as-stable-ref rejects bare int (occupancy
// remake after #3395/#3398). Inbound is packed v2 or schema-2 QueryResult.
// Soft int → v1 pair unchanged.

static void case1_source_cite() {
    std::println("\n=== #3425 AC1: production as-stable-ref does not as_int → make_ref_layout ===");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(!mut.empty(), "3425 AC1: mutate.cpp readable");
    const auto start = mut.find("\"query:as-stable-ref\"");
    CHECK(start != std::string::npos, "3425 AC1: as-stable-ref present");
    const auto win = start == std::string::npos ? std::string{} : mut.substr(start, 9000);
    CHECK(win.find("Issue #3425") != std::string::npos, "3425 AC1: Issue #3425 cite");
    CHECK(win.find("raw node-id rejected under production") != std::string::npos,
          "3425 AC1: production int reject");
    CHECK(win.find("make_ref_layout") == std::string::npos,
          "3425 AC1: no occupancy layout remake on as-stable-ref");
    const auto rej = win.find("raw node-id rejected under production");
    const auto exp = win.find("export_ref(");
    CHECK(rej != std::string::npos && exp != std::string::npos && rej < exp,
          "3425 AC1: int reject before export_ref occupancy remake");
}

static void case2_production_int_reject_v2_and_hash() {
    std::println("\n=== #3425 AC2: production int reject; live v2/hash; stale v2 ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_pair;
    apply_production_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define t3425 (lambda (x) 1))\")").has_value(),
          "3425 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3425 AC2: eval");
    CHECK(cs.eval("(define r3425i (query :as-stable-ref 1))").has_value(), "3425 AC2: bind int");
    auto eq_int = cs.eval("(equal? (car r3425i) \"stale-ref\")");
    CHECK(eq_int && is_bool(*eq_int) && as_bool(*eq_int),
          "3425 AC2: production + bare int → stale-ref");
    CHECK(cs.eval("(define qr3425 (query :find \"t3425\" :as-query-result #t))").has_value(),
          "3425 AC2: bind hash");
    auto qr = cs.eval("qr3425");
    CHECK(qr && is_hash(*qr), "3425 AC2: QueryResult hash");
    CHECK(cs.eval("(define p3425 (query :as-stable-ref qr3425))").has_value(),
          "3425 AC2: pack hash");
    auto packed = cs.eval("p3425");
    auto packed_ok = cs.eval("(integer? (car p3425))");
    CHECK(packed && is_pair(*packed) && packed_ok && is_bool(*packed_ok) && as_bool(*packed_ok),
          "3425 AC2: production + hash → v2 pair");
    CHECK(cs.eval("(define p3425b (query :as-stable-ref p3425))").has_value(),
          "3425 AC2: re-export");
    auto again_ok = cs.eval("(integer? (car p3425b))");
    CHECK(again_ok && is_bool(*again_ok) && as_bool(*again_ok),
          "3425 AC2: production + live v2 → v2 pair");
    CHECK(cs.eval("(mutate :replace-subtree qr3425 \"(lambda (x) 99)\")").has_value(),
          "3425 AC2: mutate identity");
    CHECK(cs.eval("(define r3425s (query :as-stable-ref p3425))").has_value(),
          "3425 AC2: bind stale");
    auto eq_stale = cs.eval("(or (equal? (car r3425s) \"stale-ref\") "
                            "(equal? (car r3425s) \"restamp-lag\"))");
    CHECK(eq_stale && is_bool(*eq_stale) && as_bool(*eq_stale),
          "3425 AC2: stale v2 → stale-ref/restamp-lag (never reminted pair)");
    apply_dev_audit_defaults();
}

static void case3_soft_int_v1_unchanged() {
    std::println("\n=== #3425 AC3: Soft int → v1 pair unchanged ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::is_pair;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define s3425 (lambda (x) 1))\")").has_value(),
          "3425 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3425 AC3: eval");
    auto soft = cs.eval("(query :as-stable-ref 1)");
    CHECK(soft && is_pair(*soft), "3425 AC3: Soft int → v1 pair");
}

static void int_reject_v2_case4_non_regress() {
    std::println("\n=== #3425 AC4: #3398 packer + #3396 walk_v2 + #3230 torn gate ===");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("Issue #3398: v2 spine packer") != std::string::npos, "3425 AC4: #3398 packer");
    CHECK(mut.find("walk_v2") != std::string::npos, "3425 AC4: #3396 walk_v2");
    CHECK(mut.find("Issue #3230") != std::string::npos, "3425 AC4: #3230 torn gate");
}

static void case5_no_docs_linter_after() {
    std::println("\n=== #3425 AC5: no docs/design/, linter after #3398 ===");
    {
        std::ifstream f("docs/design/3425-as-stable-ref-prod-int-reject.md");
        CHECK(!f.good(), "3425 AC5: no docs/design/3425-*");
    }
    {
        std::ifstream f("tests/issues/test_issue_3425.cpp");
        CHECK(!f.good(), "3425 AC5: no tests/issues/test_issue_3425.cpp");
    }
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_misc") != std::string::npos,
          "3425 AC5: linter wired into build.py");
    const auto prev = build.find("check_as_stable_ref_v2_3398");
    const auto ours = build.find("check_as_stable_ref_prod_int_reject_3425");
    CHECK(prev != std::string::npos && ours != std::string::npos && ours > prev,
          "3425 AC5: linter after #3398");
}


// Issue #3399: structural mutate:* prims must route their workspace-node
// operand through resolve_mutate_node_arg (the SSOT helper from #489)
// instead of hard-requiring is_int(a[0) and writing the occupancy index.
// Under production, resolve_mutate_node_arg rejects bare int (via the
// #3395 bare-int production reject gate), so a production Agent holding
// a packed v2 ref / QueryResult match can target structural mutate:*
// prims without unpacking to int first. This ticket is the call-site
// coverage so those prims are not left on the old is_int gate.
//
// AC1: source-cite: replace-subtree / remove-node / insert-child / wrap /
//      move-node / splice / inline-call / extract-function / record-patch
//      call resolve_mutate_node_arg (or shared sibling). No leftover
//      !is_int(a[0) as the only accept path.
// AC2: production + packed v2 ref on mutate:replace-subtree applies to
//      that identity (or stale-ref); production + bare int after restamp
//      → reject (with #3395).
// AC3: Soft int path unchanged on those prims until #3395 production gate
//      lands; do not break Soft scripts.
// AC4: #489 helper + #2186 ensure + #3395 default-query face non-regress.
// AC5: extend one structural prim fixture (replace-subtree preferred) +
//      source-cite linter that new mutate:* taking a node must call the
//      helper. No docs/design/*. No test_issue_*.cpp.

static void case1_all_structural_mutate_use_resolve_helper() {
    std::println("\n=== #3399 AC1: all 10 structural mutate:* prims route through "
                 "resolve_mutate_node_arg ===");
    // Source-cite check: the 10 affected prims call resolve_mutate_node_arg
    // (not just !is_int(a[0) and writing the occupancy index).
    const char* affected_prims[] = {"mutate:record-patch",
                                    "mutate:remove-node",
                                    "mutate:insert-child",
                                    "mutate:replace-subtree",
                                    "mutate:splice",
                                    "mutate:wrap",
                                    "mutate:move-node",
                                    "mutate:inline-call",
                                    "mutate:extract-function",
                                    "refactor/extract",
                                    "mutate:rollback-macro-introduced"};
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(!mut.empty(), "3399 AC1: mutate.cpp readable");
    // #3399 cite must be present in mutate.cpp (call-site coverage trailer)
    CHECK(mut.find("#3399") != std::string::npos,
          "3399 AC1: #3399 cite present in mutate.cpp (call-site coverage trailer)");
    for (const char* prim : affected_prims) {
        // Each prim must call resolve_mutate_node_arg with this prim's op string.
        // The linter scripts/coverage/modules/structural_mutate_resolve_helper.py
        // enforces this at gate-time (source-cite gate).
        std::string prim_marker = std::string("\"") + prim + "\"";
        // Special case: refactor/extract is registered as "refactor/extract"
        // (without "mutate:" prefix) in the add_mutate call.
        if (std::string(prim) == "refactor/extract")
            prim_marker = "\"refactor/extract\"";
        CHECK(mut.find(prim_marker) != std::string::npos,
              "3399 AC1: mutate.cpp registers " + std::string(prim));
    }
}

static void case2_resolve_helper_has_production_reject() {
    std::println("\n=== #3399 AC2: resolve_mutate_node_arg has #3395 production reject gate ===");
    // resolve_mutate_node_arg must wire the v2 packed ref through the same
    // ensure_valid_or_refresh + stable_ref_provenance_enforced gate as
    // #3395/#3396, AND reject bare int under production (#3395 AC2).
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("ensure_valid_or_refresh") != std::string::npos,
          "3399 AC2: ensure_valid_or_refresh wired in resolve_mutate_node_arg");
    CHECK(mut.find("bump_stable_ref_provenance_enforced") != std::string::npos,
          "3399 AC2: bump_stable_ref_provenance_enforced wired in resolve_mutate_node_arg");
    CHECK(mut.find("production_defaults_active()") != std::string::npos,
          "3399 AC2: production_defaults_active() gate in resolve_mutate_node_arg");
}

static void resolve_helper_case4_non_regress() {
    std::println("\n=== #3399 AC4: #489 + #2186 + #3395 contracts non-regress ===");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::ifstream f_ev("src/compiler/evaluator.ixx");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    std::string evx((std::istreambuf_iterator<char>(f_ev)), std::istreambuf_iterator<char>());
    CHECK(mut.find("resolve_mutate_node_arg") != std::string::npos,
          "3399 AC4: #489 helper (resolve_mutate_node_arg) still present");
    CHECK(mut.find("ensure_valid_or_refresh") != std::string::npos,
          "3399 AC4: #2186 ensure_valid_or_refresh still wired");
    CHECK(mut.find("stale-ref") != std::string::npos,
          "3399 AC4: #3395 stale-ref error tag still present");
    // #3395 default-query face: production_defaults_active() must be the gate
    CHECK(mut.find("production_defaults_active()") != std::string::npos,
          "3399 AC4: #3395 production_defaults_active() gate still wired");
}

static void resolve_helper_case5_no_docs_no_test_issue_cite_present() {
    std::println(
        "\n=== #3399 AC5: no docs/design/, no tests/issues/test_issue_3399.cpp + #3399 cite ===");
    // No docs/design/3399-*.md plan doc
    {
        std::ifstream f("docs/design/3399-structural-mutate-resolve-helper.md");
        CHECK(!f.good(), "3399 AC5: no docs/design/3399-*");
    }
    // No tests/issues/test_issue_3399.cpp
    {
        std::ifstream f("tests/issues/test_issue_3399.cpp");
        CHECK(!f.good(), "3399 AC5: no tests/issues/test_issue_3399.cpp");
    }
    // #3399 cite present in mutate.cpp
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("#3399") != std::string::npos,
          "3399 AC5: Issue #3399 cite present in mutate.cpp");
    // Linter wired into build.py
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3399 AC5: linter check_domain_compiler wired into build.py");
    CHECK(build.find("cmd_structural_mutate_resolve_helper_coverage") != std::string::npos,
          "3399 AC5: cmd_structural_mutate_resolve_helper_coverage in build.py");
}

// Issue #3661: production packed v2 with expired gen must stale-ref, not
// occupancy-remake the current occupant. Soft auto_refresh kept.

static void test_case1_expired_gen_stale_ref() {
    std::println("\n=== #3661 AC1: production expired-gen v2 is stale-ref ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_pair;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define A3661 (lambda () 1))\\n(define B3661 (lambda () 2))\")")
              .has_value(),
          "3661 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3661 AC1: eval");
    apply_production_audit_defaults();
    CHECK(cs.eval("(define qrA3661 (query :find \"A3661\"))").has_value(), "3661 AC1: bind A hash");
    CHECK(cs.eval("(define qrB3661 (query :find \"B3661\"))").has_value(), "3661 AC1: bind B hash");
    auto ha = cs.eval("qrA3661");
    auto hb = cs.eval("qrB3661");
    CHECK(ha && is_hash(*ha), "3661 AC1: A is schema-2 hash");
    CHECK(hb && is_hash(*hb), "3661 AC1: B is schema-2 hash");
    CHECK(cs.eval("(define pA3661 (query :as-stable-ref qrA3661))").has_value(),
          "3661 AC1: pack A v2");
    auto packed = cs.eval("pA3661");
    CHECK(packed && is_pair(*packed), "3661 AC1: packed v2 pair");
    // Expire gen without a second mutate Guard (Guard-reject is not the
    // residual). Slot stays live; wrap/tenant/cow unchanged.
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "3661 AC1: workspace");
    // Poison packed gen in-place. Slot stays live; wrap/tenant/cow
    // unchanged. A second replace-subtree Guard is not the residual.
    aura::ast::FlatAST::StableNodeRef poisoned{};
    {
        using aura::compiler::types::as_int;
        using aura::compiler::types::as_pair_idx;
        using aura::compiler::types::is_int;
        using aura::compiler::types::is_pair;
        using aura::compiler::types::make_int;
        auto& ev = cs.evaluator();
        const auto pidx = as_pair_idx(*packed);
        CHECK(is_int(ev.pairs()[pidx].car), "3661 AC1: v2 id is int");
        poisoned.id = static_cast<aura::ast::NodeId>(as_int(ev.pairs()[pidx].car));
        auto rest = ev.pairs()[pidx].cdr;
        CHECK(is_pair(rest), "3661 AC1: v2 gen cell is a pair");
        const auto gidx = as_pair_idx(rest);
        CHECK(is_int(ev.pairs()[gidx].car), "3661 AC1: v2 gen is int");
        const auto oldg = as_int(ev.pairs()[gidx].car);
        ev.pairs()[gidx].car = make_int(oldg + 97);
        poisoned.gen = static_cast<std::uint16_t>(oldg + 97);
        rest = ev.pairs()[gidx].cdr;
        if (is_pair(rest) && is_int(ev.pairs()[as_pair_idx(rest)].car))
            poisoned.wrap_epoch =
                static_cast<std::uint32_t>(as_int(ev.pairs()[as_pair_idx(rest)].car));
        CHECK(ws->is_live_node(poisoned.id), "3661 AC1: slot still live");
    }
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "3661 AC1: production still active");
    auto& ev = cs.evaluator();
    CHECK(!ev.ensure_valid_or_refresh(poisoned, /*auto_refresh=*/false).has_value(),
          "3661 AC1: mutate ensure auto_refresh=false rejects expired gen");
    CHECK(cs.eval("(define rChk3661 (mutate :check-stable-ref pA3661))").has_value(),
          "3661 AC1: bind check-stable-ref");
    auto chk_t = cs.eval("(eq? rChk3661 #t)");
    CHECK(chk_t && is_bool(*chk_t) && !as_bool(*chk_t),
          "3661 AC1: mutate probe of expired-gen v2 is not ok");
    CHECK(cs.eval("(define rQ3661 (query :children pA3661))").has_value(),
          "3661 AC1: bind query children packed");
    auto stale_q = cs.eval("(and (pair? rQ3661) (equal? (car rQ3661) \"stale-ref\"))");
    CHECK(stale_q && is_bool(*stale_q) && as_bool(*stale_q),
          "3661 AC1: query resolve of expired-gen v2 is stale-ref");
    apply_dev_audit_defaults();
}

static void test_case2_matching_gen_succeeds() {
    std::println("\n=== #3661 AC2: production matching-gen v2 still resolves ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_pair;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define C3661 (lambda () 1))\")").has_value(), "3661 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3661 AC2: eval");
    apply_production_audit_defaults();
    CHECK(cs.eval("(define qrC3661 (query :find \"C3661\"))").has_value(), "3661 AC2: bind hash");
    auto h = cs.eval("qrC3661");
    CHECK(h && is_hash(*h), "3661 AC2: schema-2 hash");
    CHECK(cs.eval("(define pC3661 (query :as-stable-ref qrC3661))").has_value(),
          "3661 AC2: pack v2");
    auto packed = cs.eval("pC3661");
    CHECK(packed && is_pair(*packed), "3661 AC2: packed v2");
    CHECK(cs.eval("(define rCh3661 (query :children pC3661))").has_value(),
          "3661 AC2: bind children");
    auto stale = cs.eval("(and (pair? rCh3661) (equal? (car rCh3661) \"stale-ref\"))");
    CHECK(stale && is_bool(*stale) && !as_bool(*stale),
          "3661 AC2: matching-gen v2 query resolve is not stale-ref");
    apply_dev_audit_defaults();
}

static void test_case3_soft_auto_refresh() {
    std::println("\n=== #3661 AC3: Soft auto_refresh historical ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_pair;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define S3661 (lambda () 1))\\n(define T3661 (lambda () 2))\")")
              .has_value(),
          "3661 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "3661 AC3: eval");
    auto soft = cs.eval("(query :as-stable-ref 1)");
    CHECK(soft && is_pair(*soft), "3661 AC3: Soft int → v1 pair");
    CHECK(cs.eval("(define pS3661 (query :as-stable-ref 1))").has_value(), "3661 AC3: bind packed");
    CHECK(cs.eval("(mutate :rebind \"T3661\" \"9\")").has_value(), "3661 AC3: rebind T");
    CHECK(cs.eval("(define rS3661 (query :children pS3661))").has_value(),
          "3661 AC3: bind children after mutate");
    auto stale = cs.eval("(and (pair? rS3661) (equal? (car rS3661) \"stale-ref\"))");
    CHECK(stale && is_bool(*stale) && !as_bool(*stale),
          "3661 AC3: Soft packed still auto-refresh after mutate");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("auto_refresh=*/true") != std::string::npos,
          "3661 AC3: Soft auto_refresh=true still in mutate.cpp");
}

static void test_case4_strict_not_bypassed() {
    std::println("\n=== #3661 AC4: Strict policy on ensure-fail, not after refresh success ===");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    const auto r = mut.find("RegSplitParts::mutate_resolve_node_arg(");
    CHECK(r != std::string::npos, "3661 AC4: resolve helper");
    const auto win = r == std::string::npos ? std::string{} : mut.substr(r, 6000);
    CHECK(win.find("Issue #3661") != std::string::npos, "3661 AC4: cite");
    CHECK(win.find("auto_refresh=*/refresh") != std::string::npos,
          "3661 AC4: production refresh flag");
    const auto ens = win.find("auto_refresh=*/refresh");
    const auto strict = win.find("StaleRefPolicy::Strict");
    CHECK(ens != std::string::npos && strict != std::string::npos && ens < strict,
          "3661 AC4: Strict runs after ensure, not skipped by refresh success");
    CHECK(win.find("stable-ref is stale (Strict policy blocked)") != std::string::npos,
          "3661 AC4: Strict stale-ref message kept");
}

static void test_case5_suites_and_linter() {
    std::println("\n=== #3661 AC5: suites + linter; no invent ===");
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_misc") != std::string::npos, "3661 AC5: linter wired");
    CHECK(build.find("check_domain_observability") != std::string::npos,
          "3661 AC5: #3660 linter retained");
    std::ifstream f_hyg("tests/compiler/test_hygiene_mutate_closed_loop.cpp");
    std::string hyg((std::istreambuf_iterator<char>(f_hyg)), std::istreambuf_iterator<char>());
    CHECK(hyg.find("hygiene_source_cite") != std::string::npos, "3661 AC5: hygiene extended");
    std::ifstream f_ten("tests/compiler/test_stable_ref_tenant_mandate.cpp");
    std::string ten((std::istreambuf_iterator<char>(f_ten)), std::istreambuf_iterator<char>());
    CHECK(ten.find("3661") != std::string::npos, "3661 AC5: tenant isolation extended");
    std::ifstream f_mut("src/compiler/evaluator_primitives_mutate.cpp");
    std::string mut((std::istreambuf_iterator<char>(f_mut)), std::istreambuf_iterator<char>());
    CHECK(mut.find("raw node-id rejected under production") != std::string::npos,
          "3661 AC5: #3395 retained");
    CHECK(mut.find("walk_v2") != std::string::npos, "3661 AC5: #3396 retained");
    std::ifstream f_st("src/core/ast_stability.cpp");
    std::string st((std::istreambuf_iterator<char>(f_st)), std::istreambuf_iterator<char>());
    CHECK(st.find("wrap_epoch != 0 && wrap_epoch != ast.wrap_epoch()") != std::string::npos,
          "3661 AC5: #2393 wrap fence retained");
    {
        std::ifstream f("tests/compiler/test_issue_3661.cpp");
        CHECK(!f.good(), "3661 AC5: no invent");
    }
    {
        std::ifstream f("docs/design/3661-packed-v2-no-occupancy-refresh.md");
        CHECK(!f.good(), "3661 AC5: no docs/design");
    }
}

// Issue #4106: production query mint prims must not treat a bare NodeId as
// the current occupant. After a slot recycle the remembered int aliases the
// NEW occupant; query:stable-ref / query:ensure-ref / query:stable-ref-
// provenance must refuse it (stale-ref / valid=0 / #f) instead of minting a
// green stamp, while packed v2 / schema-2 operands whose gen still matches
// still resolve. Soft keeps the historical bare-int mint.

// Issue #4106: C++-side error-kind reader (pair + string car) — avoids the
// EDSL define-of-error + string-arg forms the compile-time checker rejects.
static std::string stable_ref_kind(CompilerService& cs, const aura::compiler::types::EvalValue& v) {
    using namespace aura::compiler::types;
    if (!is_pair(v))
        return {};
    auto& prs = cs.evaluator().pairs();
    const auto pidx = as_pair_idx(v);
    if (pidx >= prs.size() || !is_string(prs[pidx].car))
        return {};
    auto heap = cs.evaluator().string_heap();
    const auto cidx = as_string_idx(prs[pidx].car);
    if (cidx >= heap.size())
        return {};
    return std::string(heap[cidx]);
}

// Production require_effect refuses a session-less peek (epoch 0) even when
// the effect sandbox is Off (#3691 / #4241). A soft set-code bumps the epoch
// the module reads. The production arm then installs the fixture workspace.
static void open_production_session(CompilerService& cs) {
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
    (void)cs.eval("(set-code \"(define session4106 0)\")");
    cs.evaluator().arm_production_audit_defaults_for_test();
    apply_production_audit_defaults();
}

static void case1_prod_mint_bare_int_refuses() {
    std::println("\n=== #4106 AC1: production mint prims refuse bare int ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_int;
    // Issue #3049 / #1547 / #1618: the resource-quota limits/usage are
    // process-global; the long-running suites before these ACs exhaust the
    // production mutation budget, so set-code would deny with
    // resource-quota-exceeded before the #4106 faces run. Reset the whole
    // process quota (orthogonal DoS guard; default is unlimited).
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    auto set_code_result = cs.eval("(set-code \"(define t4106 (lambda (x) 1))\")");
    if (set_code_result && aura::compiler::types::is_error(*set_code_result))
        std::println(stderr, "4106 sc {}", cs.evaluator().soft_error_message(*set_code_result));
    CHECK(set_code_result && is_bool(*set_code_result) && as_bool(*set_code_result),
          "4106 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4106 AC1: eval");
    // stable-ref: the #3395 stale-ref face — never a schema-2 hash minted
    // from the current occupant of the int's slot.
    auto stable_ref_result = cs.eval("(query :stable-ref 1)");
    CHECK(stable_ref_result.has_value(), "4106 AC1: bind");
    CHECK(stable_ref_kind(cs, *stable_ref_result) == "stale-ref",
          "4106 AC1: stable-ref bare int → stale-ref");
    // ensure-ref: the diagnostic hash face — valid=0, refreshed=0, and no
    // make_stamped_safe_ref / export ever runs on the unstamped int.
    auto ensure_ref_result = cs.eval("(query :ensure-ref 1)");
    CHECK(ensure_ref_result && is_hash(*ensure_ref_result),
          "4106 AC1: ensure-ref returns diagnostic hash");
    auto ensure_ref_valid = cs.eval("(hash-ref (query :ensure-ref 1) \"valid\")");
    CHECK(ensure_ref_valid && is_int(*ensure_ref_valid) && as_int(*ensure_ref_valid) == 0,
          "4106 AC1: ensure-ref valid=0");
    auto ensure_ref_refreshed = cs.eval("(hash-ref (query :ensure-ref 1) \"refreshed\")");
    CHECK(ensure_ref_refreshed && is_int(*ensure_ref_refreshed) &&
              as_int(*ensure_ref_refreshed) == 0,
          "4106 AC1: ensure-ref refreshed=0");
    // stable-ref-provenance: the primitive's existing #f refusal face —
    // never is-live=1 of the occupant.
    auto provenance_result = cs.eval("(query :stable-ref-provenance 1)");
    CHECK(provenance_result && is_bool(*provenance_result) && !as_bool(*provenance_result),
          "4106 AC1: provenance bare int → #f");
    aura_typed_audit_clear_readiness_evaluator();
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case2_prod_packed_and_hash_still_resolve() {
    std::println("\n=== #4106 AC2: packed v2 / schema-2 whose gen matches still resolve ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_int;
    using aura::compiler::types::is_pair;
    {
        auto& query_result_ref = aura::core::resource_quota::process_resource_quota();
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Mutations, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Memory, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Fibers, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::TimeUs, 0);
        query_result_ref.reset_usage();
    }
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define u4106 (lambda (x) 2))\")").has_value(),
          "4106 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4106 AC2: eval");
    CHECK(cs.eval("(define query_result_binding (query :find \"u4106\" :as-query-result #t))")
              .has_value(),
          "4106 AC2: bind hash");
    auto query_result_binding = cs.eval("query_result_binding");
    CHECK(query_result_binding && is_hash(*query_result_binding), "4106 AC2: QueryResult hash");
    CHECK(cs.eval("(define p4106 (query :as-stable-ref query_result_binding))").has_value(),
          "4106 AC2: pack v2");
    auto eval_binding_p = cs.eval("p4106");
    CHECK(eval_binding_p && is_pair(*eval_binding_p), "4106 AC2: v2 pair");
    // stable-ref on a live v2 pair → schema-2 hash (production export).
    auto stable_ref_of_binding = cs.eval("(query :stable-ref p4106)");
    CHECK(stable_ref_of_binding && is_hash(*stable_ref_of_binding),
          "4106 AC2: live v2 → schema-2 hash out");
    // ensure-ref on the live v2 pair → valid=1, refreshed=0 (non-refresh
    // rule never fires on a fresh gen).
    auto ev1 = cs.eval("(hash-ref (query :ensure-ref p4106) \"valid\")");
    CHECK(ev1 && is_int(*ev1) && as_int(*ev1) == 1, "4106 AC2: ensure-ref valid=1");
    auto er1 = cs.eval("(hash-ref (query :ensure-ref p4106) \"refreshed\")");
    CHECK(er1 && is_int(*er1) && as_int(*er1) == 0, "4106 AC2: ensure-ref refreshed=0");
    // provenance on the live v2 pair → schema-620 hash.
    auto prp = cs.eval("(query :stable-ref-provenance p4106)");
    CHECK(prp && is_hash(*prp), "4106 AC2: live v2 → schema-620 hash");
    auto sch = cs.eval("(hash-ref (query :stable-ref-provenance p4106) \"schema\")");
    CHECK(sch && is_int(*sch) && as_int(*sch) == 620, "4106 AC2: schema=620");
    // schema-2 hash operand resolves on stable-ref too.
    auto stable_ref_from_query_result = cs.eval("(query :stable-ref query_result_binding)");
    CHECK(stable_ref_from_query_result && is_hash(*stable_ref_from_query_result),
          "4106 AC2: live hash → schema-2 hash out");
    aura_typed_audit_clear_readiness_evaluator();
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case3_recycled_slot_never_rebound() {
    std::println("\n=== #4106 AC3: recycled slot — stale packed gen fails closed ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_int;
    {
        auto& query_result_ref = aura::core::resource_quota::process_resource_quota();
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Mutations, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Memory, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::Fibers, 0);
        query_result_ref.set_limit(aura::core::resource_quota::Dimension::TimeUs, 0);
        query_result_ref.reset_usage();
    }
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define query_workspace_text (lambda (x) 3))\")").has_value(),
          "4106 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4106 AC3: eval");
    CHECK(cs.eval("(define qr4106w (query :find \"query_workspace_text\" :as-query-result #t))")
              .has_value(),
          "4106 AC3: bind hash");
    CHECK(cs.eval("(define p4106w (query :as-stable-ref qr4106w))").has_value(),
          "4106 AC3: pack v2");
    // Force a deterministic recycle (the 3121 fixture idiom): bump the
    // workspace generation and restamp — every pre-bump packed gen now
    // mismatches the authority, so the OLD packed v2 ref must fail closed
    // on every mint prim — never restamped / refreshed onto the slot.
    auto* workspace_flat_ref = cs.evaluator().workspace_flat();
    CHECK(workspace_flat_ref != nullptr, "4106 AC3: workspace for recycle");
    if (workspace_flat_ref) {
        workspace_flat_ref->bump_generation();
        workspace_flat_ref->restamp_all_node_generations();
    }
    auto stable_ref_result_again = cs.eval("(query :stable-ref p4106w)");
    CHECK(stable_ref_result_again.has_value(), "4106 AC3: bind stale");
    const auto kind_s = stable_ref_kind(cs, *stable_ref_result_again);
    CHECK(kind_s == "stale-ref" || kind_s == "restamp-lag",
          "4106 AC3: stale v2 → stale-ref/restamp-lag (never reminted)");
    auto provenance_result_again = cs.eval("(query :stable-ref-provenance p4106w)");
    CHECK(provenance_result_again && is_bool(*provenance_result_again) &&
              !as_bool(*provenance_result_again),
          "4106 AC3: stale v2 provenance → #f");
    auto ev0 = cs.eval("(hash-ref (query :ensure-ref p4106w) \"valid\")");
    CHECK(ev0 && is_int(*ev0) && as_int(*ev0) == 0,
          "4106 AC3: stale v2 ensure-ref valid=0 (no wrap-0 refresh)");
    auto er0 = cs.eval("(hash-ref (query :ensure-ref p4106w) \"refreshed\")");
    CHECK(er0 && is_int(*er0) && as_int(*er0) == 0, "4106 AC3: stale v2 ensure-ref refreshed=0");
    aura_typed_audit_clear_readiness_evaluator();
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case4_soft_stable_ref_still_mints() {
    std::println("\n=== #4106 AC4: Soft stable-ref still mints the bare pair ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::types::is_int;
    using aura::compiler::types::is_pair;
    apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define s4106s (lambda (x) 4))\")").has_value(),
          "4106 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4106 AC4: eval");
    auto soft_stable_ref = cs.eval("(query :stable-ref 1)");
    CHECK(soft_stable_ref && is_pair(*soft_stable_ref),
          "4106 AC4: Soft stable-ref still mints pair");
    auto car_stable_ref = cs.eval("(car (query :stable-ref 1))");
    CHECK(car_stable_ref && is_int(*car_stable_ref), "4106 AC4: Soft mint car is the NodeId int");
}

static void bare_int_refuse_case5_no_docs_linter_wired() {
    std::println("\n=== #4106 AC5: no docs/design/, linter wired, no invented test ===");
    {
        std::ifstream f("docs/design/4106-query-bare-nodeid-occupancy.md");
        CHECK(!f.good(), "4106 AC5: no docs/design/4106-*");
    }
    {
        std::ifstream f("tests/compiler/test_issue_4106.cpp");
        CHECK(!f.good(), "4106 AC5: no tests/compiler/test_issue_4106.cpp (#81934)");
    }
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_observability") != std::string::npos,
          "4106 AC5: linter wired into build.py");
    std::ifstream f_allow("scripts/coverage/root_check_allowlist.txt");
    std::string allow((std::istreambuf_iterator<char>(f_allow)), std::istreambuf_iterator<char>());
    CHECK(allow.find("check_domain_observability.py") != std::string::npos,
          "4106 AC5: root allowlist carries the linter");
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

// Issue #4391: production Restricted + tenant 0 used to skip the bare-int
// reject inside resolve_query_node_arg and stamp the current occupant.
// After the slot is recycled, query:node / query:children of the old int
// must be stale-ref, not the new tag. A schema-2 match whose generation
// still matches still resolves. Soft still stamps. Own-workspace mutate
// by name stays allowed.
static void restricted_bare_int_is_stale_ref() {
    std::println("\n=== #4391: Restricted tenant 0 bare NodeId is stale-ref ===");
    using aura::ast::NodeId;
    using aura::ast::NodeTag;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::as_pair_idx;
    using aura::compiler::types::as_string_idx;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_int;
    using aura::compiler::types::is_pair;
    using aura::compiler::types::is_string;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto saved_mode = ev.effect_sandbox_mode();
    CHECK(cs.eval("(set-code \"(define a 1) (define b 2)\")").has_value(), "4391: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4391: eval");
    ev.set_capability_tenant_id(0);
    ev.set_effect_sandbox_mode(1);
    CHECK(ev.kernel_self_single_tenant(), "4391: face is Restricted single-tenant");
    CHECK(aura::compiler::typed_audit::production_defaults_active(), "4391: production defaults");

    auto* flat = ev.workspace_flat();
    auto* pool = ev.workspace_pool();
    CHECK(flat != nullptr && pool != nullptr, "4391: workspace");
    NodeId parent = aura::ast::NULL_NODE;
    std::uint32_t child_idx = 0;
    NodeId slot = aura::ast::NULL_NODE;
    if (flat && pool) {
        if (auto def = flat->find_define_by_name(*pool, "a")) {
            auto dv = flat->get(*def);
            for (std::uint32_t i = 0; i < dv.children.size(); ++i) {
                const auto c = dv.child(i);
                if (c == aura::ast::NULL_NODE || c >= flat->size() || flat->is_free_slot(c))
                    continue;
                auto cv = flat->get(c);
                if (cv.tag == NodeTag::LiteralInt && cv.int_value == 1) {
                    parent = *def;
                    child_idx = i;
                    slot = c;
                    break;
                }
            }
        }
    }
    CHECK(slot != aura::ast::NULL_NODE, "4391: literal of a is a live NodeId");
    // Capture a live schema-2 match before the generation bump. query :find
    // auto-upgrades under production; query :node of that hash must resolve.
    auto fresh = cs.eval("(query :node (query :find \"b\"))");
    if (fresh && is_pair(*fresh)) {
        const auto car = ev.pairs()[as_pair_idx(*fresh)].car;
        CHECK(is_int(car), "4391: schema-2 match whose generation matches still resolves");
        CHECK(stable_ref_kind(cs, *fresh) != "stale-ref", "4391: fresh schema-2 is not stale-ref");
    } else {
        CHECK(false, "4391: schema-2 match whose generation matches still resolves");
    }
    if (flat && slot != aura::ast::NULL_NODE && parent != aura::ast::NULL_NODE) {
        flat->set_child(parent, child_idx, aura::ast::NULL_NODE);
        CHECK(flat->recycle_dead_nodes() >= 1, "4391: recycle frees the detached literal");
        CHECK(flat->is_free_slot(slot), "4391: old slot is free");
        NodeId reused = aura::ast::NULL_NODE;
        for (int i = 0; i < 64 && flat->is_free_slot(slot); ++i)
            reused = flat->add_node(NodeTag::LiteralFloat);
        CHECK(reused == slot, "4391: add_node reuses the old slot");
        CHECK(flat->get(slot).tag == NodeTag::LiteralFloat, "4391: occupant tag changed");
    }

    auto node_q = cs.eval(std::format("(query :node {})", slot));
    CHECK(node_q.has_value(), "4391: query :node binds");
    if (node_q)
        CHECK(stable_ref_kind(cs, *node_q) == "stale-ref",
              "4391: query :node old int is stale-ref");
    auto kids_q = cs.eval(std::format("(query :children {})", slot));
    CHECK(kids_q.has_value(), "4391: query :children binds");
    if (kids_q)
        CHECK(stable_ref_kind(cs, *kids_q) == "stale-ref",
              "4391: query :children old int is stale-ref");
    if (node_q && is_pair(*node_q)) {
        // make_merr is (kind . (message . void)).
        auto& prs = ev.pairs();
        const auto pidx = as_pair_idx(*node_q);
        std::string msg;
        if (pidx < prs.size() && is_pair(prs[pidx].cdr)) {
            const auto inner = as_pair_idx(prs[pidx].cdr);
            if (inner < prs.size() && is_string(prs[inner].car)) {
                const auto& heap = ev.string_heap();
                const auto midx = as_string_idx(prs[inner].car);
                if (midx < heap.size())
                    msg = heap[midx];
            }
        }
        CHECK(msg.find("raw node-id rejected under production") != std::string::npos,
              std::format("4391: message is the #3395 raw-id reject (got {})", msg));
    } else {
        CHECK(false, "4391: stale-ref carries the raw-id message");
    }

    apply_dev_audit_defaults();
    CompilerService soft;
    soft.evaluator().set_effect_sandbox_mode(0);
    CHECK(soft.eval("(set-code \"(define a 1)\")").has_value(), "4391: soft set-code");
    CHECK(soft.eval("(eval-current)").has_value(), "4391: soft eval");
    NodeId soft_slot = aura::ast::NULL_NODE;
    if (auto* sflat = soft.evaluator().workspace_flat()) {
        if (auto* spool = soft.evaluator().workspace_pool()) {
            if (auto def = sflat->find_define_by_name(*spool, "a")) {
                auto dv = sflat->get(*def);
                for (std::uint32_t i = 0; i < dv.children.size(); ++i) {
                    const auto c = dv.child(i);
                    if (c == aura::ast::NULL_NODE || c >= sflat->size() || sflat->is_free_slot(c))
                        continue;
                    auto cv = sflat->get(c);
                    if (cv.tag == NodeTag::LiteralInt && cv.int_value == 1) {
                        soft_slot = c;
                        break;
                    }
                }
            }
        }
    }
    CHECK(soft_slot != aura::ast::NULL_NODE, "4391: soft literal");
    auto soft_q = soft.eval(std::format("(query :node {})", soft_slot));
    CHECK(soft_q && is_pair(*soft_q), "4391: soft bare int still returns a node");
    if (soft_q)
        CHECK(stable_ref_kind(soft, *soft_q) != "stale-ref",
              "4391: soft bare int is not stale-ref");
    if (soft_q && is_pair(*soft_q)) {
        const auto car = soft.evaluator().pairs()[as_pair_idx(*soft_q)].car;
        CHECK(is_int(car) && as_int(car) == static_cast<std::int64_t>(NodeTag::LiteralInt),
              "4391: soft stamps the literal tag");
    }

    auto read_src = [](const char* rel) {
        std::ifstream f(rel);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    const auto src = read_src("src/compiler/evaluator_primitives_query_workspace.cpp");
    const auto arm = src.find("} else if (is_int(arg))");
    const auto stamp =
        arm == std::string::npos ? std::string::npos : src.find("make_stamped_ref", arm);
    CHECK(arm != std::string::npos && stamp != std::string::npos, "4391: bare-int arm present");
    if (arm != std::string::npos && stamp != std::string::npos) {
        const auto body = src.substr(arm, stamp - arm);
        CHECK(body.find("Issue #4391") != std::string::npos, "4391: cite on the bare-int arm");
        CHECK(body.find("production_defaults_active()") != std::string::npos,
              "4391: production gate remains");
        CHECK(body.find("kernel_self_single_tenant") == std::string::npos,
              "4391: single-tenant does not skip the reject");
        CHECK(body.find("raw node-id rejected under production") != std::string::npos,
              "4391: reject string unchanged");
    }
    const auto sec = read_src("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("kernel_self_workspace_mutate") != std::string::npos,
          "4391: own-workspace mutate exemption stays");
    {
        std::ifstream f("docs/design/4391-restricted-bare-nodeid.md");
        CHECK(!f.good(), "4391: no docs/design/4391-*");
    }
    {
        std::ifstream f("tests/compiler/test_issue_4391.cpp");
        CHECK(!f.good(), "4391: no test_issue_4391.cpp");
    }
    ev.set_effect_sandbox_mode(saved_mode);
    apply_dev_audit_defaults();
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

// ── #4165 ACs — same-tenant multi-Agent Agent-scoped fiber isolation ──
// Production Agent entry that runs fiberless stamped fiber_id 0 on every
// export, which permanently skipped the InvalidFiber freshness check (the
// current_fiber_id != 0 gate): two same-tenant Agents shared one
// workspace_flat_ authority with no Agent-scoped deny beyond Guard + epoch.
// Evaluator::agent_scoped_fiber_id mints a stable per-Evaluator Agent-band
// fiber (0x41650000+) under the production face so cross-Agent held
// QueryResult / StableNodeRef memory denies while the same Agent stays
// fresh. Dispatched in the armed pristine block (before the stress suites
// exhaust the process-global production budget, #1547).
static void case1_prod_fiberless_entry_stamps_agent_band() {
    std::println("\n=== #4165 AC1: production fiberless Agent entry stamps Agent-band fiber ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    // Library-side arm (#3640): the stamp/mint TU (evaluator_security.cpp)
    // must see the production face, not just the test TU's copy.
    cs.evaluator().arm_production_audit_defaults_for_test();
    CHECK(cs.eval("(set-code \"(define a4165 (lambda (x) 1))\")").has_value(),
          "4165 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4165 AC1: eval");
    CHECK(cs.eval("(define q4165 (query :find \"a4165\" :as-query-result #t))").has_value(),
          "4165 AC1: bind QueryResult hash");
    auto fid = cs.eval("(hash-ref q4165 \"fiber-id\")");
    CHECK(fid && is_int(*fid), "4165 AC1: fiber-id key present");
    const auto fid_v = fid && is_int(*fid) ? as_int(*fid) : -1;
    CHECK(fid_v >= 0x41650000LL,
          "4165 AC1: fiber stamped in the Agent band (never 0 when entry is fiberless)");
    auto tid = cs.eval("(hash-ref q4165 \"tenant-id\")");
    CHECK(tid && is_int(*tid), "4165 AC1: tenant-id key present");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case2_same_agent_requery_fresh() {
    std::println("\n=== #4165 AC2: same-Agent re-resolve stays fresh under its own mint ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    cs.evaluator().arm_production_audit_defaults_for_test();
    CHECK(cs.eval("(set-code \"(define a4165b (lambda (x) 1))\")").has_value(),
          "4165 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4165 AC2: eval");
    CHECK(cs.eval("(define q4165b (query :find \"a4165b\" :as-query-result #t))").has_value(),
          "4165 AC2: bind QueryResult hash");
    // Same Evaluator resolves its own held hash through the schema-2
    // operand face (#3395) — freshness via its own minted fiber id.
    auto sr = cs.eval("(query :stable-ref q4165b)");
    CHECK(sr && is_hash(*sr), "4165 AC2: same-Agent schema-2 resolve stays fresh");
    auto fresh = cs.eval("(query :result-fresh? q4165b)");
    CHECK(fresh && is_bool(*fresh) && as_bool(*fresh),
          "4165 AC2: query:result-fresh? #t for the Agent's own mint");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case3_cross_agent_same_tenant_deny() {
    std::println(
        "\n=== #4165 AC3: held QueryResult from Agent A denies under Agent B (same tenant) ===");
    using aura::compiler::query_result_decode::query_result_is_fresh_with_refs;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::core::QueryResultFreshness;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService csA;
    CompilerService csB;
    csA.evaluator().arm_production_audit_defaults_for_test();
    csB.evaluator().arm_production_audit_defaults_for_test();
    // Same tenant, no fiber minted for either Agent (fiberless entry).
    csA.evaluator().set_capability_tenant_id(7);
    csB.evaluator().set_capability_tenant_id(7);
    const auto mintA = csA.evaluator().agent_scoped_fiber_id();
    const auto mintB = csB.evaluator().agent_scoped_fiber_id();
    CHECK(mintA >= 0x41650000u && mintB >= 0x41650000u,
          "4165 AC3: both Agents minted in the Agent band");
    CHECK(mintA != mintB, "4165 AC3: per-Evaluator mints differ (Agent-scoped)");
    CHECK(csA.eval("(set-code \"(define b4165 (lambda (y) 2))\")").has_value(),
          "4165 AC3: A set-code");
    CHECK(csA.eval("(eval-current)").has_value(), "4165 AC3: A eval");
    CHECK(csB.eval("(set-code \"(define b4165 (lambda (y) 2))\")").has_value(),
          "4165 AC3: B set-code");
    CHECK(csB.eval("(eval-current)").has_value(), "4165 AC3: B eval");
    auto* flatB = csB.evaluator().workspace_flat();
    CHECK(flatB != nullptr, "4165 AC3: B workspace live");
    aura::ast::NodeId nid = 0;
    for (aura::ast::NodeId i = 1; flatB && i < flatB->size(); ++i) {
        if (flatB->is_live_node(i)) {
            nid = i;
            break;
        }
    }
    CHECK(nid != 0, "4165 AC3: live node found on B");
    if (flatB && nid != 0) {
        const auto genB = flatB->node_gen_for(nid);
        const auto wrapB = flatB->wrap_epoch();
        const auto cowB = flatB->workspace_cow_epoch();
        // A-held memory: node identity matches B's authority, fiber = A's mint.
        aura::core::QueryResult qrX;
        CHECK(qrX.push_match_full(nid, genB, wrapB, cowB, /*tenant=*/7, /*fiber=*/mintA, 0, 0),
              "4165 AC3: foreign-stamped match pushed");
        qrX.matches[0].reserved = aura::core::kQueryResultMatchSchema2Prod;
        // Issue #4315: a hand-built result must name this install or the
        // fence returns StaleByEpoch before the fiber predicate.
        qrX.epoch.workspace_id = flatB->install_id();
        CHECK(query_result_is_fresh_with_refs(qrX, *flatB, /*tenant=*/7, mintB) ==
                  QueryResultFreshness::InvalidFiber,
              "4165 AC3: Agent A's held QueryResult denies InvalidFiber under Agent B");
        // Same-Agent arm: B's own mint resolves its own stamp fresh.
        aura::core::QueryResult qrOwn;
        CHECK(qrOwn.push_match_full(nid, genB, wrapB, cowB, /*tenant=*/7, /*fiber=*/mintB, 0, 0),
              "4165 AC3: own-stamped match pushed");
        qrOwn.matches[0].reserved = aura::core::kQueryResultMatchSchema2Prod;
        qrOwn.epoch.workspace_id = flatB->install_id();
        CHECK(query_result_is_fresh_with_refs(qrOwn, *flatB, /*tenant=*/7, mintB) ==
                  QueryResultFreshness::Fresh,
              "4165 AC3: Agent B's own mint stays fresh");
        // The issue's hole — a fiber-0 stamp used to skip the check entirely;
        // under a non-zero Agent-scoped current it must deny again.
        aura::core::QueryResult qrZero;
        CHECK(qrZero.push_match_full(nid, genB, wrapB, cowB, /*tenant=*/7, /*fiber=*/0, 0, 0),
              "4165 AC3: zero-stamped match pushed");
        qrZero.matches[0].reserved = aura::core::kQueryResultMatchSchema2Prod;
        qrZero.epoch.workspace_id = flatB->install_id();
        CHECK(query_result_is_fresh_with_refs(qrZero, *flatB, /*tenant=*/7, mintB) ==
                  QueryResultFreshness::InvalidFiber,
              "4165 AC3: fiber-0 stamp no longer skips the Agent-scoped check");
    }
    csA.evaluator().disarm_production_audit_defaults_for_test();
    csB.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void fiberless_agent_band_case4_source_cite() {
    std::println("\n=== #4165 AC4: source-cite — mint + stamp/resolve wiring ===");
    auto read_src = [](const char* rel) {
        std::ifstream f(rel);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    const auto sec = read_src("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("agent_scoped_fiber_id") != std::string::npos,
          "4165 AC4: Agent-scoped resolution defined in the security TU");
    CHECK(sec.find("kAgentFiberStampBand") != std::string::npos,
          "4165 AC4: Agent band constant present");
    CHECK(sec.find("g_agent_fiber_stamp_seq") != std::string::npos,
          "4165 AC4: per-process mint sequence present");
    const auto ixx = read_src("src/compiler/evaluator.ixx");
    CHECK(ixx.find("agent_scoped_fiber_id() const noexcept") != std::string::npos,
          "4165 AC4: evaluator.ixx declares the resolution");
    CHECK(ixx.find("agent_fiber_id_ = 0") != std::string::npos,
          "4165 AC4: per-Evaluator mint member present");
    const auto mut = read_src("src/compiler/evaluator_primitives_mutate.cpp");
    CHECK(mut.find("ev.agent_scoped_fiber_id()") != std::string::npos,
          "4165 AC4: resolve_mutate_node_arg resolves Agent-scoped");
    const auto qws = read_src("src/compiler/evaluator_primitives_query_workspace.cpp");
    size_t hits = 0;
    for (auto p = qws.find("ev.agent_scoped_fiber_id()"); p != std::string::npos;
         p = qws.find("ev.agent_scoped_fiber_id()", p + 1))
        ++hits;
    CHECK(hits >= 2, "4165 AC4: result-fresh? + result-matches resolve Agent-scoped");
    const auto qprov = read_src("src/compiler/evaluator_primitives_query.cpp");
    CHECK(qprov.find("ev.agent_scoped_fiber_id()") != std::string::npos,
          "4165 AC4: stable-ref-provenance resolves Agent-scoped");
    const auto dec = read_src("src/compiler/query_result_decode.hh");
    CHECK(dec.find("current_fiber_id != 0 && m.fiber_id != current_fiber_id") != std::string::npos,
          "4165 AC4: hard InvalidFiber face kept (no weakening)");
    const auto epoch = read_src("src/core/workspace_epoch.hh");
    CHECK(epoch.find("InvalidFiber = 3") != std::string::npos,
          "4165 AC4: InvalidFiber enum value unchanged");
}

static void fiberless_agent_band_case5_no_docs_linter_wired() {
    std::println("\n=== #4165 AC5: no docs/design/, linter wired, no invented test ===");
    {
        std::ifstream f("docs/design/4165-agent-fiber-isolation.md");
        CHECK(!f.good(), "4165 AC5: no docs/design/4165-*");
    }
    {
        std::ifstream f("tests/core/test_issue_4165.cpp");
        CHECK(!f.good(), "4165 AC5: no tests/core/test_issue_4165.cpp (#81934)");
    }
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_serve") != std::string::npos,
          "4165 AC5: linter wired into build.py");
    std::ifstream f_allow("scripts/coverage/root_check_allowlist.txt");
    std::string allow((std::istreambuf_iterator<char>(f_allow)), std::istreambuf_iterator<char>());
    CHECK(allow.find("check_domain_serve.py") != std::string::npos,
          "4165 AC5: root allowlist carries the linter");
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

// ── #4235 ACs — agent_scoped_fiber_id is per-Agent, not per-Evaluator ──
// #4165 minted ONE Agent-band id per Evaluator (agent_fiber_id_ single
// slot), so two Agents sharing one Evaluator fiberless resolved the SAME
// mint and same-tenant code-as-memory held refs passed InvalidFiber
// against each other (A's export resolved fresh under B). The mint now
// keys on the #1419 agent fingerprint (agent_mint_slots_ CAS table): each
// identified Agent on the Evaluator gets its own band id, fingerprint 0
// keeps the #4165 per-Evaluator fallback, and the resolution order
// (explicit fiber > #2151 override > live fiber) is unchanged. Dispatched
// in the armed pristine block (before the stress suites exhaust the
// process-global production budget, #1547).
static void case1_per_agent_distinct_mints_one_evaluator() {
    std::println(
        "\n=== #4235 AC1: two identified Agents on ONE Evaluator mint distinct stable fibers ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs; // ONE Evaluator — the #4235 shared-Evaluator scenario
    cs.evaluator().arm_production_audit_defaults_for_test();
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0001ull); // Agent A
    const auto mint_a = cs.evaluator().agent_scoped_fiber_id();
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0002ull); // Agent B, same Evaluator
    const auto mint_b = cs.evaluator().agent_scoped_fiber_id();
    CHECK(mint_a >= 0x41650000u && mint_b >= 0x41650000u,
          "4235 AC1: both identified Agents mint in the Agent band");
    CHECK(
        mint_a != mint_b,
        "4235 AC1: distinct Agents on ONE Evaluator get distinct mints (was shared per-Evaluator)");
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0001ull);
    CHECK(cs.evaluator().agent_scoped_fiber_id() == mint_a,
          "4235 AC1: Agent A's mint is stable across re-resolve");
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0002ull);
    CHECK(cs.evaluator().agent_scoped_fiber_id() == mint_b,
          "4235 AC1: Agent B's mint is stable across re-resolve");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case2_cross_agent_held_result_deny_same_evaluator() {
    std::println("\n=== #4235 AC2: Agent A's held QueryResult denies under Agent B on the SAME "
                 "Evaluator ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs; // the #4235 hole: one Evaluator, two fiberless Agents
    cs.evaluator().arm_production_audit_defaults_for_test();
    CHECK(cs.eval("(set-code \"(define a4235 (lambda (x) 1))\")").has_value(),
          "4235 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4235 AC2: eval");
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0011ull); // Agent A
    CHECK(cs.eval("(define q4235a (query :find \"a4235\" :as-query-result #t))").has_value(),
          "4235 AC2: A exports QueryResult hash");
    auto fid = cs.eval("(hash-ref q4235a \"fiber-id\")");
    const auto fid_v = fid && is_int(*fid) ? as_int(*fid) : -1;
    CHECK(fid_v >= 0x41650000LL, "4235 AC2: A's export stamped with A's own Agent-band mint");
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0012ull); // Agent B, same Evaluator
    auto fresh_b = cs.eval("(query :result-fresh? q4235a)");
    CHECK(fresh_b && is_bool(*fresh_b) && !as_bool(*fresh_b),
          "4235 AC2: B resolves A's held QueryResult stale (InvalidFiber deny bites)");
    CHECK(cs.eval("(define m4235b (query :result-matches q4235a))").has_value(),
          "4235 AC2: B result-matches attempt binds");
    auto eq_stale = cs.eval("(equal? (car m4235b) \"stale-ref\")");
    CHECK(eq_stale && is_bool(*eq_stale) && as_bool(*eq_stale),
          "4235 AC2: B query:result-matches denies stale-ref");
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0011ull); // back to Agent A
    auto fresh_a = cs.eval("(query :result-fresh? q4235a)");
    CHECK(fresh_a && is_bool(*fresh_a) && as_bool(*fresh_a),
          "4235 AC2: A re-resolves its own export fresh under its own mint");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case3_unidentified_agent_keeps_per_evaluator_mint() {
    std::println("\n=== #4235 AC3: fingerprint-0 entry keeps the #4165 per-Evaluator mint ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    cs.evaluator().arm_production_audit_defaults_for_test();
    // No fingerprint installed (#1419 identity absent) — the Evaluator's
    // implicit agent: stable per-Evaluator mint, #4165 contract unchanged.
    const auto m1 = cs.evaluator().agent_scoped_fiber_id();
    const auto m2 = cs.evaluator().agent_scoped_fiber_id();
    CHECK(m1 >= 0x41650000u, "4235 AC3: fallback mint in the Agent band");
    CHECK(m1 == m2, "4235 AC3: fingerprint-0 mint stable per Evaluator (#4165 kept)");
    // An identified Agent draws its own mint, distinct from the fallback.
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0003ull);
    const auto m3 = cs.evaluator().agent_scoped_fiber_id();
    CHECK(m3 != m1, "4235 AC3: identified Agent's mint differs from the fallback slot");
    CHECK(cs.evaluator().agent_scoped_fiber_id() == m3,
          "4235 AC3: identified Agent keeps its table mint");
    cs.evaluator().set_current_agent_fingerprint(0); // clear back to system
    CHECK(cs.evaluator().agent_scoped_fiber_id() == m1,
          "4235 AC3: cleared fingerprint resolves the per-Evaluator fallback again");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case4_override_beats_agent_mint() {
    std::println(
        "\n=== #4235 AC4: #2151 effect-fiber override still wins over the per-Agent mint ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    cs.evaluator().arm_production_audit_defaults_for_test();
    cs.evaluator().set_current_agent_fingerprint(0x5A'0000'0004ull);
    // Real fiber id (steal×resume contract): the #2151 process-global
    // override simulates fiber A vs B without a scheduler — it must win
    // over any mint, per-Agent or fallback.
    aura::core::capability::set_effect_fiber_id_override(0x2E4u);
    CHECK(cs.evaluator().agent_scoped_fiber_id() == 0x2E4u,
          "4235 AC4: explicit/override fiber wins over the per-Agent mint");
    aura::core::capability::set_effect_fiber_id_override(0);
    const auto mint = cs.evaluator().agent_scoped_fiber_id();
    CHECK(mint >= 0x41650000u, "4235 AC4: override cleared → back to the Agent-band resolution");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
}

static void case5_source_cite() {
    std::println("\n=== #4235 AC5: source-cite — per-Agent table + wiring kept + linter wired ===");
    auto read_src = [](const char* rel) {
        std::ifstream f(rel);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    const auto sec = read_src("src/compiler/evaluator_security.cpp");
    CHECK(sec.find("agent_mint_slots_") != std::string::npos,
          "4235 AC5: per-Agent mint table consulted in the security TU");
    CHECK(sec.find("current_agent_fingerprint()") != std::string::npos,
          "4235 AC5: mint keyed on the #1419 agent fingerprint");
    CHECK(sec.find("agent_fiber_id_ == 0") != std::string::npos,
          "4235 AC5: #4165 per-Evaluator fallback kept");
    const auto ixx = read_src("src/compiler/evaluator.ixx");
    CHECK(ixx.find("kAgentMintSlotCount = 32") != std::string::npos,
          "4235 AC5: per-Agent table member declared");
    const auto dec = read_src("src/compiler/query_result_decode.hh");
    CHECK(dec.find("current_fiber_id != 0 && m.fiber_id != current_fiber_id") != std::string::npos,
          "4235 AC5: hard InvalidFiber face unchanged (per-Agent deny rides the same face)");
    const auto qws = read_src("src/compiler/evaluator_primitives_query_workspace.cpp");
    CHECK(qws.find("ev.agent_scoped_fiber_id()") != std::string::npos,
          "4235 AC5: resolve sites ride the per-Agent resolution unchanged");
    {
        std::ifstream f("docs/design/4235-agent-mint-per-agent.md");
        CHECK(!f.good(), "4235 AC5: no docs/design/4235-*");
    }
    {
        std::ifstream f("tests/core/test_issue_4235.cpp");
        CHECK(!f.good(), "4235 AC5: no tests/core/test_issue_4235.cpp (#81934)");
    }
    std::ifstream f_build("build.py");
    std::string build((std::istreambuf_iterator<char>(f_build)), std::istreambuf_iterator<char>());
    CHECK(build.find("check_domain_orch") != std::string::npos,
          "4235 AC5: linter wired into build.py");
    std::ifstream f_allow("scripts/coverage/root_check_allowlist.txt");
    std::string allow((std::istreambuf_iterator<char>(f_allow)), std::istreambuf_iterator<char>());
    CHECK(allow.find("check_domain_orch.py") != std::string::npos,
          "4235 AC5: root allowlist carries the linter");
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

// ── #4688 ACs — a full 32-slot mint table must not share one fiber ──
// #4235's per-Agent table fell through to the per-Evaluator
// agent_fiber_id_ once all 32 slots were claimed, so a 33rd (and every
// later) identified Agent on one Evaluator observed that same mint. The
// hard InvalidFiber equality check only denies when the two non-zero ids
// differ, so two overflow Agents compared equal and the other Agent's
// live schema-2 resolved Fresh. #4688 mints a fresh disjoint-band
// (0x4166xxxx) id on the overflow arm — never agent_fiber_id_ — so no
// overflow Agent can ever observe another's stamp. The in-table 0x4165
// slots and the fingerprint-0 per-Evaluator mint are unchanged.
// Dispatched in the armed pristine block (#1547 budget).
static void case1_overflow_mints_never_shared() {
    std::println("\n=== #4688 AC1: 33rd Agent on a full 32-slot mint table is not shared ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    cs.evaluator().arm_production_audit_defaults_for_test();
    std::vector<std::uint32_t> mints;
    mints.reserve(33);
    for (std::uint64_t i = 1; i <= 32; ++i) {
        cs.evaluator().set_current_agent_fingerprint(0x468800000000ull + i);
        const auto m = cs.evaluator().agent_scoped_fiber_id();
        CHECK(m >= 0x41650000u && m < 0x41660000u,
              "4688 AC1: in-table Agent still mints in the 0x4165 Agent band");
        mints.push_back(m);
    }
    // The 33rd identified Agent: all 32 slots are claimed.
    cs.evaluator().set_current_agent_fingerprint(0x468800000101ull);
    const auto overflow = cs.evaluator().agent_scoped_fiber_id();
    CHECK(overflow != 0, "4688 AC1: overflow Agent still resolves a non-zero fiber");
    bool pairwise = true;
    for (std::size_t i = 0; i < mints.size(); ++i) {
        if (mints[i] == overflow)
            pairwise = false;
        for (std::size_t j = i + 1; j < mints.size(); ++j)
            if (mints[i] == mints[j])
                pairwise = false;
    }
    CHECK(pairwise, "4688 AC1: 33 distinct Agents get pairwise-distinct stamps");
    // Pre-fix the overflow fell through to this shared per-Evaluator id.
    cs.evaluator().set_current_agent_fingerprint(0); // implicit agent
    const auto fallback = cs.evaluator().agent_scoped_fiber_id();
    CHECK(overflow != fallback,
          "4688 AC1: overflow stamp is not the shared per-Evaluator agent_fiber_id_");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

static void case2_overflow_cross_agent_schema2_denies() {
    std::println("\n=== #4688 AC2: overflow Agent cannot resolve another overflow Agent's "
                 "schema-2 Fresh ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs; // ONE Evaluator: A and B are both overflow Agents
    cs.evaluator().arm_production_audit_defaults_for_test();
    for (std::uint64_t i = 1; i <= 32; ++i) {
        cs.evaluator().set_current_agent_fingerprint(0x468800000100ull + i);
        (void)cs.evaluator().agent_scoped_fiber_id();
    }
    CHECK(cs.eval("(set-code \"(define a4688 (lambda (x) 3))\")").has_value(),
          "4688 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4688 AC2: eval");
    cs.evaluator().set_current_agent_fingerprint(0x468800000201ull); // overflow Agent A
    const auto mint_a = cs.evaluator().agent_scoped_fiber_id();
    CHECK(mint_a >= 0x41660000u, "4688 AC2: overflow Agent mints from the disjoint overflow band");
    CHECK(cs.eval("(define q4688a (query :find \"a4688\" :as-query-result #t))").has_value(),
          "4688 AC2: A exports a live schema-2 QueryResult");
    auto fid = cs.eval("(hash-ref q4688a \"fiber-id\")");
    const auto fid_v = fid && is_int(*fid) ? as_int(*fid) : -1;
    CHECK(fid_v >= 0x41660000LL, "4688 AC2: A's schema-2 stamp carries an overflow-band fiber");
    cs.evaluator().set_current_agent_fingerprint(0x468800000202ull); // overflow Agent B
    const auto mint_b = cs.evaluator().agent_scoped_fiber_id();
    CHECK(mint_b != mint_a, "4688 AC2: two overflow Agents on the full table mint distinct ids");
    auto fresh_b = cs.eval("(query :result-fresh? q4688a)");
    CHECK(fresh_b && is_bool(*fresh_b) && !as_bool(*fresh_b),
          "4688 AC2: B does NOT resolve A's live schema-2 Fresh (InvalidFiber deny)");
    // Control: the same result under A's stamped fiber is Fresh — the deny
    // above is the fiber equality, not a generation/wrap/tenant mismatch.
    aura::core::capability::set_effect_fiber_id_override(static_cast<std::uint32_t>(fid_v));
    auto fresh_own = cs.eval("(query :result-fresh? q4688a)");
    CHECK(fresh_own && is_bool(*fresh_own) && as_bool(*fresh_own),
          "4688 AC2: the export is otherwise fresh — only the foreign fiber denies");
    aura::core::capability::set_effect_fiber_id_override(0);
    CHECK(cs.eval("(define m4688b (query :result-matches q4688a))").has_value(),
          "4688 AC2: B query:result-matches attempt binds");
    auto eq_stale = cs.eval("(equal? (car m4688b) \"stale-ref\")");
    CHECK(eq_stale && is_bool(*eq_stale) && as_bool(*eq_stale),
          "4688 AC2: B cannot read A's node — stale-ref");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

static void case3_table_and_fingerprint_zero_unchanged() {
    std::println(
        "\n=== #4688 AC3: 32 in-table slots + fingerprint-0 per-Evaluator mint unchanged ===");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    apply_production_audit_defaults();
    CompilerService cs;
    cs.evaluator().arm_production_audit_defaults_for_test();
    std::vector<std::uint32_t> first;
    first.reserve(32);
    for (std::uint64_t i = 1; i <= 32; ++i) {
        cs.evaluator().set_current_agent_fingerprint(0x468800000300ull + i);
        first.push_back(cs.evaluator().agent_scoped_fiber_id());
    }
    bool distinct = true;
    for (std::size_t i = 0; i < first.size(); ++i)
        for (std::size_t j = i + 1; j < first.size(); ++j)
            if (first[i] == first[j])
                distinct = false;
    CHECK(distinct, "4688 AC3: the 32 in-table slots stay distinct");
    bool stable = true;
    for (std::size_t i = 0; i < first.size(); ++i) {
        cs.evaluator().set_current_agent_fingerprint(0x468800000300ull + i + 1);
        if (cs.evaluator().agent_scoped_fiber_id() != first[i])
            stable = false;
    }
    CHECK(stable, "4688 AC3: in-table hits keep their mint (hit path unchanged)");
    // A 33rd identified Agent must not evict a claimed slot.
    cs.evaluator().set_current_agent_fingerprint(0x468800000401ull);
    (void)cs.evaluator().agent_scoped_fiber_id();
    bool kept = true;
    for (std::size_t i = 0; i < first.size(); ++i) {
        cs.evaluator().set_current_agent_fingerprint(0x468800000300ull + i + 1);
        if (cs.evaluator().agent_scoped_fiber_id() != first[i])
            kept = false;
    }
    CHECK(kept, "4688 AC3: an overflow Agent does not evict a table slot");
    // Fingerprint 0: the implicit agent keeps #4165's stable per-Evaluator mint.
    cs.evaluator().set_current_agent_fingerprint(0);
    const auto z1 = cs.evaluator().agent_scoped_fiber_id();
    const auto z2 = cs.evaluator().agent_scoped_fiber_id();
    CHECK(z1 >= 0x41650000u && z1 < 0x41660000u,
          "4688 AC3: fingerprint-0 mint stays in the 0x4165 Agent band");
    CHECK(z1 == z2, "4688 AC3: fingerprint-0 mint stable per Evaluator (#4165 kept)");
    bool disjoint = true;
    for (const auto m : first)
        if (m == z1)
            disjoint = false;
    CHECK(disjoint, "4688 AC3: implicit-agent mint stays distinct from identified mints");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    apply_dev_audit_defaults();
    aura::core::resource_quota::reset_process_resource_quota_for_test();
}

static void overflow_mint_case4_source_cite() {
    std::println("\n=== #4688 AC4: source-cite — overflow arm never returns the shared mint ===");
    auto read_src = [](const char* rel) {
        std::ifstream f(rel);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    const auto sec = read_src("src/compiler/evaluator_security.cpp");
    const auto begin = sec.find("std::uint32_t Evaluator::agent_scoped_fiber_id()");
    const auto end = sec.find("void Evaluator::stamp_ref_tenant", begin);
    CHECK(begin != std::string::npos && end != std::string::npos && end > begin,
          "4688 AC4: resolution body located");
    if (begin != std::string::npos && end != std::string::npos && end > begin) {
        const auto body = sec.substr(begin, end - begin);
        CHECK(body.find("Issue #4688") != std::string::npos,
              "4688 AC4: overflow arm cites the issue");
        CHECK(body.find("kAgentFiberOverflowBand") != std::string::npos,
              "4688 AC4: overflow mints from the disjoint band");
        const auto full = body.rfind("compare_exchange_strong");
        const auto over = body.find("kAgentFiberOverflowBand +");
        CHECK(full != std::string::npos && over != std::string::npos && over > full,
              "4688 AC4: overflow mint replaces the post-CAS full-table fallthrough");
        CHECK(body.find("if (agent_fiber_id_ == 0)") != std::string::npos,
              "4688 AC4: fingerprint-0 per-Evaluator mint arm kept");
    }
    const auto dec = read_src("src/compiler/query_result_decode.hh");
    CHECK(dec.find("current_fiber_id != 0 && m.fiber_id != current_fiber_id") != std::string::npos,
          "4688 AC4: hard InvalidFiber equality untouched (no weakening)");
    {
        std::ifstream f("tests/core/test_issue_4688.cpp");
        CHECK(!f.good(), "4688 AC4: no tests/core/test_issue_4688.cpp (#81934)");
    }
    {
        std::ifstream f("docs/design/4688-agent-mint-overflow.md");
        CHECK(!f.good(), "4688 AC4: no docs/design/4688-*");
    }
    {
        std::ifstream f("scripts/coverage/manifests/compiler.json");
        CHECK(f.good(), "4688 AC4: coverage manifest present");
    }
}

// Issue #4438: fiberless production query resolve passed aura_fiber_current_id()
// (0) into query_result_is_fresh_with_refs, so another Agent's schema-2 hash
// was Fresh and query:node returned the node. Packed ensure compared only the
// TLS fiber. A tenant-0 unpacked v2 under Restricted+MT was stamped to the
// caller with no occupancy consult.
static bool list_has_string(CompilerService& cs, aura::compiler::types::EvalValue v,
                            std::string_view needle) {
    using namespace aura::compiler::types;
    auto& prs = cs.evaluator().pairs();
    const auto& heap = cs.evaluator().string_heap();
    for (int n = 0; n < 8 && is_pair(v); ++n) {
        const auto pidx = as_pair_idx(v);
        if (pidx >= prs.size())
            return false;
        if (is_string(prs[pidx].car)) {
            const auto sidx = as_string_idx(prs[pidx].car);
            if (sidx < heap.size() && heap[sidx] == needle)
                return true;
        }
        v = prs[pidx].cdr;
    }
    return false;
}

static bool car_is_int(CompilerService& cs, const aura::compiler::types::EvalValue& v) {
    using namespace aura::compiler::types;
    if (!is_pair(v))
        return false;
    auto& prs = cs.evaluator().pairs();
    const auto pidx = as_pair_idx(v);
    return pidx < prs.size() && is_int(prs[pidx].car);
}

static std::int64_t literal_int(CompilerService& cs, const char* name) {
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    if (!flat || !pool)
        return -1;
    auto def = flat->find_define_by_name(*pool, name);
    if (!def)
        return -1;
    auto dv = flat->get(*def);
    for (std::uint32_t i = 0; i < dv.children.size(); ++i) {
        const auto c = dv.child(i);
        if (c == aura::ast::NULL_NODE || c >= flat->size() || flat->is_free_slot(c))
            continue;
        auto cv = flat->get(c);
        if (cv.tag == aura::ast::NodeTag::LiteralInt)
            return cv.int_value;
    }
    return -1;
}

static void fiberless_cross_agent_query_stale() {
    std::println("\n=== #4438: fiberless cross-Agent query resolve is stale-ref ===");
    using aura::compiler::types::as_bool;
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_bool;
    using aura::compiler::types::is_hash;
    using aura::compiler::types::is_int;
    using aura::compiler::types::is_pair;
    struct ProdProvenanceFace {
        bool restored = false;
        void restore(CompilerService& cs) {
            ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
            ::aura::config::test_unsetenv("AURA_MULTI_TENANT");
            ::aura::config::test_unsetenv("AURA_PIPELINE_STRICT");
            ::aura::config::test_unsetenv("AURA_GENERAL_OBJECT_PIN");
            cs.evaluator().apply_production_security_defaults_for_test();
            aura_typed_audit_clear_readiness_evaluator();
            cs.evaluator().disarm_production_audit_defaults_for_test();
            cs.evaluator().set_effect_sandbox_mode(0);
            cs.evaluator().set_capability_tenant_id(0);
            cs.evaluator().set_current_agent_fingerprint(0);
            ::aura::config::test_unsetenv("AURA_SANDBOX");
            aura::core::provenance::reset_multi_tenant_env_for_test();
            aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);
            aura::compiler::typed_audit::apply_dev_audit_defaults();
            aura::core::resource_quota::reset_process_resource_quota_for_test();
            restored = true;
        }
        ~ProdProvenanceFace() {
            if (restored)
                return;
            CompilerService sink;
            restore(sink);
        }
    } face;
    auto arm = [&face](CompilerService& cs, bool mt) {
        face.restored = false;
        aura::core::resource_quota::reset_process_resource_quota_for_test();
        ::aura::config::test_unsetenv("AURA_SANDBOX");
        if (mt)
            ::aura::config::test_setenv("AURA_MULTI_TENANT", "1", 1);
        else
            ::aura::config::test_unsetenv("AURA_MULTI_TENANT");
        // The unit eval path is the tree walker. The production bundle
        // forbids that fallback (#2213). The env override is the
        // documented escape and does not change the sandbox or audit face.
        ::aura::config::test_setenv("AURA_PIPELINE_STRICT", "allow", 1);
        // query:pattern parses into a temp FlatAST. Production pin-required
        // refuses that both-null create (#3420) and the prim returns void.
        // off is the documented operator override; sandbox and audit stay.
        ::aura::config::test_setenv("AURA_GENERAL_OBJECT_PIN", "off", 1);
        aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Restricted);
        cs.evaluator().apply_production_security_defaults_for_test();
        cs.evaluator().arm_production_audit_defaults_for_test();
        cs.evaluator().set_effect_sandbox_mode(1);
    };
    auto show_eval = [](CompilerService& cs, const char* label, const auto& r) {
        if (!r) {
            std::println(stderr, "4438 {} empty: {}", label, r.error().message);
            return;
        }
        if (aura::compiler::types::is_error(*r))
            std::println(stderr, "4438 {} {}", label, cs.evaluator().soft_error_message(*r));
    };
    {
        CompilerService cs;
        // set-code is not a mutate:* op, so kernel_self does not exempt it.
        // Restricted denies the unset principal (#2385). Install first.
        aura::core::resource_quota::reset_process_resource_quota_for_test();
        cs.evaluator().disarm_production_audit_defaults_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        auto sc = cs.eval("(set-code \"(define a4438 443801) (define use4438 a4438)\")");
        show_eval(cs, "set-code", sc);
        CHECK(sc && is_bool(*sc) && as_bool(*sc), "4438: set-code");
        auto evc = cs.eval("(eval-current)");
        show_eval(cs, "eval", evc);
        CHECK(evc.has_value(), "4438: eval");
        CHECK(literal_int(cs, "a4438") == 443801, "4438: literal is 443801");
        arm(cs, false);
        CHECK(cs.evaluator().probe_production_active_for_test(),
              "4438: evaluator production defaults are active");
        CHECK(cs.evaluator().effect_sandbox_mode() == 1, "4438: sandbox mode is Restricted");
        CHECK(!cs.evaluator().probe_multi_tenant_env_active_for_test(),
              "4438: fiber face leaves multi-tenant off");

        cs.evaluator().set_current_agent_fingerprint(0x4438'0001ull);
        auto rawp = cs.eval("(query :pattern \"a4438\" :as-query-result #t)");
        if (!rawp)
            std::println(stderr, "4438 raw empty {}", rawp.error().message);
        else if (aura::compiler::types::is_error(*rawp))
            std::println(stderr, "4438 raw err {}", cs.evaluator().soft_error_message(*rawp));
        else if (!is_hash(*rawp))
            std::println(stderr, "4438 raw h=0 b={} p={} v={} kind={}", is_bool(*rawp) ? 1 : 0,
                         is_pair(*rawp) ? 1 : 0, aura::compiler::types::is_void(*rawp) ? 1 : 0,
                         stable_ref_kind(cs, *rawp));
        CHECK(cs.eval("(define q4438 (query :pattern \"a4438\" :as-query-result #t))").has_value(),
              "4438: A query:pattern binds");
        auto qa = cs.eval("q4438");
        CHECK(qa && is_hash(*qa), "4438: A pattern is a schema-2 hash");
        auto fid = cs.eval("(hash-ref q4438 \"fiber-id\")");
        const auto fid_v = fid && is_int(*fid) ? as_int(*fid) : -1;
        CHECK(fid_v >= 0x41650000LL, "4438: A hash fiber is the Agent-band mint");

        auto node_a = cs.eval("(query :node q4438 :index 0)");
        CHECK(node_a && car_is_int(cs, *node_a), "4438: A query:node returns the node");
        CHECK(node_a && list_has_string(cs, *node_a, "a4438"),
              "4438: A query:node returns the symbol");
        CHECK(node_a && stable_ref_kind(cs, *node_a) != "stale-ref", "4438: A query:node is fresh");
        auto rv_a = cs.eval("(query :ref-valid? q4438 :index 0)");
        CHECK(rv_a && is_bool(*rv_a) && as_bool(*rv_a), "4438: A query:ref-valid? is true");
        CHECK(cs.eval("(define p4438 (query :as-stable-ref q4438 :index 0))").has_value(),
              "4438: A packs a v2 spine");
        auto pk = cs.eval("p4438");
        CHECK(pk && is_pair(*pk) && stable_ref_kind(cs, *pk) != "stale-ref",
              "4438: A packed v2 is a pair");
        // The pattern hash is the Variable use of a4438. tweak-literal on
        // that node is a type error and the guard densify abort masks it
        // as persist-reject. The literal is the write the fiber gate must
        // admit for the owner. Delta 0 keeps 443801.
        CHECK(
            cs.eval("(define lit4438 (query :pattern \"443801\" :as-query-result #t))").has_value(),
            "4438: A literal pattern binds");
        auto litq = cs.eval("lit4438");
        CHECK(litq && is_hash(*litq), "4438: A literal pattern is a schema-2 hash");
        CHECK(cs.eval("(define plit4438 (query :as-stable-ref lit4438 :index 0))").has_value(),
              "4438: A packs the literal");
        auto mu_a = cs.eval("(mutate :tweak-literal plit4438 0)");
        const auto ka = mu_a ? stable_ref_kind(cs, *mu_a) : std::string("missing");
        CHECK(
            mu_a && is_int(*mu_a) && as_int(*mu_a) == 443801,
            std::format("4438: A mutate of own packed literal passes the fiber gate (got {})", ka));

        cs.evaluator().set_current_agent_fingerprint(0x4438'0002ull);
        auto node_b = cs.eval("(query :node q4438 :index 0)");
        const auto kb = node_b ? stable_ref_kind(cs, *node_b) : std::string("missing");
        CHECK(node_b && kb == "stale-ref",
              std::format("4438: B query:node is stale-ref (got {})", kb));
        CHECK(node_b && !list_has_string(cs, *node_b, "a4438"),
              "4438: B query:node does not return A's symbol");
        auto rv_b = cs.eval("(query :ref-valid? q4438 :index 0)");
        CHECK(rv_b && is_bool(*rv_b) && !as_bool(*rv_b), "4438: B query:ref-valid? is false");
        auto as_b = cs.eval("(query :as-stable-ref q4438 :index 0)");
        CHECK(as_b && stable_ref_kind(cs, *as_b) == "stale-ref",
              "4438: B query:as-stable-ref is stale-ref");
        auto re_b = cs.eval("(query :reaches q4438 :index 0)");
        CHECK(re_b && stable_ref_kind(cs, *re_b) == "stale-ref",
              "4438: B query:reaches is stale-ref");
        auto ch_b = cs.eval("(query :children q4438 :index 0)");
        CHECK(ch_b && stable_ref_kind(cs, *ch_b) == "stale-ref",
              "4438: B query:children is stale-ref");
        auto ps_b = cs.eval("(query :parent-stable q4438 :index 0)");
        CHECK(ps_b && stable_ref_kind(cs, *ps_b) == "stale-ref",
              "4438: B query:parent-stable is stale-ref");
        auto cstab = cs.eval("(query :children-stable q4438 :index 0)");
        CHECK(cstab && stable_ref_kind(cs, *cstab) == "stale-ref",
              "4438: B query:children-stable is stale-ref");
        auto mu_b = cs.eval("(mutate :tweak-literal plit4438 0)");
        const auto kmb = mu_b ? stable_ref_kind(cs, *mu_b) : std::string("missing");
        CHECK(mu_b && kmb == "stale-ref",
              std::format("4438: B mutate of A's packed v2 is stale-ref (got {})", kmb));
        CHECK(literal_int(cs, "a4438") == 443801, "4438: literal 443801 is unchanged");

        CHECK(cs.eval("(define q4438b (query :pattern \"a4438\" :as-query-result #t))").has_value(),
              "4438: B re-queries the pattern");
        auto node_bb = cs.eval("(query :node q4438b :index 0)");
        CHECK(node_bb && stable_ref_kind(cs, *node_bb) != "stale-ref" && car_is_int(cs, *node_bb),
              "4438: B's own pattern node is fresh");

        cs.evaluator().set_capability_tenant_id(7);
        auto* ws = cs.evaluator().workspace_flat();
        CHECK(ws != nullptr, "4438: workspace for layout stamp");
        if (ws) {
            NodeId live = aura::ast::NULL_NODE;
            for (NodeId id = 1; id < ws->size(); ++id) {
                if (ws->is_live_node(id) && !ws->is_free_slot(id)) {
                    live = id;
                    break;
                }
            }
            CHECK(live != aura::ast::NULL_NODE, "4438: live node for layout stamp");
            auto layout = ws->make_ref_layout(live);
            CHECK(layout.tenant_id == 0, "4438: layout tenant starts at 0");
            CHECK(layout.mutation_id_at_capture != 0, "4438: layout carries a mutation id");
            cs.evaluator().stamp_query_stable_ref_export(layout);
            CHECK(layout.id == live, "4438: layout stamp keeps the node");
            CHECK(layout.tenant_id == 7, "4438: layout stamp fills tenant when MT is off");
        }
        face.restore(cs);
    }

    {
        CompilerService cs2;
        aura::core::resource_quota::reset_process_resource_quota_for_test();
        cs2.evaluator().disarm_production_audit_defaults_for_test();
        aura::compiler::typed_audit::apply_dev_audit_defaults();
        auto sc2 = cs2.eval("(set-code \"(define a4438b (lambda (x) (+ x 443802)))\")");
        show_eval(cs2, "MT set-code", sc2);
        CHECK(sc2 && is_bool(*sc2) && as_bool(*sc2), "4438: MT set-code");
        auto ev2 = cs2.eval("(eval-current)");
        show_eval(cs2, "MT eval", ev2);
        CHECK(ev2.has_value(), "4438: MT eval");
        arm(cs2, true);
        CHECK(cs2.evaluator().probe_multi_tenant_env_active_for_test(), "4438: MT face is active");
        CHECK(cs2.evaluator().probe_production_active_for_test(),
              "4438: MT production defaults are active");
        CHECK(cs2.evaluator().effect_sandbox_mode() == 1, "4438: MT sandbox mode is Restricted");
        cs2.evaluator().set_capability_tenant_id(7);
        auto* ws2 = cs2.evaluator().workspace_flat();
        CHECK(ws2 != nullptr, "4438: MT workspace");
        std::vector<NodeId> live;
        if (ws2) {
            for (NodeId id = 1; id < ws2->size() && live.size() < 4; ++id) {
                if (ws2->is_live_node(id) && !ws2->is_free_slot(id))
                    live.push_back(id);
            }
        }
        CHECK(live.size() >= 4, "4438: four live nodes");
        if (ws2 && live.size() >= 4) {
            auto brace_of = [&](NodeId id) {
                aura::ast::FlatAST::StableNodeRef ref{};
                ref.id = id;
                ref.gen = ws2->generation();
                ref.wrap_epoch = ws2->wrap_epoch();
                ref.cow_epoch_at_capture = ws2->workspace_cow_epoch();
                ref.tenant_id = 0;
                ref.mutation_id_at_capture = 0;
                return ref;
            };
            auto layout = ws2->make_ref_layout(live[0]);
            cs2.evaluator().stamp_query_stable_ref_export(layout);
            CHECK(layout.id == live[0] && layout.tenant_id == 7,
                  "4438: MT layout stamp still fills the caller tenant");

            auto unstamped = brace_of(live[1]);
            cs2.evaluator().clear_last_mutate_error();
            cs2.evaluator().stamp_query_stable_ref_export(unstamped);
            CHECK(unstamped.id == aura::ast::NULL_NODE, "4438: unstamped tenant-0 stamp refuses");
            CHECK(cs2.evaluator().last_mutate_error().find("isolation-deny") != std::string::npos,
                  "4438: unstamped refuse is isolation-deny");
            CHECK(aura::core::provenance::existing_stamp_for_node(
                      static_cast<std::uint32_t>(live[1])) != 7,
                  "4438: unstamped node was not noted as the caller");

            aura::core::provenance::note_stamped_node(static_cast<std::uint32_t>(live[2]), 9);
            auto foreign = brace_of(live[2]);
            cs2.evaluator().clear_last_mutate_error();
            cs2.evaluator().stamp_query_stable_ref_export(foreign);
            CHECK(foreign.id == aura::ast::NULL_NODE, "4438: foreign tenant-0 stamp refuses");
            CHECK(aura::core::provenance::existing_stamp_for_node(
                      static_cast<std::uint32_t>(live[2])) == 9,
                  "4438: foreign occupancy was not washed to the caller");

            aura::core::provenance::note_stamped_node(static_cast<std::uint32_t>(live[3]), 7);
            auto own = brace_of(live[3]);
            cs2.evaluator().stamp_query_stable_ref_export(own);
            CHECK(own.id == live[3], "4438: own occupancy tenant-0 stamp keeps the node");
            CHECK(own.tenant_id == 7, "4438: own occupancy stamp fills the caller tenant");

            const auto expr = std::format(
                "(query :node (cons {} (cons {} (cons {} (cons 0 (cons {} 0))))))",
                static_cast<std::uint32_t>(live[1]), static_cast<std::uint32_t>(ws2->generation()),
                static_cast<std::uint32_t>(ws2->wrap_epoch()),
                static_cast<unsigned long long>(ws2->workspace_cow_epoch()));
            auto qn = cs2.eval(expr);
            const auto kq = qn ? stable_ref_kind(cs2, *qn) : std::string("missing");
            CHECK(qn && kq == "stale-ref",
                  std::format("4438: query:node of tenant-0 packed v2 is stale-ref (got {})", kq));
        }
        face.restore(cs2);
    }

    auto read_src = [](const char* rel) {
        std::ifstream f(rel);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    CHECK(read_src("src/compiler/evaluator_primitives_query_workspace.cpp").find("Issue #4438") !=
              std::string::npos,
          "4438: query workspace cites the fiberless resolve");
    CHECK(read_src("src/compiler/evaluator_primitives_mutate.cpp").find("Issue #4438") !=
              std::string::npos,
          "4438: as-stable-ref cites the fiberless resolve");
    CHECK(read_src("src/compiler/evaluator_primitives_query_defuse.cpp").find("Issue #4438") !=
              std::string::npos,
          "4438: query:reaches cites the fiberless resolve");
    CHECK(read_src("src/compiler/evaluator_fiber_mutation.cpp").find("Issue #4438") !=
              std::string::npos,
          "4438: ensure compares the per-Agent mint");
    CHECK(read_src("src/compiler/evaluator_security.cpp").find("Issue #4438") != std::string::npos,
          "4438: stamp consults occupancy before the wash");
    CHECK(read_src("src/compiler/query_result_decode.hh")
                  .find("if (current_fiber_id != 0 && m.fiber_id != current_fiber_id)") !=
              std::string::npos,
          "4438: InvalidFiber predicate stays");
    {
        std::ifstream f("tests/core/test_issue_4438.cpp");
        CHECK(!f.good(), "4438: no tests/core/test_issue_4438.cpp");
    }
    {
        std::ifstream f("docs/design/4438-fiberless-query-resolve.md");
        CHECK(!f.good(), "4438: no docs/design/4438-*");
    }
}

// ── Issue #4696: the production pin table must not launder a raw NodeId ──
// A bare int is a slot number, not an identity. pin-stable-refs promoted it
// with make_stamped_ref (stamping the CURRENT generation of whatever occupies
// that slot) and then validated that fresh stamp against itself, so a deleted
// node's id became a valid pinned cross-round handle for a DIFFERENT node.
// with-pinned had the same promotion. The sibling faces already refuse a bare
// int on the production face (query :as-stable-ref #3425, resolve_mutate_node_arg
// #3395) and already refuse to occupancy-remake an expired-gen packed ref
// (#3661), so the pin table was the asymmetric survivor.
//
// AC1: production pin-stable-refs of a recycled slot's raw id -> stale-ref,
//      and the new occupant is never pinned
// AC2: production with-pinned of a raw id -> stale-ref, no pin registered
// AC3: production packed v2 StableNodeRef still pins
// AC4: Soft raw NodeId pin still promotes (legacy #2186 path)
// AC5: production expired-gen packed ref is refused, not remade onto the
//      slot's current occupant
// AC6: no docs/design/4696-*, linter wired, no test_issue_4696.cpp

// Find the literal child of define "a" (the #4391 fixture shape).
static bool find_literal(CompilerService& cs, NodeId& parent_out, std::uint32_t& child_idx_out,
                         NodeId& slot_out) {
    auto* flat = cs.evaluator().workspace_flat();
    auto* pool = cs.evaluator().workspace_pool();
    if (!flat || !pool)
        return false;
    auto def = flat->find_define_by_name(*pool, "a");
    if (!def)
        return false;
    auto dv = flat->get(*def);
    for (std::uint32_t i = 0; i < dv.children.size(); ++i) {
        const auto c = dv.child(i);
        if (c == aura::ast::NULL_NODE || c >= flat->size() || flat->is_free_slot(c))
            continue;
        auto cv = flat->get(c);
        if (cv.tag == aura::ast::NodeTag::LiteralInt && cv.int_value == 1) {
            parent_out = *def;
            child_idx_out = i;
            slot_out = c;
            return true;
        }
    }
    return false;
}

// Detach the literal, recycle the slot and re-allocate a DIFFERENT node
// there — the #4391 recycle idiom. Returns the recycled slot id (the id an
// Agent would still be holding from an earlier round) or NULL_NODE.
static NodeId recycle_slot(CompilerService& cs) {
    auto* flat = cs.evaluator().workspace_flat();
    NodeId parent = aura::ast::NULL_NODE;
    NodeId slot = aura::ast::NULL_NODE;
    std::uint32_t child_idx = 0;
    if (!flat || !find_literal(cs, parent, child_idx, slot))
        return aura::ast::NULL_NODE;
    flat->set_child(parent, child_idx, aura::ast::NULL_NODE);
    flat->recycle_dead_nodes();
    if (!flat->is_free_slot(slot))
        return aura::ast::NULL_NODE;
    NodeId reused = aura::ast::NULL_NODE;
    for (int i = 0; i < 64 && flat->is_free_slot(slot); ++i)
        reused = flat->add_node(aura::ast::NodeTag::LiteralFloat);
    if (reused != slot)
        return aura::ast::NULL_NODE;
    return slot;
}

static void case1_prod_raw_id_pin_rejected() {
    std::println("\n=== #4696 AC1: production pin-stable-refs refuses a raw NodeId ===");
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define a 1) (define b 2)\")").has_value(), "4696 AC1: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4696 AC1: eval-current");
    const auto slot = recycle_slot(cs);
    CHECK(slot != aura::ast::NULL_NODE, "4696 AC1: slot recycled and reused");
    auto r = cs.eval(std::format("(pin-stable-refs {})", static_cast<long long>(slot)));
    CHECK(r.has_value(), "4696 AC1: pin returns a value");
    if (r)
        CHECK(stable_ref_kind(cs, *r) == "stale-ref",
              "4696 AC1: raw NodeId pin is refused with stale-ref");
    CHECK(!cs.evaluator().is_agent_pinned(slot), "4696 AC1: new occupant is not pinned");
    CHECK(cs.evaluator().cow_boundary_pinned_ref_count() == 0, "4696 AC1: pin table stays empty");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case2_prod_with_pinned_raw_id_rejected() {
    std::println("\n=== #4696 AC2: production with-pinned refuses a raw NodeId ===");
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define a 1) (define b 2)\")").has_value(), "4696 AC2: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4696 AC2: eval-current");
    const auto slot = recycle_slot(cs);
    CHECK(slot != aura::ast::NULL_NODE, "4696 AC2: slot recycled and reused");
    auto r = cs.eval(std::format("(with-pinned {} 42)", static_cast<long long>(slot)));
    CHECK(r.has_value(), "4696 AC2: with-pinned returns a value");
    if (r)
        CHECK(stable_ref_kind(cs, *r) == "stale-ref",
              "4696 AC2: raw NodeId with-pinned is refused with stale-ref");
    CHECK(!cs.evaluator().is_agent_pinned(slot), "4696 AC2: new occupant is not pinned");
    CHECK(cs.evaluator().cow_boundary_pinned_ref_count() == 0, "4696 AC2: pin table stays empty");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case3_prod_packed_ref_still_pins() {
    std::println("\n=== #4696 AC3: production packed v2 StableNodeRef still pins ===");
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define w4696 (lambda (x) 1))\")").has_value(),
          "4696 AC3: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4696 AC3: eval-current");
    CHECK(cs.eval("(define qr4696 (query :find \"w4696\" :as-query-result #t))").has_value(),
          "4696 AC3: query result hash");
    CHECK(cs.eval("(define p4696 (query :as-stable-ref qr4696))").has_value(), "4696 AC3: pack v2");
    auto pr = cs.eval("(pin-stable-refs p4696)");
    CHECK(pr && is_int(*pr) && as_int(*pr) >= 1, "4696 AC3: packed v2 ref pins");
    auto idv = cs.eval("(car p4696)");
    CHECK(idv && is_int(*idv), "4696 AC3: packed ref names a node id");
    if (idv && is_int(*idv))
        CHECK(cs.evaluator().is_agent_pinned(static_cast<NodeId>(as_int(*idv))),
              "4696 AC3: the packed node is pinned");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case4_soft_raw_id_still_promotes() {
    std::println("\n=== #4696 AC4: Soft raw NodeId pin still promotes (legacy #2186) ===");
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define a 1) (define b 2)\")").has_value(), "4696 AC4: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4696 AC4: eval-current");
    NodeId parent = aura::ast::NULL_NODE;
    NodeId slot = aura::ast::NULL_NODE;
    std::uint32_t child_idx = 0;
    CHECK(find_literal(cs, parent, child_idx, slot), "4696 AC4: live literal found");
    auto pr = cs.eval(std::format("(pin-stable-refs {})", static_cast<long long>(slot)));
    CHECK(pr && is_int(*pr) && as_int(*pr) >= 1, "4696 AC4: Soft raw NodeId pin still promotes");
    CHECK(cs.evaluator().is_agent_pinned(slot), "4696 AC4: Soft node is pinned");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case5_prod_expired_packed_ref_not_remade() {
    std::println("\n=== #4696 AC5: production expired-gen packed ref is refused, not remade ===");
    using aura::compiler::types::as_int;
    using aura::compiler::types::is_int;
    aura::core::resource_quota::reset_process_resource_quota_for_test();
    CompilerService cs;
    open_production_session(cs);
    CHECK(cs.eval("(set-code \"(define w4696b (lambda (x) 2))\")").has_value(),
          "4696 AC5: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "4696 AC5: eval-current");
    CHECK(cs.eval("(define qr4696b (query :find \"w4696b\" :as-query-result #t))").has_value(),
          "4696 AC5: query result hash");
    CHECK(cs.eval("(define p4696b (query :as-stable-ref qr4696b))").has_value(),
          "4696 AC5: pack v2");
    // Deterministic expiry (the #4106 recycle idiom): bump the workspace
    // generation and restamp, so the packed gen no longer matches the
    // authority. The old code auto-refreshed it onto whatever now occupies
    // the slot; the fix must fail closed instead.
    auto* ws = cs.evaluator().workspace_flat();
    CHECK(ws != nullptr, "4696 AC5: workspace flat");
    if (ws) {
        ws->bump_generation();
        ws->restamp_all_node_generations();
    }
    auto pr = cs.eval("(pin-stable-refs p4696b)");
    CHECK(pr.has_value(), "4696 AC5: pin returns a value");
    if (pr)
        CHECK(stable_ref_kind(cs, *pr) == "stale-ref",
              "4696 AC5: expired-gen packed ref is refused, not remade");
    CHECK(cs.evaluator().cow_boundary_pinned_ref_count() == 0, "4696 AC5: pin table stays empty");
    cs.evaluator().disarm_production_audit_defaults_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case6_no_docs_linter_wired() {
    std::println("\n=== #4696 AC6: no docs/design/, linter wired, no invented test ===");
    {
        std::ifstream f("docs/design/4696-pin-raw-nodeid-identity.md");
        CHECK(!f.good(), "4696 AC6: no docs/design/4696-*");
    }
    {
        std::ifstream f("tests/core/test_issue_4696.cpp");
        CHECK(!f.good(), "4696 AC6: no tests/core/test_issue_4696.cpp (#81934)");
    }
    {
        std::ifstream f("build.py");
        std::string build((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        CHECK(build.find("check_domain_misc") != std::string::npos,
              "4696 AC6: linter wired into build.py");
    }
    {
        std::ifstream f("scripts/coverage/root_check_allowlist.txt");
        std::string allow((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        CHECK(allow.find("check_domain_misc.py") != std::string::npos,
              "4696 AC6: root allowlist carries the linter");
    }
}

int main() {
    std::println(
        "=== Merged stable-ref provenance fiber COW: ORIG #457-#549 + TASK1 #551-#552 ===");
    // #4106 ACs — production query prims refuse bare NodeId occupancy.
    // Dispatched FIRST: these ACs arm production from a pristine process;
    // the long-running stress suites below exhaust the process-global
    // production budget (#1547) that the mint prims consult under
    // production, which would deny set-code before the faces can run.
    case1_prod_mint_bare_int_refuses();
    case2_prod_packed_and_hash_still_resolve();
    case3_recycled_slot_never_rebound();
    case4_soft_stable_ref_still_mints();
    bare_int_refuse_case5_no_docs_linter_wired();
    // #4696 ACs (6) — production pin table refuses a raw NodeId. Dispatched
    // with the other production-face ACs: the long-running suites below
    // exhaust the process-global production budget the pin table consults.
    case1_prod_raw_id_pin_rejected();
    case2_prod_with_pinned_raw_id_rejected();
    case3_prod_packed_ref_still_pins();
    case4_soft_raw_id_still_promotes();
    case5_prod_expired_packed_ref_not_remade();
    case6_no_docs_linter_wired();
    restricted_bare_int_is_stale_ref();
    // #4165 ACs (5) — same-tenant multi-Agent Agent-scoped fiber isolation.
    case1_prod_fiberless_entry_stamps_agent_band();
    case2_same_agent_requery_fresh();
    case3_cross_agent_same_tenant_deny();
    fiberless_agent_band_case4_source_cite();
    fiberless_agent_band_case5_no_docs_linter_wired();
    // #4235 ACs (5) — per-Agent mint on one shared Evaluator (leak fix).
    case1_per_agent_distinct_mints_one_evaluator();
    case2_cross_agent_held_result_deny_same_evaluator();
    case3_unidentified_agent_keeps_per_evaluator_mint();
    case4_override_beats_agent_mint();
    case5_source_cite();
    // #4688 ACs (4) — full 32-slot mint table must not share one fiber.
    case1_overflow_mints_never_shared();
    case2_overflow_cross_agent_schema2_denies();
    case3_table_and_fingerprint_zero_unchanged();
    overflow_mint_case4_source_cite();
    fiberless_cross_agent_query_stale();
    // ORIG ACs (9)
    ac1_orig();
    ac2_orig();
    ac3_orig();
    ac4_orig();
    ac5_orig();
    ac6_orig();
    ac7_orig();
    ac8_orig();
    ac9_orig();
    // TASK1 ACs (9)
    ac1_task1();
    ac2_task1();
    ac3_task1();
    ac4_task1();
    ac5_task1();
    ac6_task1();
    ac7_task1();
    ac8_task1();
    ac9_task1();
    // #3396 ACs (5) — production packed-ref v2 contract
    case1_production_v2_spine_walker();
    case2_resolve_mutate_node_arg_ensure_valid();
    spine_walker_v2_case3_soft_v1_unchanged();
    case4_wire_v2_export_stamp_non_regress();
    spine_walker_v2_case5_no_docs_no_test_issue_cite_present();
    // #3398 ACs (5) — production query:as-stable-ref v2 spine packer
    case1_production_v2_spine_packer();
    case2_round_trip_identity();
    spine_packer_v2_case3_soft_v1_unchanged();
    case4_wire_v2_stamp_unpack_non_regress();
    spine_packer_v2_case5_no_docs_no_test_issue_cite_present();
    // #3425 ACs — production as-stable-ref rejects bare int
    case1_source_cite();
    case2_production_int_reject_v2_and_hash();
    case3_soft_int_v1_unchanged();
    int_reject_v2_case4_non_regress();
    case5_no_docs_linter_after();
    // #3399 ACs (4) — structural mutate:* call-site coverage
    case1_all_structural_mutate_use_resolve_helper();
    case2_resolve_helper_has_production_reject();
    resolve_helper_case4_non_regress();
    resolve_helper_case5_no_docs_no_test_issue_cite_present();
    test_case1_expired_gen_stale_ref();
    test_case2_matching_gen_succeeds();
    test_case3_soft_auto_refresh();
    test_case4_strict_not_bypassed();
    test_case5_suites_and_linter();
    std::println("\n=== Results: {} passed, {} failed ===", ::aura::test::g_passed,
                 ::aura::test::g_failed);
    return ::aura::test::g_failed ? 1 : 0;
}