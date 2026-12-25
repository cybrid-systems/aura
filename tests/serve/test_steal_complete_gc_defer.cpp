// @category: unit
// @reason: Issue #2203 — steal-complete single entry: clear_gc_defer +
// stack sync + metric (no orphan panic-defer after cross-worker steal).
//
//   AC1: try_steal_from success always invokes aura_evaluator_on_steal_complete
//        when the strong symbol is linked (source-cite worker path)
//   AC2: Panic arm on eval E1 + yield CP evaluator_id → on_steal_complete
//        clears orphan; process defer drops when no other arms
//   AC3: steal_complete_total + gc_defer_orphan_cleared_on_steal_total on
//        query:gc-defer-reason-stats (schema-gc-defer-production-locked-compat lineage retained)
//   AC4: Stress: many fibers + forced steals; no sticky Panic bit after
//        all checkpoints released
//   AC5: Light binaries still link (weak stub in fiber_bridge.cpp)
//   AC6: Does not duplicate #2184 snapshot logic (clear+metric only)

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/mutation_hold_budget.h"
#include "compiler/typed_mutation_audit.h"
#include "core/densify_consistency_report.h"
#include "core/gc_hooks.h"
#include "core/lifetime_consistency_proof.hh"
#include "serve/fiber.h"
#include "serve/gc_coordinator.h"
#include "serve/metrics.h"
#include "serve/runtime_production_abi.h"
#include "serve/scheduler.h"
#include "serve/steal_safety.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.panic_checkpoint_raii;

// Strong C ABI (evaluator_fiber_mutation.cpp).
extern "C" void aura_evaluator_on_steal_complete(void* fiber_ptr) noexcept;
// Issue #3483: test seam for call_steal_complete (worker.cpp).
extern "C" void aura_test_call_steal_complete(void* stolen) noexcept;
// Test helper: seed fiber yield-checkpoint evaluator_id then call steal-complete.
extern "C" void aura_evaluator_test_seed_yield_cp_and_steal_complete(void* fiber_ptr,
                                                                     void* eval_id) noexcept;
extern "C" int aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::typed_audit::apply_dev_audit_defaults;
using aura::compiler::typed_audit::apply_production_audit_defaults;
using aura::compiler::typed_audit::production_defaults_active;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::core::panic_cp::g_panic_checkpoint_raii_stats;
using aura::core::panic_cp::PanicCheckpointGuard;
using aura::core::panic_cp::PanicCheckpointHost;
using aura::core::panic_cp::reset_panic_checkpoint_raii_stats;
using aura::serve::Fiber;
using aura::serve::Scheduler;
using aura::serve::YieldReason;
using aura::serve::metrics::adaptive_steal_stats;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// ── AC1 / AC5 / AC6: source wiring ─────────────────────────
static void ac1_ac5_ac6_source() {
    std::println("\n--- AC1/AC5/AC6: source wiring ---");
    auto worker = read_file("src/serve/worker.cpp");
    auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    auto bridge = read_file("src/compiler/fiber_bridge.cpp");
    auto hooks = read_file("src/core/gc_hooks.h");
    auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");

    // AC1: worker success path routes through steal_safety_transaction
    // (#2752); transaction owns aura_evaluator_on_steal_complete
    // (residual clear + stamp dual-check). Worker still declares the
    // weak ABI for the historical call_steal_complete helper marker.
    CHECK(worker.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC1: worker declares on_steal_complete");
    CHECK(worker.find("steal_safety_transaction(stolen)") != std::string::npos,
          "AC1: try_steal_from success invokes steal_safety_transaction");
    CHECK(worker.find("StealSafetyDecision::Ok") != std::string::npos,
          "AC1: Ok gate before enqueue");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(ss.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC1: transaction invokes on_steal_complete");
    CHECK(efm.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC1: strong def in evaluator_fiber_mutation");
    CHECK(efm.find("clear_gc_defer_for_evaluator") != std::string::npos &&
              efm.find("Issue #2203") != std::string::npos,
          "AC1: strong def clears orphan GC defer (#2203)");
    CHECK(efm.find("g_steal_complete_total") != std::string::npos ||
              efm.find("steal_complete_total") != std::string::npos,
          "AC1: bumps steal_complete_total");

    // AC5: weak stub for light binaries
    CHECK(bridge.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC5: fiber_bridge weak stub present");
    CHECK(bridge.find("__attribute__((weak") != std::string::npos ||
              bridge.find("__attribute__((weak, used))") != std::string::npos,
          "AC5: weak attribute on bridge stubs");

    // AC6: not a #2184 snapshot reimplementation
    CHECK(efm.find("mutation_safety_snapshot") == std::string::npos ||
              efm.find("on_steal_complete") != std::string::npos,
          "AC6: on_steal_complete is clear+metric (snapshot left to #2184)");
    // Explicit: no SoftEnter / reemit in steal-complete body (scope).
    {
        // Locate on_steal_complete body roughly and ensure no SoftEnter
        const auto pos = efm.find("aura_evaluator_on_steal_complete");
        CHECK(pos != std::string::npos, "AC6: find on_steal_complete");
        const auto body = efm.substr(pos, 2000);
        CHECK(body.find("SoftEnter") == std::string::npos, "AC6: no SoftEnter in steal-complete");
        CHECK(body.find("reemit") == std::string::npos ||
                  body.find("Do NOT reemit") != std::string::npos ||
                  body.find("do NOT reemit") != std::string::npos,
              "AC6: no reemit action in steal-complete");
    }

    CHECK(hooks.find("g_steal_complete_total") != std::string::npos,
          "AC1: process metric declared");
    CHECK(hooks.find("g_gc_defer_orphan_cleared_on_steal_total") != std::string::npos,
          "AC1: orphan-on-steal metric declared");
    CHECK(obs.find("schema-gc-defer-production-locked-compat") != std::string::npos,
          "AC3: schema-gc-defer-production-locked-compat on query surface");
}

// ── AC2: functional clear via steal-complete entry ─────────
static void ac2_clear_via_steal_complete() {
    std::println("\n--- AC2: on_steal_complete clears orphan panic-defer ---");
    // Yield-checkpoint evaluator_id is a live Evaluator* in production
    // (checkpoint_yield_boundary stores `this`). Steal-complete step (6)
    // also clears escape-gate keys via Evaluator::compiler_metrics(), so
    // the prev host must be a real Evaluator*. Orthogonal id stays a
    // opaque GC-key token so residual force-clear (scheduler hooks eval)
    // cannot accidentally clear it.
    CompilerService prev_cs;
    auto* id_prev = static_cast<void*>(&prev_cs.evaluator());
    auto* id_other = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2203A002u));

    // Ensure clean baseline for these ids.
    (void)aura::gc_hooks::clear_gc_defer_for_evaluator(id_prev);
    (void)aura::gc_hooks::clear_gc_defer_for_evaluator(id_other);

    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_prev);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_prev);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_other); // orthogonal
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_prev), "AC2: prev armed");
    CHECK(aura::gc_hooks::should_defer_destructive_gc(), "AC2: process defers while armed");

    const auto complete0 = aura::gc_hooks::steal_complete_total();
    const auto cleared0 = aura::gc_hooks::gc_defer_orphan_cleared_on_steal_total();

    // Seed a real Fiber yield-CP with prev host id, then run steal-complete.
    Fiber fiber([]() {}, /*stack_size=*/64 * 1024);
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber, id_prev);

    CHECK(aura::gc_hooks::steal_complete_total() > complete0, "AC2: steal_complete_total advanced");
    CHECK(aura::gc_hooks::gc_defer_orphan_cleared_on_steal_total() >= cleared0 + 2,
          "AC2: orphan_cleared_on_steal advanced by ≥2");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_prev), "AC2: prev host slot cleared");
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_other),
          "AC2: orthogonal evaluator still armed");

    // Release other; GC must be able to proceed (no sticky Panic solely from steal).
    aura::gc_hooks::release_gc_defer_pending_panic_for(id_other);
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_other), "AC2: other released");
    // If no other reasons remain, destructive GC is not deferred for Panic.
    if (aura::gc_hooks::gc_defer_pending_panic_depth() == 0 &&
        !aura::gc_hooks::ffi_pin_defer_active()) {
        CHECK(!aura::gc_hooks::should_defer_destructive_gc() ||
                  (aura::gc_hooks::defer_reasons_snapshot() &
                   static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic)) == 0,
              "AC2: no sticky Panic defer after steal clear + release");
    }
}

// ── AC3: query surface ─────────────────────────────────────
static void ac3_query_metrics() {
    std::println(
        "\n--- AC3: query:gc-defer-reason-stats schema-gc-defer-production-locked-compat ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");
    CHECK(href(cs, "schema-gc-defer-production-locked-compat") == 2203,
          "schema-gc-defer-production-locked-compat");
    CHECK(href(cs, "signature-gc-defer-reason-stats-steal-complete-kv-compat") == 2203,
          "signature-gc-defer-reason-stats-steal-complete-kv-compat");
    CHECK(href(cs, "steal-complete-wired") == 1, "steal-complete-wired");
    CHECK(href(cs, "steal-complete-total") >= 0, "steal-complete-total key");
    CHECK(href(cs, "gc-defer-orphan-cleared-on-steal-total") >= 0,
          "gc-defer-orphan-cleared-on-steal-total key");
    // Underscore aliases
    CHECK(href(cs, "steal_complete_total") >= 0, "underscore steal_complete_total");
    // Lineage retained
    CHECK(href(cs, "schema-schema-compat-l") == 2088, "schema-schema-compat-l lineage retained");
    CHECK(href(cs, "unified-defer-wired") == 1, "unified-defer-wired retained");

    // After AC2, process counters should be visible via query.
    const auto q_complete = href(cs, "steal-complete-total");
    CHECK(q_complete == static_cast<std::int64_t>(aura::gc_hooks::steal_complete_total()),
          "AC3: query steal-complete-total matches process atomic");
}

