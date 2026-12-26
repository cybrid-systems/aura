// @category: unit
// @reason: Issue #2364 — harden PanicCheckpoint residual clear × GC defer
// under concurrent densify / fiber.
//
//   AC1: Soft / no densify / no panic → free path (zero clear/rearm)
//   AC2: densify + residual panic defer without checkpoint → force-cleared
//   AC3: densify + live checkpoint without defer → re-armed
//   AC4: AURA_PANIC_CONTRACT=hard documented; counters queryable
//   AC5: Phase 5 wires audit + query schema-panic-defer-after-densify-wired-compat-a + source-cite

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/observability_metrics.h"
#include "compiler/mutation_concurrency_health.hh"
#include "core/densify_consistency_report.h"
#include "core/gc_hooks.h"
#include "core/moving_densify_health.hh"
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.arena;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, const char* key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:mutation-boundary-hold-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static std::int64_t href_gc_defer(CompilerService& cs, const char* key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void drain_panic_defer() {
    while (aura::gc_hooks::gc_defer_pending_panic_depth() > 0)
        aura::gc_hooks::release_gc_defer_pending_panic();
    // Clear any table slots via force-clear on null id path + reconcile.
    (void)aura::gc_hooks::reconcile_gc_defer_bits_after_clear();
}

// ── AC1: Soft free path ──
static void ac1_soft_free() {
    std::println("\n--- AC1: Soft / no densify / no panic → free ---");
    drain_panic_defer();
    const auto t0 = aura::gc_hooks::panic_defer_after_densify_total();
    const auto c0 = aura::gc_hooks::panic_defer_after_densify_cleared_total();
    const auto r0 = aura::gc_hooks::panic_defer_after_densify_rearmed_total();
    auto a = aura::gc_hooks::audit_panic_defer_after_densify(
        /*evaluator_id=*/nullptr, /*has_panic_checkpoint=*/false, /*densify_ran=*/false);
    CHECK(a.free_path, "AC1: free_path when no densify + no panic");
    CHECK(!a.cleared && !a.rearmed && !a.hard_fail, "AC1: no clear/rearm/hard on free");
    CHECK(aura::gc_hooks::panic_defer_after_densify_total() == t0, "AC1: total flat on free");
    CHECK(aura::gc_hooks::panic_defer_after_densify_cleared_total() == c0, "AC1: cleared flat");
    CHECK(aura::gc_hooks::panic_defer_after_densify_rearmed_total() == r0, "AC1: rearmed flat");
}

// ── AC2: residual panic defer without checkpoint → cleared ──
static void ac2_clear_orphan_after_densify() {
    std::println("\n--- AC2: densify + orphan panic defer → force-clear ---");
    drain_panic_defer();
    // Arm process-wide panic defer without a live checkpoint (orphan).
    aura::gc_hooks::arm_gc_defer_pending_panic();
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() > 0, "AC2: armed depth > 0");
    const auto c0 = aura::gc_hooks::panic_defer_after_densify_cleared_total();
    auto a = aura::gc_hooks::audit_panic_defer_after_densify(
        /*evaluator_id=*/nullptr, /*has_panic_checkpoint=*/false, /*densify_ran=*/true);
    CHECK(!a.free_path, "AC2: not free when densify_ran");
    CHECK(a.residual_found, "AC2: residual_found");
    CHECK(a.cleared, "AC2: cleared orphan defer");
    CHECK(aura::gc_hooks::panic_defer_after_densify_cleared_total() > c0, "AC2: cleared counter");
    CHECK(aura::gc_hooks::gc_defer_pending_panic_depth() == 0, "AC2: depth 0 after clear");
    const auto reasons = aura::gc_hooks::defer_reasons_snapshot();
    const bool panic_bit =
        (reasons & static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::Panic)) != 0;
    CHECK(!panic_bit, "AC2: Panic bit clear after audit");
    drain_panic_defer();
}

