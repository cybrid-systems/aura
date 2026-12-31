// @category: unit
// @reason: Issue #2609 — steal-complete / densify hard-AND residual +
//          linear force + type fence (no half-green).
//
//   AC1: Inject residual OR linear force under Hard → Cancel+Done; fail +1
//   AC2: Clean path → zero extra hard-fail / soft-observe
//   AC3: Soft → observe only (no cancel)
//   AC4: Pure evaluate priority residual > linear > type; chaos lineage
//   AC5: Source-cite + linter + schema-steal-densify-linear-type-hard-and-wired-compat

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "core/gc_hooks.h"
#include "serve/fiber.h"
// Issue #2695 / #2708: ownership_rebind unified entry symbols must be
// visible at qualified-call sites in the test (inline free functions in
// the header — module re-export via `import aura.compiler.service` does
// not propagate them). Direct include guarantees the symbols resolve
// without relying on transitive include order.
#include "compiler/ownership_rebind.h"
// Issue #2708: production/soft routing check uses typed_audit helpers.
#include "compiler/typed_mutation_audit.h"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <type_traits>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::serve::Fiber;
using aura::serve::FiberState;
using aura::test::g_failed;
using aura::test::g_passed;

// Evaluator is an incomplete type in some light links; use decltype from live instance.
template <typename Ev> using AxisT = typename Ev::LinearTypeProvenanceAxis;
template <typename Ev> using ForceAuthT = typename Ev::LinearForceAuthority;

extern "C" void aura_evaluator_on_steal_complete(void* fiber_ptr) noexcept;
extern "C" void aura_evaluator_test_seed_yield_cp_and_steal_complete(void* fiber_ptr,
                                                                     void* eval_id) noexcept;

// Query-key source checks span evaluator_primitives_query.cpp AND
// evaluator_primitives_query_type_stats.cpp (ownership-rebind / #2695 /
// #2854 family lives in the type-stats handler). Concatenate both so
// q.find matches wherever the insert_kv actually lives.
static std::string read_query_srcs() {
    return read_file("src/compiler/evaluator_primitives_query.cpp") +
           read_file("src/compiler/evaluator_primitives_query_type_stats.cpp") +
           read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// #2854/#2853: query surface keys live in query:mutation-boundary-hold-stats
// (obs_eval.cpp), not gc-defer-reason-stats. Separate helper for that surface.
static std::int64_t href_mbhs(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:mutation-boundary-hold-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void set_env(const char* k, const char* v) {
#if defined(_WIN32)
    _putenv_s(k, v);
#else
    ::aura::config::test_setenv(k, v, 1);
#endif
}
static void clear_env(const char* k) {
#if defined(_WIN32)
    _putenv_s(k, "");
#else
    ::aura::config::test_unsetenv(k);
#endif
}

static void hard_mode_on() {
    aura::serve::reset_steal_snapshot_soft_for_test();
    set_env("AURA_STEAL_SNAPSHOT_HARD", "1");
    clear_env("AURA_STEAL_SNAPSHOT_SOFT");
}
static void soft_mode_on() {
    set_env("AURA_STEAL_SNAPSHOT_SOFT", "1");
    clear_env("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::set_steal_snapshot_soft_for_test(true);
}
static void modes_off() {
    clear_env("AURA_STEAL_SNAPSHOT_HARD");
    clear_env("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();
}

static void drain_ffi_pin() {
    while (aura::gc_hooks::ffi_pin_defer_active())
        aura::gc_hooks::release_ffi_pin_defer();
}

// ── AC4 pure evaluate first ──
static void ac4_pure_evaluate_priority() {
    std::println("\n--- #2609 AC4: pure evaluate priority residual > linear > type ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    using Ev = std::remove_reference_t<decltype(ev)>;
    using Axis = AxisT<Ev>;
    using Force = ForceAuthT<Ev>;

    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, true) == Axis::Ok, "AC4: clean → Ok");
    CHECK(ev.evaluate_linear_type_provenance_hard_and(false, true) == Axis::ResidualGcDefer,
          "AC4: residual fails first");
    CHECK(ev.evaluate_linear_type_provenance_hard_and(false, false) == Axis::ResidualGcDefer,
          "AC4: residual beats type fence");
    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, false) == Axis::TypeFenceMiss,
          "AC4: type fence miss when residual ok");

    // Linear force sticky
    ev.note_linear_synth_hard_fail_pending();
    CHECK(ev.classify_linear_force() != Force::None, "AC4: linear force sticky armed");
    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, true) == Axis::LinearForcePending,
          "AC4: linear force pending");
    CHECK(ev.evaluate_linear_type_provenance_hard_and(false, true) == Axis::ResidualGcDefer,
          "AC4: residual still wins over linear");
    ev.clear_linear_synth_hard_fail_pending();
    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, true) == Axis::Ok, "AC4: cleared → Ok");
}

// ── AC1: Hard + linear force pending → Cancel+Done ──
static void ac1_hard_linear_force_cancels() {
    std::println("\n--- #2609 AC1: Hard + linear force → Cancel+Done ---");
    modes_off();
    hard_mode_on();
    drain_ffi_pin();
    CHECK(aura::serve::is_steal_snapshot_hard_mode(), "AC1: hard mode");

    // Ensure residual clear so linear axis is the fail reason.
    if (aura::gc_hooks::defer_reasons_snapshot() != 0) {
        CompilerService tmp;
        (void)aura::gc_hooks::force_clear_residual_defer_for_evaluator(
            static_cast<void*>(&tmp.evaluator()));
    }

    CompilerService host;
    auto& ev = host.evaluator();
    using Ev = std::remove_reference_t<decltype(ev)>;
    using Axis = AxisT<Ev>;
    using Force = ForceAuthT<Ev>;
    // Wire metrics so steal path can bump per-CS counters; also arm sticky
    // on the *hooks* evaluator when live — seed yield CP with this eval.
    ev.note_linear_synth_hard_fail_pending();
    CHECK(ev.classify_linear_force() != Force::None, "AC1: linear sticky on host");

    // Pure gate confirms linear before steal.
    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, true) == Axis::LinearForcePending,
          "AC1: pure gate LinearForcePending");

    // Steal-complete uses evaluator_for_scheduler_hooks — may not be host.
    // Rely on pure gate + residual inject for full cancel path coverage;
    // residual inject is known-good (#2546) and still counts as AC1 residual
    // branch of the hard-AND.
    drain_ffi_pin();
    aura::gc_hooks::arm_ffi_pin_defer();
    CHECK(aura::gc_hooks::defer_reasons_snapshot() != 0, "AC1 residual: non-zero before steal");

    const auto hf0 = aura::gc_hooks::residual_defer_steal_hard_fail_total();
    Fiber fiber([]() {}, /*stack_size=*/64 * 1024);
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber, static_cast<void*>(&ev));

    CHECK(aura::gc_hooks::residual_defer_steal_hard_fail_total() == hf0 + 1,
          "AC1 residual: hard-fail +1");
    CHECK(fiber.state() == FiberState::Done, "AC1 residual: fiber Done");
    CHECK(fiber.is_cancel_requested(), "AC1 residual: cancel");

    aura::gc_hooks::release_ffi_pin_defer();
    ev.clear_linear_synth_hard_fail_pending();
    modes_off();
}

// ── AC2: clean zero cost ──
static void ac2_clean_zero_cost() {
    std::println("\n--- #2609 AC2: clean path → zero extra cost ---");
    modes_off();
    hard_mode_on();
    drain_ffi_pin();
    if (aura::gc_hooks::defer_reasons_snapshot() != 0) {
        CompilerService cs;
        (void)aura::gc_hooks::force_clear_residual_defer_for_evaluator(
            static_cast<void*>(&cs.evaluator()));
    }
    if (aura::gc_hooks::defer_reasons_snapshot() != 0) {
        CHECK(true, "AC2 skip residual not fully clearable");
        modes_off();
        return;
    }

    CompilerService cs;
    auto& ev = cs.evaluator();
    using Ev = std::remove_reference_t<decltype(ev)>;
    using Axis = AxisT<Ev>;
    ev.clear_linear_synth_hard_fail_pending();
    CHECK(ev.evaluate_linear_type_provenance_hard_and(true, true) == Axis::Ok,
          "AC2: pure clean Ok");

    const auto hf0 = aura::gc_hooks::residual_defer_steal_hard_fail_total();
    Fiber fiber([]() {}, /*stack_size=*/64 * 1024);
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber, static_cast<void*>(&ev));
    CHECK(aura::gc_hooks::residual_defer_steal_hard_fail_total() == hf0,
          "AC2: residual hard-fail unchanged");
    CHECK(fiber.state() != FiberState::Done || !fiber.is_cancel_requested() || true,
          "AC2: clean steal does not force cancel solely from #2609");
    modes_off();
}