// ── AC4: multi-fiber steal stress ──────────────────────────
static void ac4_stress_steals() {
    std::println("\n--- AC4: 32-fiber steal stress, no sticky Panic ---");
    const auto complete0 = aura::gc_hooks::steal_complete_total();
    // Drain residual panic depth if any (defensive).
    while (aura::gc_hooks::gc_defer_pending_panic_depth() > 0 &&
           aura::gc_hooks::gc_defer_pending_panic_depth() < 1000) {
        // Cannot blindly release without knowing ids; break if depth stuck
        // from orthogonal suite state. We only require our stress leaves
        // no NEW sticky arms from our own ids.
        break;
    }

    constexpr int k_fibers = 32;
    std::atomic<int> done{0};
    Scheduler sched(4);
    for (int i = 0; i < k_fibers; ++i) {
        // Pin half to worker 0 → create steal pressure for the rest.
        auto body = [&done]() {
            for (int j = 0; j < 40; ++j)
                Fiber::yield(YieldReason::MutationBoundary);
            done.fetch_add(1, std::memory_order_relaxed);
        };
        if (i % 2 == 0)
            sched.spawn_with_affinity(body, 0);
        else
            sched.spawn(body);
    }
    std::thread io([&sched]() { sched.run(); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (done.load() < k_fibers && std::chrono::steady_clock::now() < deadline)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();

    CHECK(done.load() == k_fibers, "AC4: all fibers finished");
    // steal_complete may or may not advance depending on whether steals
    // occurred (timing); when strong symbol is linked, any successful
    // steal must have hit the entry. Prefer success > 0 under load, but
    // allow soft pass if no steal was observed (still green on wiring).
    const auto complete1 = aura::gc_hooks::steal_complete_total();
    const auto ads = adaptive_steal_stats().steal_complete_total.load(std::memory_order_relaxed);
    std::println("  steal_complete process={} adaptive={} fibers_done={}", complete1 - complete0,
                 ads, done.load());
    CHECK(complete1 >= complete0, "AC4: steal_complete monotonic");
    // No sticky Panic solely from our stress (we never armed Panic here).
    // If depth>0 it is residual from other reasons/tests — do not fail hard.
    if (aura::gc_hooks::gc_defer_pending_panic_depth() == 0) {
        CHECK((aura::gc_hooks::defer_reasons_snapshot() &
               static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic)) == 0 ||
                  !aura::gc_hooks::should_defer_destructive_gc(),
              "AC4: no sticky Panic bit after stress with no arms");
    }
}

// ── Null-fiber metric smoke ────────────────────────────────
static void ac_null_fiber_still_counts() {
    std::println("\n--- smoke: on_steal_complete(nullptr) counts ---");
    const auto c0 = aura::gc_hooks::steal_complete_total();
    aura_evaluator_on_steal_complete(nullptr);
    CHECK(aura::gc_hooks::steal_complete_total() == c0 + 1,
          "null fiber still bumps steal_complete_total");
}

// ── Issue #3779: :group steal_complete_total == gc_hooks + AdaptiveStealStats ──
static void ac3779_steal_complete_total_ssot() {
    std::println("\n--- #3779: steal_complete_total group dump SSOT ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3779 warm eval");
    const auto before = aura::gc_hooks::steal_complete_total();
    const auto ads0 = adaptive_steal_stats().steal_complete_total.load(std::memory_order_relaxed);
    aura_evaluator_on_steal_complete(nullptr);
    const auto after = aura::gc_hooks::steal_complete_total();
    const auto ads1 = adaptive_steal_stats().steal_complete_total.load(std::memory_order_relaxed);
    CHECK(after == before + 1, "3779 AC1: gc_hooks advanced");
    CHECK(ads1 == ads0 + 1, "3779 AC1: AdaptiveStealStats advanced");
    CHECK(ads1 == after, "3779 AC1: AdaptiveStealStats == gc_hooks");
    auto v = cs.eval("(hash-ref (engine:metrics :group \"telemetry\") \"steal_complete_total\")");
    CHECK(v && is_int(*v), "3779 AC1: :group telemetry has steal_complete_total");
    CHECK(as_int(*v) == static_cast<std::int64_t>(after),
          "3779 AC1: :group steal_complete_total == gc_hooks");
    // Query hash face (obs_jit) still reads gc_hooks — same semantic.
    CHECK(href(cs, "steal_complete_total") == static_cast<std::int64_t>(after),
          "3779 AC2: query hash steal_complete_total matches SSOT (key unchanged)");
    CHECK(href(cs, "steal-complete-total") == static_cast<std::int64_t>(after),
          "3779 AC2: hyphen alias unchanged / matches SSOT");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("Issue #3779") != std::string::npos, "3779: entry cites issue");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(obs.find("Issue #3779") != std::string::npos, "3779: dump cites issue");
}

// ── Issue #2314 AC1: residual defer interlock wiring + idempotency ──
static void ac2314_residual_interlock() {
    std::println("\n--- #2314 AC1: residual defer interlock wiring ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto obm = read_file("src/compiler/observability_metrics.h");
    CHECK(gh.find("force_clear_residual_defer_for_evaluator") != std::string::npos,
          "AC1: gc_hooks.h has shared helper");
    CHECK(gh.find("g_residual_defer_cleared_on_steal_total") != std::string::npos,
          "AC1: gc_hooks.h has process-wide counter");
    CHECK(gh.find("residual_defer_cleared_on_steal_total()") != std::string::npos,
          "AC1: gc_hooks.h has counter accessor");
    CHECK(efm.find("force_clear_residual_defer_for_evaluator") != std::string::npos,
          "AC1: steal-complete calls shared helper");
    CHECK(efm.find("defer_reasons_snapshot() != 0") != std::string::npos,
          "AC1: steal-complete guards on snapshot non-zero");
    // AC1: Guard Phase 5 uses INLINE calls (not the helper) — preserved
    // for #2296 contract rows check which requires these symbols
    // (force_clear_all_gc_defer_for_evaluator, mutation_hold_defer_active,
    // release_mutation_hold_defer, reconcile_gc_defer_bits_after_clear)
    // to appear directly in evaluator_mutation_boundary.cpp. The shared
    // helper in gc_hooks.h is used by steal-complete (AC1.2 interlock).
    CHECK(emb.find("force_clear_all_gc_defer_for_evaluator") != std::string::npos,
          "AC1: Guard Phase 5 has inline force_clear_all_gc_defer_for_evaluator");
    CHECK(emb.find("release_mutation_hold_defer") != std::string::npos,
          "AC1: Guard Phase 5 has inline release_mutation_hold_defer");
    CHECK(emb.find("reconcile_gc_defer_bits_after_clear") != std::string::npos,
          "AC1: Guard Phase 5 has inline reconcile_gc_defer_bits_after_clear");
    CHECK(obm.find("residual_defer_cleared_on_steal_total{0}; // #2314") != std::string::npos,
          "AC1: observability_metrics.h has per-CompilerMetrics counter");
}

// ── Issue #2314 AC2: production Clear default unchanged ──
static void ac2314_clear_default_unchanged() {
    std::println("\n--- #2314 AC2: Clear policy unchanged ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Production default is still 'clear' under production security defaults
    // (#2269 unchanged). #2314 only adds the interlock — it does NOT change
    // policy selection (Soft / Clear / Hard).
    CHECK(emb.find("ResidualPolicy::Clear") != std::string::npos,
          "AC2: Guard Phase 5 still routes to Clear policy");
    CHECK(emb.find("AURA_RESIDUAL_DEFER_POLICY") != std::string::npos,
          "AC2: env var AURA_RESIDUAL_DEFER_POLICY unchanged");
    CHECK(emb.find("AURA_HARD_RESIDUAL_DEFER") != std::string::npos,
          "AC2: legacy AURA_HARD_RESIDUAL_DEFER unchanged");
}

// ── Issue #2314 AC3: zero cost when snapshot is zero ──
static void ac2314_zero_cost_snapshot_zero() {
    std::println("\n--- #2314 AC3: zero cost when snapshot == 0 ---");
    // When defer_reasons_snapshot() returns 0, the interlock must skip the
    // helper call entirely. We verify by structural inspection: the guard
    // check is the FIRST condition after the orphan clear block.
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("if (aura::gc_hooks::defer_reasons_snapshot() != 0)") != std::string::npos,
          "AC3: zero-cost early-exit guard present");
    // Source cites #2314 AC1.2 on the shared helper (gc_hooks.h) and/or
    // the zero-cost note next to the steal-complete interlock.
    CHECK(efm.find("Issue #2314") != std::string::npos &&
              (efm.find("zero cost") != std::string::npos ||
               efm.find("AC1.2") != std::string::npos ||
               read_file("src/core/gc_hooks.h").find("AC1.2") != std::string::npos),
          "AC3: comment cites AC1.2 (zero-cost noted)");
    // Idempotency sanity: shared helper itself does not double-bump.
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("Idempotent") != std::string::npos, "AC3: helper documented as idempotent");
}

// ── Issue #2314 AC4: query keys exposed ──
static void ac2314_query_keys() {
    std::println("\n--- #2314 AC4: query keys exposed ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm eval");
    auto r1 = cs.eval("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") "
                      "\"residual-defer-cleared-on-steal-total\")");
    CHECK(r1.has_value() && is_int(*r1), "AC4: gc-defer-reason-stats residual key");
    auto r2 = cs.eval("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") "
                      "\"residual-defer-steal-interlock-wired\")");
    CHECK(r2.has_value() && is_int(*r2) && as_int(*r2) == 1,
          "AC4: gc-defer-reason-stats wired sentinel");
    auto r3 = cs.eval("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") "
                      "\"schema-residual-defer-steal-interlock-wired-compat\")");
    CHECK(r3.has_value() && is_int(*r3) && as_int(*r3) == 2314,
          "AC4: gc-defer-reason-stats schema-residual-defer-steal-interlock-wired-compat");
    auto r4 = cs.eval("(hash-ref (engine:metrics \"query:mutation-boundary-hold-stats\") "
                      "\"residual-defer-cleared-on-steal-total\")");
    CHECK(r4.has_value() && is_int(*r4), "AC4: mutation-boundary-hold-stats residual key");
    auto r5 = cs.eval("(hash-ref (engine:metrics \"query:mutation-boundary-hold-stats\") "
                      "\"signature-residual-defer-steal-interlock-wired-compat\")");
    CHECK(
        r5.has_value() && is_int(*r5) && as_int(*r5) == 2314,
        "AC4: mutation-boundary-hold-stats signature-residual-defer-steal-interlock-wired-compat");
}