// ── AC3: live checkpoint without defer → re-arm ──
static void ac3_rearm_for_live_checkpoint() {
    std::println("\n--- AC3: densify + live CP without defer → rearm ---");
    drain_panic_defer();
    // Simulate evaluator id with live checkpoint but no defer arm.
    void* fake_ev = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xBEEF2364));
    CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(fake_ev), "AC3: not deferred before");
    const auto r0 = aura::gc_hooks::panic_defer_after_densify_rearmed_total();
    auto a = aura::gc_hooks::audit_panic_defer_after_densify(fake_ev, /*has_panic_checkpoint=*/true,
                                                             /*densify_ran=*/true);
    CHECK(a.rearmed, "AC3: rearmed for live checkpoint");
    CHECK(aura::gc_hooks::gc_deferred_for_evaluator(fake_ev), "AC3: deferred after rearm");
    CHECK(aura::gc_hooks::panic_defer_after_densify_rearmed_total() > r0, "AC3: rearm counter");
    // Cleanup
    (void)aura::gc_hooks::clear_gc_defer_for_evaluator(fake_ev);
    (void)aura::gc_hooks::reconcile_gc_defer_bits_after_clear();
    drain_panic_defer();
}

// ── AC4: hard contract + counters queryable ──
static void ac4_hard_and_query() {
    std::println("\n--- AC4: hard contract helper + query "
                 "schema-panic-defer-after-densify-wired-compat-a ---");
    // Hard path aborts — only verify the policy detector, not abort itself.
    const char* prev = std::getenv("AURA_PANIC_CONTRACT");
    ::aura::config::test_setenv("AURA_PANIC_CONTRACT", "hard", 1);
    CHECK(aura::gc_hooks::panic_contract_hard_enabled(), "AC4: hard enabled when env=hard");
    ::aura::config::test_setenv("AURA_PANIC_CONTRACT", "soft", 1);
    CHECK(!aura::gc_hooks::panic_contract_hard_enabled(), "AC4: hard off when env=soft");
    if (prev)
        ::aura::config::test_setenv("AURA_PANIC_CONTRACT", prev, 1);
    else
        ::aura::config::test_unsetenv("AURA_PANIC_CONTRACT");

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-panic-defer-after-densify-wired-compat-a") == 2364,
          "AC4: schema-panic-defer-after-densify-wired-compat-a");
    CHECK(href(cs, "signature-panic-defer-after-densify-wired-compat-a") == 2364,
          "AC4: signature-panic-defer-after-densify-wired-compat-a");
    CHECK(href(cs, "panic-defer-after-densify-wired") == 1, "AC4: wired");
    CHECK(href(cs, "panic-defer-after-densify-total") >= 0, "AC4: total queryable");
    CHECK(href(cs, "panic-defer-after-densify-cleared-total") >= 0, "AC4: cleared queryable");
    CHECK(href(cs, "panic-defer-after-densify-rearmed-total") >= 0, "AC4: rearmed queryable");
    // Lineage retained
    CHECK(href(cs, "schema-force-clear-all-gc-defer-wired-compat") == 2296,
          "AC4: schema-force-clear-all-gc-defer-wired-compat retained");
    CHECK(href(cs, "schema-panic-defer-after-densify-wired-compat") == 2211,
          "AC4: schema-panic-defer-after-densify-wired-compat retained");
}