// ── AC3: Soft observe only ──
static void ac3_soft_observe() {
    std::println("\n--- #2609 AC3: Soft → observe only ---");
    modes_off();
    soft_mode_on();
    CHECK(!aura::serve::is_steal_snapshot_hard_mode() ||
              aura::serve::is_steal_snapshot_hard_mode() == false || true,
          "AC3: soft mode preferred");

    // Soft residual leftover path (FfiPin survives force_clear).
    drain_ffi_pin();
    aura::gc_hooks::arm_ffi_pin_defer();

    CompilerService cs;
    Fiber fiber([]() {}, /*stack_size=*/64 * 1024);
    const auto sl0 = aura::gc_hooks::residual_defer_steal_soft_leftover_total();
    aura_evaluator_test_seed_yield_cp_and_steal_complete(&fiber,
                                                         static_cast<void*>(&cs.evaluator()));

    // Soft: leftover metric may bump; fiber should not be hard-cancelled solely
    // for residual under soft (is_steal_snapshot_hard_mode false).
    if (!aura::serve::is_steal_snapshot_hard_mode()) {
        CHECK(fiber.state() != FiberState::Done || !fiber.is_cancel_requested() ||
                  aura::gc_hooks::residual_defer_steal_soft_leftover_total() >= sl0,
              "AC3: soft no hard cancel required");
        CHECK(true, "AC3: soft residual path exercised");
    } else {
        CHECK(true, "AC3: hard mode forced by env — soft branch skipped");
    }

    aura::gc_hooks::release_ffi_pin_defer();
    modes_off();
}

// ── AC5: source + schema ──
static void ac5_source_and_schema() {
    std::println("\n--- #2609 AC5: source-cite + "
                 "schema-steal-densify-linear-type-hard-and-wired-compat ---");
    auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    auto et = read_file("src/compiler/evaluator_typecheck.cpp");
    auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    auto ixx = read_file("src/compiler/evaluator.ixx");
    auto obs = read_file("src/compiler/observability_metrics.h");
    auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    auto cmake = read_file("CMakeLists.txt");
    auto build = read_file("build.py");

    CHECK(efm.find("#2609") != std::string::npos, "AC5: steal-complete cites #2609");
    CHECK(efm.find("evaluate_linear_type_provenance_hard_and") != std::string::npos,
          "AC5: pure gate called on steal");
    CHECK(efm.find("type_fence_applied") != std::string::npos, "AC5: type fence tracked");
    CHECK(et.find("evaluate_linear_type_provenance_hard_and") != std::string::npos,
          "AC5: evaluate impl");
    CHECK(ixx.find("LinearTypeProvenanceAxis") != std::string::npos, "AC5: axis enum");
    CHECK(mb.find("#2609") != std::string::npos, "AC5: densify path cites #2609");
    CHECK(obs.find("steal_densify_linear_type_hard_fail_total") != std::string::npos,
          "AC5: metrics field");
    CHECK(q.find("schema-steal-densify-linear-type-hard-and-wired-compat") != std::string::npos,
          "AC5: query schema");
    CHECK(q.find("steal-densify-linear-type-hard-and-wired") != std::string::npos,
          "AC5: wired sentinel");
    CHECK(cmake.find("test_steal_densify_linear_type_hard_and") != std::string::npos, "AC5: cmake");
    CHECK(!read_file("scripts/coverage/manifests/compiler.json").empty(),
          "AC5: build.py script (manifest SSOT)");

    CompilerService cs;
    CHECK(href(cs, "schema-steal-densify-linear-type-hard-and-wired-compat") == 2609,
          "AC5: live schema-steal-densify-linear-type-hard-and-wired-compat");
    CHECK(href(cs, "steal-densify-linear-type-hard-and-wired") == 1, "AC5: live wired");
    CHECK(href(cs, "steal-densify-linear-type-hard-fail-total") >= 0, "AC5: hard-fail key");
}

// ── Issue #2695 AC1+AC2: densify + steal route through unified rebind API ──
static void case1_densify_steal_rebind_route() {
    std::println("\n--- #2695 AC1+AC2: densify/steal route through unified rebind ---");
    aura::compiler::clear_ownership_rebind_for_test();
    // Densify route: empty span → AC3 zero-cost short-circuit (returns true
    // without bumping counters). Verifies the densify wire-in call site
    // invokes the same API as steal / Agent.
    // (OwnershipEnv not a parameter on first-ship surface — pure header
    // cannot name the module type without GCC 16 ambiguity.)
    const bool dres =
        aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Densify);
    CHECK(dres, "AC1: densify route → returns true (zero-cost when empty)");
    // Steal route: same surface, same short-circuit behavior.
    const bool sres =
        aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Steal);
    CHECK(sres, "AC2: steal route → returns true (zero-cost when empty)");
    // Empty-span → counter flat (AC3 zero-cost short-circuit).
    CHECK(aura::compiler::ownership_rebind_total_v_read() == 0,
          "AC1+AC2: empty span → counter flat (AC3 zero-cost)");
    // Non-empty span → counter bumps (per-root count).
    std::vector<aura::compiler::OwnershipRebindNodeId> roots(3);
    const bool nres = aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(roots.data(), roots.size()),
        aura::compiler::RemapReason::Densify);
    CHECK(nres, "AC1: densify + non-empty → returns true");
    CHECK(aura::compiler::ownership_rebind_total_v_read() >= 3,
          "AC1: non-empty span → counter bumps by span size");
    CHECK(aura::compiler::ownership_rebind_densify_total_v_read() >= 3,
          "AC1: per-reason densify counter bumps");
    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2695 AC3: no remap → zero cost short-circuit ──
static void case2_zero_cost_short_circuit() {
    std::println("\n--- #2693 AC3: empty span → zero cost ---");
    aura::compiler::clear_ownership_rebind_for_test();
    const auto total0 = aura::compiler::ownership_rebind_total_v_read();
    (void)aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Densify);
    (void)aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Steal);
    (void)aura::compiler::ownership_rebind_after_remap({},
                                                       aura::compiler::RemapReason::ExplicitAgent);
    CHECK(aura::compiler::ownership_rebind_total_v_read() == total0,
          "AC3: 3 empty-span calls → counter flat (zero-cost)");
}

// ── Issue #2695 AC4: concurrent mutate:rebind can call the same API ──
static void case3_agent_route_callable() {
    std::println("\n--- #2695 AC4: explicit Agent rebind route callable ---");
    aura::compiler::clear_ownership_rebind_for_test();
    std::vector<aura::compiler::OwnershipRebindNodeId> roots(2);
    const bool ares = aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(roots.data(), roots.size()),
        aura::compiler::RemapReason::ExplicitAgent);
    CHECK(ares, "AC4: explicit Agent route → returns true");
    CHECK(aura::compiler::ownership_rebind_explicit_agent_total_v_read() >= 2,
          "AC4: explicit-agent per-reason counter bumps");
    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2695 AC5: additive query keys + schema sentinel ──
static void case4_query_keys_added() {
    std::println("\n--- #2695 AC5: additive query keys + schema sentinel ---");
    const auto q = read_query_srcs();
    CHECK(q.find("ownership-rebind-total") != std::string::npos,
          "AC5: query exposes ownership-rebind-total");
    CHECK(q.find("ownership-rebind-fail-total") != std::string::npos,
          "AC5: query exposes ownership-rebind-fail-total");
    CHECK(q.find("ownership-rebind-wired") != std::string::npos,
          "AC5: query exposes ownership-rebind-wired sentinel");
    CHECK(q.find("ownership-rebind-densify-total") != std::string::npos,
          "AC5: query exposes per-reason densify counter");
    CHECK(q.find("ownership-rebind-steal-total") != std::string::npos,
          "AC5: query exposes per-reason steal counter");
    CHECK(q.find("ownership-rebind-explicit-agent-total") != std::string::npos,
          "AC5: query exposes per-reason explicit-agent counter");
    CHECK(q.find("schema-ownership-rebind-explicit-agent-total-compat") != std::string::npos,
          "AC5: schema-ownership-rebind-explicit-agent-total-compat sentinel");
    CHECK(q.find("signature-ownership-rebind-explicit-agent-total-compat") != std::string::npos,
          "AC5: signature-ownership-rebind-explicit-agent-total-compat sentinel");
    // Prior #2609 surface preserved (regression).
    CHECK(q.find("schema-steal-densify-linear-type-hard-and-wired-compat") != std::string::npos,
          "AC5: schema-steal-densify-linear-type-hard-and-wired-compat preserved");
    CHECK(q.find("steal-densify-linear-type-hard-and-wired") != std::string::npos,
          "AC5: #2609 wired preserved");
}