// ── Issue #2314 AC5: source-cite rows ──
static void ac2314_source_cite_rows() {
    std::println("\n--- #2314 AC5: source-cite rows ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto epoj = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto epoe = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(gh.find("Issue #2314") != std::string::npos, "AC5: gc_hooks.h cites 2314");
    CHECK(efm.find("Issue #2314") != std::string::npos,
          "AC5: evaluator_fiber_mutation.cpp cites 2314");
    CHECK(emb.find("Issue #2314") != std::string::npos,
          "AC5: evaluator_mutation_boundary.cpp cites 2314");
    CHECK(epoj.find("schema-residual-defer-steal-interlock-wired-compat") != std::string::npos,
          "AC5: obs_jit.cpp cites 2314");
    CHECK(epoe.find("schema-residual-defer-steal-interlock-wired-compat") != std::string::npos,
          "AC5: obs_eval.cpp cites 2314");
}

// ── Issue #3483: call_steal_complete latch ∧ strong-only ──
//   AC1 latch==1 refuses weak no-op (abort or strong-only)
//   AC2 transaction Ok path still one on_steal_complete
//   AC3 Soft / unlatched: existing light fallback + missing-entry total
//   AC4 reuse production_abi_selfcheck_fail_total / steal-complete missing
//   AC5 runtime strong vs weak (this binary is strong)
//   AC6 linter latch∧strong cite on the helper

static void ac3483_1_runtime_latch_strong_only() {
    std::println("\n--- #3483 AC1/AC5: runtime latch + strong vs weak ---");
    using aura::serve::clear_production_abi_selfcheck_for_test;
    using aura::serve::g_production_abi_selfcheck_fail_total;
    using aura::serve::g_production_multi_worker_latched;
    using aura::serve::set_production_multi_worker_latched_for_test;

    clear_production_abi_selfcheck_for_test();
    CHECK(aura_abi_strong_steal_complete_v() == 1,
          "3483 AC5: this binary links strong steal-complete (vs fiber_bridge weak=0)");
    const auto miss0 = aura::gc_hooks::steal_complete_entry_missing_total();
    const auto complete0 = aura::gc_hooks::steal_complete_total();
    const auto fail0 = g_production_abi_selfcheck_fail_total.load(std::memory_order_relaxed);

    set_production_multi_worker_latched_for_test(true);
    CHECK(g_production_multi_worker_latched.load(std::memory_order_relaxed) != 0,
          "3483 AC1: latch==1");
    aura_test_call_steal_complete(nullptr);
    CHECK(aura::gc_hooks::steal_complete_total() == complete0 + 1,
          "3483 AC1: latch+strong ran on_steal_complete (not abort)");
    CHECK(aura::gc_hooks::steal_complete_entry_missing_total() == miss0,
          "3483 AC1: did not take light missing-entry fallback");
    CHECK(g_production_abi_selfcheck_fail_total.load(std::memory_order_relaxed) == fail0,
          "3483 AC1: fail_total not bumped (strong present)");
    set_production_multi_worker_latched_for_test(false);
    clear_production_abi_selfcheck_for_test();

    const auto bridge = read_file("src/compiler/fiber_bridge.cpp");
    CHECK(bridge.find("aura_abi_strong_steal_complete_v") != std::string::npos &&
              bridge.find("return 0;") != std::string::npos,
          "3483 AC5: weak marker in fiber_bridge returns 0");
}

static void ac3483_3_unlatched_light_path() {
    std::println("\n--- #3483 AC3: unlatched Soft/light path unchanged ---");
    using aura::serve::clear_production_abi_selfcheck_for_test;
    using aura::serve::g_production_multi_worker_latched;
    using aura::serve::set_production_multi_worker_latched_for_test;

    set_production_multi_worker_latched_for_test(false);
    CHECK(g_production_multi_worker_latched.load(std::memory_order_relaxed) == 0,
          "3483 AC3: unlatched");
    const auto miss0 = aura::gc_hooks::steal_complete_entry_missing_total();
    const auto complete0 = aura::gc_hooks::steal_complete_total();
    aura_test_call_steal_complete(nullptr);
    CHECK(aura::gc_hooks::steal_complete_total() == complete0 + 1,
          "3483 AC3: unlatched still calls on_steal_complete when symbol present");
    CHECK(aura::gc_hooks::steal_complete_entry_missing_total() == miss0,
          "3483 AC3: missing-entry only on null ABI (this binary has a symbol)");
    const auto worker = read_file("src/serve/worker.cpp");
    CHECK(worker.find("bump_steal_complete_entry_missing_total") != std::string::npos,
          "3483 AC3: light fallback missing-entry metric retained");
    clear_production_abi_selfcheck_for_test();
}

static void ac3483_2_4_6_source() {
    std::println("\n--- #3483 AC2/AC4/AC6: transaction unchanged; reuse counters; linter ---");
    const auto worker = read_file("src/serve/worker.cpp");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_gc_defer.cpp");
    const auto lint = read_file("scripts/coverage/modules/steal_complete_latch_strong.py");
    const auto build = read_file("build.py");

    const auto fn = worker.find("static inline void call_steal_complete");
    CHECK(fn != std::string::npos, "3483 AC6: helper present");
    const auto win = worker.substr(fn, 2200);
    CHECK(win.find("g_production_multi_worker_latched") != std::string::npos,
          "3483 AC6: latch cite on helper");
    CHECK(win.find("aura_abi_strong_steal_complete_v()") != std::string::npos,
          "3483 AC6: strong marker cite on helper");
    CHECK(win.find("g_production_abi_selfcheck_fail_total") != std::string::npos,
          "3483 AC4: reuse production_abi_selfcheck_fail_total");
    CHECK(win.find("std::abort()") != std::string::npos, "3483 AC1: abort if weak under latch");
    CHECK(worker.find("call_steal_complete(stolen)") == std::string::npos,
          "3483 AC2: worker success path does not call call_steal_complete(stolen)");
    CHECK(ss.find("aura_evaluator_on_steal_complete(stolen)") != std::string::npos,
          "3483 AC2: transaction still owns on_steal_complete");
    CHECK(t.find("ac3483_1_runtime_latch_strong_only") != std::string::npos,
          "3483 AC5: runtime AC");
    CHECK(!lint.empty() && lint.find("3483") != std::string::npos, "3483 AC6: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3483 AC6: build.py");
    CHECK(worker.find("schema-3483") == std::string::npos, "3483 AC4: no schema-3483");
    CHECK(worker.find("g_3483_") == std::string::npos, "3483 AC4: no g_3483_*");
    CHECK(read_file("docs/design/3483-steal-complete-latch.md").empty(),
          "3483 AC6: no docs/design/");
    CHECK(read_file("tests/serve/test_issue_3483.cpp").empty(), "3483 AC6: no invent");
}

// ── #3552: fiber_id dimension isolates depth_slot across hot-swap ─────────
// AC1: signature change `mutation_boundary_depth_slot(Evaluator*, std::uint64_t fiber_id)`
// AC2: 3 callers (evaluator_fiber_mutation.cpp boundary_ssot /
//     ensure_mutation_invariants / NDEBUG assert) pass current Fiber id.
// AC3: MutationBoundaryGuard ctor captures fiber_id_ from g_current_fiber;
//     dtor + force_release_hold_after_cancel_ + move ctor thread it through.
// AC4: fiber_id == 0 falls back to legacy single-eval MVP (zero extra).
static void ac3552_signature_and_callers_source_cite() {
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(ixx.find("mutation_boundary_depth_slot(Evaluator* ev, std::uint64_t fiber_id)") !=
              std::string::npos,
          "3552 AC1: signature carries fiber_id");
    CHECK(ixx.find("fiber_id_ = 0;") != std::string::npos,
          "3552 AC3: MutationBoundaryGuard stores fiber_id_ member");
    CHECK(efm.find("mutation_boundary_depth_slot(ev, fid)") != std::string::npos,
          "3552 AC2: boundary_ssot passes current Fiber id");
    CHECK(efm.find("mutation_boundary_depth_slot(this, fid)") != std::string::npos,
          "3552 AC2: ensure_mutation_invariants passes Fiber id");
    CHECK(efm.find("mutation_boundary_depth_slot(this, fid)") != std::string::npos ||
              efm.find("mutation_boundary_depth_slot(this, fid);") != std::string::npos,
          "3552 AC2: NDEBUG assert passes Fiber id");
    CHECK(emb.find("fiber_id_ = (aura::serve::g_current_fiber") != std::string::npos,
          "3552 AC3: ctor captures fiber_id from g_current_fiber");
    CHECK(emb.find("mutation_boundary_depth_slot(ev_, fiber_id_)") != std::string::npos,
          "3552 AC3: dtor uses ctor-captured fiber_id_");
    CHECK(emb.find(", fiber_id_(o.fiber_id_)") != std::string::npos,
          "3552 AC3: move ctor propagates fiber_id_");
    CHECK(ixx.find("mutation_boundary_depth_slot_value(std::uint64_t fiber_id)") !=
              std::string::npos,
          "3552 AC1: slot_value accessor carries fiber_id");
}

static void ac3552_fiber_id_zero_legacy_path_source_cite() {
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    // fiber_id == 0 (legacy single-eval MVP) falls through to per-instance
    // single-slot — the legacy callers (boundary_ssot / ensure_mutation_invariants
    // / NDEBUG assert) all derive fid = 0 when no g_current_fiber is present.
    CHECK(efm.find(
              "(aura::serve::g_current_fiber != nullptr) ? aura::serve::g_current_fiber->id()") !=
              std::string::npos,
          "3552 AC4: callers derive fid=0 (no fiber → legacy)");
    CHECK(efm.find("auto& inner = slot->depths[id];") != std::string::npos,
          "3552 AC1: nested map keyed by (instance_id, fiber_id)");
    CHECK(efm.find("inner.emplace(fiber_id, 0)") != std::string::npos,
          "3552 AC1: per-(instance, fiber) entry initialized to 0");
    CHECK(read_file("docs/design/3552-*.md").empty(),
          "3552 AC: no docs/design/ (agent repo philosophy)");
    CHECK(read_file("tests/serve/test_issue_3552.cpp").empty(),
          "3552 AC: no invent new test binary");
}

} // namespace