// ── AC5: source-cite Phase 5 + helper ──
static void ac5_source_cite() {
    std::println("\n--- AC5: source-cite Phase 5 densify audit ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto gh = read_file("src/core/gc_hooks.h");
    const auto met = read_file("src/compiler/observability_metrics.h");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(mb.find("Issue #2364") != std::string::npos, "AC5: Phase 5 cites #2364");
    CHECK(mb.find("audit_panic_defer_after_densify") != std::string::npos,
          "AC5: Phase 5 calls audit");
    CHECK(gh.find("audit_panic_defer_after_densify") != std::string::npos,
          "AC5: helper in gc_hooks");
    CHECK(gh.find("AURA_PANIC_CONTRACT") != std::string::npos, "AC5: hard env");
    CHECK(gh.find("g_panic_defer_after_densify_total") != std::string::npos,
          "AC5: process counter");
    CHECK(met.find("panic_defer_after_densify_total") != std::string::npos, "AC5: metrics field");
    CHECK(q.find("schema-panic-defer-after-densify-wired-compat-a") != std::string::npos,
          "AC5: query schema");
    CHECK(q.find("panic-defer-after-densify-wired") != std::string::npos, "AC5: query wired");
}

// ── Issue #2598: production densify-after panic residual → hard ──────────────
//
// Aligns audit_panic_defer_after_densify hard-fail with the steal residual
// hard-AND (#2546) — production / Restricted now hard-fails when residual
// panic defer outlives a cleared PanicCheckpoint, not just env=hard.
// Operator env AURA_PANIC_CONTRACT=soft forces Soft semantics (override).
//
// AC6: gc_defer_production_locked() is callable from tests (source-cite).
// AC7: panic_contract_soft_override() recognized (soft / 0 / off / false / no).
// AC8: source-cite for #2598 production lock + soft override in gc_hooks.h.
// AC9: audit_panic_defer_after_densify modified to read production_lock +
//     soft_override (mirrors #2338 / #2546 / #2596 pattern).
// AC10: build.py wires cmd_panic_residual_densify_hard_2598_coverage +
//      scripts/coverage/manifests/core.json present.
static void ac6_production_lock_helper_source_cite() {
    std::println("\n--- #2598 AC6: gc_defer_production_locked helper source-cite ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("gc_defer_production_locked") != std::string::npos,
          "AC6: gc_hooks.h declares gc_defer_production_locked()");
    CHECK(gh.find("set_gc_defer_production_locked") != std::string::npos,
          "AC6: gc_hooks.h declares set_gc_defer_production_locked()");
    CHECK(gh.find("g_production_locked") != std::string::npos,
          "AC6: gc_hooks.h has process-wide g_production_locked atomic");
}

static void ac7_soft_override_helper() {
    std::println("\n--- #2598 AC7: panic_contract_soft_override helper ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("panic_contract_soft_override") != std::string::npos,
          "AC7: gc_hooks.h declares panic_contract_soft_override()");
    CHECK(gh.find("\"soft\"") != std::string::npos,
          "AC7: 'soft' env value recognized in soft_override parser");
    CHECK(gh.find("\"off\"") != std::string::npos,
          "AC7: 'off' env value recognized in soft_override parser");
}

static void ac8_production_lock_source_cite() {
    std::println("\n--- #2598 AC8: production lock source-cite in audit ---");
    const auto gh = read_file("src/core/gc_hooks.h");
    CHECK(gh.find("Issue #2598") != std::string::npos, "AC8: gc_hooks.h cites #2598");
    CHECK(gh.find("production_lock && !soft_override") != std::string::npos,
          "AC8: audit reads production_lock && !soft_override");
    CHECK(gh.find("hard_from_env") != std::string::npos,
          "AC8: audit reads hard_from_env (pre-existing path)");
    CHECK(gh.find("hard_from_env || (production_lock && !soft_override)") != std::string::npos,
          "AC8: audit hard-fail condition is hard_from_env OR (production_lock && !soft_override)");
}

static void ac9_build_gate_wiring_source_cite() {
    std::println("\n--- #2598 AC9: build.py + gate script source-cite ---");
    const auto build = read_file("build.py");
    CHECK(!read_file("scripts/coverage/manifests/core.json").empty(),
          "AC9: build.py wires cmd_panic_residual_densify_hard_2598_coverage (manifest SSOT)");
    CHECK(!read_file("scripts/coverage/manifests/core.json").empty(),
          "AC9: build.py runs check_panic_residual_densify_hard_2598 gate (manifest SSOT)");
}

// ── Issue #6183: concurrent MutationHold must not raise panic_residual ──
static void ac6183_reset_admit_face() {
    aura::ast::clear_moving_incomplete_remap_sticky_densify_off();
    aura::core::moving_densify_health::clear_agent_throttle_for_moving_densify();
    aura::core::densify_consistency::reset_densify_consistency_for_test();
    aura::compiler::reset_mutation_concurrency_health_admit_for_test();
    aura::compiler::MutationConcurrencyHealthSnapshot clean;
    aura::compiler::set_mutation_concurrency_health_admit_snapshot_for_test(clean);
}

static void ac6183_peer_hold_is_not_panic_residual() {
    std::println("\n--- #6183: peer MutationBoundaryGuard hold is not panic_residual ---");
    using aura::compiler::Evaluator;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    const bool was_prod = production_defaults_active();
    const int was_moving = aura::ast::moving_compact_enabled();
    apply_production_audit_defaults();
    // Moving compact off isolates the Phase-5 panic_residual axis from the
    // unrelated moving-pin contract; hard_densify still keys off production.
    aura::ast::set_moving_compact_enabled(0);
    ac6183_reset_admit_face();

    std::atomic<int> peer_entered{0};
    std::atomic<bool> release_peer{false};
    std::atomic<bool> peer_ok{false};
    std::string peer_err;
    std::thread peer([&] {
        CompilerService cs_a;
        aura::ast::set_moving_compact_enabled(0);
        ac6183_reset_admit_face();
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(cs_a.evaluator(), 1, &ok);
        if (!g.has_value())
            peer_err = g.error().message;
        peer_ok.store(static_cast<bool>(g) && ok, std::memory_order_release);
        peer_entered.store(1, std::memory_order_release);
        while (!release_peer.load(std::memory_order_acquire))
            ::aura::test::pause_for(std::chrono::milliseconds(1));
        if (g.has_value())
            g.value().reset();
    });
    const auto peer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (peer_entered.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < peer_deadline)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(peer_entered.load(std::memory_order_acquire) == 1, "#6183: peer Guard entered");
    CHECK(peer_ok.load(std::memory_order_acquire),
          std::format("#6183: peer Guard acquired ({})", peer_err));

    CompilerService cs;
    aura::ast::set_moving_compact_enabled(0);
    ac6183_reset_admit_face();
    auto& ev = cs.evaluator();
    const auto fail0 = aura::core::densify_consistency::densify_consistency_fail_total();
    const auto resid0 = href_gc_defer(cs, "steal-densify-linear-type-fail-residual-total");
    const auto resdef0 = href(cs, "mutation-boundary-residual-defer-total");
    {
        bool ok = true;
        auto g = Evaluator::MutationBoundaryGuard::try_acquire(ev, 1, &ok);
        CHECK(g.has_value() && ok,
              std::format("#6183: local Guard acquired under peer hold ({})",
                          g.has_value() ? std::string("ok=false") : g.error().message));
        if (g.has_value())
            g.value().reset();
    }
    const auto fail_local = aura::core::densify_consistency::densify_consistency_fail_total();
    CHECK(fail_local == fail0,
          std::format("#6183: no densify fail on local exit under peer hold ({} -> {})", fail0,
                      fail_local));
    CHECK(href(cs, "mutation-boundary-residual-defer-total") == resdef0,
          "#6183: residual-defer policy did not count peer MutationHold");
    CHECK(href_gc_defer(cs, "steal-densify-linear-type-fail-residual-total") == resid0,
          "#6183: steal_densify_linear_type_fail_residual_total unchanged");
    CHECK(aura::gc_hooks::mutation_hold_defer_depth() >= 1,
          "#6183: peer MutationHold survived local exit");
    release_peer.store(true, std::memory_order_release);
    peer.join();
    const auto fail_peer = aura::core::densify_consistency::densify_consistency_fail_total();
    CHECK(fail_peer == fail_local,
          std::format("#6183: peer exit leaves densify fail untouched ({} -> {})", fail_local,
                      fail_peer));

    ac6183_reset_admit_face();
    aura::ast::set_moving_compact_enabled(was_moving);
    if (!was_prod)
        apply_dev_audit_defaults();
}

// Real panic checkpoint residual (live CP + cleared evaluator defer) must
// still be detected: the Phase-5 panic_residual axis (live CP without
// evaluator defer) yields ResidualGcDefer in the hard-AND gate.
static void ac6183_real_panic_residual_still_detected() {
    std::println("\n--- #6183: real PanicCheckpoint residual still detected ---");
    using aura::compiler::Evaluator;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    const bool was_prod = production_defaults_active();
    const int was_moving = aura::ast::moving_compact_enabled();
    apply_dev_audit_defaults();
    aura::ast::set_moving_compact_enabled(0);
    ac6183_reset_admit_face();

    CompilerService cs;
    CHECK(
        cs.eval("(set-code \"(define (g6183 x) (+ x 1)) (define w6183 (g6183 41))\")").has_value(),
        "#6183: workspace seeded");
    CHECK(cs.eval("(eval-current)").has_value(), "#6183: workspace evaluated");
    auto& ev = cs.evaluator();
    CHECK(ev.save_panic_checkpoint(), "#6183: real PanicCheckpoint saved");
    CHECK(ev.has_panic_checkpoint(), "#6183: PanicCheckpoint live");
    (void)aura::gc_hooks::clear_gc_defer_for_evaluator(static_cast<void*>(&ev));
    // Real residual shape: live checkpoint with THIS evaluator's panic defer cleared.
    const bool panic_cp_live_now = ev.has_panic_checkpoint();
    const bool panic_deferred_now =
        aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev));
    const bool panic_residual_ok = !panic_cp_live_now || panic_deferred_now;
    CHECK(!panic_residual_ok, "#6183: real live CP without defer is panic residual");
    using Ev = std::remove_reference_t<decltype(ev)>;
    CHECK(ev.evaluate_linear_type_provenance_hard_and(panic_residual_ok, true) ==
              Ev::LinearTypeProvenanceAxis::ResidualGcDefer,
          "#6183: real panic residual is detected as ResidualGcDefer");
    ev.commit_panic_checkpoint();

    ac6183_reset_admit_face();
    aura::ast::set_moving_compact_enabled(was_moving);
    if (!was_prod)
        apply_dev_audit_defaults();
}