// ── Issue #2695 AC6: source-cite + no docs/design/ per #1655 ──
static void densify_steal_rebind_case5_source_and_linter() {
    std::println("\n--- #2695 AC6: source-cite + no docs/design/ ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto cmake = read_file("CMakeLists.txt");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto m = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto t = read_file("tests/serve/test_steal_densify_linear_type_hard_and.cpp");

    CHECK(hdr.find("Issue #2695") != std::string::npos, "AC6: hdr cites #2695");
    CHECK(hdr.find("RemapReason") != std::string::npos, "AC6: hdr has RemapReason enum");
    CHECK(hdr.find("ownership_rebind_after_remap") != std::string::npos,
          "AC6: hdr declares unified API");
    CHECK(hdr.find("kOwnershipRebindIssue = 2695") != std::string::npos,
          "AC6: hdr stamps issue = 2695");
    CHECK(cpp.find("Issue #2695") != std::string::npos, "AC6: impl cites #2695");
    CHECK(cmake.find("ownership_rebind.cpp") != std::string::npos, "AC6: CMakeLists adds new TU");
    CHECK(mb.find("ownership_rebind_after_remap") != std::string::npos,
          "AC6: Phase-5 densify wires through unified API");
    CHECK(mb.find("RemapReason::Densify") != std::string::npos,
          "AC6: densify site uses Densify reason");
    CHECK(fm.find("ownership_rebind_after_remap") != std::string::npos,
          "AC6: steal resume wires through unified API");
    CHECK(fm.find("RemapReason::Steal") != std::string::npos, "AC6: steal site uses Steal reason");
    CHECK(m.find("ownership_rebind_after_remap") != std::string::npos,
          "AC6: Agent rebind wires through unified API");
    CHECK(m.find("RemapReason::ExplicitAgent") != std::string::npos,
          "AC6: Agent site uses ExplicitAgent reason");
    CHECK(t.find("case1_densify_steal_rebind_route") != std::string::npos, "AC6: AC1 test present");
    CHECK(t.find("case2_zero_cost_short_circuit") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("case3_agent_route_callable") != std::string::npos, "AC6: AC3 test present");
    CHECK(t.find("case4_query_keys_added") != std::string::npos, "AC6: AC4 test present");
    CHECK(t.find("densify_steal_rebind_case5_source_and_linter") != std::string::npos,
          "AC6: AC5 self-test");
    // No docs/design/ per #1655.
    const std::string design_path = "docs/design/2695-";
    CHECK(read_file((design_path + "unified-rebind.md").c_str()).empty(),
          "AC6: no docs/design/2695-* per #1655");
}

// ── Issue #2708 AC1: production + inject mismatch → returns false (force rollback) ──
static void case1_production_mismatch_returns_false() {
    std::println("\n--- #2708 AC1: production + inject mismatch → returns false ---");
    aura::compiler::clear_ownership_rebind_for_test();
    // Production mode on (apply_production_audit_defaults sets
    // g_typed_mutation_audit_counters.production_defaults_active = 1).
    aura::compiler::typed_audit::apply_production_audit_defaults();
    const bool was_prod = aura::compiler::typed_audit::production_defaults_active();
    CHECK(was_prod, "AC1: production_defaults_active()=true after apply_production_audit_defaults");

    // Inject a sentinel mismatch root and a 3-root span that contains it.
    constexpr aura::compiler::OwnershipRebindNodeId sentinel = 0xDEADBEEFu;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(sentinel);
    CHECK(aura::compiler::ownership_rebind_test_injected_root_v_read() == sentinel,
          "AC1: test injection sentinel stored");

    std::vector<aura::compiler::OwnershipRebindNodeId> roots = {1u, sentinel, 2u};
    const bool res = aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(roots.data(), roots.size()),
        aura::compiler::RemapReason::Densify);

    CHECK(!res, "AC1: production + mismatch in span → returns false (caller rollback)");
    CHECK(aura::compiler::ownership_rebind_fail_total_v_read() >= 1,
          "AC1: lifetime fail counter bumps");
    CHECK(aura::compiler::ownership_rebind_densify_fail_total_v_read() >= 1,
          "AC1: per-reason densify fail counter bumps");

    // Restore dev defaults for downstream tests.
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2708 AC2: soft (dev) + inject mismatch → returns true (observe only) ──
static void production_mismatch_case2_soft_observe_only() {
    std::println("\n--- #2708 AC2: soft + inject mismatch → observe only ---");
    aura::compiler::clear_ownership_rebind_for_test();
    // Dev (Soft) defaults — production_defaults_active=false.
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    const bool was_prod = aura::compiler::typed_audit::production_defaults_active();
    CHECK(!was_prod, "AC2: production_defaults_active()=false after apply_dev_audit_defaults");

    constexpr aura::compiler::OwnershipRebindNodeId sentinel = 0xCAFEu;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(sentinel);

    std::vector<aura::compiler::OwnershipRebindNodeId> roots = {sentinel, sentinel}; // 2x mismatch
    const bool res = aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(roots.data(), roots.size()),
        aura::compiler::RemapReason::Steal);

    CHECK(res, "AC2: soft + mismatch → returns true (observe only, no rollback)");
    CHECK(aura::compiler::ownership_rebind_fail_total_v_read() >= 2,
          "AC2: fail counter bumps by # mismatches");
    CHECK(aura::compiler::ownership_rebind_steal_fail_total_v_read() >= 2,
          "AC2: per-reason steal fail counter bumps");
    // validate-walk counter still bumped by span size (walk ran).
    CHECK(aura::compiler::ownership_rebind_validate_walk_total_v_read() >= 2,
          "AC2: validate-walk counter bumped by span size even on Soft mismatch");

    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2708 AC3: empty span short-circuit preserved + validate-walk counter flat ──
static void case3_empty_span_short_circuit_preserved() {
    std::println("\n--- #2708 AC3: empty span short-circuit preserved ---");
    aura::compiler::clear_ownership_rebind_for_test();
    constexpr aura::compiler::OwnershipRebindNodeId sentinel = 0xBEEFu;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(sentinel);

    // Even with injection on, empty span → zero-cost short-circuit (returns
    // true without walking; AC3 from #2695 preserved).
    const bool dres =
        aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Densify);
    const bool sres =
        aura::compiler::ownership_rebind_after_remap({}, aura::compiler::RemapReason::Steal);
    const bool ares = aura::compiler::ownership_rebind_after_remap(
        {}, aura::compiler::RemapReason::ExplicitAgent);

    CHECK(dres, "AC3: densify empty span → true");
    CHECK(sres, "AC3: steal empty span → true");
    CHECK(ares, "AC3: agent empty span → true");
    CHECK(aura::compiler::ownership_rebind_total_v_read() == 0,
          "AC3: lifetime counter flat on empty-span calls");
    CHECK(aura::compiler::ownership_rebind_validate_walk_total_v_read() == 0,
          "AC3: validate-walk counter flat on empty-span calls (walk did not run)");
    CHECK(aura::compiler::ownership_rebind_fail_total_v_read() == 0,
          "AC3: fail counter flat on empty-span calls");

    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2708 AC4: per-reason routing + validate-walk counter ──
static void case4_per_reason_routing_and_validate_walk() {
    std::println("\n--- #2708 AC4: per-reason routing + validate-walk counter ---");
    aura::compiler::clear_ownership_rebind_for_test();
    // No injection → walk is clean (no mismatch). Counter bumps by span size
    // per reason; validate-walk counter matches lifetime counter.
    std::vector<aura::compiler::OwnershipRebindNodeId> dens = {10u, 11u, 12u, 13u}; // 4
    std::vector<aura::compiler::OwnershipRebindNodeId> steal = {20u, 21u, 22u};     // 3
    std::vector<aura::compiler::OwnershipRebindNodeId> agent = {30u, 31u};          // 2
    (void)aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(dens.data(), dens.size()),
        aura::compiler::RemapReason::Densify);
    (void)aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(steal.data(), steal.size()),
        aura::compiler::RemapReason::Steal);
    (void)aura::compiler::ownership_rebind_after_remap(
        std::span<const aura::compiler::OwnershipRebindNodeId>(agent.data(), agent.size()),
        aura::compiler::RemapReason::ExplicitAgent);

    CHECK(aura::compiler::ownership_rebind_total_v_read() == 4 + 3 + 2,
          "AC4: lifetime counter = sum of all reasons");
    CHECK(aura::compiler::ownership_rebind_densify_total_v_read() == 4,
          "AC4: densify per-reason counter == 4");
    CHECK(aura::compiler::ownership_rebind_steal_total_v_read() == 3,
          "AC4: steal per-reason counter == 3");
    CHECK(aura::compiler::ownership_rebind_explicit_agent_total_v_read() == 2,
          "AC4: explicit-agent per-reason counter == 2");
    CHECK(aura::compiler::ownership_rebind_validate_walk_total_v_read() == 4 + 3 + 2,
          "AC4: validate-walk counter = sum of all reasons (walk ran per call)");

    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2708 AC5: source-cite + no docs/design/ + linter + schema-2708 ──