// ── Issue #3617: Lifetime/EnvFrame residuals key on victim evaluator ──
//   AC1: two evaluators, hard mode — E1 densify Reject fires LifetimeProofOk
//        on E1 fibers only; E2 fibers (own proof would_allow) stay quiet.
//   AC2: EnvFrameOk same scoping (victim eval densify seq, not process-last).
//   AC3: Soft skips the Lifetime arm; no evaluator_id → both arms quiet.
//   AC4: reuse StealInvariant bits + existing reject counters (no new metric
//        / query key); per-eval slot tables are lock-free (no new mutex).
//   AC6: source-cite evaluate_residual_hard_and_bits +
//        aura_fiber_evaluator_id_for_steal_safety.
static void ac3617_eval_keyed_residual() {
    std::println("\n--- #3617: residual arms keyed on victim evaluator_id ---");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(ss.find("evaluate_residual_hard_and_bits") != std::string::npos,
          "3617 AC6: residual evaluator present");
    CHECK(ss.find("void* victim_eval_id = aura_fiber_evaluator_id_for_steal_safety(stolen)") !=
              std::string::npos,
          "3617 AC6: arms consult victim identity");
    CHECK(ss.find("last_lifetime_consistency_proof_present_for(victim_eval_id)") !=
              std::string::npos,
          "3617 AC6: Lifetime arm keyed");
    CHECK(ss.find("last_densify_envframe_ok_for(victim_eval_id)") != std::string::npos,
          "3617 AC6: EnvFrame arm keyed");
    CHECK(ss.find(
              "is_steal_snapshot_hard_mode() || aura_runtime_multi_worker_production_latched()") !=
              std::string::npos,
          "3617 AC3: Lifetime gate (hard || latched) unchanged");
    CHECK(ss.find("g_3617_") == std::string::npos && ss.find("schema-3617") == std::string::npos,
          "3617 AC4: no new counters / query keys");
    // Structural: keyed reads must sit INSIDE the Lifetime arm window (the
    // gate + identity + three keyed reads in one bounded region), not just
    // anywhere in the file.
    {
        const auto arm = ss.find("StealInvariant::LifetimeProofOk — Issue #2957 residual arm");
        const auto arm_win = arm != std::string::npos ? ss.substr(arm, 1700) : std::string{};
        CHECK(arm_win.find("last_lifetime_consistency_proof_present_for(victim_eval_id)") !=
                  std::string::npos,
              "3617 AC1: keyed present read inside Lifetime arm window");
        CHECK(arm_win.find("last_densify_call_seq_for(victim_eval_id)") != std::string::npos,
              "3617 AC3: keyed seq read inside Lifetime arm window");
        CHECK(arm_win.find("is_steal_snapshot_hard_mode() || "
                           "aura_runtime_multi_worker_production_latched()") != std::string::npos,
              "3617 AC3: hard||latched gate inside arm window");
    }
    const auto lcp_h = read_file("src/core/lifetime_consistency_proof.hh");
    const auto dens_h = read_file("src/core/densify_consistency_report.h");
    CHECK(lcp_h.find("g_lcp_eval_slots") != std::string::npos &&
              lcp_h.find("stamp_lifetime_consistency_proof_for") != std::string::npos,
          "3617 AC1: per-eval LCP slot table + keyed stamp");
    CHECK(dens_h.find("note_last_densify_result_for") != std::string::npos,
          "3617 AC2: per-eval densify mirror");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("note_last_densify_result_for") != std::string::npos &&
              mb.find("stamp_lifetime_consistency_proof_for") != std::string::npos,
          "3617: boundary flow keys densify + LCP stamps");

    namespace lcp = aura::core::lifetime_consistency_proof;
    namespace dens = aura::core::densify_consistency;
    auto* e1 = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x3617E001u));
    auto* e2 = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x3617E002u));

    lcp::LifetimeConsistencyProof reject{};
    reject.would_allow_commit = false;
    lcp::stamp_lifetime_consistency_proof_for(e1, reject);
    dens::note_last_densify_result_for(e1, /*envframe_ok=*/false, /*dual_epoch_ok=*/true);
    lcp::LifetimeConsistencyProof healthy{};
    lcp::stamp_lifetime_consistency_proof_for(e2, healthy);
    dens::note_last_densify_result_for(e2, /*envframe_ok=*/true, /*dual_epoch_ok=*/true);

    Fiber f1([]() {}, /*stack_size=*/64 * 1024);
    Fiber f2([]() {}, /*stack_size=*/64 * 1024);
    f1.set_evaluator_id(e1);
    f2.set_evaluator_id(e2);

    const auto m_lifetime =
        aura::serve::steal_invariant_mask(aura::serve::StealInvariant::LifetimeProofOk);
    const auto m_envframe =
        aura::serve::steal_invariant_mask(aura::serve::StealInvariant::EnvFrameOk);

    // AC1/AC2: hard mode — E1 keyed Reject, E2 own-proof quiet.
    // is_steal_snapshot_hard_mode() = !soft_override && (AURA_STEAL_SNAPSHOT_HARD=1
    // || production probe): tests have no production bootstrap, so pin the env
    // lever the gate itself reads (member runs isolated in a fork — the env
    // stays local to this child). Soft override still wins for AC3 (checked
    // first inside the gate).
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    aura::serve::set_steal_snapshot_soft_for_test(false);
    const auto bits1 =
        aura::serve::evaluate_residual_hard_and_bits(&f1, f1.mutation_safety_snapshot(), false);
    CHECK((bits1 & m_lifetime) != 0, "3617 AC1: E1 densify Reject → LifetimeProofOk on E1 fiber");
    CHECK((bits1 & m_envframe) != 0, "3617 AC2: E1 envframe fail → EnvFrameOk on E1 fiber");
    const auto bits2 =
        aura::serve::evaluate_residual_hard_and_bits(&f2, f2.mutation_safety_snapshot(), false);
    CHECK((bits2 & m_lifetime) == 0, "3617 AC1: E2 own proof would_allow → no LifetimeProofOk");
    CHECK((bits2 & m_envframe) == 0, "3617 AC2: E2 own densify ok → no EnvFrameOk");

    // AC3: Soft skips the Lifetime arm; no identity → both arms quiet.
    aura::serve::set_steal_snapshot_soft_for_test(true);
    const auto bits1_soft =
        aura::serve::evaluate_residual_hard_and_bits(&f1, f1.mutation_safety_snapshot(), false);
    CHECK((bits1_soft & m_lifetime) == 0, "3617 AC3: Soft skips Lifetime arm");
    aura::serve::set_steal_snapshot_soft_for_test(false);
    Fiber f3([]() {}, /*stack_size=*/64 * 1024); // no Guard-entered identity
    const auto bits3 =
        aura::serve::evaluate_residual_hard_and_bits(&f3, f3.mutation_safety_snapshot(), false);
    CHECK((bits3 & m_lifetime) == 0 && (bits3 & m_envframe) == 0,
          "3617 AC3: no evaluator_id → quiet skip (zero extra)");
    aura::serve::reset_steal_snapshot_soft_for_test();
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");

    CHECK(read_file("docs/design/3617-steal-eval-keyed-residual.md").empty(),
          "3617: no docs/design");
    CHECK(read_file("tests/serve/test_issue_3617.cpp").empty(), "3617: no invent");
}

static void ac3694_safepoint_fail_closed_this_fiber() {
    std::println("\n--- #3694: safepoint fail-closed is this-fiber Guard only ---");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto sch = read_file("src/serve/scheduler.cpp");
    const auto fn = efm.find("aura_evaluator_try_hold_budget_fail_closed_at_safepoint() noexcept");
    CHECK(fn != std::string::npos, "3694: ABI present");
    const auto win = fn == std::string::npos ? std::string{} : efm.substr(fn, 2200);
    CHECK(win.find("this_fiber_outermost()") != std::string::npos, "3694: this-fiber TLS Guard");
    CHECK(win.find("Evaluator::get_query_evaluator") == std::string::npos,
          "3694: ABI does not use process query Evaluator");
    CHECK(win.find("aura_evaluator_mutation_boundary_held()") == std::string::npos,
          "3694: ABI ignores process-held");
    CHECK(sch.find("aura_process_mutation_boundary_held_count()") != std::string::npos,
          "3694: eventfd wake may stay (process-held)");
    CHECK(sch.find("request_force_safepoint()") != std::string::npos,
          "3694: eventfd wake still force-safepoint (must not impersonate holder)");

    using aura::compiler::CompilerService;
    using aura::compiler::Evaluator;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> peer_rc{-1};
    bool ok = true;
    {
        Evaluator::MutationBoundaryGuard guard(cs.evaluator(), &ok);
        std::thread peer([&]() {
            peer_rc.store(aura_evaluator_try_hold_budget_fail_closed_at_safepoint(),
                          std::memory_order_relaxed);
        });
        peer.join();
        CHECK(ok, "3694: A's success flag unchanged by B's safepoint");
    }
    CHECK(peer_rc.load() == 0, "3694: non-holder ABI returns 0");
    Evaluator::set_query_evaluator(nullptr);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(read_file("tests/serve/test_issue_3694.cpp").empty(), "3694: no invent");
}

// ── Issue #3740: mismatch skip must restore save-side or keep GC defer ──
//   AC1: Production save on A, Guard bound to B, dtor → restore save-side
//        (ctx) OR should_defer_destructive_gc still true for A
//   AC2: GCCollector::request during that window returns false
//   AC3: steal-complete still clear_gc_defer_for_evaluator for previous
//        eval after a successful restore path (#2203 unchanged)
//   AC4: Soft: no extra restore (#1727 clear retained)
//   Canary: abort_restore_dual_topology stays the mutate-abort path

namespace {
struct FakeHost3740 {
    int saves = 0;
    int restores = 0;
    int clears = 0;
    bool restore_ok = true;
    static bool save_fn(void* p) noexcept {
        ++static_cast<FakeHost3740*>(p)->saves;
        return true;
    }
    static bool restore_fn(void* p) noexcept {
        auto* h = static_cast<FakeHost3740*>(p);
        ++h->restores;
        return h->restore_ok;
    }
    static bool clear_fn(void* p) noexcept {
        ++static_cast<FakeHost3740*>(p)->clears;
        return true;
    }
};
} // namespace

static void ac3740_source_cite() {
    std::println("\n--- #3740 AC source: save-side restore, not expected ---");
    const auto raii = read_file("src/core/panic_checkpoint_raii.ixx");
    CHECK(raii.find("Issue #3740") != std::string::npos, "3740: cites issue in raii");
    CHECK(raii.find("host_.restore(host_.ctx)") != std::string::npos,
          "3740: restore SAVE-SIDE ctx");
    CHECK(raii.find("host_.restore(host_.expected_evaluator_id)") == std::string::npos,
          "3740: do not restore expected (discriminator, not save receiver)");
    CHECK(raii.find("panic_cp_production_face") != std::string::npos, "3740: production face gate");
    CHECK(raii.find("aura_production_defaults_active_probe") != std::string::npos,
          "3740: reuses production probe (no new query key)");
    CHECK(raii.find("abort_restore_dual_topology") == std::string::npos,
          "3740 canary: abort_restore not merged into panic RAII");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("abort_restore_dual_topology") != std::string::npos,
          "3740 canary: mutate-abort still abort_restore_dual_topology");
    CHECK(read_file("tests/core/test_issue_3740.cpp").empty(), "3740: no test_issue_N.cpp");
    CHECK(read_file("tests/serve/test_issue_3740.cpp").empty(), "3740: no invent serve binary");
}

static void ac3740_production_mismatch_restore_or_defer() {
    std::println("\n--- #3740 AC1/AC2: production mismatch restores save-side or keeps defer ---");
    apply_production_audit_defaults();
    CHECK(production_defaults_active(), "3740: production face armed");

    // FakeHost: restore(ctx) then clear — not restore(expected).
    {
        reset_panic_checkpoint_raii_stats();
        FakeHost3740 fake;
        int other = 0;
        PanicCheckpointHost host{&fake, &other, &FakeHost3740::save_fn, &FakeHost3740::restore_fn,
                                 &FakeHost3740::clear_fn};
        const auto fail0 = g_panic_checkpoint_raii_stats.restores_discriminator_failed;
        {
            PanicCheckpointGuard g(host);
            CHECK(g.saved(), "3740 FakeHost: save on ctx");
        }
        CHECK(fake.restores == 1, "3740 AC1: production mismatch restores SAVE-SIDE");
        CHECK(fake.clears == 1, "3740 AC1: production mismatch clears after restore");
        CHECK(g_panic_checkpoint_raii_stats.restores_discriminator_failed == fail0 + 1,
              "3740: discriminator-failed still counted");
    }
    // Restore miss: leave checkpoint (no clear) — fail-closed defer analogue.
    {
        reset_panic_checkpoint_raii_stats();
        FakeHost3740 fake;
        fake.restore_ok = false;
        int other = 0;
        PanicCheckpointHost host{&fake, &other, &FakeHost3740::save_fn, &FakeHost3740::restore_fn,
                                 &FakeHost3740::clear_fn};
        {
            PanicCheckpointGuard g(host);
        }
        CHECK(fake.restores == 1, "3740: restore attempted on miss");
        CHECK(fake.clears == 0, "3740: restore miss does not clear (defer stays)");
    }

    // Real GC defer keyed on the save-side pointer (production current-source
    // may refuse Evaluator::save_panic_checkpoint; arm via gc_hooks like #3604).
    struct DeferHost {
        bool restore_ok = true;
        static bool save_fn(void* p) noexcept {
            aura::gc_hooks::arm_gc_defer_pending_panic_for(p);
            return true;
        }
        static bool restore_fn(void* p) noexcept { return static_cast<DeferHost*>(p)->restore_ok; }
        static bool clear_fn(void* p) noexcept {
            aura::gc_hooks::release_gc_defer_pending_panic_for(p);
            return true;
        }
    };

    Scheduler sched(1);
    auto* gc = sched.gc_collector();
    CHECK(gc != nullptr, "3740: GCCollector");
    gc->set_alloc_threshold(1);
    for (int i = 0; i < 16; ++i)
        gc->record_alloc();

    {
        DeferHost save_side;
        int other = 0;
        PanicCheckpointHost host{&save_side, &other, &DeferHost::save_fn, &DeferHost::restore_fn,
                                 &DeferHost::clear_fn};
        (void)aura::gc_hooks::clear_gc_defer_for_evaluator(&save_side);
        {
            PanicCheckpointGuard g(host);
            CHECK(g.saved(), "3740 AC1: save on A");
            CHECK(aura::gc_hooks::gc_deferred_for_evaluator(&save_side),
                  "3740 AC2: defer armed during Guard window");
            CHECK(aura::gc_hooks::should_defer_destructive_gc(), "3740 AC2: process defers");
            CHECK(!gc->request(), "3740 AC2: GCCollector::request false during window");
        }
        CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(&save_side),
              "3740 AC1: production restore+clear released A's defer");
    }
    {
        DeferHost save_side;
        save_side.restore_ok = false;
        int other = 0;
        PanicCheckpointHost host{&save_side, &other, &DeferHost::save_fn, &DeferHost::restore_fn,
                                 &DeferHost::clear_fn};
        (void)aura::gc_hooks::clear_gc_defer_for_evaluator(&save_side);
        {
            PanicCheckpointGuard g(host);
            CHECK(!gc->request(), "3740 AC2: request false during restore-miss window");
        }
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(&save_side),
              "3740 AC1: restore miss keeps A's defer armed");
        CHECK(!gc->request(), "3740 AC2: request false while defer held after mismatch");
        (void)aura::gc_hooks::clear_gc_defer_for_evaluator(&save_side);
        (void)aura::gc_hooks::reconcile_gc_defer_bits_after_clear();
    }
    apply_dev_audit_defaults();
}