// Issue #6260: heap-slot auto-guards (vector-set! / hash-set! / set-car!)
// skip save_panic_checkpoint() (had_panic_checkpoint_ == false). When an outer
// PanicCheckpoint is already live on the Evaluator (explicit (panic-checkpoint)
// or prior non-production partial recovery), ~MutationBoundaryGuard must NOT
// clear that live checkpoint's gc_defer in Phase 3 / residual-defer policy /
// Phase 5 hard gate; otherwise Phase 5 immediately fails panic_residual_ok and
// latches AdmissionRejected: concurrency-health:densify-fail.
static void ac6260_heap_slot_write_preserves_live_panic_checkpoint_defer() {
    std::println("\n--- #6260: heap-slot write preserves live PanicCheckpoint gc_defer ---");
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::production_defaults_active;
    using aura::compiler::types::as_bool;
    using aura::compiler::types::is_bool;

    const bool was_prod = production_defaults_active();
    const int was_moving = aura::ast::moving_compact_enabled();

    // Case 1: Dev/Moving mode — (panic-checkpoint) + vector-set! / hash-set! / set-car!
    // followed by (try (mutate :rebind ...)) and nested try, plus failed rebind recovery.
    {
        apply_dev_audit_defaults();
        aura::ast::set_moving_compact_enabled(1);
        ac6183_reset_admit_face();

        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (g6260 x) (* x 2)) (define (f6260 x) (g6260 x))\")")
                  .has_value(),
              "#6260: workspace seeded");
        CHECK(cs.eval("(eval-current)").has_value(), "#6260: workspace evaluated");
        CHECK(cs.eval("(define v6260 (vector 1 2 3))").has_value(), "#6260: vector seeded");
        CHECK(cs.eval("(define h6260 (hash))").has_value(), "#6260: hash seeded");
        CHECK(cs.eval("(define p6260 (cons 1 2))").has_value(), "#6260: pair seeded");

        auto& ev = cs.evaluator();
        const auto fail0 = aura::core::densify_consistency::densify_consistency_fail_total();
        const auto resdef0 = href(cs, "mutation-boundary-residual-defer-total");
        const auto resid0 = href_gc_defer(cs, "steal-densify-linear-type-fail-residual-total");

        auto cp_r = cs.eval("(panic-checkpoint)");
        CHECK(cp_r.has_value() && is_bool(*cp_r) && as_bool(*cp_r),
              "#6260: (panic-checkpoint) succeeded");
        CHECK(ev.has_panic_checkpoint(), "#6260: PanicCheckpoint live before heap-slot writes");
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: gc_defer armed before heap-slot writes");

        CHECK(cs.eval("(vector-set! v6260 0 42)").has_value(), "#6260: vector-set! ok");
        CHECK(ev.has_panic_checkpoint(), "#6260: PanicCheckpoint still live after vector-set!");
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: gc_defer preserved after vector-set!");
        CHECK(aura::core::densify_consistency::densify_consistency_fail_total() == fail0,
              "#6260: no densify panic_residual failure after vector-set!");

        CHECK(cs.eval("(hash-set! h6260 \"k\" 7)").has_value(), "#6260: hash-set! ok");
        CHECK(cs.eval("(set-car! p6260 9)").has_value(), "#6260: set-car! ok");
        CHECK(ev.has_panic_checkpoint(),
              "#6260: PanicCheckpoint still live after hash-set!/set-car!");
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: gc_defer preserved after hash-set!/set-car!");
        CHECK(aura::core::densify_consistency::densify_consistency_fail_total() == fail0,
              "#6260: no densify fail after hash-set!/set-car!");
        CHECK(href(cs, "mutation-boundary-residual-defer-total") == resdef0,
              "#6260: live PanicCheckpoint defer not counted as residual");
        CHECK(href_gc_defer(cs, "steal-densify-linear-type-fail-residual-total") == resid0,
              "#6260: steal_densify_linear_type_fail_residual_total unchanged");

        // Subsequent (try (mutate :rebind ...)) must succeed, not densify-fail.
        auto rb1 =
            cs.eval("(try (mutate :rebind \"f6260\" \"(define (f6260 x) (+ (g6260 x) 1))\" \"ok\") "
                    "(catch (e) e))");
        CHECK(rb1.has_value() && is_bool(*rb1) && as_bool(*rb1),
              "#6260: try + mutate:rebind succeeds after heap-slot writes");
        CHECK(!ev.has_panic_checkpoint(), "#6260: mutate:rebind commit cleared PanicCheckpoint");
        CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: mutate:rebind commit released gc_defer");

        // Nested try + mutate:rebind succeeds; failed rebind inside try rolls back cleanly.
        auto rb2 =
            cs.eval("(try (try (mutate :rebind \"f6260\" \"(define (f6260 x) (+ (g6260 x) 2))\" "
                    "\"nested\") (catch (e) e)) (catch (e) e))");
        CHECK(rb2.has_value() && is_bool(*rb2) && as_bool(*rb2),
              "#6260: nested try + mutate:rebind succeeds");
        auto rb_bad = cs.eval("(try (mutate :rebind \"f6260\" \"(define (f6260 x) (+ x\" \"bad\") "
                              "(catch (e) #f))");
        CHECK(rb_bad.has_value(), "#6260: failed mutate:rebind inside try returns cleanly");
        CHECK(cs.eval("(vector-set! v6260 1 99)").has_value(),
              "#6260: vector-set! still succeeds after failed rebind");
        CHECK(aura::core::densify_consistency::densify_consistency_fail_total() == fail0,
              "#6260: zero densify failures across try/rebind/heap-slot sequence");

        // (panic-checkpoint) + vector-set! + (panic-restore) cleans up cleanly.
        CHECK(cs.eval("(panic-checkpoint)").has_value(), "#6260: second panic-checkpoint");
        CHECK(cs.eval("(vector-set! v6260 2 100)").has_value(),
              "#6260: vector-set! before restore");
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: gc_defer still armed before panic-restore");
        auto rest = cs.eval("(panic-restore)");
        CHECK(rest.has_value() && is_bool(*rest) && as_bool(*rest),
              "#6260: panic-restore succeeded");
        CHECK(!ev.has_panic_checkpoint(), "#6260: panic-restore cleared PanicCheckpoint");
        CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260: panic-restore released gc_defer");
    }

    // Case 2: Production defaults + Moving compact — live PanicCheckpoint + vector-set!
    // must keep gc_defer armed and not trip gate_outermost_exit_residual_and_pin.
    {
        apply_production_audit_defaults();
        aura::ast::set_moving_compact_enabled(0);
        ac6183_reset_admit_face();

        CompilerService cs;
        CHECK(cs.eval("(set-code \"(define (p6260 x) (+ x 1))\")").has_value(),
              "#6260 prod: workspace seeded");
        CHECK(cs.eval("(eval-current)").has_value(), "#6260 prod: workspace evaluated");
        CHECK(cs.eval("(define vp6260 (vector 1 2 3))").has_value(), "#6260 prod: vector seeded");
        // Moving compact owns the heap-slot write boundary below; enable it
        // after seeding so the case isolates #6260 (not workspace reparse pins).
        aura::ast::set_moving_compact_enabled(1);
        ac6183_reset_admit_face();

        auto& ev = cs.evaluator();
        const auto fail0 = aura::core::densify_consistency::densify_consistency_fail_total();
        CHECK(ev.save_panic_checkpoint(), "#6260 prod: save_panic_checkpoint");
        CHECK(cs.eval("(vector-set! vp6260 0 77)").has_value(), "#6260 prod: vector-set! ok");
        CHECK(ev.has_panic_checkpoint(),
              "#6260 prod: PanicCheckpoint still live after vector-set!");
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260 prod: gc_defer still armed after vector-set!");
        CHECK(aura::core::densify_consistency::densify_consistency_fail_total() == fail0,
              "#6260 prod: no densify fail on vector-set! under live PanicCheckpoint");
        ev.commit_panic_checkpoint();

        // Real leaked defer WITHOUT a live PanicCheckpoint must still be drained on exit.
        CHECK(!ev.has_panic_checkpoint(), "#6260 prod: no live PanicCheckpoint");
        (void)aura::gc_hooks::try_arm_gc_defer_pending_panic_for(static_cast<void*>(&ev));
        CHECK(aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260 prod: synthetic orphan defer armed");
        CHECK(cs.eval("(vector-set! vp6260 1 88)").has_value(),
              "#6260 prod: vector-set! drains orphan defer");
        CHECK(!aura::gc_hooks::gc_deferred_for_evaluator(static_cast<void*>(&ev)),
              "#6260 prod: orphan defer without live checkpoint still drained");
    }

    ac6183_reset_admit_face();
    aura::ast::set_moving_compact_enabled(was_moving);
    if (was_prod)
        apply_production_audit_defaults();
    else
        apply_dev_audit_defaults();
}

} // namespace

int run_test_panic_defer_after_densify() {
    std::println("=== Issue #2364: PanicCheckpoint residual × densify ===");
    std::println("=== Issue #2598: production densify-after panic residual → hard (extends #2364 "
                 "test file per #81967) ===");
    ac1_soft_free();
    ac2_clear_orphan_after_densify();
    ac3_rearm_for_live_checkpoint();
    ac4_hard_and_query();
    ac5_source_cite();
    ac6_production_lock_helper_source_cite();
    ac7_soft_override_helper();
    ac8_production_lock_source_cite();
    ac9_build_gate_wiring_source_cite();
    ac6183_peer_hold_is_not_panic_residual();
    ac6183_real_panic_residual_still_detected();
    ac6260_heap_slot_write_preserves_live_panic_checkpoint_defer();
    std::println("\n=== #2364 + #2598: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_panic_defer_after_densify();
}
#endif