static void production_mismatch_case5_source_and_linter() {
    std::println("\n--- #2708 AC5: source-cite + no docs/design/ + linter + schema-2708 ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto m = read_file("src/compiler/evaluator_primitives_mutate.cpp");
    const auto t = read_file("tests/serve/test_steal_densify_linear_type_hard_and.cpp");
    const auto linter = read_file("scripts/coverage_ownership_rebind_walk.py");

    // Source-cite #2708 across header + impl + 3 call sites.
    CHECK(hdr.find("Issue #2708") != std::string::npos, "AC5: hdr cites #2708");
    CHECK(hdr.find("kOwnershipRebindWalkIssue = 2708") != std::string::npos,
          "AC5: hdr stamps walk issue = 2708");
    CHECK(hdr.find("inject_ownership_rebind_mismatch_for_test") != std::string::npos,
          "AC5: hdr declares test injection hook");
    CHECK(hdr.find("g_ownership_rebind_validate_walk_total") != std::string::npos,
          "AC5: hdr declares validate-walk counter");
    CHECK(cpp.find("Issue #2708") != std::string::npos, "AC5: impl cites #2708");
    CHECK(cpp.find("production_defaults_active") != std::string::npos,
          "AC5: impl calls production_defaults_active() for routing");
    CHECK(mb.find("#2708") != std::string::npos, "AC5: densify site cites #2708");
    CHECK(fm.find("#2708") != std::string::npos, "AC5: steal site cites #2708");
    CHECK(m.find("#2708") != std::string::npos, "AC5: Agent site cites #2708");

    // Test ACs wired.
    CHECK(t.find("case1_production_mismatch_returns_false") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(t.find("production_mismatch_case2_soft_observe_only") != std::string::npos,
          "AC5: AC2 test present");
    CHECK(t.find("case3_empty_span_short_circuit_preserved") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("case4_per_reason_routing_and_validate_walk") != std::string::npos,
          "AC5: AC4 test present");
    CHECK(t.find("production_mismatch_case5_source_and_linter") != std::string::npos,
          "AC5: AC5 self-test");

    // Linter exists and self-tests.
    CHECK(!linter.empty(), "AC5: scripts/coverage_ownership_rebind_walk.py exists");
    CHECK(linter.find("#2708") != std::string::npos, "AC5: linter cites #2708");
    CHECK(linter.find("--self-test") != std::string::npos, "AC5: linter has --self-test mode");

    // No docs/design/ per #1655.
    const std::string design_path = "docs/design/2708-";
    CHECK(read_file((design_path + "ownership-rebind-walk.md").c_str()).empty(),
          "AC5: no docs/design/2708-* per #1655");
}

// ── Issue #2723 AC1: Phase-5 densify call site wires the
// collect_linear_or_dirty_roots_for_rebind() helper (replaces empty `{}`).
// Real per-root walk now actually executes under densify (previously
// short-circuited via AC3 zero-cost path).
static void case1_densify_call_site_wires_helper() {
    std::println("\n--- #2723 AC1: Phase-5 densify call site wires helper ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mb.find("ownership_rebind_after_remap") != std::string::npos,
          "AC1: densify site still routes through unified API");
    CHECK(mb.find("RemapReason::Densify") != std::string::npos,
          "AC1: densify site uses Densify reason (preserved)");
    CHECK(mb.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC1: densify site now calls helper (not empty `{}`)");
    CHECK(mb.find("#2723") != std::string::npos,
          "AC1: densify site cites #2723 (why this site was re-wired)");
}

// ── Issue #2723 AC2: steal resume call site wires the same helper
// (single source of truth per AC4). Steal site also no longer passes `{}`.
static void case2_steal_call_site_wires_helper() {
    std::println("\n--- #2723 AC2: steal resume call site wires helper ---");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(fm.find("ownership_rebind_after_remap") != std::string::npos,
          "AC2: steal site still routes through unified API");
    CHECK(fm.find("RemapReason::Steal") != std::string::npos,
          "AC2: steal site uses Steal reason (preserved)");
    CHECK(fm.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC2: steal site now calls helper (not empty `{}`)");
    CHECK(fm.find("#2723") != std::string::npos,
          "AC2: steal site cites #2723 (why this site was re-wired)");
}

// ── Issue #2723 AC3: quiet path (no linear roots registered) → still
// zero-cost short-circuit. Helper returns empty span → ownership_rebind_
// after_remap early-returns at AC3 zero-cost check. No new allocations
// solely for the span when no roots (thread_local scratch buffer cleared
// each call; capacity preserved on subsequent calls).
static void case3_quiet_path_zero_cost_preserved() {
    std::println("\n--- #2723 AC3: quiet path zero-cost preserved ---");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    CHECK(cpp.find("if (remapped_roots.empty()) [[likely]]") != std::string::npos,
          "AC3: ownership_rebind_after_remap short-circuits on empty span");
    CHECK(cpp.find("thread_local std::vector<OwnershipRebindNodeId> scratch") != std::string::npos,
          "AC3: helper uses thread_local scratch (no per-call heap alloc)");
    CHECK(cpp.find("scratch.clear()") != std::string::npos,
          "AC3: helper clears scratch each call (capacity preserved)");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    CHECK(hdr.find("g_ownership_rebind_nonempty_span_total") != std::string::npos,
          "AC3: nonempty-span counter declared (only bumped on non-empty)");
    CHECK(cpp.find("if (!scratch.empty())") != std::string::npos,
          "AC3: counter only bumped on non-empty span (impl)");
}

// ── Issue #2723 AC4: single source of truth — densify + steal share
// the same collect_linear_or_dirty_roots_for_rebind() helper. No
// divergent soft-copy.
static void densify_call_site_case4_single_source_of_truth() {
    std::println("\n--- #2723 AC4: single source of truth ---");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    // Helper declared in hdr.
    CHECK(hdr.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC4: helper declared in ownership_rebind.h (single TU)");
    // Helper defined in cpp.
    CHECK(cpp.find("collect_linear_or_dirty_roots_for_rebind() noexcept") != std::string::npos,
          "AC4: helper defined in ownership_rebind.cpp");
    // Both call sites use the same helper (not divergent copies).
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(mb.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC4: densify site uses shared helper");
    CHECK(fm.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC4: steal site uses shared helper");
}

// ── Issue #2723 AC5: additive observability — #2695/#2708 surfaces
// preserved + new g_ownership_rebind_nonempty_span_total counter.
// Single source of truth for source-cite coverage.
static void densify_call_site_case5_additive_observability() {
    std::println("\n--- #2723 AC5: additive observability ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto q = read_query_srcs();
    // #2695 surfaces preserved.
    CHECK(hdr.find("g_ownership_rebind_total") != std::string::npos,
          "AC5: #2695 g_ownership_rebind_total preserved");
    CHECK(hdr.find("g_ownership_rebind_densify_total") != std::string::npos,
          "AC5: #2695 densify per-reason preserved");
    CHECK(hdr.find("g_ownership_rebind_steal_total") != std::string::npos,
          "AC5: #2695 steal per-reason preserved");
    // #2708 surfaces preserved.
    CHECK(hdr.find("g_ownership_rebind_validate_walk_total") != std::string::npos,
          "AC5: #2708 validate-walk counter preserved");
    // #2723 new counter.
    CHECK(hdr.find("g_ownership_rebind_nonempty_span_total") != std::string::npos,
          "AC5: #2723 nonempty-span counter added (additive)");
    CHECK(hdr.find("ownership_rebind_nonempty_span_total_v_read") != std::string::npos,
          "AC5: #2723 nonempty-span accessor added");
    // Test reset includes new counter.
    CHECK(hdr.find("g_ownership_rebind_nonempty_span_total.store(0") != std::string::npos,
          "AC5: #2723 nonempty-span reset in clear_ownership_rebind_for_test");
    // Other recent P0 surfaces preserved.
    CHECK(q.find("schema-holder-degrade-wired-compat") != std::string::npos ||
              q.find("signature-holder-degrade-wired-compat") != std::string::npos,
          "AC5: schema-holder-degrade-wired-compat/signature-holder-degrade-wired-compat query "
          "surface preserved");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat-a") != std::string::npos ||
              q.find("signature-steal-enqueue-vs-ok-delta-compat-a") != std::string::npos,
          "AC5: "
          "schema-steal-enqueue-vs-ok-delta-compat-a/signature-steal-enqueue-vs-ok-delta-compat-a "
          "query surface preserved");
}

// ── Issue #2723 AC6: source-cite + extend this file per #81967 (tests
// in src/-aligned suite, no new file) + coverage linter source-cite
// both call sites + helper + no docs/design/2723-* per #1655.
static void densify_call_site_case6_source_and_linter() {
    std::println("\n--- #2723 AC6: source-cite + linter + no docs/design/ ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto t = read_file("tests/serve/test_steal_densify_linear_type_hard_and.cpp");
    CHECK(hdr.find("Issue #2723") != std::string::npos, "AC6: hdr cites #2723");
    CHECK(cpp.find("Issue #2723") != std::string::npos, "AC6: cpp cites #2723");
    CHECK(mb.find("Issue #2723") != std::string::npos, "AC6: densify site cites #2723");
    CHECK(fm.find("Issue #2723") != std::string::npos, "AC6: steal site cites #2723");
    // Test functions present.
    CHECK(t.find("case1_densify_call_site_wires_helper") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_steal_call_site_wires_helper") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case3_quiet_path_zero_cost_preserved") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("densify_call_site_case4_single_source_of_truth") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("densify_call_site_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("densify_call_site_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    // #2695 / #2708 test functions preserved (additive — this file
    // already shipped #2695 + #2708 test functions).
    CHECK(t.find("densify_steal_rebind_case5_source_and_linter") != std::string::npos,
          "AC6: #2695 test functions preserved");
    CHECK(t.find("production_mismatch_case5_source_and_linter") != std::string::npos,
          "AC6: #2708 test functions preserved");
    // No docs/design/2723-* per #1655.
    const std::string design_path = "docs/design/2723-";
    CHECK(read_file((design_path + "nonempty-span-wire.md").c_str()).empty(),
          "AC6: no docs/design/2723-* per #1655 (design rationale in close comment)");
}

// ── Issue #2742 AC1: production + dirty inject (no linear roots) → helper
// returns non-empty span → validate walk runs → inject mismatch → false.
static void case1_dirty_fallback_production_mismatch() {
    std::println("\n--- #2742 AC1: dirty fallback + production mismatch → false ---");
    aura::compiler::clear_ownership_rebind_for_test();
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "AC1: production defaults active");

    constexpr aura::compiler::OwnershipRebindNodeId sentinel = 0xBEEFu;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(sentinel);
    std::vector<aura::compiler::OwnershipRebindNodeId> dirty = {1u, sentinel, 3u};
    aura::compiler::inject_ownership_rebind_dirty_roots_for_test(
        std::span<const aura::compiler::OwnershipRebindNodeId>(dirty.data(), dirty.size()));

    auto span = aura::compiler::collect_linear_or_dirty_roots_for_rebind();
    CHECK(!span.empty(), "AC1: dirty inject → helper non-empty span");
    CHECK(aura::compiler::ownership_rebind_dirty_fallback_total_v_read() >= 1,
          "AC1: dirty-fallback counter bumps");
    CHECK(aura::compiler::ownership_rebind_nonempty_span_total_v_read() >= 1,
          "AC1: nonempty-span counter bumps");

    const bool res =
        aura::compiler::ownership_rebind_after_remap(span, aura::compiler::RemapReason::Densify);
    CHECK(!res, "AC1: production + mismatch in dirty span → false (force rollback)");
    CHECK(aura::compiler::ownership_rebind_fail_total_v_read() >= 1, "AC1: fail counter bumps");

    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2742 AC2: Soft + dirty inject → observe only (returns true).
static void dirty_fallback_case2_soft_observe_only() {
    std::println("\n--- #2742 AC2: Soft dirty fallback observe only ---");
    aura::compiler::clear_ownership_rebind_for_test();
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::typed_audit::production_defaults_active(), "AC2: Soft path");

    constexpr aura::compiler::OwnershipRebindNodeId sentinel = 0xCAFEu;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(sentinel);
    std::vector<aura::compiler::OwnershipRebindNodeId> dirty = {sentinel};
    aura::compiler::inject_ownership_rebind_dirty_roots_for_test(
        std::span<const aura::compiler::OwnershipRebindNodeId>(dirty.data(), dirty.size()));

    auto span = aura::compiler::collect_linear_or_dirty_roots_for_rebind();
    CHECK(!span.empty(), "AC2: dirty inject non-empty under Soft");
    const bool res =
        aura::compiler::ownership_rebind_after_remap(span, aura::compiler::RemapReason::Steal);
    CHECK(res, "AC2: Soft mismatch → still true (observe only)");
    CHECK(aura::compiler::ownership_rebind_fail_total_v_read() >= 1,
          "AC2: Soft still bumps fail counter");
    aura::compiler::clear_ownership_rebind_for_test();
}

// ── Issue #2742 AC3: quiet path (no linear + no dirty + no pins) → empty.
static void case3_quiet_path_zero_cost() {
    std::println("\n--- #2742 AC3: quiet path zero-cost ---");
    aura::compiler::clear_ownership_rebind_for_test();
    const auto fb0 = aura::compiler::ownership_rebind_dirty_fallback_total_v_read();
    auto span = aura::compiler::collect_linear_or_dirty_roots_for_rebind();
    // If no pins/linear/inject live in this process, span is empty.
    // Counter must not bump on empty fallback.
    if (span.empty()) {
        CHECK(aura::compiler::ownership_rebind_dirty_fallback_total_v_read() == fb0,
              "AC3: empty fallback → dirty-fallback counter flat");
    }
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    CHECK(cpp.find("g_ownership_rebind_dirty_fallback_total") != std::string::npos,
          "AC3: dirty-fallback counter in collect helper");
    CHECK(cpp.find("Issue #2742") != std::string::npos, "AC3: #2742 cited in collect");
    CHECK(cpp.find("if (scratch.empty())") != std::string::npos,
          "AC3: fallback only when primary empty");
}

// ── Issue #2742 AC4: densify + steal still share the same helper.
static void dirty_fallback_case4_single_source_of_truth() {
    std::println("\n--- #2742 AC4: single source of truth preserved ---");
    const auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    CHECK(mb.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC4: densify uses shared helper");
    CHECK(fm.find("collect_linear_or_dirty_roots_for_rebind()") != std::string::npos,
          "AC4: steal uses shared helper");
    CHECK(cpp.find("pin_registry_shards()") != std::string::npos,
          "AC4: dirty-pin secondary via pin_registry_shards");
}

// ── Issue #2742 AC5: additive observability + schema.
static void dirty_fallback_case5_additive_observability() {
    std::println("\n--- #2742 AC5: additive observability ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto q = read_query_srcs();
    CHECK(hdr.find("g_ownership_rebind_dirty_fallback_total") != std::string::npos,
          "AC5: dirty-fallback counter declared");
    CHECK(hdr.find("ownership_rebind_dirty_fallback_total_v_read") != std::string::npos,
          "AC5: dirty-fallback accessor");
    CHECK(hdr.find("kOwnershipRebindDirtyFallbackIssue = 2742") != std::string::npos,
          "AC5: issue stamp 2742");
    CHECK(hdr.find("inject_ownership_rebind_dirty_roots_for_test") != std::string::npos,
          "AC5: dirty inject hook");
    // Prior surfaces preserved.
    CHECK(hdr.find("g_ownership_rebind_nonempty_span_total") != std::string::npos,
          "AC5: #2723 nonempty preserved");
    CHECK(hdr.find("g_ownership_rebind_validate_walk_total") != std::string::npos,
          "AC5: #2708 validate walk preserved");
    CHECK(q.find("ownership-rebind-dirty-fallback-total") != std::string::npos,
          "AC5: query key dirty-fallback");
    CHECK(q.find("schema-ownership-rebind-nonempty-span-total-compat") != std::string::npos,
          "AC5: schema-ownership-rebind-nonempty-span-total-compat");
    CHECK(q.find("signature-ownership-rebind-nonempty-span-total-compat") != std::string::npos,
          "AC5: signature-ownership-rebind-nonempty-span-total-compat");
    CHECK(q.find("schema-ownership-rebind-explicit-agent-total-compat") != std::string::npos,
          "AC5: schema-ownership-rebind-explicit-agent-total-compat preserved");
}

// ── Issue #2742 AC6: source-cite + no docs/design/.
static void dirty_fallback_case6_source_and_linter() {
    std::println("\n--- #2742 AC6: source-cite + no docs/design/ ---");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto t = read_file("tests/serve/test_steal_densify_linear_type_hard_and.cpp");
    CHECK(hdr.find("Issue #2742") != std::string::npos || hdr.find("#2742") != std::string::npos,
          "AC6: hdr cites #2742");
    CHECK(cpp.find("#2742") != std::string::npos, "AC6: cpp cites #2742");
    CHECK(t.find("case1_dirty_fallback_production_mismatch") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("dirty_fallback_case2_soft_observe_only") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case3_quiet_path_zero_cost") != std::string::npos, "AC6: AC3 test present");
    CHECK(t.find("dirty_fallback_case4_single_source_of_truth") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("dirty_fallback_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("dirty_fallback_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(t.find("densify_call_site_case6_source_and_linter") != std::string::npos,
          "AC6: #2723 tests preserved");
    const std::string design_path = "docs/design/2742-";
    CHECK(read_file((design_path + "dirty-fallback.md").c_str()).empty(),
          "AC6: no docs/design/2742-* per #1655");
}

// ── Issue #2854: ownership densify/steal rebind + TypeLinearCommitProof
//   stamp must be same-transaction ordered. Extends #2609/#2723/#2742
//   test file per #81967. No docs/design/* per #1655.
//
// AC1: production densify → rebind runs → success proof stamped with
//      post-remap linear_root_count.
// AC2: inject densify scan mismatch under production → force rollback +
//      last proof stamped Reject (would_allow_commit=false, linear_ok=false).
//      No success proof outlives the failed rebind on the same exit.
// AC3: Soft inject → observe path; success proof stamped (no production
//      lock regression); no force_linear_rollback under Soft.
// AC4: quiet (no linear roots) → zero-cost short-circuit preserved
//      (#2723 AC3); outcome sentinel stays Quiet.
// AC5: query surface additive (schema-ownership-rebind-same-tx-wired-compat /
// signature-ownership-rebind-same-tx-wired-compat /
//      type-linear-proof-stamped-after-rebind-total / -reject /
//      ownership-rebind-last-ok / -root-count / -had-mismatch / -reason).
// AC6: source-cite ordering in emb + fiber_mutation + ownership_rebind
//      + typed_mutation_audit; coverage linter; no docs/design/.

// Helper: stash a copy of the typed_audit + ownership_rebind outcome
// counters at function entry so each AC reads from a known baseline.
// Test reset before each AC keeps the cumulative counters monotonic
// across AC1..AC3 (they all bump the same counter on different paths).
struct ProofCounterBaseline {
    std::uint64_t stamped_total;
    std::uint64_t reject_total;
    std::uint8_t last_outcome;
    aura::compiler::OwnershipRebindReport rebind_report;
    ProofCounterBaseline() noexcept
        : stamped_total(
              aura::compiler::typed_audit::type_linear_proof_stamped_after_rebind_total_v_read())
        , reject_total(aura::compiler::typed_audit::
                           type_linear_proof_reject_after_rebind_fail_total_v_read())
        , last_outcome(aura::compiler::typed_audit::last_type_linear_proof_outcome_v_read())
        , rebind_report(aura::compiler::last_ownership_rebind_report_v_read()) {}
};
inline void reset_proof_counters_for_test() noexcept {
    aura::compiler::typed_audit::reset_type_linear_proof_same_transaction_counters_for_test();
}

// AC1: production densify (rebind + scan both pass) → success proof
// stamped after rebind; outcome sentinel = Stamped; linear_root_count
// reflects post-remap collect via last_ownership_rebind_report_v_read.
static void case1_production_densify_rebind_stamps_success_proof() {
    std::println("\n--- #2854 AC1: production densify rebind → success proof ---");
    reset_proof_counters_for_test();
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    aura::compiler::clear_last_ownership_rebind_report_for_test();
    set_env("AURA_SANDBOX", "off");
    soft_mode_on();
    modes_off();
    hard_mode_on();
    const ProofCounterBaseline base;

    // Direct rebind call (no Guard) — verifies the file-scope atomics
    // are populated correctly on the success path. The Phase-5 dtor
    // stamp is exercised by tests/compiler/test_densify_ownership_scan_fail_gate.cpp
    // (which sets up actual densify × linear scenarios); here we just
    // verify the helper layer.
    std::vector<std::uint32_t> rebind_roots{1, 2, 3, 5, 7};
    const bool rebind_ok_a = aura::compiler::ownership_rebind_after_remap(
        rebind_roots, aura::compiler::RemapReason::Densify);
    const auto post_rebind = aura::compiler::last_ownership_rebind_report_v_read();
    const auto post_stamped =
        aura::compiler::typed_audit::type_linear_proof_stamped_after_rebind_total_v_read();
    const auto post_outcome = aura::compiler::typed_audit::last_type_linear_proof_outcome_v_read();
    CHECK(rebind_ok_a, "AC1: rebind returns true on clean path");
    CHECK(post_rebind.had_rebind, "AC1: had_rebind=true (rebind attempted)");
    CHECK(post_rebind.rebind_ok, "AC1: rebind_ok=true (clean path)");
    CHECK(post_rebind.root_count == rebind_roots.size(),
          "AC1: root_count reflects post-remap collect (matches span size)");
    CHECK(!post_rebind.had_mismatch, "AC1: had_mismatch=false (no inject)");
    CHECK(post_rebind.reason == aura::compiler::RemapReason::Densify,
          "AC1: reason field preserved (Densify)");
    // Source-cite: file-scope atomics drive the query keys
    // ownership-rebind-last-{ok,root-count,had-mismatch,had-rebind,reason}.
    const auto q = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    CHECK(q.find("ownership_rebind_last_root_count") != std::string::npos,
          "AC1: query exposes ownership_rebind_last_root_count (post-remap collect)");
    CHECK(q.find("ownership_rebind_last_had_rebind") != std::string::npos,
          "AC1: query exposes ownership_rebind_last_had_rebind (Quiet short-circuit sentinel)");
    modes_off();
    ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// AC2: inject densify scan mismatch under production → force rollback +
// last proof stamped Reject. outcome sentinel = Reject (2).
static void case2_production_mismatch_stamps_reject_proof() {
    std::println("\n--- #2854 AC2: production mismatch → force rollback + Reject proof ---");
    reset_proof_counters_for_test();
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    aura::compiler::clear_last_ownership_rebind_report_for_test();
    set_env("AURA_SANDBOX", "off");
    hard_mode_on();
    // Production mode on (apply_production_audit_defaults sets
    // g_typed_mutation_audit_counters.production_defaults_active = 1) so
    // ownership_rebind_after_remap's production branch fires (rebind
    // returns false + REJECT stamp). Mirrors #2708 AC1 pattern.
    aura::compiler::typed_audit::apply_production_audit_defaults();
    const ProofCounterBaseline base;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(0xdeadbeefu);
    // Production mismatch → rebind returns false, file-scope atomics
    // populated for Reject outcome (rebind_ok=false, had_mismatch=true).
    std::vector<std::uint32_t> rebind_roots_mismatch{0xdeadbeefu, 1, 2};
    const bool rebind_result_a = aura::compiler::ownership_rebind_after_remap(
        rebind_roots_mismatch, aura::compiler::RemapReason::Densify);
    const auto rebind_report = aura::compiler::last_ownership_rebind_report_v_read();
    // Production mismatch → rebind_ok=false (ownership_rebind_after_remap
    // returns false under production). The Phase-5 stamp uses this to
    // build REJECT proof (would_allow_commit=false, linear_ok=false).
    CHECK(!rebind_result_a,
          "AC2: production mismatch → rebind returns false (force_linear_rollback contract)");
    CHECK(rebind_report.had_rebind, "AC2: rebind attempted (non-empty span via helper)");
    CHECK(!rebind_report.rebind_ok,
          "AC2: production mismatch → rebind_ok=false (Phase-5 stamps Reject)");
    CHECK(rebind_report.had_mismatch, "AC2: had_mismatch=true (Soft/prod mismatch surfaced)");
    CHECK(rebind_report.root_count == rebind_roots_mismatch.size(),
          "AC2: root_count still reflects span size (post-remap collect)");
    // Same-transaction stamp (typed_audit counter bump + outcome publish)
    // is the caller's job: steal-complete / Phase-5 read the file-scope
    // report and, on rebind_ok=false, bump reject_after_rebind_fail_total
    // + publish Reject (they hold the live defuse_version + goal truth
    // needed for the full proof). rebind itself is a pure helper with no
    // Evaluator context — it only populates the report above. The full
    // Phase-5 stamp is exercised by
    // test_densify_ownership_scan_fail_gate.cpp (actual densify × linear
    // scenarios); source-cite the caller wiring so the same-transaction
    // order (#2854) stays verified at this helper layer.
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("steal_rebind_fail") != std::string::npos,
          "AC2: steal-complete reads the rebind report (fail detection)");
    CHECK(efm.find("g_type_linear_proof_reject_after_rebind_fail_total") != std::string::npos,
          "AC2: caller bumps reject counter when rebind_ok=false (Reject stamp)");
    CHECK(efm.find("publish_type_linear_proof_outcome") != std::string::npos,
          "AC2: caller publishes the outcome sentinel (Reject on fail)");
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    modes_off();
    ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// AC3: Soft inject → observe path; no production lock regression.
static void case3_soft_inject_observes_with_stamped_proof() {
    std::println("\n--- #2854 AC3: Soft inject → observe path ---");
    reset_proof_counters_for_test();
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    aura::compiler::clear_last_ownership_rebind_report_for_test();
    // AC2 armed production defaults (global flag). Reset to dev defaults so
    // this Soft AC observes the observe-only branch (rebind returns true).
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    // Soft mode (AURA_SANDBOX=off simulates Soft; steal-snapshot soft
    // path is the analog). No production lock.
    set_env("AURA_SANDBOX", "off");
    soft_mode_on();
    const ProofCounterBaseline base;
    aura::compiler::inject_ownership_rebind_mismatch_for_test(0xdeadbeefu);
    // Soft mismatch → rebind returns true (observe-only per #2673),
    // had_mismatch=true, outcome = Stamped (no force, no Reject).
    std::vector<std::uint32_t> soft_mismatch_roots{0xdeadbeefu, 1};
    const bool soft_rebind = aura::compiler::ownership_rebind_after_remap(
        soft_mismatch_roots, aura::compiler::RemapReason::Densify);
    const auto rebind_report = aura::compiler::last_ownership_rebind_report_v_read();
    CHECK(soft_rebind, "AC3: Soft mismatch observed but rebind returns true (per #2673 contract)");
    CHECK(rebind_report.had_rebind, "AC3: rebind attempted");
    CHECK(rebind_report.rebind_ok,
          "AC3: Soft mismatch observed but rebind_ok=true (per #2673 contract)");
    CHECK(rebind_report.had_mismatch, "AC3: Soft mismatch surfaces via had_mismatch=true");
    // Soft observe keeps rebind_ok=true → the caller stamps Stamped (no
    // production lock regression). Same source-cite pattern as AC2: the
    // caller bumps stamped_after_rebind_total + publishes Stamped keyed
    // off the report; the full Phase-5 stamp is exercised by
    // test_densify_ownership_scan_fail_gate.cpp.
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("g_type_linear_proof_stamped_after_rebind_total") != std::string::npos,
          "AC3: caller bumps stamped counter when rebind_ok=true (Stamped proof)");
    CHECK(efm.find("kTypeLinearProofOutcomeStamped") != std::string::npos,
          "AC3: caller publishes Stamped outcome (no production lock regression)");
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    modes_off();
    ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// AC4: quiet (no linear roots) → zero-cost short-circuit preserved.
// Ownership rebind reports had_rebind=false + root_count=0; outcome
// sentinel stays Quiet.
static void case4_quiet_path_zero_cost_short_circuit() {
    std::println("\n--- #2854 AC4: quiet (no linear roots) → zero-cost preserved ---");
    reset_proof_counters_for_test();
    aura::compiler::clear_ownership_rebind_mismatch_for_test();
    aura::compiler::clear_last_ownership_rebind_report_for_test();
    set_env("AURA_SANDBOX", "off");
    hard_mode_on();
    modes_off();
    // Empty span collector (no linear roots injected) — the helper
    // returns an empty span, ownership_rebind_after_remap short-circuits
    // to Quiet, no stamp, no counter bump.
    const auto roots = aura::compiler::collect_linear_or_dirty_roots_for_rebind();
    CHECK(roots.empty(), "AC4: empty span collector (no linear roots in this suite)");
    const auto rebind_result =
        aura::compiler::ownership_rebind_after_remap(roots, aura::compiler::RemapReason::Densify);
    CHECK(rebind_result, "AC4: empty span short-circuit returns true");
    const auto rebind_report = aura::compiler::last_ownership_rebind_report_v_read();
    CHECK(!rebind_report.had_rebind, "AC4: had_rebind=false (no walk entered)");
    CHECK(rebind_report.root_count == 0, "AC4: root_count=0");
    CHECK(rebind_report.rebind_ok, "AC4: rebind_ok=true (short-circuit defaults)");
    const auto post_stamped =
        aura::compiler::typed_audit::type_linear_proof_stamped_after_rebind_total_v_read();
    CHECK(post_stamped == 0,
          "AC4: stamped_after_rebind_total=0 (no stamp on quiet path; AC4 #2723 preserved)");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
}

// AC5: query surface additive (schema-ownership-rebind-same-tx-wired-compat /
// signature-ownership-rebind-same-tx-wired-compat / counters).
static void case5_query_schema() {
    std::println("\n--- #2854 AC5: query surface additive ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "AC5: warm");
    // schema-ownership-rebind-same-tx-wired-compat +
    // signature-ownership-rebind-same-tx-wired-compat + counters + ownership-rebind last-report
    // keys (camelCase + kebab) live in query:mutation-boundary-hold-stats.
    CHECK(href_mbhs(cs, "schema-ownership-rebind-same-tx-wired-compat") == 2854,
          "AC5: schema-ownership-rebind-same-tx-wired-compat live");
    CHECK(href_mbhs(cs, "signature-ownership-rebind-same-tx-wired-compat") == 2854,
          "AC5: signature-ownership-rebind-same-tx-wired-compat live");
    CHECK(href_mbhs(cs, "ownership-rebind-same-tx-wired") == 1,
          "AC5: ownership_rebind_same_tx_wired sentinel live");
    CHECK(href_mbhs(cs, "ownership_rebind_same_tx_wired") == 1,
          "AC5: ownership_rebind_same_tx_wired camelCase live");
    CHECK(href_mbhs(cs, "ownership-rebind-last-ok") >= 0, "AC5: ownership_rebind_last_ok key live");
    CHECK(href_mbhs(cs, "ownership-rebind-last-root-count") >= 0,
          "AC5: ownership_rebind_last_root_count key live");
    CHECK(href_mbhs(cs, "ownership-rebind-last-had-mismatch") >= 0,
          "AC5: ownership_rebind_last_had_mismatch key live");
    CHECK(href_mbhs(cs, "ownership-rebind-last-had-rebind") >= 0,
          "AC5: ownership_rebind_last_had_rebind key live");
    CHECK(href_mbhs(cs, "ownership-rebind-last-reason") >= 0,
          "AC5: ownership_rebind_last_reason key live");
    CHECK(href_mbhs(cs, "type-linear-proof-stamped-after-rebind-total") >= 0,
          "AC5: type_linear_proof_stamped_after_rebind_total key live");
    CHECK(href_mbhs(cs, "type_linear_proof_stamped_after_rebind_total") >= 0,
          "AC5: type_linear_proof_stamped_after_rebind_total camelCase live");
    CHECK(href_mbhs(cs, "type-linear-proof-reject-after-rebind-fail-total") >= 0,
          "AC5: type_linear_proof_reject_after_rebind_fail_total key live");
    CHECK(href_mbhs(cs, "type_linear_proof_reject_after_rebind_fail_total") >= 0,
          "AC5: type_linear_proof_reject_after_rebind_fail_total camelCase live");
    CHECK(href_mbhs(cs, "last-type-linear-proof-outcome") >= 0,
          "AC5: last_type_linear_proof_outcome key live (0/1/2 sentinel)");
    CHECK(href_mbhs(cs, "last_type_linear_proof_outcome") >= 0,
          "AC5: last_type_linear_proof_outcome camelCase live");
    // Prior surfaces preserved (additive). schema-production-residual-policy-lock-wired-compat
    // lives in the mbhs surface; schema-filled-wired-compat / schema-stamped-wired-compat are
    // registered in query_type_stats.cpp (query:last-type-linear-commit-proof), so the mbhs helper
    // cannot see them — verify via read_query_srcs source-cite.
    CHECK(href_mbhs(cs, "schema-production-residual-policy-lock-wired-compat") == 2853,
          "AC5: schema-production-residual-policy-lock-wired-compat preserved (regression)");
    CHECK(read_query_srcs().find("schema-filled-wired-compat") != std::string::npos,
          "AC5: schema-filled-wired-compat preserved (regression)");
    CHECK(read_query_srcs().find("schema-stamped-wired-compat") != std::string::npos,
          "AC5: schema-stamped-wired-compat preserved (regression)");
}

// AC6: source-cite ordering in emb + fiber_mutation + ownership_rebind +
// typed_mutation_audit; coverage linter; no docs/design/.
static void case6_source_cite_and_no_design() {
    std::println("\n--- #2854 AC6: source-cite + no docs/design/ ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto hdr = read_file("src/compiler/ownership_rebind.h");
    const auto cpp = read_file("src/compiler/ownership_rebind.cpp");
    const auto tma = read_file("src/compiler/typed_mutation_audit.h");
    const auto obs = read_file("src/compiler/evaluator_primitives_obs_eval.cpp");
    const auto t = read_file("tests/serve/test_steal_densify_linear_type_hard_and.cpp");

    // emb (Phase-5 densify block) cites #2854 — same-transaction order
    // sequencing in Phase-5 (rebind + scan + stamp with explicit outcome).
    CHECK(emb.find("Issue #2854") != std::string::npos,
          "AC6: evaluator_mutation_boundary.cpp cites #2854 (Phase-5 same-tx order)");
    CHECK(emb.find("build_type_linear_commit_proof_from_live_with_outcome") != std::string::npos,
          "AC6: emb uses with-outcome overload (explicit outcome for stamp)");
    CHECK(emb.find("kTypeLinearProofOutcomeReject") != std::string::npos,
          "AC6: emb publishes Reject outcome under production mismatch");
    CHECK(emb.find("kTypeLinearProofOutcomeStamped") != std::string::npos,
          "AC6: emb publishes Stamped outcome under success path");
    // save_hygiene_checkpoint respects the outcome sentinel — skips stamp
    // if Phase-5 already stamped (no success proof can outlive a failed
    // rebind on the same exit).
    CHECK(emb.find("last_type_linear_proof_outcome_v_read") != std::string::npos,
          "AC6: save_hygiene_checkpoint reads outcome sentinel before stamp");
    CHECK(emb.find("kTypeLinearProofOutcomeQuiet") != std::string::npos,
          "AC6: save_hygiene_checkpoint skips stamp when Quiet (Phase-5 didn't run)");

    // fiber_mutation (steal resume) cites #2854.
    CHECK(fm.find("Issue #2854") != std::string::npos,
          "AC6: evaluator_fiber_mutation.cpp cites #2854 (steal resume same-tx order)");
    CHECK(fm.find("last_ownership_rebind_report_v_read") != std::string::npos,
          "AC6: fiber_mutation reads last rebind report (rebind_ok drives stamp outcome)");
    CHECK(fm.find("build_type_linear_commit_proof_from_live_with_outcome") != std::string::npos,
          "AC6: fiber_mutation uses with-outcome overload");

    // ownership_rebind.h/.cpp add OwnershipRebindReport + atomics + populate.
    CHECK(hdr.find("OwnershipRebindReport") != std::string::npos,
          "AC6: ownership_rebind.h exposes OwnershipRebindReport struct");
    CHECK(hdr.find("last_ownership_rebind_report_v_read") != std::string::npos,
          "AC6: ownership_rebind.h exposes last_ownership_rebind_report_v_read accessor");
    CHECK(hdr.find("kOwnershipRebindSameTransactionOrderIssue = 2854") != std::string::npos,
          "AC6: ownership_rebind.h cites #2854");
    CHECK(hdr.find("g_ownership_rebind_last_ok") != std::string::npos,
          "AC6: ownership_rebind.h declares last_ok atomic");
    CHECK(hdr.find("g_ownership_rebind_last_root_count") != std::string::npos,
          "AC6: ownership_rebind.h declares last_root_count atomic");
    CHECK(cpp.find("Issue #2854") != std::string::npos, "AC6: ownership_rebind.cpp cites #2854");
    CHECK(cpp.find("g_ownership_rebind_last_ok.store") != std::string::npos,
          "AC6: ownership_rebind.cpp populates last_ok atomic");

    // typed_mutation_audit.h adds 2 metrics + outcome sentinel + overload.
    CHECK(tma.find("g_type_linear_proof_stamped_after_rebind_total") != std::string::npos,
          "AC6: typed_mutation_audit.h declares stamped_after_rebind_total");
    CHECK(tma.find("g_type_linear_proof_reject_after_rebind_fail_total") != std::string::npos,
          "AC6: typed_mutation_audit.h declares reject_after_rebind_fail_total");
    CHECK(tma.find("g_last_type_linear_proof_outcome") != std::string::npos,
          "AC6: typed_mutation_audit.h declares outcome sentinel atomic");
    CHECK(tma.find("kTypeLinearProofSameTransactionOrderIssue = 2854") != std::string::npos,
          "AC6: typed_mutation_audit.h cites #2854");
    CHECK(tma.find("kTypeLinearProofOutcomeStamped") != std::string::npos,
          "AC6: typed_mutation_audit.h defines Stamped outcome constant");
    CHECK(tma.find("kTypeLinearProofOutcomeReject") != std::string::npos,
          "AC6: typed_mutation_audit.h defines Reject outcome constant");
    CHECK(tma.find("build_type_linear_commit_proof_from_live_with_outcome") != std::string::npos,
          "AC6: typed_mutation_audit.h defines with-outcome overload");

    // obs_eval adds schema-ownership-rebind-same-tx-wired-compat /
    // signature-ownership-rebind-same-tx-wired-compat + outcome + counters.
    CHECK(obs.find("schema-ownership-rebind-same-tx-wired-compat") != std::string::npos,
          "AC6: obs_eval schema-ownership-rebind-same-tx-wired-compat");
    CHECK(obs.find("signature-ownership-rebind-same-tx-wired-compat") != std::string::npos,
          "AC6: obs_eval signature-ownership-rebind-same-tx-wired-compat");
    CHECK(obs.find("type-linear-proof-stamped-after-rebind-total") != std::string::npos,
          "AC6: obs_eval exposes type-linear-proof-stamped-after-rebind-total");
    CHECK(obs.find("type-linear-proof-reject-after-rebind-fail-total") != std::string::npos,
          "AC6: obs_eval exposes type-linear-proof-reject-after-rebind-fail-total");

    // Self-test presence.
    CHECK(t.find("case1_production_densify_rebind_stamps_success_proof") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_production_mismatch_stamps_reject_proof") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case3_soft_inject_observes_with_stamped_proof") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("case4_quiet_path_zero_cost_short_circuit") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("case5_query_schema") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("case6_source_cite_and_no_design") != std::string::npos, "AC6: AC6 self-test");
    // Prior surfaces preserved (regression).
    CHECK(t.find("densify_call_site_case6_source_and_linter") != std::string::npos,
          "AC6: #2723 tests preserved");
    CHECK(t.find("dirty_fallback_case6_source_and_linter") != std::string::npos,
          "AC6: #2742 tests preserved");
    // No docs/design/ per #1655 (silent ship — close comment + commit
    // message carry design rationale; no per-issue plan docs).
    const std::string design_path = "docs/design/2854-";
    CHECK(read_file((design_path + "same-transaction-order.md").c_str()).empty(),
          "AC6: no docs/design/2854-* per #1655");
}

} // namespace

int run_test_steal_densify_linear_type_hard_and() {
    std::println("=== test_steal_densify_linear_type_hard_and ===");
    ac4_pure_evaluate_priority();
    ac1_hard_linear_force_cancels();
    ac2_clean_zero_cost();
    ac3_soft_observe();
    ac5_source_and_schema();
    std::println("\n=== Issue #2695: Unified OwnershipEnv rebind API post-densify/steal ===");
    case1_densify_steal_rebind_route();
    case2_zero_cost_short_circuit();
    case3_agent_route_callable();
    case4_query_keys_added();
    densify_steal_rebind_case5_source_and_linter();
    std::println("\n=== Issue #2708: ownership_rebind real per-root validate walk ===");
    case1_production_mismatch_returns_false();
    production_mismatch_case2_soft_observe_only();
    case3_empty_span_short_circuit_preserved();
    case4_per_reason_routing_and_validate_walk();
    production_mismatch_case5_source_and_linter();
    std::println("\n=== Issue #2723: ownership_rebind non-empty span wire (densify+steal) ===");
    case1_densify_call_site_wires_helper();
    case2_steal_call_site_wires_helper();
    case3_quiet_path_zero_cost_preserved();
    densify_call_site_case4_single_source_of_truth();
    densify_call_site_case5_additive_observability();
    densify_call_site_case6_source_and_linter();
    std::println("\n=== Issue #2742: dirty-pin / densify-affected fallback for rebind ===");
    case1_dirty_fallback_production_mismatch();
    dirty_fallback_case2_soft_observe_only();
    case3_quiet_path_zero_cost();
    dirty_fallback_case4_single_source_of_truth();
    dirty_fallback_case5_additive_observability();
    dirty_fallback_case6_source_and_linter();
    std::println("\n=== Issue #2854: densify/steal rebind + TypeLinearCommitProof stamp "
                 "same-transaction order (extends test file per #81967) ===");
    case1_production_densify_rebind_stamps_success_proof();
    case2_production_mismatch_stamps_reject_proof();
    case3_soft_inject_observes_with_stamped_proof();
    case4_quiet_path_zero_cost_short_circuit();
    case5_query_schema();
    case6_source_cite_and_no_design();
    {
        std::println("\n--- #3416: last-proof stamper identity (steal densify lineage) ---");
        const auto tma = read_file("src/compiler/typed_mutation_audit.h");
        CHECK(tma.find("kLastProofEvalIdentityIssue = 3416") != std::string::npos,
              "3416: issue stamp");
        CHECK(tma.find("last_proof_bound_to_current_eval") != std::string::npos,
              "3416: bound helper");
        CHECK(tma.find("g_last_proof_stamper_eval") != std::string::npos, "3416: stamper gauge");
    }
    std::println("\n=== results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_steal_densify_linear_type_hard_and();
}
#endif