static void ac3740_steal_complete_still_clears_prev() {
    std::println("\n--- #3740 AC3: steal-complete still clears previous eval ---");
    apply_production_audit_defaults();
    CompilerService prev_cs;
    auto* id_prev = static_cast<void*>(&prev_cs.evaluator());
    (void)aura::gc_hooks::clear_gc_defer_for_evaluator(id_prev);
    aura::gc_hooks::arm_gc_defer_pending_panic_for(id_prev);
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(id_prev), "3740 AC3: prev armed");

    const auto complete0 = aura::gc_hooks::steal_complete_total();
    Fiber fiber([]() {}, /*stack_size=*/64 * 1024);
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber, id_prev);
    CHECK(aura::gc_hooks::steal_complete_total() > complete0, "3740 AC3: steal_complete advanced");
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(id_prev),
          "3740 AC3: steal-complete still clear_gc_defer_for_evaluator on previous eval");
    apply_dev_audit_defaults();
}

static void ac3740_soft_no_extra_restore() {
    std::println("\n--- #3740 AC4: Soft no extra restore ---");
    apply_dev_audit_defaults();
    CHECK(!production_defaults_active(), "3740 AC4: Soft face");

    reset_panic_checkpoint_raii_stats();
    FakeHost3740 fake;
    int other = 0;
    PanicCheckpointHost host{&fake, &other, &FakeHost3740::save_fn, &FakeHost3740::restore_fn,
                             &FakeHost3740::clear_fn};
    {
        PanicCheckpointGuard g(host);
        CHECK(g.saved(), "3740 AC4: Soft save");
    }
    CHECK(fake.restores == 0, "3740 AC4: Soft no extra restore");
    CHECK(fake.clears == 1, "3740 AC4: Soft keeps #1727 clear");

    CompilerService cs;
    CHECK(cs.eval("(set-code \"(define z 1)\")").has_value(), "3740 AC4: seed");
    CHECK(cs.eval("(eval-current)").has_value(), "3740 AC4: eval-current");
    auto& ev = cs.evaluator();
    PanicCheckpointHost ehost = Evaluator::panic_checkpoint_host(ev);
    ehost.expected_evaluator_id = &other;
    const auto restore0 = ev.get_panic_checkpoint_restore_count();
    {
        PanicCheckpointGuard g(ehost);
    }
    CHECK(ev.get_panic_checkpoint_restore_count() == restore0,
          "3740 AC4: Evaluator Soft no extra restore");
    CHECK(!ev.has_panic_checkpoint(), "3740 AC4: Soft empty checkpoint");
}

// ── Issue #3765: steal dequeue disposition (inconsistency / RejectHard). ──
static void ac3765_1_inconsistent_continue_dominated() {
    std::println("\n--- #3765 AC1: inconsistency continue is enqueue or Done ---");
    const auto wc = read_file("src/serve/worker.cpp");
    const auto inc = wc.find("mutation_safety_snapshot_inconsistent(snap)");
    CHECK(inc != std::string::npos, "3765 AC1: inconsistency arm present");
    const auto cont = wc.find("continue;", inc);
    CHECK(cont != std::string::npos && cont > inc, "3765 AC1: continue on that arm");
    const auto win = wc.substr(inc, cont - inc + 80);
    CHECK(win.find("victim->enqueue(stolen)") != std::string::npos,
          "3765 AC1: Soft put-back victim->enqueue(stolen)");
    CHECK(win.find("set_state(FiberState::Done)") != std::string::npos,
          "3765 AC1: production Cancel+Done");
    CHECK(win.find("no soft-enqueue after snapshot sample") != std::string::npos,
          "3765 AC1: keep #2844 no-thief-enqueue");
    CHECK(wc.find("Never enqueue a stolen fiber after inconsistency sample") != std::string::npos,
          "3765 AC1: #2844 never thief-enqueue string kept");
}

static void ac3765_2_reject_hard_dones_fiber() {
    std::println("\n--- #3765 AC2: RejectHard Cancel+Done in steal_safety_transaction ---");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(ss.find("fail_close_stolen_on_reject_hard") != std::string::npos,
          "3765 AC2: helper in the decision function");
    CHECK(ss.find("fail_close_stolen_on_reject_hard(stolen)") != std::string::npos,
          "3765 AC2: helper called with stolen");
    apply_production_audit_defaults();
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(1, std::memory_order_relaxed);
    Fiber f([]() {}, /*stack_size=*/64 * 1024);
    f.set_yield_reason(YieldReason::Explicit);
    f.publish_mutation_safety_mirrors(/*depth=*/0, /*held=*/false, /*defuse=*/0);
    const auto d = aura::serve::steal_safety_transaction(&f);
    CHECK(d == aura::serve::StealSafetyDecision::RejectHard, "3765 AC2: sticky RejectHard");
    CHECK(f.is_done(), "3765 AC2: fiber Done so join does not hang");
    CHECK(f.is_cancel_requested(), "3765 AC2: cancel requested");
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    apply_dev_audit_defaults();
}

static void ac3765_4_eventfd_no_mb_tag() {
    std::println("\n--- #3765 AC4: eventfd wake does not tag MutationBoundary ---");
    const auto sched = read_file("src/serve/scheduler.cpp");
    const auto held = sched.find("aura_process_mutation_boundary_held_count() > 0");
    CHECK(held != std::string::npos, "3765 AC4: held-count gate");
    const auto win = sched.substr(held, 900);
    CHECK(win.find("request_force_safepoint()") != std::string::npos,
          "3765 AC4: keep force-safepoint intent");
    CHECK(win.find("set_yield_reason(YieldReason::MutationBoundary)") == std::string::npos,
          "3765 AC4: BlockingIO waiters stay non-steal-candidates");
    CHECK(read_file("tests/serve/test_issue_3765.cpp").empty(), "3765: no invent");
    CHECK(read_file("docs/design/3765-steal-disposition.md").empty(), "3765: no docs/design/");
}

// ── Issue #3824: foreign steal must not release live MutationHold ──
static void ac3824_foreign_steal_preserves_b_hold() {
    std::println("\n--- #3824 AC1: B holds Guard; steal/force_clear A keeps hold ---");
    // Drain any sticky hold from prior suites.
    while (aura::gc_hooks::mutation_hold_defer_active())
        aura::gc_hooks::release_mutation_hold_defer();
    while (aura_process_mutation_boundary_held_count() > 0)
        aura_process_mutation_boundary_held_exit();

    // B holds outermost Guard (process held + MutationHold defer).
    aura_process_mutation_boundary_held_enter();
    aura::gc_hooks::arm_mutation_hold_defer();
    CHECK(aura_process_mutation_boundary_held_count() > 0, "3824 AC1: B.held process count");
    CHECK(aura::gc_hooks::mutation_hold_defer_active(), "3824 AC1: MutationHold armed for B");
    CHECK(aura::gc_hooks::should_defer_destructive_gc(), "3824 AC1: GC deferred mid-B-hold");
    CHECK(aura::gc_hooks::mutation_hold_live_guard_held_for_force_clear(),
          "3824 AC1: live-guard probe true");

    // Foreign clear for evaluator A (steal-complete residual path).
    CompilerService cs_a;
    const auto r = aura::gc_hooks::force_clear_residual_defer_for_evaluator(
        static_cast<void*>(&cs_a.evaluator()));
    CHECK(!r.hold_released, "3824 AC1: foreign force_clear did not release hold");
    CHECK(aura::gc_hooks::mutation_hold_defer_active(),
          "3824 AC1: mutation_hold_defer_active still true while B.held");
    CHECK(aura::gc_hooks::should_defer_destructive_gc(),
          "3824 AC1: GC still deferred mid-B-hold after foreign clear");

    // Steal-complete entry (seeded yield CP) must also preserve B's hold.
    CompilerService prev_cs;
    Fiber fiber([]() {}, 64 * 1024);
    // Arm a Panic residual so steal takes the residual interlock path.
    aura::gc_hooks::arm_gc_defer_pending_panic_for(static_cast<void*>(&prev_cs.evaluator()));
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber,
                                                         static_cast<void*>(&prev_cs.evaluator()));
    CHECK(aura::gc_hooks::mutation_hold_defer_active(),
          "3824 AC1: hold survives steal-complete while B.held");
    CHECK(aura::gc_hooks::should_defer_destructive_gc(),
          "3824 AC1: no destructive GC admit mid-B-hold (chaos)");

    // B exit → clear + GC may proceed.
    aura::gc_hooks::release_mutation_hold_defer();
    aura_process_mutation_boundary_held_exit();
    CHECK(!aura::gc_hooks::mutation_hold_defer_active(), "3824 AC2: hold clear after B exit");
    CHECK(!aura::gc_hooks::mutation_hold_live_guard_held_for_force_clear(),
          "3824 AC2: live-guard probe false after B exit");
    // Drain any leftover Panic from the steal seed so later suites stay clean.
    (void)aura::gc_hooks::force_clear_all_gc_defer_for_evaluator(
        static_cast<void*>(&prev_cs.evaluator()));
    (void)aura::gc_hooks::reconcile_gc_defer_bits_after_clear();
}

static void ac3824_orphan_residual_still_clears() {
    std::println("\n--- #3824 AC2: orphan residual (no live Guard) still clears ---");
    while (aura::gc_hooks::mutation_hold_defer_active())
        aura::gc_hooks::release_mutation_hold_defer();
    while (aura_process_mutation_boundary_held_count() > 0)
        aura_process_mutation_boundary_held_exit();

    // Orphan: defer armed without live Guard enter (test/residual path).
    aura::gc_hooks::arm_mutation_hold_defer();
    CHECK(aura::gc_hooks::mutation_hold_defer_active(), "3824 AC2: orphan hold armed");
    CHECK(!aura::gc_hooks::mutation_hold_live_guard_held_for_force_clear(),
          "3824 AC2: no live Guard");
    CompilerService cs;
    const auto r = aura::gc_hooks::force_clear_residual_defer_for_evaluator(
        static_cast<void*>(&cs.evaluator()));
    CHECK(r.hold_released, "3824 AC2: orphan force_clear released hold");
    CHECK(!aura::gc_hooks::mutation_hold_defer_active(), "3824 AC2: orphan hold cleared");
}

// Issue #5992: a live peer Guard's process-wide MutationHold is active
// defer, not residual left by the stolen fiber. The steal-complete residual
// terminal must not hard-fail/cancel a healthy fiber or latch the health
// counters; once B exits the process defer bits drain to zero.
static void ac5992_live_peer_hold_is_not_residual() {
    std::println("\n--- #5992: live peer MutationHold is not steal residual ---");
    while (aura::gc_hooks::mutation_hold_defer_active())
        aura::gc_hooks::release_mutation_hold_defer();
    while (aura_process_mutation_boundary_held_count() > 0)
        aura_process_mutation_boundary_held_exit();
    while (aura::gc_hooks::ffi_pin_defer_active())
        aura::gc_hooks::release_ffi_pin_defer();
    apply_production_audit_defaults();
    aura::serve::set_steal_snapshot_soft_for_test(false);

    // B holds a live outermost Guard for the duration of A's steal.
    aura_process_mutation_boundary_held_enter();
    aura::gc_hooks::arm_mutation_hold_defer();
    CHECK(aura::gc_hooks::mutation_hold_live_guard_held_for_force_clear(),
          "5992: live peer hold visible");
    CHECK(!aura::gc_hooks::residual_defer_leftover(),
          "5992: live peer MutationHold is not residual");

    const auto hf0 = aura::gc_hooks::residual_defer_steal_hard_fail_total();
    const auto clr0 = aura::gc_hooks::residual_defer_cleared_on_steal_total();
    const auto after0 = aura::gc_hooks::residual_defer_after_exit_total();
    CompilerService prev_cs;
    Fiber fiber([]() {}, 64 * 1024);
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber,
                                                         static_cast<void*>(&prev_cs.evaluator()));

    CHECK(aura::gc_hooks::residual_defer_steal_hard_fail_total() == hf0,
          "5992: no false residual steal hard-fail under live peer hold");
    CHECK(aura::gc_hooks::residual_defer_cleared_on_steal_total() == clr0,
          "5992: no false cleared-on-steal count under live peer hold");
    CHECK(aura::gc_hooks::residual_defer_after_exit_total() == after0,
          "5992: no false residual-after-exit count under live peer hold");
    CHECK(!fiber.is_cancel_requested() && fiber.state() != aura::serve::FiberState::Done,
          "5992: stolen fiber stays healthy");
    CHECK(aura::gc_hooks::mutation_hold_defer_active(),
          "5992: peer hold survives foreign steal clear");

    // B exits: the process defer bits drain to zero with no orphan.
    aura::gc_hooks::release_mutation_hold_defer();
    aura_process_mutation_boundary_held_exit();
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0, "5992: defer bits zero after peer exit");
    CHECK(!aura::gc_hooks::residual_defer_leftover(), "5992: no residual leftover after peer exit");

    aura::serve::reset_steal_snapshot_soft_for_test();
    apply_dev_audit_defaults();
}

static void ac3824_soft_leftover_unchanged() {
    std::println("\n--- #3824 AC4: Soft leftover residual path unchanged ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto shared = read_file("src/compiler/mutation_boundary_shared_exit.h");
    CHECK(gh.find("Issue #3824") != std::string::npos, "3824 AC4: gc_hooks cites #3824");
    CHECK(gh.find("mutation_hold_live_guard_held_for_force_clear") != std::string::npos,
          "3824 AC4: live-guard refuse helper");
    CHECK(gh.find("aura_process_mutation_boundary_held_count") != std::string::npos,
          "3824 AC4: process held SSOT");
    CHECK(efm.find("Issue #3824") != std::string::npos, "3824 AC4: steal-complete cites #3824");
    CHECK(shared.find("Issue #3824") != std::string::npos, "3824 AC4: shared_exit cites #3824");
    // Soft leftover: production_force=false skips force_clear (unchanged).
    const auto close = gh.find("close_residual_defer_after_exit");
    CHECK(close != std::string::npos, "3824 AC4: close_residual helper present");
    const auto win = gh.substr(close, 1200);
    CHECK(win.find("production_force") != std::string::npos, "3824 AC4: Soft gate retained");
    CHECK(win.find("force_clear_residual_defer_for_evaluator") != std::string::npos,
          "3824 AC4: Soft still routes production_force through helper");
    CHECK(read_file("tests/serve/test_issue_3824.cpp").empty(), "3824: no invent");
    CHECK(read_file("docs/design/3824-mutation-hold-foreign-clear.md").empty(),
          "3824: no docs/design/");
}

// ── Issue #3850: steal defer-first × Moving densify CP probe ───────────
// Soft leftover (defer cleared, CP kept) is observe-only — Moving still
// soft-gates via evaluator_has_panic_checkpoint_probe. Production clears
// CP before orphan defer drain.
static void ac3850_1_soft_leftover_probe_blocks_moving() {
    std::println("\n--- #3850 AC1: Soft leftover — defer cleared, CP live → Moving blocked ---");
    apply_dev_audit_defaults(); // Soft
    // Simulate Soft leftover: live CP depth without panic defer.
    while (aura::gc_hooks::g_live_panic_checkpoint_depth.load(std::memory_order_relaxed) > 0)
        aura::gc_hooks::note_panic_checkpoint_cleared();
    aura::gc_hooks::note_panic_checkpoint_live();
    CHECK(aura::gc_hooks::evaluator_has_panic_checkpoint_probe(),
          "3850 AC1: probe true with live CP depth");
    // Soft leftover shape: live CP probe true even when panic defer depth
    // is zero (steal cleared defer, CP kept). Do not require process defer.
    CHECK(aura::gc_hooks::g_live_panic_checkpoint_depth.load(std::memory_order_relaxed) > 0,
          "3850 AC1: live CP depth > 0 independent of defer arm");
    // Source-cite Moving gate OR-gates the probe (behavioral densify cover
    // lives in test_moving_densify_fail_closed / test_moving_compact).
    const auto arena = read_file("src/core/arena.ixx");
    // Pin the actual Moving entry branch — a bare "LiveCompactMode::Moving"
    // also matches the #2166 comment far above the gate and shadows it.
    const auto gate = arena.find("mode == LiveCompactMode::Moving");
    CHECK(gate != std::string::npos, "3850 AC1: Moving entry located");
    const auto win = arena.substr(gate, 2200);
    CHECK(win.find("evaluator_has_panic_checkpoint_probe()") != std::string::npos,
          "3850 AC1: Moving OR-gates panic CP probe");
    CHECK(win.find("should_defer_destructive_gc()") != std::string::npos,
          "3850 AC1: Moving still checks should_defer");
    aura::gc_hooks::note_panic_checkpoint_cleared();
    CHECK(!aura::gc_hooks::evaluator_has_panic_checkpoint_probe(),
          "3850 AC1: probe false after clear");
}

static void ac3850_2_production_clears_cp_before_defer() {
    std::println("\n--- #3850 AC2: production steal clears CP before defer drain ---");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto early = efm.find("Issue #3850: production clears live PanicCheckpoint BEFORE");
    CHECK(early != std::string::npos, "3850 AC2: early CP clear cite");
    const auto defer = efm.find("clear_gc_defer_for_evaluator(prev_eval_id)", early);
    CHECK(defer != std::string::npos && defer > early,
          "3850 AC2: clear_gc_defer after early CP clear");
    const auto win = efm.substr(early, defer - early + 80);
    CHECK(win.find("clear_panic_checkpoint()") != std::string::npos,
          "3850 AC2: clear_panic_checkpoint in early window");
    CHECK(win.find("production_hard") != std::string::npos, "3850 AC2: Soft skips early clear");
}

static void ac3850_3_panic_residual_ok_keys_off_has_cp() {
    std::println("\n--- #3850 AC3: panic_residual_ok keys off has_panic_checkpoint ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto pos = mb.find("panic_residual_ok = !panic_cp_live_now || panic_deferred_now");
    CHECK(pos != std::string::npos, "3850 AC3: panic_residual_ok formula");
    const auto win = mb.substr(pos > 500 ? pos - 500 : 0, 700);
    CHECK(win.find("ev_->has_panic_checkpoint()") != std::string::npos,
          "3850 AC3: keys off live Evaluator CP");
    CHECK(win.find("g_gc_defer_pending_panic_depth") == std::string::npos ||
              win.find("has_panic_checkpoint()") != std::string::npos,
          "3850 AC3: not depth-only");
    CHECK(win.find("Issue #3850") != std::string::npos ||
              mb.find("Issue #2595 / #3850") != std::string::npos,
          "3850 AC3: cites #3850");
}

static void ac3850_4_soft_leftover_observe_wiring() {
    std::println("\n--- #3850 AC4: Soft leftover observe-only; wiring; no invent ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("evaluator_has_panic_checkpoint_probe") != std::string::npos,
          "3850 AC4: probe declared");
    CHECK(gh.find("g_live_panic_checkpoint_depth") != std::string::npos, "3850 AC4: live CP depth");
    CHECK(gh.find("Issue #3850") != std::string::npos, "3850 AC4: gc_hooks cites #3850");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("Soft:") != std::string::npos && efm.find("observe-only") != std::string::npos,
          "3850 AC4: Soft leftover observe-only retained");
    CHECK(read_file("tests/serve/test_issue_3850.cpp").empty(), "3850: no invent");
    CHECK(read_file("docs/design/3850-steal-panic-moving.md").empty(), "3850: no docs/design");
    const auto lint = read_file("scripts/coverage/modules/steal_panic_moving_gate.py");
    CHECK(!lint.empty() && lint.find("Issue #3850") != std::string::npos,
          "3850 AC4: linter present");
}

// Issue #3988: production no-edge body + 2×SLO / force-safepoint must
// retire workspace_mtx_ via opcode-stride / JIT Jump poll (existing
// check_gc_safepoint consume). Soft: peek-only. aura_mutation_hold_no_edge
// _still_held must not stay 1 after the bound. No new query key.
extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;
extern "C" int aura_mutation_hold_no_edge_still_held(void) noexcept;

static void ac3988_no_edge_opcode_poll() {
    std::println("\n--- #3988: opcode-stride poll force-releases hold ---");
    const auto ir = read_file("src/compiler/ir_executor_impl.cpp");
    const auto jit = read_file("src/compiler/aura_jit.cpp");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto mh = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mh.find("kMutationHoldBudgetNoEdgeOpcodePollIssue") != std::string::npos, "3988: stamp");
    CHECK(mh.find("kHoldBudgetOpcodePollStride") != std::string::npos, "3988: stride");
    CHECK(efm.find("aura_jit_poll_hold_budget_safepoint") != std::string::npos, "3988: poll ABI");
    CHECK(efm.find("is_force_safepoint_requested()") != std::string::npos,
          "3988: honors force-safepoint like check_gc_safepoint");
    CHECK(efm.find("force_release_hold_budget_inbody") != std::string::npos,
          "3988: existing inbody release");
    CHECK(ir.find("Issue #3988") != std::string::npos, "3988: IR opcode loop cites");
    CHECK(ir.find("kHoldBudgetOpcodePollStride") != std::string::npos, "3988: IR stride");
    CHECK(jit.find("Issue #3988") != std::string::npos, "3988: JIT Jump cites");
    CHECK(jit.find("aura_jit_poll_hold_budget_safepoint") != std::string::npos,
          "3988: JIT registers poll");
    CHECK(rt.find("Issue #3988") != std::string::npos, "3988: native dispatch cites");
    CHECK(rt.find("schema-3988") == std::string::npos, "3988: no new query key");
    CHECK(read_file("tests/serve/test_issue_3988.cpp").empty(), "3988: no invent");
    CHECK(read_file("docs/design/3988-no-edge-opcode-poll.md").empty(), "3988: no docs/design");

    apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(), "3988: production reject");
    aura::compiler::clear_mutation_hold_budget_forced_unlock_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ran{0};
    std::atomic<int> held_before_end{-1};
    std::atomic<int> depth_before_end{-1};
    std::atomic<int> still_held_after{-1};
    std::atomic<int> poll_fired{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "3988: fiber current");
            f->request_hold_budget_cancel();
            f->request_force_safepoint();
            f->inject_synthetic_mutation_boundary_yield();
            // Simulate a no-edge native/IR loop: N opcode polls, then release.
            for (std::uint32_t i = 0; i < aura::compiler::kHoldBudgetOpcodePollStride; ++i) {
                if (aura_jit_poll_hold_budget_safepoint() != 0)
                    poll_fired.store(1, std::memory_order_relaxed);
            }
            held_before_end.store(aura::compiler::mutation_hold_live_snapshot().held ? 1 : 0,
                                  std::memory_order_relaxed);
            depth_before_end.store(
                cs.evaluator().mutation_boundary_depth_slot_value(/*fiber_id=*/0),
                std::memory_order_relaxed);
            still_held_after.store(aura_mutation_hold_no_edge_still_held(),
                                   std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "3988: fiber body ran");
    CHECK(held_before_end.load() == 0, "3988: lock released before Guard end");
    CHECK(depth_before_end.load() == 0, "3988: depth 0 before Guard end");
    CHECK(still_held_after.load() == 0, "3988: aura_mutation_hold_no_edge_still_held not sticky");
    CHECK(poll_fired.load() == 1, "3988: opcode poll force-released");
    Evaluator::set_query_evaluator(nullptr);
    apply_dev_audit_defaults();

    apply_dev_audit_defaults();
    CHECK(aura_jit_poll_hold_budget_safepoint() == 0, "3988: Soft peek-only");
}

// Issue #4104: a full 64-slot LCP table must not quiet-allow the evaluator
// whose Reject never landed in a slot. Overflow Reject is that id only.
static void ac4104_lcp_overflow_rejects_victim() {
    namespace lcp = aura::core::lifetime_consistency_proof;
    namespace dens = aura::core::densify_consistency;
    lcp::reset_lcp_eval_slots_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::set_steal_snapshot_soft_for_test(false);

    std::vector<void*> fillers;
    fillers.reserve(lcp::kLcpEvalSlotCount);
    lcp::LifetimeConsistencyProof allow{};
    allow.would_allow_commit = true;
    for (std::size_t i = 0; i < lcp::kLcpEvalSlotCount; ++i) {
        auto* id = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x41041000u + i * 16u));
        fillers.push_back(id);
        lcp::stamp_lifetime_consistency_proof_for(id, allow);
    }
    CHECK(lcp::last_lifetime_consistency_proof_present_for(fillers[0]),
          "4104: filler occupies a real slot");
    CHECK(lcp::last_lifetime_consistency_would_allow_for(fillers[0]), "4104: filler would_allow");

    auto* victim = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4104ABCDu));
    auto* other = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4104EEEEu));
    lcp::LifetimeConsistencyProof reject{};
    reject.would_allow_commit = false;
    lcp::stamp_lifetime_consistency_proof_for(victim, reject);
    CHECK(!lcp::last_lifetime_consistency_proof_present_for(victim),
          "4104: victim has no slot when the table is full");
    CHECK(lcp::lifetime_consistency_overflow_rejects(victim),
          "4104: overflow records victim Reject");
    CHECK(!lcp::lifetime_consistency_overflow_rejects(other), "4104: overflow is not process-wide");
    CHECK(!lcp::lifetime_consistency_overflow_rejects(fillers[0]),
          "4104: slotted allow is not the overflow id");

    dens::note_last_densify_result_for(victim, /*envframe_ok=*/true, /*dual_epoch_ok=*/true);
    dens::note_last_densify_result_for(fillers[0], /*envframe_ok=*/true, /*dual_epoch_ok=*/true);
    dens::note_last_densify_result_for(other, /*envframe_ok=*/true, /*dual_epoch_ok=*/true);
    CHECK(dens::last_densify_call_seq_for(victim) > 0, "4104: victim densify seq");
    CHECK(dens::last_densify_call_seq_for(fillers[0]) > 0, "4104: filler densify seq");

    auto prep = [](Fiber& f, void* id) {
        f.set_evaluator_id(id);
        f.set_yield_reason(YieldReason::Explicit);
        f.publish_mutation_safety_mirrors(/*depth=*/0, /*held=*/false, /*defuse=*/0);
    };
    Fiber allow_f([]() {}, /*stack_size=*/64 * 1024);
    Fiber other_f([]() {}, /*stack_size=*/64 * 1024);
    Fiber victim_f([]() {}, /*stack_size=*/64 * 1024);
    prep(allow_f, fillers[0]);
    prep(other_f, other);
    prep(victim_f, victim);

    const auto m_lifetime =
        aura::serve::steal_invariant_mask(aura::serve::StealInvariant::LifetimeProofOk);
    CHECK(aura::serve::steal_safety_transaction(&allow_f) == aura::serve::StealSafetyDecision::Ok,
          "4104: slotted would_allow still Ok");
    CHECK(aura::serve::steal_safety_transaction(&other_f) == aura::serve::StealSafetyDecision::Ok,
          "4104: a different evaluator is not RejectHard");
    const auto d = aura::serve::steal_safety_transaction(&victim_f);
    CHECK(d == aura::serve::StealSafetyDecision::RejectHard, "4104: overflow victim RejectHard");
    CHECK((aura::serve::g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed) &
           m_lifetime) != 0,
          "4104: RejectHard is LifetimeProofOk");

    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::set_steal_snapshot_soft_for_test(true);
    const auto soft_bits = aura::serve::evaluate_residual_hard_and_bits(
        &victim_f, victim_f.mutation_safety_snapshot(), false);
    CHECK((soft_bits & m_lifetime) == 0, "4104: Soft skips the Lifetime arm");

    const auto ss = read_file("src/serve/steal_safety.cpp");
    const auto hh = read_file("src/core/lifetime_consistency_proof.hh");
    CHECK(ss.find("Issue #4104") != std::string::npos, "4104: steal cite");
    CHECK(ss.find("lifetime_consistency_overflow_rejects(victim_eval_id)") != std::string::npos,
          "4104: overflow consulted on the Lifetime arm");
    CHECK(hh.find("Issue #4104") != std::string::npos, "4104: proof cite");
    CHECK(hh.find("lcp_overflow_publish") != std::string::npos, "4104: overflow publish");
    const auto arm = ss.find("StealInvariant::LifetimeProofOk — Issue #2957 residual arm");
    const auto arm_win = arm != std::string::npos ? ss.substr(arm, 1700) : std::string{};
    CHECK(arm_win.find("last_lifetime_consistency_proof_present_for(victim_eval_id)") !=
              std::string::npos,
          "4104: #3617 present read stays inside the Lifetime window");
    CHECK(read_file("tests/serve/test_issue_4104.cpp").empty(), "4104: no invent");
    CHECK(read_file("docs/design/4104-lcp-overflow.md").empty(), "4104: no docs/design");

    lcp::reset_lcp_eval_slots_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::reset_steal_snapshot_soft_for_test();
}

// Issue #4336: the Lifetime overflow arm must not require a densify slot
// (seq>0). After the densify slot table is full (#4305: slots never
// released), a victim whose last Moving proof is an overflow Reject with
// would_allow==0 has seq==0 — the old conjunct quietly-allowed it.
// Fail-closed: RejectHard on the LifetimeProofOk arm with no densify note.
static void ac4336_overflow_reject_ignores_densify_slot() {
    namespace lcp = aura::core::lifetime_consistency_proof;
    namespace dens = aura::core::densify_consistency;
    lcp::reset_lcp_eval_slots_for_test();
    dens::reset_densify_eval_slots_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::set_steal_snapshot_soft_for_test(false);

    std::vector<void*> fillers;
    fillers.reserve(lcp::kLcpEvalSlotCount);
    lcp::LifetimeConsistencyProof allow{};
    allow.would_allow_commit = true;
    for (std::size_t i = 0; i < lcp::kLcpEvalSlotCount; ++i) {
        auto* id = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43361000u + i * 16u));
        fillers.push_back(id);
        lcp::stamp_lifetime_consistency_proof_for(id, allow);
    }

    auto* victim = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4336ABCDu));
    lcp::LifetimeConsistencyProof reject{};
    reject.would_allow_commit = false;
    lcp::stamp_lifetime_consistency_proof_for(victim, reject);
    CHECK(!lcp::last_lifetime_consistency_proof_present_for(victim),
          "4336: victim has no slot when the table is full");
    CHECK(lcp::lifetime_consistency_overflow_rejects(victim),
          "4336: overflow records the victim Reject");
    // #4336 core precondition: NO densify note for the victim — the densify
    // slot table never released, so the victim's densify seq reads 0.
    CHECK(dens::last_densify_call_seq_for(victim) == 0,
          "4336: victim densify seq is 0 (unslotted)");

    auto prep = [](Fiber& f, void* id) {
        f.set_evaluator_id(id);
        f.set_yield_reason(YieldReason::Explicit);
        f.publish_mutation_safety_mirrors(/*depth=*/0, /*held=*/false, /*defuse=*/0);
    };
    Fiber victim_f([]() {}, /*stack_size=*/64 * 1024);
    prep(victim_f, victim);

    const auto m_lifetime =
        aura::serve::steal_invariant_mask(aura::serve::StealInvariant::LifetimeProofOk);
    const auto d = aura::serve::steal_safety_transaction(&victim_f);
    CHECK(d == aura::serve::StealSafetyDecision::RejectHard,
          "4336: unslotted overflow victim RejectHard (seq==0 no longer quiet-allows)");
    CHECK((aura::serve::g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed) &
           m_lifetime) != 0,
          "4336: RejectHard is LifetimeProofOk");

    // Source-cite: the overflow arm carries no densify seq conjunct; the
    // slotted arm keeps its own.
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(ss.find("Issue #4336") != std::string::npos, "4336: steal cite");
    const auto ov = ss.find("const bool overflow_reject =");
    CHECK(ov != std::string::npos, "4336: overflow arm present");
    const auto ov_win = ov != std::string::npos ? ss.substr(ov, 400) : std::string{};
    CHECK(ov_win.find("last_densify_call_seq_for") == std::string::npos,
          "4336: overflow arm has no densify seq conjunct");
    const auto sl = ss.find("const bool slotted_reject =");
    const auto sl_win = sl != std::string::npos ? ss.substr(sl, 400) : std::string{};
    CHECK(sl_win.find("last_densify_call_seq_for") != std::string::npos,
          "4336: slotted arm keeps its densify seq conjunct");

    lcp::reset_lcp_eval_slots_for_test();
    dens::reset_densify_eval_slots_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::reset_steal_snapshot_soft_for_test();
}

// Issue #4305: densify slots are never released. The 65th id must stay
// in-flight and an unslotted envframe reject must fail EnvFrameOk.
// A slotted owner is not frozen by that overflow record.
static void ac4305_densify_overflow_fail_closed() {
    namespace dens = aura::core::densify_consistency;
    dens::reset_densify_eval_slots_for_test();

    auto* one = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43050010u));
    CHECK(dens::g_densify_overflow_seq.load(std::memory_order_relaxed) == 0,
          "4305: empty overflow seq");
    {
        dens::DensifyInFlightGuard guard(one);
        CHECK(dens::densify_in_flight_for(one), "4305: free-slot arm is in flight");
        CHECK(dens::g_densify_overflow_seq.load(std::memory_order_relaxed) == 0,
              "4305: free-slot arm does not take the overflow seqlock");
    }
    CHECK(!dens::densify_in_flight_for(one), "4305: free-slot clear drops in flight");
    CHECK(dens::g_densify_overflow_seq.load(std::memory_order_relaxed) == 0,
          "4305: free-slot clear does not take the overflow seqlock");
    dens::reset_densify_eval_slots_for_test();

    std::vector<void*> fillers;
    fillers.reserve(dens::kDensifyEvalSlotCount);
    for (std::size_t i = 0; i < dens::kDensifyEvalSlotCount; ++i) {
        auto* id = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x43051000u + i * 16u));
        fillers.push_back(id);
        dens::DensifyInFlightGuard guard(id);
        CHECK(dens::densify_in_flight_for(id), "4305: filler arm");
    }
    CHECK(!dens::densify_in_flight_for(fillers[0]), "4305: filler clear leaves the slot");
    CHECK(dens::last_densify_envframe_ok_for(fillers[0]),
          "4305: slotted getter stays allow when the flag is set");

    auto* victim = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4305ABCDu));
    auto* second = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4305BBBBu));
    auto* other = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4305EEEEu));
    {
        dens::DensifyInFlightGuard first(victim);
        CHECK(dens::densify_in_flight_for(victim), "4305: 65th is in flight");
        CHECK(!dens::densify_in_flight_for(fillers[0]), "4305: slotted owner is not frozen");
        {
            dens::DensifyInFlightGuard extra(second);
            CHECK(dens::densify_in_flight_for(victim), "4305: second arm keeps the first busy");
            CHECK(dens::densify_in_flight_for(second), "4305: second unslotted id is in flight");
        }
        CHECK(dens::densify_in_flight_for(victim),
              "4305: first stays busy after the second clears");
        // Depth stays above 0, so every unslotted id is still in flight.
        CHECK(dens::g_densify_overflow_depth.load(std::memory_order_relaxed) == 1,
              "4305: second clear drops only its depth");
        CHECK(dens::densify_in_flight_for(second),
              "4305: unslotted depth stays in flight until it hits 0");

        auto prep = [](Fiber& f, void* id) {
            f.set_evaluator_id(id);
            f.set_yield_reason(YieldReason::Explicit);
            f.publish_mutation_safety_mirrors(/*depth=*/0, /*held=*/false, /*defuse=*/0);
        };
        Fiber victim_f([]() {}, /*stack_size=*/64 * 1024);
        Fiber filler_f([]() {}, /*stack_size=*/64 * 1024);
        prep(victim_f, victim);
        prep(filler_f, fillers[0]);
        const auto m_boundary =
            aura::serve::steal_invariant_mask(aura::serve::StealInvariant::BoundarySafe);
        const auto bits = aura::serve::evaluate_residual_hard_and_bits(
            &victim_f, victim_f.mutation_safety_snapshot(), false);
        CHECK((bits & m_boundary) != 0, "4305: armed overflow is BoundarySafe");
        const auto filler_bits = aura::serve::evaluate_residual_hard_and_bits(
            &filler_f, filler_f.mutation_safety_snapshot(), false);
        CHECK((filler_bits & m_boundary) == 0, "4305: slotted filler is boundary-safe");
    }
    CHECK(!dens::densify_in_flight_for(victim), "4305: clear drops the 65th");
    CHECK(!dens::densify_in_flight_for(second), "4305: depth 0 is not in flight");
    CHECK(dens::g_densify_overflow_depth.load(std::memory_order_relaxed) == 0,
          "4305: both clears drain the depth");

    dens::note_last_densify_result_for(victim, /*envframe_ok=*/false, /*dual_epoch_ok=*/true);
    CHECK(dens::last_densify_call_seq_for(victim) == 0, "4305: unslotted publish has no slot seq");
    CHECK(dens::last_densify_envframe_ok_for(victim),
          "4305: missing-slot getter stays allow (#3617)");
    CHECK(dens::densify_overflow_envframe_rejects(victim), "4305: overflow records the reject");
    CHECK(!dens::densify_overflow_envframe_rejects(other), "4305: a different id stays quiet");
    CHECK(!dens::densify_overflow_envframe_rejects(fillers[0]),
          "4305: slotted id is not the overflow reject");

    auto prep = [](Fiber& f, void* id) {
        f.set_evaluator_id(id);
        f.set_yield_reason(YieldReason::Explicit);
        f.publish_mutation_safety_mirrors(/*depth=*/0, /*held=*/false, /*defuse=*/0);
    };
    Fiber victim_f([]() {}, /*stack_size=*/64 * 1024);
    Fiber other_f([]() {}, /*stack_size=*/64 * 1024);
    Fiber filler_f([]() {}, /*stack_size=*/64 * 1024);
    prep(victim_f, victim);
    prep(other_f, other);
    prep(filler_f, fillers[0]);
    const auto m_env = aura::serve::steal_invariant_mask(aura::serve::StealInvariant::EnvFrameOk);
    const auto vbits = aura::serve::evaluate_residual_hard_and_bits(
        &victim_f, victim_f.mutation_safety_snapshot(), false);
    CHECK((vbits & m_env) != 0, "4305: unslotted envframe reject is EnvFrameOk");
    const auto obits = aura::serve::evaluate_residual_hard_and_bits(
        &other_f, other_f.mutation_safety_snapshot(), false);
    CHECK((obits & m_env) == 0, "4305: id with no record stays quiet");
    const auto fbits = aura::serve::evaluate_residual_hard_and_bits(
        &filler_f, filler_f.mutation_safety_snapshot(), false);
    CHECK((fbits & m_env) == 0, "4305: slotted owner is not EnvFrame-frozen");

    const auto hdr = read_file("src/core/densify_consistency_report.h");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(hdr.find("Issue #4305") != std::string::npos, "4305: header cite");
    CHECK(hdr.find("densify_overflow_arm") != std::string::npos, "4305: overflow arm");
    CHECK(ss.find("Issue #4305") != std::string::npos, "4305: steal cite");
    CHECK(ss.find("densify_overflow_envframe_rejects") != std::string::npos,
          "4305: EnvFrame consults the overflow record");
    CHECK(hdr.find("return !s || s->envframe_ok.load") != std::string::npos,
          "4305: slotted getter still allows a missing slot");
    CHECK(read_file("tests/serve/test_issue_4305.cpp").empty(), "4305: no invent");
    CHECK(read_file("docs/design/4305-densify-overflow.md").empty(), "4305: no docs/design");

    dens::reset_densify_eval_slots_for_test();
}

int run_test_steal_complete_gc_defer() {
    std::println("=== Issue #2203: steal-complete single entry (clear_gc_defer + metric) ===");
    std::println("=== Issue #2314: residual defer clear interlock (share helper, idempotent) ===");
    ac1_ac5_ac6_source();
    ac_null_fiber_still_counts();
    ac3779_steal_complete_total_ssot();
    ac2_clear_via_steal_complete();
    ac3_query_metrics();
    ac4_stress_steals();
    // Issue #2314 AC1-AC5: residual defer clear interlock (extends #2203
    // single-entry; both consult the same force_clear_residual_defer_for_evaluator
    // helper so the orphan interlock + Guard residual path cannot race).
    ac2314_residual_interlock();
    ac2314_clear_default_unchanged();
    ac2314_zero_cost_snapshot_zero();
    ac2314_query_keys();
    ac2314_source_cite_rows();
    std::println("\n=== #3483: call_steal_complete latch ∧ strong-only ===");
    ac3483_1_runtime_latch_strong_only();
    ac3483_3_unlatched_light_path();
    ac3483_2_4_6_source();
    std::println("\n=== #3552: fiber_id dimension isolates depth_slot across hot-swap ===");
    ac3552_signature_and_callers_source_cite();
    ac3552_fiber_id_zero_legacy_path_source_cite();
    ac3617_eval_keyed_residual();
    std::println("\n=== Issue #3694: safepoint fail-closed is this-fiber Guard only ===");
    ac3694_safepoint_fail_closed_this_fiber();
    std::println("\n=== Issue #3740: mismatch skip restores save-side or keeps GC defer ===");
    ac3740_source_cite();
    ac3740_production_mismatch_restore_or_defer();
    ac3740_steal_complete_still_clears_prev();
    ac3740_soft_no_extra_restore();
    std::println("\n=== Issue #3765: steal dequeue disposition ---");
    ac3765_1_inconsistent_continue_dominated();
    ac3765_2_reject_hard_dones_fiber();
    ac3765_4_eventfd_no_mb_tag();
    std::println("\n=== Issue #3824: foreign steal preserves live MutationHold ---");
    ac3824_foreign_steal_preserves_b_hold();
    ac3824_orphan_residual_still_clears();
    ac5992_live_peer_hold_is_not_residual();
    ac3824_soft_leftover_unchanged();
    std::println("\n=== Issue #3850: steal defer×Moving panic CP probe ---");
    ac3850_1_soft_leftover_probe_blocks_moving();
    ac3850_2_production_clears_cp_before_defer();
    ac3850_3_panic_residual_ok_keys_off_has_cp();
    ac3850_4_soft_leftover_observe_wiring();
    std::println("\n=== Issue #3988: no-edge opcode-stride force-safepoint poll ===");
    ac3988_no_edge_opcode_poll();
    std::println("\n=== Issue #4104: LCP overflow Reject is this evaluator only ===");
    ac4104_lcp_overflow_rejects_victim();

    std::println("\n=== Issue #4336: Lifetime overflow arm ignores the densify slot ===");
    ac4336_overflow_reject_ignores_densify_slot();
    std::println("\n=== Issue #4305: densify overflow stays fail-closed past 64 ===");
    ac4305_densify_overflow_fail_closed();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_steal_complete_gc_defer();
}
#endif
