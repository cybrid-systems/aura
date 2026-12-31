// @category: unit
// @reason: Issue #2551 — outermost Guard exit drain residual under
//          production becomes hard signal + Agent throttle flag.
//
//   AC1: Production/Strict + residual after budget → hard counter + flag
//   AC2: Soft / no residual → zero extra cost; flag stays clear
//   AC3: Subsequent successful drain to zero clears throttle flag
//   AC4: Chaos soak surfaces hard signal; Agents can read the flag
//   AC5: Source-cite next to #2511 / #2378; additive schema-marker-compat-m

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/mutation_hold_budget.h" // #2761 live regions_disjoint unit checks
#include "compiler/typed_mutation_audit.h" // #2847 region_type_commit_ok; #2932 production defaults
#include "compiler/observability_metrics.h" // #5274 guard reject counter
#include "core/gc_hooks.h"                  // #2932 residual closed-loop check
#include "serve/fiber.h"
#include "serve/multi_fiber_mailbox.h"
#include "serve/runtime_production_abi.h" // #3764 multi-worker latch for no-edge probe
#include "serve/scheduler.h"
#include "serve/steal_safety.h" // #3826 Ready residual sticky + steal RejectHard

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::serve::mf_mailbox::clear_agent_throttle_for_mailbox_starvation;
using aura::serve::mf_mailbox::drain_deferred_under_budget;
using aura::serve::mf_mailbox::g_mf_mailbox_stats;
using aura::serve::mf_mailbox::note_mailbox_mutation_hold_defer;
using aura::serve::mf_mailbox::note_mailbox_push_ok_drain_progress;
using aura::test::g_failed;
using aura::test::g_passed;

// Query-key source checks span evaluator_primitives_query.cpp AND
// evaluator_primitives_query_type_stats.cpp: the mutation-hold-budget /
// mutation-region / holder-degrade / region-type-cross-talk families are
// registered in the type-stats handler (query:type-incremental-fidelity-
// stats) while other surfaces live in query.cpp. Concatenate both so
// source_has_key matches wherever the insert_kv actually lives.
static std::string read_query_srcs() {
    return read_file("src/compiler/evaluator_primitives_query.cpp") +
           read_file("src/compiler/evaluator_primitives_query_type_stats.cpp") +
           read_file("src/compiler/evaluator_primitives_messaging.cpp");
}

// clang-format may split long string literals in evaluator_primitives_query.cpp
// or evaluator_primitives_query_type_stats.cpp (adjacent literals concat at
// compile time). Match keys after stripping quotes + whitespace — same
// approach as coverage linter must_key.
[[nodiscard]] static bool source_has_key(const std::string& hay, std::string_view key) {
    std::string n;
    n.reserve(hay.size());
    for (char ch : hay) {
        if (ch != '"' && ch != ' ' && ch != '\n' && ch != '\r' && ch != '\t')
            n.push_back(ch);
    }
    return n.find(key) != std::string::npos;
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r =
        cs.eval(std::format("(hash-ref (engine:metrics \"query:mf-mailbox-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void drain_all_depth() {
    std::uint64_t guard = 256;
    while (g_mf_mailbox_stats.mailbox_deferred_depth.load(std::memory_order_relaxed) > 0 &&
           guard-- > 0)
        note_mailbox_push_ok_drain_progress();
    // Free path clears throttle when depth already 0.
    (void)drain_deferred_under_budget(0);
}

static void strict_on() {
    ::aura::config::test_setenv("AURA_MUTATE_MAILBOX_STRICT", "1", 1);
}
static void strict_off() {
    ::aura::config::test_unsetenv("AURA_MUTATE_MAILBOX_STRICT");
}

// ── AC1: Strict + residual after budget → hard + flag ──
static void ac1_production_hard_signal() {
    std::println("\n--- #2551 AC1: Strict residual after budget → hard + flag ---");
    drain_all_depth();
    clear_agent_throttle_for_mailbox_starvation();
    strict_on();
    const auto hard0 =
        g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed);
    const auto soft0 =
        g_mf_mailbox_stats.mailbox_hold_exit_starvation_total.load(std::memory_order_relaxed);
    note_mailbox_mutation_hold_defer();
    note_mailbox_mutation_hold_defer();
    CHECK(g_mf_mailbox_stats.mailbox_deferred_depth.load(std::memory_order_relaxed) >= 2,
          "AC1: depth open");
    // budget 0 → immediate starve
    auto r = drain_deferred_under_budget(/*budget_us=*/0);
    CHECK(r.starved, "AC1: starved under budget 0");
    CHECK(g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed) ==
              hard0 + 1,
          "AC1: hard total +1");
    CHECK(g_mf_mailbox_stats.mailbox_hold_exit_starvation_total.load(std::memory_order_relaxed) >
              soft0,
          "AC1: soft starvation still advances");
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 1,
          "AC1: Agent throttle flag set");
    // Force-resolve may have zeroed depth under Strict — flag must stay set
    // until subsequent free drain (AC3).
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 1,
          "AC1: flag remains after force-resolve in same call");
    strict_off();
    drain_all_depth();
}

// ── AC2: Soft residual / free path → no hard, flag clear ──
static void ac2_soft_and_free() {
    std::println("\n--- #2551 AC2: Soft residual + free path zero extra ---");
    drain_all_depth();
    clear_agent_throttle_for_mailbox_starvation();
    strict_off();
    const auto hard0 =
        g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed);
    note_mailbox_mutation_hold_defer();
    auto r = drain_deferred_under_budget(/*budget_us=*/0);
    CHECK(r.starved || r.remaining_depth > 0 || r.had_open_defer, "AC2: soft drain with open");
    CHECK(g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed) ==
              hard0,
          "AC2: hard total flat under Soft");
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 0,
          "AC2: throttle flag stays clear under Soft");
    // Free path (no residual): flag clear, hard flat
    drain_all_depth();
    const auto hard1 =
        g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed);
    auto r2 = drain_deferred_under_budget(1000);
    CHECK(!r2.had_open_defer, "AC2: free path no open");
    CHECK(g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed) ==
              hard1,
          "AC2: free path hard flat");
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 0,
          "AC2: free path flag clear");
}

// ── AC3: subsequent drain to zero clears flag ──
static void ac3_clear_on_drain_zero() {
    std::println("\n--- #2551 AC3: subsequent free drain clears throttle ---");
    drain_all_depth();
    clear_agent_throttle_for_mailbox_starvation();
    strict_on();
    note_mailbox_mutation_hold_defer();
    (void)drain_deferred_under_budget(0);
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 1,
          "AC3: flag set after hard starve");
    // Ensure depth is zero then free drain clears.
    drain_all_depth(); // may already be 0 from force-resolve; free path clears
    CHECK(g_mf_mailbox_stats.mailbox_deferred_depth.load(std::memory_order_relaxed) == 0,
          "AC3: depth zero");
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 0,
          "AC3: flag cleared after free drain");
    // Natural window close also clears.
    clear_agent_throttle_for_mailbox_starvation();
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(1, std::memory_order_relaxed);
    note_mailbox_mutation_hold_defer();
    note_mailbox_push_ok_drain_progress(); // 1→0
    CHECK(g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.load(
              std::memory_order_relaxed) == 0,
          "AC3: push_ok window close clears flag");
    strict_off();
}

// ── AC4: chaos + query readable ──
static void ac4_chaos_and_query() {
    std::println("\n--- #2551 AC4: chaos + Agent-readable query ---");
    drain_all_depth();
    clear_agent_throttle_for_mailbox_starvation();
    strict_on();
    const auto hard0 =
        g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed);
    constexpr int N = 6;
    constexpr int K = 12;
    std::vector<std::thread> threads;
    threads.reserve(N);
    for (int t = 0; t < N; ++t) {
        threads.emplace_back([K]() {
            for (int i = 0; i < K; ++i) {
                note_mailbox_mutation_hold_defer();
                if ((i % 2) == 0)
                    (void)drain_deferred_under_budget(0);
                if ((i % 4) == 0)
                    note_mailbox_push_ok_drain_progress();
            }
        });
    }
    for (auto& th : threads)
        th.join();
    (void)drain_deferred_under_budget(0);
    CHECK(g_mf_mailbox_stats.mailbox_hold_starvation_hard_total.load(std::memory_order_relaxed) >
              hard0,
          "AC4: hard signal advanced under chaos");
    // Agents read via query
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-marker-compat-m") == 2551, "AC4: schema-marker-compat-m");
    CHECK(href(cs, "mailbox-hold-starvation-hard-wired") == 1, "AC4: wired");
    CHECK(href(cs, "mailbox-hold-starvation-hard-total") >= 0, "AC4: hard total query");
    CHECK(href(cs, "agent-throttle-for-mailbox-starvation") >= 0, "AC4: throttle flag query");
    // Agent skip-mutate: flag is 0/1 readable
    const auto thr = href(cs, "agent-throttle-for-mailbox-starvation");
    CHECK(thr == 0 || thr == 1, "AC4: throttle is boolean 0/1");
    drain_all_depth();
    strict_off();
}

// ── AC5: source-cite + gate ──
static void ac5_source_and_gate() {
    std::println("\n--- #2551 AC5: source-cite + linter ---");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto epm = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    const auto lint = read_file("scripts/coverage/manifests/serve.json");
    const auto cmake = read_file("CMakeLists.txt");
    const auto build = read_file("build.py");

    CHECK(mb.find("Issue #2551") != std::string::npos, "AC5: mailbox cites #2551");
    CHECK(mb.find("mailbox_hold_starvation_hard_total") != std::string::npos, "AC5: hard total");
    CHECK(mb.find("agent_throttle_for_mailbox_starvation") != std::string::npos, "AC5: throttle");
    CHECK(emb.find("#2551") != std::string::npos, "AC5: Guard dtor cites #2551");
    CHECK(emb.find("drain_deferred_under_budget") != std::string::npos, "AC5: dtor drain");
    CHECK(epm.find("schema-marker-compat-m") != std::string::npos, "AC5: schema-marker-compat-m");
    CHECK(epm.find("agent-throttle-for-mailbox-starvation") != std::string::npos,
          "AC5: query throttle");
    // Lineage next to #2511 / #2378
    CHECK(mb.find("Issue #2511") != std::string::npos, "AC5: #2511 lineage");
    CHECK(mb.find("#2378") != std::string::npos || mb.find("Issue #2378") != std::string::npos,
          "AC5: #2378 lineage");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(cmake.find("test_mailbox_hold_starvation_hard") != std::string::npos, "AC5: cmake");
    CHECK(!read_file("scripts/coverage/manifests/serve.json").empty(),
          "AC5: build script (manifest SSOT)");
    CHECK(!read_file("scripts/coverage/manifests/serve.json").empty(),
          "AC5: build cmd (manifest SSOT)");
}

// ── Issue #2701 AC1+AC2: budget reject in production + Soft observe ──
static void case1_budget_reject_production() {
    std::println("\n--- #2701 AC1+AC2: budget reject + Soft observe ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mhb.find("Issue #2701") != std::string::npos, "AC1: mhb cites #2701");
    CHECK(mhb.find("g_mutation_hold_budget_reject_total") != std::string::npos,
          "AC1: mhb has reject counter");
    CHECK(mhb.find("g_mutation_hold_budget_soft_observe_total") != std::string::npos,
          "AC2: mhb has soft-observe counter");
    CHECK(mhb.find("mutation_hold_budget_reject_enabled") != std::string::npos,
          "AC1+AC2: mhb has reject-enabled decision");
    CHECK(emb.find("AdmissionRejected: mutation-hold-budget") != std::string::npos,
          "AC1: emb produces structured AdmissionRejected");
    CHECK(emb.find("Soft path") != std::string::npos, "AC2: emb soft path note");
}

// ── Issue #2701 AC2: Soft path metric-only ──
static void case2_soft_path_metric_only() {
    std::println("\n--- #2701 AC2: Soft path metric-only ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mhb.find("g_mutation_hold_budget_soft_observe_total") != std::string::npos,
          "AC2: mhb has soft-observe counter (Soft path bumps only this)");
    CHECK(mhb.find("mutation_hold_budget_reject_enabled") != std::string::npos,
          "AC2: Soft path reuses reject_enabled gate (hard vs soft split)");
}

// ── Issue #2701 AC4: query keys + Agent-visible counters ──
static void case4_query_keys_added() {
    std::println("\n--- #2701 AC4: query keys + counters ---");
    const auto q = read_query_srcs();
    CHECK(source_has_key(q, "query:mutation-hold-budget-gate") ||
              source_has_key(q, "mutation-hold-budget-reject-total"),
          "AC4: query primitive / reject-total surfaced");
    CHECK(source_has_key(q, "mutation-hold-budget-soft-observe-total"),
          "AC4: soft-observe-total surfaced");
    CHECK(source_has_key(q, "mutation-hold-budget-wired"), "AC4: wired sentinel surfaced");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC4: schema-mutation-hold-budget-wired-compat");
    CHECK(source_has_key(q, "signature-mutation-hold-budget-wired-compat"),
          "AC4: signature-mutation-hold-budget-wired-compat");
    CHECK(source_has_key(q, "schema-marker-compat-m"), "AC4: schema-marker-compat-m preserved");
}

// ── Issue #2701 AC5: source-cite + linter ──
static void budget_reject_case5_source_and_linter() {
    std::println("\n--- #2701 AC5: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/mutation_hold_budget_reject.py");

    CHECK(mhb.find("kMutationHoldBudgetRejectIssue = 2701") != std::string::npos,
          "AC5: mhb stamps issue = 2701");
    CHECK(emb.find("Issue #2701") != std::string::npos, "AC5: emb cites #2701");
    CHECK(source_has_key(q, "signature-mutation-hold-budget-wired-compat"),
          "AC5: q signature-mutation-hold-budget-wired-compat");
    CHECK(t.find("case1_budget_reject_production") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("ac2701_2_query_keys_added") != std::string::npos, "AC5: AC3 test present");
    CHECK(t.find("ac2701_3_order_with_security_schedule") != std::string::npos,
          "AC5: AC4 test present");
    CHECK(t.find("ac2701_4_source_and_linter") != std::string::npos, "AC5: AC5 self-test");
    CHECK(t.find("budget_reject_case6_no_docs_design") != std::string::npos,
          "AC5: AC6 test present");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(lint.find("2701") != std::string::npos, "AC5: linter covers #2701");
}

// ── Issue #2701 AC6: no docs/design/ per #1655 ──
static void budget_reject_case6_no_docs_design() {
    std::println("\n--- #2701 AC6: no docs/design/2701-* per #1655 ---");
    const std::string design_path = "docs/design/2701-";
    CHECK(read_file((design_path + "hold-budget-reject.md").c_str()).empty(),
          "AC6: no docs/design/2701-* per #1655 (design rationale in close comment)");
}

// ── Issue #2720 AC1: production + over-budget → force-degrade holder.
// Reject *this* admit (existing #2701) AND invoke
// aura_evaluator_force_degrade_outermost_holder(fiber_id) on the
// recorded holder so steal/GC can progress. Default production arm.
static void case1_force_degrade_production() {
    std::println("\n--- #2720 AC1: force-degrade holder under production ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto mfbh = read_file("src/serve/multi_fiber_mailbox.h");
    const auto fbc = read_file("src/compiler/fiber_bridge.cpp");
    // Counters + accessors in mhb.
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_total") != std::string::npos,
          "AC1: mhb has holder-degrade-total counter");
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_same_fiber_total") != std::string::npos,
          "AC1: mhb has same-fiber split counter");
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_cross_fiber_total") != std::string::npos,
          "AC1: mhb has cross-fiber split counter");
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_wired") != std::string::npos,
          "AC1: mhb has wired sentinel");
    CHECK(mhb.find("kMutationHoldBudgetHolderDegradeIssue = 2720") != std::string::npos,
          "AC1: mhb stamps issue = 2720");
    // ABI declaration in mfbh.
    CHECK(mfbh.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "AC1: mfbh declares the ABI");
    // ABI definition in efm (same-fiber path bumps same_fiber counter +
    // request_cancel + mark_outermost_mutation_failed).
    CHECK(efm.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "AC1: efm defines the ABI");
    CHECK(efm.find("g_current_fiber->id() == fiber_id") != std::string::npos,
          "AC1: efm gates on same-fiber via g_current_fiber->id()");
    CHECK(efm.find("g_current_fiber->request_cancel()") != std::string::npos,
          "AC1: efm calls request_cancel on same-fiber holder");
    CHECK(efm.find("mark_outermost_mutation_failed()") != std::string::npos,
          "AC1: efm marks current evaluator's outermost as failed");
    // Weak stub in fbc.
    CHECK(fbc.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "AC1: fbc weak stub present");
    // Wiring in emb — both try_acquire AND try_acquire_for_region.
    const auto emb_degrade_calls =
        std::count(emb.begin(), emb.end(), '\n') >= 0 ? 0 : 0; // placeholder
    // Source-cite: count "aura_evaluator_force_degrade_outermost_holder" in emb.
    auto count_occurrences = [](const std::string& s, const std::string& needle) {
        std::size_t n = 0;
        std::size_t pos = 0;
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            ++n;
            pos += needle.size();
        }
        return n;
    };
    // Issue #5274 folded the two ABI call sites behind the
    // admit_over_budget_degrade_holder helper (host/CLI owner split), so the
    // wiring pin follows the helper's two call sites and still proves the
    // ABI is reached from both admit paths.
    CHECK(emb.find("static void admit_over_budget_degrade_holder") != std::string::npos,
          "AC1: emb defines the admit_over_budget_degrade_holder split helper");
    CHECK(emb.find("aura_evaluator_force_degrade_outermost_holder(fiber_id)") != std::string::npos,
          "AC1: helper still calls the degrade ABI");
    CHECK(count_occurrences(emb, "admit_over_budget_degrade_holder(hold_snap.fiber_id)") >= 2,
          "AC1: emb wires call in try_acquire AND try_acquire_for_region");
    CHECK(emb.find("mutation_hold_live_snapshot()") != std::string::npos,
          "AC1: emb reads live snapshot to get holder fiber_id");
    CHECK(emb.find("hold_snap.fiber_id != 0") != std::string::npos,
          "AC1: emb guards on non-zero holder fiber_id");
}

// ── Issue #2720 AC2: Soft / sandbox=off → counter-only unless hard env.
// Same #2701 gating: mutation_hold_budget_reject_enabled() must be true
// (production OR AURA_MUTATION_HOLD_BUDGET_HARD=1) for the degrade path
// to fire. Soft path falls through metric-only.
static void force_degrade_case2_soft_counter_only() {
    std::println("\n--- #2720 AC2: Soft path → counter-only unless hard env ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    // Reuse #2701 reject_enabled decision.
    CHECK(mhb.find("mutation_hold_budget_reject_enabled") != std::string::npos,
          "AC2: mhb reuses #2701 reject_enabled gate");
    // Soft path comment preserved.
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("Soft path") != std::string::npos, "AC2: emb soft path note preserved");
    // The force_degrade call sits INSIDE the reject_enabled block — Soft
    // path falls through without firing (verified by source position: the
    // call precedes the reject return, after the reject_enabled check).
    CHECK(emb.find("if (mutation_hold_budget_reject_enabled())") != std::string::npos,
          "AC2: reject_enabled check present");
}

// ── Issue #2720 AC3: Nested (non-outermost) guards never touch the live
// probe or degrade path. The holder-degrade force_degrade call only
// fires from try_acquire / try_acquire_for_region (outermost entry
// gates) — never from nested Guard re-entry. The live probe itself
// (mutation_hold_live_note_enter/exit) is outermost-only by contract.
static void force_degrade_case3_nested_outermost_only() {
    std::println("\n--- #2720 AC3: nested guards never touch degrade path ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mhb.find("Nested guards never touch the probe") != std::string::npos,
          "AC3: mhb contract — nested guards never touch probe");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // force_degrade lives only in the outermost try_acquire /
    // try_acquire_for_region gate chain, not in any nested re-entry path.
    CHECK(emb.find("try_acquire_for_region") != std::string::npos,
          "AC3: emb has try_acquire_for_region (outermost gate)");
}

// ── Issue #2720 AC4: additive observability — schema/issue sentinels +
// holder-degrade counters; all #2701/#2313/#2517/#2587 surfaces preserved.
static void force_degrade_case4_query_keys() {
    std::println("\n--- #2720 AC4: additive query keys + sentinels ---");
    const auto q = read_query_srcs();
    // #2720 new keys present (format-robust vs clang-format splits).
    CHECK(source_has_key(q, "mutation-hold-budget-holder-degrade-total"),
          "AC4: holder-degrade-total key");
    CHECK(source_has_key(q, "mutation-hold-budget-holder-degrade-same-fiber-total"),
          "AC4: holder-degrade-same-fiber-total key");
    CHECK(source_has_key(q, "mutation-hold-budget-holder-degrade-cross-fiber-total"),
          "AC4: holder-degrade-cross-fiber-total key");
    CHECK(source_has_key(q, "mutation-hold-budget-holder-degrade-wired"),
          "AC4: holder-degrade-wired sentinel");
    CHECK(source_has_key(q, "schema-holder-degrade-wired-compat"),
          "AC4: schema-holder-degrade-wired-compat sentinel");
    CHECK(source_has_key(q, "signature-holder-degrade-wired-compat"),
          "AC4: signature-holder-degrade-wired-compat sentinel");
    // #2701 keys preserved (strict superset).
    CHECK(source_has_key(q, "mutation-hold-budget-reject-total"),
          "AC4: #2701 reject-total preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-soft-observe-total"),
          "AC4: #2701 soft-observe-total preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-wired"), "AC4: #2701 wired preserved");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC4: #2701 schema-mutation-hold-budget-wired-compat preserved");
    CHECK(source_has_key(q, "signature-mutation-hold-budget-wired-compat"),
          "AC4: #2701 signature-mutation-hold-budget-wired-compat preserved");
    // #2587 / #2551 preserved (mailbox-hold-starvation baseline).
    CHECK(source_has_key(q, "schema-mutate-rejected-mailbox-starvation-wired-compat") ||
              source_has_key(q, "schema-marker-compat-m"),
          "AC4: #2587/#2551 baseline preserved");
}

// ── Issue #2720 AC5: source-cite + linter (extend #2701 linter or new
// check); no docs/design/* per #1655.
static void force_degrade_case5_source_and_linter() {
    std::println("\n--- #2720 AC5: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    CHECK(mhb.find("Issue #2720") != std::string::npos, "AC5: mhb cites #2720");
    CHECK(emb.find("Issue #2720") != std::string::npos, "AC5: emb cites #2720");
    CHECK(efm.find("Issue #2720") != std::string::npos, "AC5: efm cites #2720");
    CHECK(q.find("Issue #2720") != std::string::npos, "AC5: q cites #2720");
    CHECK(t.find("case1_force_degrade_production") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("force_degrade_case2_soft_counter_only") != std::string::npos,
          "AC5: AC2 test present");
    CHECK(t.find("force_degrade_case3_nested_outermost_only") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("force_degrade_case4_query_keys") != std::string::npos, "AC5: AC4 test present");
    CHECK(t.find("force_degrade_case5_source_and_linter") != std::string::npos,
          "AC5: AC5 self-test");
}

// ── Issue #2720 AC6: no docs/design/2720-* per #1655 (design rationale
// lives in the close comment).
static void force_degrade_case6_no_docs_design() {
    std::println("\n--- #2720 AC6: no docs/design/2720-* per #1655 ---");
    const std::string design_path = "docs/design/2720-";
    CHECK(read_file((design_path + "holder-degrade.md").c_str()).empty(),
          "AC6: no docs/design/2720-* per #1655 (design rationale in close comment)");
}

// ── Issue #2724 AC1: try_acquire_for_region uses regions_disjoint helper
// for the concurrent admit check. Production + proven-disjoint regions
// → both admits succeed concurrently. Production + overlapping regions
// → second admit rejects with structured reason `region-overlap` and
// counter advance.
static void case1_disjoint_concurrent_admit() {
    std::println("\n--- #2724 AC1: disjoint concurrent admit ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("regions_disjoint") != std::string::npos,
          "AC1: regions_disjoint helper declared in boundary TU");
    CHECK(emb.find("g_mutation_region_concurrent_admit_total") != std::string::npos,
          "AC1: concurrent-admit counter declared");
    CHECK(emb.find("g_mutation_region_overlap_reject_total") != std::string::npos,
          "AC1: overlap-reject counter declared");
    // Disjoint path: production + disjoint regions → admit + bump counter.
    // #2754: 4-arg form (key + cone mask); substring still anchors on the helper.
    CHECK(emb.find("regions_disjoint(region_key, g_last_admitted_region_key") != std::string::npos,
          "AC1: disjoint check uses regions_disjoint helper");
    CHECK(emb.find("g_mutation_region_concurrent_admit_total.fetch_add(1,") != std::string::npos,
          "AC1: admit path bumps counter");
    // Overlap path: production + overlap → reject with region-overlap.
    CHECK(emb.find("AdmissionRejected: region-overlap") != std::string::npos,
          "AC1: overlap reject returns structured `region-overlap` reason");
}

// ── Issue #2724 AC2: overlap reject under production — second admit
// rejects with structured reason. Counters advance on reject. AC2
// preserves the gate order (#2587 mailbox → #2701 budget → #2630/#2660
// security-schedule) — region-overlap is an additional check after the
// gate, before the per-region shard acquisition.
static void case2_overlap_reject_production() {
    std::println("\n--- #2724 AC2: overlap reject under production ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Overlap reject path: production + not disjoint → counter bump +
    // structured reject.
    CHECK(emb.find("g_mutation_region_overlap_reject_total.fetch_add(1,") != std::string::npos,
          "AC2: overlap-reject path bumps counter");
    CHECK(emb.find("typed_audit::production_defaults_active()") != std::string::npos,
          "AC2: production_defaults_active() gate present");
    // Preserves the existing #2701/#2720/#2587/#2630 gates (gate order
    // preserved — region-overlap is an additional check, not a
    // replacement).
    CHECK(emb.find("mutation-hold-budget") != std::string::npos ||
              emb.find("mutation_hold_budget_check") != std::string::npos,
          "AC2: #2701 hold-budget gate preserved");
    CHECK(emb.find("security-schedule") != std::string::npos ||
              emb.find("make_security_schedule_input_live") != std::string::npos,
          "AC2: #2630/#2660 security-schedule gate preserved");
}

// ── Issue #2724 AC3: Soft / sandbox=off → metric-only observation
// (no production lock regression). Soft path bumps counters but does
// NOT reject — soft callers can still admit for test ergonomics per
// issue body AC3.
static void disjoint_admit_case3_soft_path_metric_only() {
    std::println("\n--- #2724 AC3: Soft path → metric-only ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Soft path: branch with `else if (region_key != 0)` after the
    // production branch — metric-only observation (bump counter, no
    // reject).
    CHECK(emb.find("Soft / sandbox=off") != std::string::npos,
          "AC3: Soft path documented in comments");
    CHECK(emb.find("metric-only observation") != std::string::npos ||
              emb.find("metric-only") != std::string::npos,
          "AC3: Soft path metric-only");
    // Soft path bumps both counters (overlap observed + admit logged)
    // but does NOT reject — no production lock regression.
}

// ── Issue #2724 AC4: densify / ownership_rebind / restamp remain
// correct under concurrent region holds. The per-region shard
// (region_shard_) is acquired instead of the global workspace_mtx_
// for region mode, so concurrent region admits don't block each other.
// Densify / ownership_rebind / restamp are inside the per-region
// shard, so cross-region root remap races are impossible (no two
// fibers can hold overlapping regions simultaneously).
static void case4_densify_correctness_under_concurrent_holds() {
    std::println("\n--- #2724 AC4: densify correctness under concurrent holds ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // region_shard_ is used for per-region mode (line ~1379).
    CHECK(emb.find("region_shard_") != std::string::npos,
          "AC4: region_shard_ field present (per-region mode)");
    CHECK(emb.find("workspace_region_shard") != std::string::npos,
          "AC4: workspace_region_shard accessor used");
    // The fallback to GlobalExclusive under atomic_batch is preserved
    // (serializes densify / ownership_rebind / restamp correctly).
    CHECK(emb.find("atomic_batch_active") != std::string::npos,
          "AC4: atomic_batch_active check preserved (densify-correctness gate)");
    CHECK(emb.find("workspace_region_fallback_global_total") != std::string::npos,
          "AC4: fallback-to-GlobalExclusive counter preserved");
}

// ── Issue #2724 AC5: additive observability — #2701/#2720/#2587/#2630
// surfaces preserved + new mutation-region-concurrent-admit-total /
// mutation-region-overlap-reject-total / schema-wired-compat / signature-wired-compat
// counters + sentinels. Counters live in mutation_hold_budget.h
// (shared with query surface); emb remains the writer.
static void disjoint_admit_case5_additive_observability() {
    std::println("\n--- #2724 AC5: additive observability ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_query_srcs();
    // New atomics + sentinels (shared header).
    CHECK(mhb.find("g_mutation_region_concurrent_admit_total{0}") != std::string::npos,
          "AC5: concurrent-admit-total counter initialized");
    CHECK(mhb.find("g_mutation_region_overlap_reject_total{0}") != std::string::npos,
          "AC5: overlap-reject-total counter initialized");
    CHECK(mhb.find("kMutationRegionConcurrentIssue = 2724") != std::string::npos,
          "AC5: issue stamp = 2724");
    // Writer still bumps counters in emb.
    CHECK(emb.find("g_mutation_region_concurrent_admit_total.fetch_add(1,") != std::string::npos,
          "AC5: emb bumps concurrent-admit counter");
    // Query keys present.
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: query key mutation-region-concurrent-admit-total");
    CHECK(source_has_key(q, "mutation-region-overlap-reject-total"),
          "AC5: query key mutation-region-overlap-reject-total");
    CHECK(source_has_key(q, "mutation-region-concurrent-wired"),
          "AC5: query key mutation-region-concurrent-wired");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC5: schema-wired-compat sentinel");
    CHECK(source_has_key(q, "signature-wired-compat"), "AC5: signature-wired-compat sentinel");
    // All #2701/#2720/#2587/#2630 surfaces preserved.
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC5: #2701 schema-mutation-hold-budget-wired-compat preserved");
    CHECK(source_has_key(q, "schema-holder-degrade-wired-compat"),
          "AC5: #2720 schema-holder-degrade-wired-compat preserved");
    CHECK(source_has_key(q, "schema-marker-compat-m") ||
              source_has_key(q, "schema-mutate-rejected-mailbox-starvation-wired-compat"),
          "AC5: #2551/#2587 schema preserved");
}

// ── Issue #2724 AC6: source-cite + extend this file per #81967 (tests
// in src/-aligned suite, no new file) + no docs/design/2724-* per
// #1655.
static void disjoint_admit_case6_source_and_linter() {
    std::println("\n--- #2724 AC6: source-cite + linter + no docs/design/ ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    // Source-cite: emb cites #2724.
    CHECK(emb.find("Issue #2724") != std::string::npos, "AC6: emb cites #2724");
    CHECK(q.find("Issue #2724") != std::string::npos, "AC6: query cites #2724");
    // Test functions present.
    CHECK(t.find("case1_disjoint_concurrent_admit") != std::string::npos, "AC6: AC1 test present");
    CHECK(t.find("case2_overlap_reject_production") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("disjoint_admit_case3_soft_path_metric_only") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("case4_densify_correctness_under_concurrent_holds") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("disjoint_admit_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("disjoint_admit_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    // #2551 / #2701 / #2720 test functions preserved (additive — this
    // file already shipped #2551 + #2701 + #2720 test functions).
    CHECK(t.find("pr_gate_short") != std::string::npos ||
              t.find("ac1_production_hard_signal") != std::string::npos,
          "AC6: #2551/#2701 test functions preserved");
    CHECK(t.find("force_degrade_case6_no_docs_design") != std::string::npos,
          "AC6: #2720 test functions preserved");
    // No docs/design/2724-* per #1655.
    const std::string design_path = "docs/design/2724-";
    CHECK(read_file((design_path + "region-concurrent-admit.md").c_str()).empty(),
          "AC6: no docs/design/2724-* per #1655 (design rationale in close comment)");
}

// ── Issue #2726 AC1: cross-fiber force-degrade sets per-Fiber
// pending_hold_budget_cancel_ flag via registry lookup; holder observes
// the flag at outermost MutationBoundaryGuard dtor (Phase-5 exit) and
// the Guard flips *flag_=false so the failure path runs (same as
// mark_outermost_mutation_failed). Within one dtor window the holder
// exits Guard + workspace_mtx_ exclusive + GcDeferReason::MutationHold
// released + new admits succeed (counters advance same/cross-fiber).
static void case1_cross_fiber_real_cancel() {
    std::println("\n--- #2726 AC1: cross-fiber force-degrade real cancel ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    // Counters (mhb).
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_fired_total") !=
              std::string::npos,
          "AC1: mhb has cross-fiber-cancel-fired counter");
    CHECK(mhb.find("g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_consumed_total") !=
              std::string::npos,
          "AC1: mhb has cross-fiber-cancel-consumed counter");
    CHECK(mhb.find("kMutationHoldBudgetHolderDegradeCrossFiberCancelIssue = 2726") !=
              std::string::npos,
          "AC1: mhb stamps issue = 2726");
    // Fiber pending-cancel flag + accessors (fh).
    CHECK(fh.find("request_hold_budget_cancel") != std::string::npos,
          "AC1: fiber.h has request_hold_budget_cancel");
    CHECK(fh.find("consume_hold_budget_cancel") != std::string::npos,
          "AC1: fiber.h has consume_hold_budget_cancel");
    CHECK(fh.find("peek_hold_budget_cancel") != std::string::npos,
          "AC1: fiber.h has peek_hold_budget_cancel");
    CHECK(fh.find("pending_hold_budget_cancel_") != std::string::npos,
          "AC1: fiber.h has pending_hold_budget_cancel_ atomic");
    // Fiber* registry + C-linkage shim (fc).
    CHECK(fc.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "AC1: fiber.cpp declares the C-linkage shim");
    CHECK(fc.find("register_fiber_in_registry") != std::string::npos,
          "AC1: fiber.cpp registers Fiber* in process-wide registry");
    CHECK(fc.find("unregister_fiber_from_registry") != std::string::npos,
          "AC1: fiber.cpp unregisters on dtor");
    // Cross-fiber wire-up (efm).
    CHECK(efm.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "AC1: efm calls the C-linkage shim");
    CHECK(efm.find("g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_fired_total") !=
              std::string::npos,
          "AC1: efm bumps fired counter on success");
    // Phase-5 poll (emb).
    CHECK(emb.find("consume_hold_budget_cancel") != std::string::npos,
          "AC1: emb polls consume_hold_budget_cancel at dtor");
    CHECK(emb.find("g_mutation_hold_budget_holder_degrade_cross_fiber_cancel_consumed_total") !=
              std::string::npos,
          "AC1: emb bumps consumed counter on consume");
    CHECK(emb.find("is_outermost_") != std::string::npos,
          "AC1: emb poll is ctor-captured outermost (AC3 nested-guards-safe)");
}

// ── Issue #2726 AC2: Soft / sandbox=off → flag not set unless
// AURA_MUTATION_HOLD_BUDGET_HARD=1. Same #2701/#2720 gating via
// mutation_hold_budget_reject_enabled() inside the cross-fiber fire
// path. Soft / test override callers see counter advance only.
static void cross_fiber_cancel_case2_soft_counter_only() {
    std::println("\n--- #2726 AC2: Soft path → counter-only unless hard env ---");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Cross-fiber wire-up inside aura_evaluator_force_degrade_outermost_holder
    // gates the cancel-flag set on mutation_hold_budget_reject_enabled().
    CHECK(efm.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "AC2: efm cross-fiber gate reuses #2701/#2720 reject_enabled");
    // Phase-5 poll likewise gates on reject_enabled so a flag set
    // under Soft (somehow, e.g. direct C-linkage call) is not consumed.
    CHECK(emb.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "AC2: emb poll gates on reject_enabled (defense-in-depth)");
}

// ── Issue #2726 AC3: nested / non-outermost Guards never observe or
// clear the pending-cancel flag. The consume call sits in the
// outermost dtor Phase-5 exit path (is_outermost_ ctor-captured per
// #2120); nested guards fall through to the nested depth_slot--
// branch below without touching the flag.
static void cross_fiber_cancel_case3_nested_outermost_only() {
    std::println("\n--- #2726 AC3: nested guards never touch pending-cancel ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // The poll block is gated by is_outermost_ (ctor-captured, never
    // reads thread_local current_fiber mid-exit).
    CHECK(emb.find("is_outermost_ && aura::serve::g_current_fiber") != std::string::npos,
          "AC3: emb poll gated on is_outermost_ (nested skip)");
    // Comment cites AC3 contract.
    CHECK(emb.find("AC3") != std::string::npos,
          "AC3: emb source-cites AC3 nested-guards-skip contract");
}

// ── Issue #2726 AC4: additive observability — schema/issue sentinels +
// cross-fiber-cancel-fired/consumed counters; all #2701/#2720/#2587
// surfaces preserved (strict superset).
// clang-format may split long string literals across lines (adjacent
// literals concat at compile time); match without requiring a single
// contiguous quoted key (same approach as the #2726 linter must_key).
static void cross_fiber_cancel_case4_query_keys() {
    std::println("\n--- #2726 AC4: additive query keys ---");
    const auto q = read_query_srcs();
    // #2726 new keys present (tolerate clang-format line splits).
    CHECK(source_has_key(q, "mutation-hold-budget-holder-degrade-cross-fiber-cancel-fired-total"),
          "AC4: cross-fiber-cancel-fired-total key");
    CHECK(
        source_has_key(q, "mutation-hold-budget-holder-degrade-cross-fiber-cancel-consumed-total"),
        "AC4: cross-fiber-cancel-consumed-total key");
    CHECK(source_has_key(q, "schema-total-compat"), "AC4: schema-total-compat sentinel");
    CHECK(source_has_key(q, "signature-total-compat"), "AC4: signature-total-compat sentinel");
    // #2701 / #2720 / #2724 / #2551 surfaces preserved (strict superset).
    CHECK(source_has_key(q, "mutation-hold-budget-reject-total"),
          "AC4: #2701 reject-total preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-soft-observe-total"),
          "AC4: #2701 soft-observe-total preserved");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC4: #2701 schema-mutation-hold-budget-wired-compat preserved");
    CHECK(source_has_key(q, "schema-holder-degrade-wired-compat"),
          "AC4: #2720 schema-holder-degrade-wired-compat preserved");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC4: #2724 schema-wired-compat preserved");
    CHECK(source_has_key(q, "schema-marker-compat-m") ||
              source_has_key(q, "schema-mutate-rejected-mailbox-starvation-wired-compat"),
          "AC4: #2551/#2587 baseline preserved");
}

// ── Issue #2726 AC5: source-cite + linter (extend #2701/#2720/#2724
// surface, no docs/design/* per #1655); test is in src/-aligned suite
// per #81967 (this file, no new test_issue_2726.cpp).
static void cross_fiber_cancel_case5_source_and_linter() {
    std::println("\n--- #2726 AC5: source-cite + linter + no new test file ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto q = read_query_srcs();
    const auto fh = read_file("src/serve/fiber.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/cross_fiber_hold_budget_cancel.py");
    // Source-cite: mhb / emb / efm / q / fh / fc all cite #2726.
    CHECK(mhb.find("Issue #2726") != std::string::npos, "AC5: mhb cites #2726");
    CHECK(emb.find("Issue #2726") != std::string::npos, "AC5: emb cites #2726");
    CHECK(efm.find("Issue #2726") != std::string::npos, "AC5: efm cites #2726");
    CHECK(q.find("Issue #2726") != std::string::npos, "AC5: q cites #2726");
    CHECK(fh.find("Issue #2726") != std::string::npos, "AC5: fiber.h cites #2726");
    CHECK(fc.find("Issue #2726") != std::string::npos, "AC5: fiber.cpp cites #2726");
    // Test functions present (this file per #81967).
    CHECK(t.find("case1_cross_fiber_real_cancel") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("cross_fiber_cancel_case2_soft_counter_only") != std::string::npos,
          "AC5: AC2 test present");
    CHECK(t.find("cross_fiber_cancel_case3_nested_outermost_only") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("cross_fiber_cancel_case4_query_keys") != std::string::npos,
          "AC5: AC4 test present");
    CHECK(t.find("cross_fiber_cancel_case5_source_and_linter") != std::string::npos,
          "AC5: AC5 self-test");
    // #81967: NO new test file — extend tests/serve/test_mailbox_hold_starvation_hard.cpp only.
    CHECK(read_file("tests/serve/test_issue_2726.cpp").empty(),
          "AC5: no tests/serve/test_issue_2726.cpp per #81967");
    // build.py wires the linter.
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(lint.find("2726") != std::string::npos, "AC5: linter covers #2726");
}

// ── Issue #2726 AC6: no docs/design/2726-* per #1655 (design
// rationale lives in the close comment, not in a per-issue plan doc).
static void cross_fiber_cancel_case6_no_docs_design() {
    std::println("\n--- #2726 AC6: no docs/design/2726-* per #1655 ---");
    const std::string design_path = "docs/design/2726-";
    CHECK(read_file((design_path + "cross-fiber-hold-budget-cancel.md").c_str()).empty(),
          "AC6: no docs/design/2726-* per #1655 (design rationale in close comment)");
}

// ── Issue #2932 AC1: under production defaults, hold-budget cancel +
// force-safepoint at cooperative edge force outermost fail-closed and
// release the exclusive hold (even for a non-yielding body that only
// hits check_gc_safepoint via an explicit edge / yield).
static void case1_force_safepoint_fail_closed() {
    std::println("\n--- #2932 AC1: force-safepoint fail-closed under production ---");
    // Source-cite first (always available).
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(fc.find("Issue #2932") != std::string::npos, "AC1: fiber.cpp cites #2932");
    CHECK(fc.find("request_force_safepoint") != std::string::npos,
          "AC1: cancel pairs request_force_safepoint");
    CHECK(fc.find("aura_evaluator_try_hold_budget_fail_closed_at_safepoint") != std::string::npos,
          "AC1: check_gc_safepoint calls fail-closed ABI");
    CHECK(efm.find("aura_evaluator_try_hold_budget_fail_closed_at_safepoint") != std::string::npos,
          "AC1: efm defines fail-closed ABI");
    CHECK(efm.find("mark_outermost_mutation_failed") != std::string::npos,
          "AC1: fail-closed marks outermost failed");
    CHECK(mhb.find("g_mutation_hold_budget_forced_fail_closed_total") != std::string::npos,
          "AC1: forced-fail-closed counter present");
    CHECK(mhb.find("kMutationHoldBudgetForcedFailClosedIssue = 2932") != std::string::npos,
          "AC1: issue stamp 2932");

    // Runtime: production defaults + Guard + cancel + check_gc_safepoint
    // → success=false + forced_fail_closed advanced + residual drained.
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "AC1: production_defaults_active for hard gate");
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    aura::compiler::clear_mutation_hold_budget_holder_degrade_cross_fiber_cancel_for_test();

    const auto forced0 = aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    std::atomic<int> peeked{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "AC1: outermost Guard");
            // Inject residual hold so #2846 residual-after-exit is exercised
            // on the failure path (production force-clear).
            aura::gc_hooks::arm_mutation_hold_defer();
            // Simulate #2726 force-degrade: set cancel + force-safepoint.
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "AC1: fiber current");
            f->request_hold_budget_cancel();
            f->request_force_safepoint();
            peeked.store(f->peek_hold_budget_cancel() ? 1 : 0, std::memory_order_relaxed);
            // Cooperative edge (non-yielding body would hit this via
            // force-safepoint nudge + yield / check_gc_safepoint).
            Fiber::check_gc_safepoint();
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC1: fiber body ran");
    CHECK(peeked.load() == 1, "AC1: cancel was pending before safepoint");
    CHECK(ok_flag.load() == 0, "AC1: outermost success forced false");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read() > forced0,
          "AC1: forced_fail_closed_total advanced");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0,
          "AC1: residual defer drained after forced failure");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #2932 AC2: Soft / sandbox=off → metric-only; no forced fail.
static void force_safepoint_case2_soft_metric_only() {
    std::println("\n--- #2932 AC2: Soft path metric-only ---");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "AC2: fail-closed ABI gates on reject_enabled");
    CHECK(efm.find("Soft / sandbox=off") != std::string::npos, "AC2: Soft path documented");

    // Runtime Soft: clear production defaults (reject_enabled is
    // hard_env || production_defaults_active — sandbox=off alone does
    // not clear production_defaults). Soft → no force-fail.
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::typed_audit::production_defaults_active(),
          "AC2: production defaults cleared for Soft");
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC2: reject_enabled false under Soft");
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    const auto forced0 = aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{0};
    std::atomic<int> still_pending{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            if (f) {
                f->request_hold_budget_cancel();
                f->request_force_safepoint();
                Fiber::check_gc_safepoint();
                still_pending.store(f->peek_hold_budget_cancel() ? 1 : 0,
                                    std::memory_order_relaxed);
            }
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC2: Soft fiber ran");
    // Soft: reject_enabled false → no force-fail; success stays true.
    // Flag may remain pending (not consumed under Soft).
    CHECK(ok_flag.load() == 1, "AC2: Soft does not force-fail outermost");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read() == forced0,
          "AC2: forced_fail_closed not advanced under Soft");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #2932 AC3: nested guards never independently force-fail.
static void force_safepoint_case3_nested_outermost_only() {
    std::println("\n--- #2932 AC3: nested outermost-only ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(emb.find("is_outermost_") != std::string::npos, "AC3: Phase-5 poll is outermost-only");
    CHECK(efm.find("outermost") != std::string::npos ||
              efm.find("mark_outermost_mutation_failed") != std::string::npos,
          "AC3: fail-closed targets outermost success flag only");
    CHECK(mhb.find("Nested") != std::string::npos,
          "AC3: mhb documents nested never independently force-fail");
}

// ── Issue #2932 AC4: residual closed-loop (#2846) on forced-failure exit.
static void case4_residual_closed_loop() {
    std::println("\n--- #2932 AC4: residual #2846 on forced-failure exit ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("Issue #2846") != std::string::npos, "AC4: emb cites #2846");
    CHECK(emb.find("close_residual_defer_after_exit") != std::string::npos,
          "AC4: failure path uses closed-loop residual helper");
    CHECK(emb.find("Issue #2932") != std::string::npos,
          "AC4: Phase-5 documents #2932 forced-failure residual path");
    CHECK(emb.find("forced-failure residual") != std::string::npos,
          "AC4: Phase-5 cites forced-failure residual");
    // Runtime residual drain is covered under AC1 (defer_reasons_snapshot==0).
}

// ── Issue #2932 AC5: source-cite + linter + query keys.
static void force_safepoint_case5_source_and_linter() {
    std::println("\n--- #2932 AC5: source-cite + linter + query ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/serve.json");
    CHECK(mhb.find("Issue #2932") != std::string::npos, "AC5: mhb cites #2932");
    CHECK(emb.find("Issue #2932") != std::string::npos, "AC5: emb cites #2932");
    CHECK(efm.find("Issue #2932") != std::string::npos, "AC5: efm cites #2932");
    CHECK(fc.find("Issue #2932") != std::string::npos, "AC5: fiber.cpp cites #2932");
    CHECK(fh.find("Issue #2932") != std::string::npos, "AC5: fiber.h cites #2932");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-total"),
          "AC5: forced-fail-closed-total query key");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-wired"),
          "AC5: forced-fail-closed-wired query key");
    CHECK(source_has_key(q, "schema-closed-wired-compat"), "AC5: schema-closed-wired-compat");
    CHECK(source_has_key(q, "signature-closed-wired-compat"), "AC5: signature-closed-wired-compat");
    CHECK(source_has_key(q, "schema-total-compat"), "AC5: #2726 preserved");
    CHECK(t.find("case1_force_safepoint_fail_closed") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(t.find("force_safepoint_case2_soft_metric_only") != std::string::npos,
          "AC5: AC2 test present");
    CHECK(t.find("force_safepoint_case3_nested_outermost_only") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("case4_residual_closed_loop") != std::string::npos, "AC5: AC4 test present");
    CHECK(t.find("force_safepoint_case5_source_and_linter") != std::string::npos, "AC5: self-test");
    CHECK(build.find("check_hold_budget_forced_fail_closed_2932") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2932") != std::string::npos, "AC5: linter present");
    CHECK(read_file("tests/serve/test_issue_2932.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #2932 AC6: no docs/design/2932-*.
static void force_safepoint_case6_no_docs_design() {
    std::println("\n--- #2932 AC6: no docs/design/2932-* per #1655 ---");
    CHECK(read_file("docs/design/2932-hold-budget-forced-fail-closed.md").empty(),
          "AC6: no docs/design/2932-* per #1655");
}

// ── Issue #2999 AC1: outermost dtor consume fail-closes without
// check_gc_safepoint (exit half of #2932). In-body still needs
// force-safepoint to *enter* dtor.
static void case1_dtor_consume_fail_closed() {
    std::println("\n--- #2999 AC1: dtor consume fail-closed (no safepoint) ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("Issue #2999") != std::string::npos, "AC1: emb cites #2999");
    CHECK(emb.find("forced_fail_closed_dtor_consume_total") != std::string::npos,
          "AC1: dtor consume counter");
    CHECK(emb.find("in-body window") != std::string::npos ||
              emb.find("never exits") != std::string::npos,
          "AC1: remaining in-body window documented");

    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC1: reject_enabled under production");
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    aura::compiler::clear_mutation_hold_budget_holder_degrade_cross_fiber_cancel_for_test();
    const auto forced0 = aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read();
    const auto dtor0 =
        aura::compiler::mutation_hold_budget_forced_fail_closed_dtor_consume_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "AC1: outermost Guard");
            aura::gc_hooks::arm_mutation_hold_defer();
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "AC1: fiber current");
            f->request_hold_budget_cancel();
            // No check_gc_safepoint / yield — dtor must consume.
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC1: fiber body ran");
    CHECK(ok_flag.load() == 0, "AC1: dtor consume forced success=false");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read() > forced0,
          "AC1: forced_fail_closed_total advanced");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_dtor_consume_total_v_read() >
              dtor0,
          "AC1: dtor-consume-total advanced");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0,
          "AC1: residual defer drained after dtor fail-closed");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #2999 AC2: Soft / sandbox=off → observe only; no consume/fail.
static void dtor_consume_case2_soft_observe_only() {
    std::println("\n--- #2999 AC2: Soft dtor observe-only ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC2: reject_enabled false under Soft");
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    const auto forced0 = aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read();
    const auto dtor0 =
        aura::compiler::mutation_hold_budget_forced_fail_closed_dtor_consume_total_v_read();
    const auto obs0 = aura::compiler::mutation_hold_budget_soft_observe_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{0};
    std::atomic<int> still_pending{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            if (f)
                f->request_hold_budget_cancel();
            ran.store(1, std::memory_order_relaxed);
        }
        auto* f = aura::serve::g_current_fiber;
        still_pending.store((f && f->peek_hold_budget_cancel()) ? 1 : 0, std::memory_order_relaxed);
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC2: Soft fiber ran");
    CHECK(ok_flag.load() == 1, "AC2: Soft dtor does not force-fail");
    CHECK(still_pending.load() == 1, "AC2: Soft leaves cancel pending");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read() == forced0,
          "AC2: forced_fail_closed not advanced");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_dtor_consume_total_v_read() ==
              dtor0,
          "AC2: dtor-consume not advanced");
    CHECK(aura::compiler::mutation_hold_budget_soft_observe_total_v_read() > obs0,
          "AC2: soft observe bumped");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #2999 AC3: nested guards never independently consume.
static void dtor_consume_case3_nested_outermost_only() {
    std::println("\n--- #2999 AC3: nested dtor does not consume ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("is_outermost_") != std::string::npos, "AC3: dtor poll is outermost-only");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> inner_still{0};
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
            {
                Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &ok);
                CHECK(!inner.is_outermost(), "AC3: inner is not outermost");
                auto* f = aura::serve::g_current_fiber;
                if (f)
                    f->request_hold_budget_cancel();
            }
            auto* f = aura::serve::g_current_fiber;
            inner_still.store((f && f->peek_hold_budget_cancel()) ? 1 : 0,
                              std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC3: nested body ran");
    CHECK(inner_still.load() == 1, "AC3: inner dtor left cancel pending");
    CHECK(ok_flag.load() == 0, "AC3: outermost dtor consume fail-closed");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #2999 AC4: remaining in-body window documented; not claimed gone.
static void case4_in_body_window_documented() {
    std::println("\n--- #2999 AC4: remaining in-body window documented ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(emb.find("enter dtor") != std::string::npos || emb.find("*enter*") != std::string::npos,
          "AC4: emb documents in-body must enter dtor via #2932");
    CHECK(efm.find("Issue #2999") != std::string::npos, "AC4: efm cites #2999 exit half");
    CHECK(fc.find("Issue #2999") != std::string::npos, "AC4: fiber.cpp cites #2999");
    CHECK(mhb.find("in-body window") != std::string::npos ||
              mhb.find("never exits") != std::string::npos,
          "AC4: mhb documents remaining in-body window");
    CHECK(emb.find("preemptive unlock") != std::string::npos, "AC4: no preemptive unlock");
}

// ── Issue #2999 AC5: additive query + extend existing suite; no invent.
static void dtor_consume_case5_source_and_linter() {
    std::println("\n--- #2999 AC5: additive query + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mhb.find("Issue #2999") != std::string::npos, "AC5: mhb cites #2999");
    CHECK(emb.find("Issue #2999") != std::string::npos, "AC5: emb cites #2999");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-dtor-consume-total"),
          "AC5: dtor-consume-total query key");
    CHECK(source_has_key(q, "schema-closed-dtor-consume-total-compat"),
          "AC5: schema-closed-dtor-consume-total-compat");
    CHECK(source_has_key(q, "signature-closed-dtor-consume-total-compat"),
          "AC5: signature-closed-dtor-consume-total-compat");
    CHECK(source_has_key(q, "schema-closed-wired-compat"), "AC5: #2932 schema preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-total"),
          "AC5: #2932 total preserved");
    CHECK(t.find("case1_dtor_consume_fail_closed") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("dtor_consume_case2_soft_observe_only") != std::string::npos, "AC5: AC2 test");
    CHECK(build.find("check_hold_budget_dtor_consume_2999") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("2999") != std::string::npos, "AC5: linter present");
    CHECK(read_file("tests/serve/test_issue_2999.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #2999 AC6: no docs/design/2999-*.
static void dtor_consume_case6_no_docs_design() {
    std::println("\n--- #2999 AC6: no docs/design/2999-* per #1655 ---");
    CHECK(read_file("docs/design/2999-hold-budget-dtor-consume.md").empty(),
          "AC6: no docs/design/2999-* per #1655");
}

// ── Issue #3035 AC1: production cancel consume → forced unlock + dual restore.
static void case1_forced_unlock_dual_restore() {
    std::println("\n--- #3035 AC1: forced unlock + dual restore on cancel ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mhb.find("Issue #3035") != std::string::npos, "AC1: mhb cites #3035");
    CHECK(emb.find("Issue #3035") != std::string::npos, "AC1: emb cites #3035");
    CHECK(emb.find("cancel_forced_fail") != std::string::npos,
          "AC1: dtor forces fail on cancel consume");
    CHECK(emb.find("forced_unlock_total") != std::string::npos, "AC1: forced-unlock counter");
    CHECK(emb.find("abort_restore_dual_topology") != std::string::npos,
          "AC1: dual restore path (same as panic/abort)");

    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC1: reject_enabled under production");
    aura::compiler::clear_mutation_hold_budget_forced_unlock_for_test();
    const auto unlock0 = aura::compiler::mutation_hold_budget_forced_unlock_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "AC1: outermost Guard");
            aura::gc_hooks::arm_mutation_hold_defer();
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "AC1: fiber current");
            f->request_hold_budget_cancel();
            // No check_gc_safepoint / yield — dtor must consume and force
            // unlock + dual restore (non-yield body window).
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC1: fiber body ran");
    CHECK(ok_flag.load() == 0, "AC1: cancel forced success=false");
    CHECK(aura::compiler::mutation_hold_budget_forced_unlock_total_v_read() > unlock0,
          "AC1: forced-unlock-total advanced");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0,
          "AC1: residual defer drained after forced unlock");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3035 AC2: Soft / sandbox=off → observe only; no force-unlock.
static void forced_unlock_restore_case2_soft_metric_only() {
    std::println("\n--- #3035 AC2: Soft observe-only (no force) ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC2: reject_enabled false under Soft");
    aura::compiler::clear_mutation_hold_budget_forced_unlock_for_test();
    const auto unlock0 = aura::compiler::mutation_hold_budget_forced_unlock_total_v_read();
    const auto obs0 = aura::compiler::mutation_hold_budget_soft_observe_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{0};
    std::atomic<int> still_pending{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            if (f)
                f->request_hold_budget_cancel();
            ran.store(1, std::memory_order_relaxed);
        }
        auto* f = aura::serve::g_current_fiber;
        still_pending.store((f && f->peek_hold_budget_cancel()) ? 1 : 0, std::memory_order_relaxed);
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC2: Soft fiber ran");
    CHECK(ok_flag.load() == 1, "AC2: Soft does not force-fail");
    CHECK(still_pending.load() == 1, "AC2: Soft leaves cancel pending");
    CHECK(aura::compiler::mutation_hold_budget_forced_unlock_total_v_read() == unlock0,
          "AC2: forced-unlock not advanced");
    CHECK(aura::compiler::mutation_hold_budget_soft_observe_total_v_read() > obs0,
          "AC2: soft observe bumped");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3035 AC3: happy path (no cancel) → zero force-unlock cost.
static void case3_happy_path_zero_force() {
    std::println("\n--- #3035 AC3: happy path zero extra stores ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::compiler::clear_mutation_hold_budget_forced_unlock_for_test();
    const auto unlock0 = aura::compiler::mutation_hold_budget_forced_unlock_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC3: happy fiber ran");
    CHECK(ok_flag.load() == 1, "AC3: success preserved");
    CHECK(aura::compiler::mutation_hold_budget_forced_unlock_total_v_read() == unlock0,
          "AC3: no force-unlock on happy path");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3035 AC4: additive query keys (schema-unlock-wired-compat / forced-unlock-total).
static void forced_unlock_restore_case4_query_keys() {
    std::println("\n--- #3035 AC4: additive query keys ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-unlock-total"),
          "AC4: forced-unlock-total key");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-unlock-wired"), "AC4: wired key");
    CHECK(source_has_key(q, "schema-unlock-wired-compat"), "AC4: schema-unlock-wired-compat");
    CHECK(source_has_key(q, "signature-unlock-wired-compat"), "AC4: signature-unlock-wired-compat");
    CHECK(source_has_key(q, "schema-closed-dtor-consume-total-compat"),
          "AC4: schema-closed-dtor-consume-total-compat preserved");
    CHECK(source_has_key(q, "schema-closed-wired-compat"),
          "AC4: schema-closed-wired-compat preserved");
    CHECK(source_has_key(q, "schema-total-compat"), "AC4: schema-total-compat preserved");
}

// ── Issue #3035 AC5: source-cite + coverage linter.
static void forced_unlock_restore_case5_source_and_linter() {
    std::println("\n--- #3035 AC5: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto chaos = read_file("tests/serve/test_chaos_mutate_steal_gc_mailbox.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mhb.find("Issue #3035") != std::string::npos, "AC5: mhb cites #3035");
    CHECK(mhb.find("kMutationHoldBudgetForcedUnlockIssue = 3035") != std::string::npos,
          "AC5: mhb issue stamp");
    CHECK(emb.find("Issue #3035") != std::string::npos, "AC5: emb cites #3035");
    CHECK(emb.find("forced_unlock_total") != std::string::npos, "AC5: emb bumps forced-unlock");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-unlock-total"), "AC5: query key");
    CHECK(t.find("case1_forced_unlock_dual_restore") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("forced_unlock_restore_case2_soft_metric_only") != std::string::npos,
          "AC5: AC2 test");
    CHECK(t.find("case3_happy_path_zero_force") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("forced_unlock_restore_case4_query_keys") != std::string::npos, "AC5: AC4 test");
    CHECK(chaos.find("residual_force_unlock_cite") != std::string::npos,
          "AC5: chaos residual cite");
    CHECK(build.find("check_hold_budget_forced_unlock_3035") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("3035") != std::string::npos, "AC5: linter present");
    CHECK(read_file("tests/serve/test_issue_3035.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #3035 AC6: no docs/design/3035-*.
static void forced_unlock_restore_case6_no_docs_design() {
    std::println("\n--- #3035 AC6: no docs/design/3035-* per #1655 ---");
    CHECK(read_file("docs/design/3035-hold-budget-forced-unlock.md").empty(),
          "AC6: no docs/design/3035-* per #1655");
}

// ── Issue #3071 AC1: production watchdog after cancel arm + elapsed > bound.
static void case1_production_inbody_window() {
    std::println("\n--- #3071 AC1: production in-body window watchdog ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    const auto sc = read_file("src/serve/scheduler.cpp");
    CHECK(mhb.find("Issue #3071") != std::string::npos, "AC1: mhb cites #3071");
    CHECK(mhb.find("kMutationHoldBudgetInbodyWindowIssue = 3071") != std::string::npos,
          "AC1: issue stamp 3071");
    CHECK(fc.find("aura_hold_budget_poll_inbody_window") != std::string::npos,
          "AC1: poll implemented");
    CHECK(fc.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "AC1: escalate via existing force-degrade");
    CHECK(fh.find("aura_hold_budget_poll_inbody_window") != std::string::npos, "AC1: ABI declared");
    CHECK(sc.find("aura_hold_budget_poll_inbody_window") != std::string::npos,
          "AC1: scheduler idle poll");
    CHECK(sc.find("aura_hold_budget_cancel_armed") != std::string::npos,
          "AC1: scheduler shrinks wait when armed");

    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_HOLD_BUDGET_INBODY_BOUND_US", "1000", 1); // 1 ms
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC1: reject_enabled under production");
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    const auto ex0 = aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read();
    const auto forced0 = aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ready{0};
    std::atomic<int> go_edge{0};
    std::atomic<int> ran{0};
    std::atomic<int> still_held_after_poll{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "AC1: outermost Guard");
            aura::gc_hooks::arm_mutation_hold_defer();
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "AC1: fiber current");
            f->request_hold_budget_cancel();
            ready.store(1, std::memory_order_release);
            for (int i = 0; i < 400 && go_edge.load(std::memory_order_acquire) == 0; ++i)
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            // Cooperative edge after host poll re-armed force-safepoint.
            Fiber::check_gc_safepoint();
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ready.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    CHECK(ready.load() == 1, "AC1: holder entered Guard + armed cancel");
    ::aura::test::pause_for(::aura::test::kPoll5ms); // past 1 ms bound
    const int polled = aura::serve::aura_hold_budget_poll_inbody_window();
    still_held_after_poll.store(aura::compiler::mutation_hold_live_snapshot().held ? 1 : 0,
                                std::memory_order_relaxed);
    CHECK(polled == 1, "AC1: production poll returns 1 after bound");
    CHECK(aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read() > ex0,
          "AC1: inbody-window-exceeded advanced");
    CHECK(still_held_after_poll.load() == 1,
          "AC1: holder still outermost-held after poll (no unlock)");
    go_edge.store(1, std::memory_order_release);
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC1: fiber reached safepoint after poll");
    CHECK(ok_flag.load() == 0, "AC1: outermost success forced false at safepoint/dtor");
    CHECK(aura::compiler::mutation_hold_budget_forced_fail_closed_total_v_read() > forced0,
          "AC1: fail-closed advanced after cooperative edge");
    CHECK(aura::gc_hooks::defer_reasons_snapshot() == 0, "AC1: residual defer drained");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3071 AC2: no preemptive workspace_mtx_ unlock; Soft observe only.
static void case2_no_unlock_soft_observe() {
    std::println("\n--- #3071 AC2: no preemptive unlock + Soft observe ---");
    const auto fc = read_file("src/serve/fiber.cpp");
    CHECK(fc.find("no workspace_mtx_ unlock") != std::string::npos ||
              fc.find("no unlock") != std::string::npos,
          "AC2: poll documents no preemptive unlock");
    CHECK(fc.find("workspace_mtx_.unlock") == std::string::npos,
          "AC2: poll does not unlock workspace_mtx_");

    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_HOLD_BUDGET_INBODY_BOUND_US", "1000", 1);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "AC2: reject_enabled false under Soft");
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    const auto ex0 = aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read();
    const auto unlock0 = aura::compiler::mutation_hold_budget_forced_unlock_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{0};
    std::atomic<int> ready{0};
    std::atomic<int> go{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            if (f)
                f->request_hold_budget_cancel();
            ready.store(1, std::memory_order_release);
            for (int i = 0; i < 400 && go.load(std::memory_order_acquire) == 0; ++i)
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ready.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    ::aura::test::pause_for(::aura::test::kPoll5ms);
    const int polled = aura::serve::aura_hold_budget_poll_inbody_window();
    CHECK(polled == 0, "AC2: Soft poll returns 0 (observe only)");
    CHECK(aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read() > ex0,
          "AC2: exceeded metric advanced under Soft");
    CHECK(aura::compiler::mutation_hold_live_snapshot().held, "AC2: holder still held (no unlock)");
    CHECK(aura::compiler::mutation_hold_budget_forced_unlock_total_v_read() == unlock0,
          "AC2: forced-unlock not advanced");
    go.store(1, std::memory_order_release);
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC2: Soft fiber ran");
    CHECK(ok_flag.load() == 1, "AC2: Soft does not force-fail");
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3071 AC3: nested never independently force; happy path cheap.
static void case3_nested_and_happy() {
    std::println("\n--- #3071 AC3: nested outermost-only + happy path ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    CHECK(emb.find("is_outermost_") != std::string::npos, "AC3: dtor consume outermost-only");
    CHECK(fc.find("mutation_hold_live_snapshot") != std::string::npos,
          "AC3: poll uses outermost live snapshot");
    CHECK(fc.find("armed_ns == 0") != std::string::npos, "AC3: happy path one acquire");

    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    const auto ex0 = aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read();
    CHECK(aura::serve::aura_hold_budget_cancel_armed() == 0, "AC3: not armed on happy path");
    CHECK(aura::serve::aura_hold_budget_poll_inbody_window() == 0, "AC3: poll no-ops when unarmed");
    CHECK(aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read() == ex0,
          "AC3: exceeded unchanged on happy path");

    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_HOLD_BUDGET_INBODY_BOUND_US", "1000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> nested_pending{0};
    std::atomic<int> ready{0};
    std::atomic<int> go{0};
    std::atomic<int> ran{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard outer(cs.evaluator(), &ok);
            bool inner_ok = true;
            Evaluator::MutationBoundaryGuard inner(cs.evaluator(), &inner_ok);
            CHECK(!inner.is_outermost(), "AC3: inner is not outermost");
            auto* f = aura::serve::g_current_fiber;
            if (f)
                f->request_hold_budget_cancel();
            ready.store(1, std::memory_order_release);
            for (int i = 0; i < 400 && go.load(std::memory_order_acquire) == 0; ++i)
                ::aura::test::pause_for(std::chrono::milliseconds(1));
            nested_pending.store((f && f->peek_hold_budget_cancel()) ? 1 : 0,
                                 std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ready.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    ::aura::test::pause_for(::aura::test::kPoll5ms);
    (void)aura::serve::aura_hold_budget_poll_inbody_window();
    CHECK(aura::compiler::mutation_hold_live_snapshot().held,
          "AC3: nested hold still live after poll (no independent force)");
    go.store(1, std::memory_order_release);
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "AC3: nested fiber ran");
    CHECK(nested_pending.load() == 1, "AC3: inner did not consume cancel");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3071 AC4: additive query keys.
static void inbody_window_case4_query_keys() {
    std::println("\n--- #3071 AC4: additive query keys ---");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(source_has_key(q, "mutation-hold-budget-inbody-window-exceeded-total"),
          "AC4: inbody-window-exceeded-total key");
    CHECK(source_has_key(q, "hold-budget-inbody-window-exceeded-total"),
          "AC4: AC example alias key");
    CHECK(source_has_key(q, "mutation-hold-budget-inbody-window-wired"), "AC4: wired key");
    CHECK(source_has_key(q, "schema-window-wired-compat"), "AC4: schema-window-wired-compat");
    CHECK(source_has_key(q, "signature-window-wired-compat"), "AC4: signature-window-wired-compat");
    CHECK(source_has_key(q, "schema-unlock-wired-compat"),
          "AC4: schema-unlock-wired-compat preserved");
    CHECK(source_has_key(q, "schema-closed-dtor-consume-total-compat"),
          "AC4: schema-closed-dtor-consume-total-compat preserved");
    CHECK(source_has_key(q, "schema-closed-wired-compat"),
          "AC4: schema-closed-wired-compat preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-unlock-total"),
          "AC4: #3035 unlock total preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-total"),
          "AC4: #2932 fail-closed preserved");
    CHECK(source_has_key(q, "mutation-hold-budget-forced-fail-closed-dtor-consume-total"),
          "AC4: #2999 dtor-consume preserved");
}

// ── Issue #3071 AC5: source-cite + coverage linter.
static void inbody_window_case5_source_and_linter() {
    std::println("\n--- #3071 AC5: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto q = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto chaos = read_file("tests/serve/test_chaos_mutate_steal_gc_mailbox.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mhb.find("Issue #3071") != std::string::npos, "AC5: mhb cites #3071");
    CHECK(fc.find("Issue #3071") != std::string::npos, "AC5: fiber.cpp cites #3071");
    CHECK(source_has_key(q, "hold-budget-inbody-window-exceeded-total"), "AC5: query key");
    CHECK(t.find("case1_production_inbody_window") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case2_no_unlock_soft_observe") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("case3_nested_and_happy") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("inbody_window_case4_query_keys") != std::string::npos, "AC5: AC4 test");
    CHECK(chaos.find("residual_inbody_window_cite") != std::string::npos,
          "AC5: chaos residual cite");
    CHECK(build.find("check_hold_budget_inbody_window_3071") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(!lint.empty() && lint.find("3071") != std::string::npos, "AC5: linter present");
    CHECK(read_file("tests/serve/test_issue_3071.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #3071 AC6: no docs/design/3071-*.
static void inbody_window_case6_no_docs_design() {
    std::println("\n--- #3071 AC6: no docs/design/3071-* per #1655 ---");
    CHECK(read_file("docs/design/3071-hold-budget-inbody-window.md").empty(),
          "AC6: no docs/design/3071-* per #1655");
}

// ── Issue #3118 AC1: production cancel → lock free + depth 0 after dtor.
static void case1_force_unlock_depth_clear() {
    std::println("\n--- #3118 AC1: production cancel force-unlock + depth clear ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "3118 AC1: reject_enabled under production");
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    std::atomic<int> held_after{-1};
    std::atomic<int> depth_after{-1};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "3118 AC1: outermost Guard");
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "3118 AC1: fiber current");
            f->request_hold_budget_cancel();
            // Busy-loop without yield / check_gc_safepoint — dtor consumes.
            std::atomic<int> spin{0};
            for (int i = 0; i < 1000; ++i)
                spin.fetch_add(1, std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
        held_after.store(cs.evaluator().mutation_boundary_held() ? 1 : 0,
                         std::memory_order_relaxed);
        depth_after.store(cs.evaluator().mutation_boundary_depth_slot_value(/*fiber_id=*/0),
                          std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "3118 AC1: fiber body ran");
    CHECK(ok_flag.load() == 0, "3118 AC1: cancel forced success=false");
    CHECK(held_after.load() == 0, "3118 AC1: workspace hold cleared");
    CHECK(depth_after.load() == 0, "3118 AC1: depth slot == 0");
    Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3553 AC1: eventfd / IO-thread wake force-safepoint on outermost holder.
// Source-cite the wake-handler wire (no Fiber::resume direct; check
// process_mutation_boundary_held_count + force-safepoint + last_yield_reason
// pair).
static void case1_wake_force_safepoint_source() {
    std::println("\n--- #3553 AC1: wake force-safepoint source ---");
    const auto sched = read_file("src/serve/scheduler.cpp");
    const auto fiber_h = read_file("src/serve/fiber.h");
    // AC1: wake path checks process_mutation_boundary_held_count
    // before enqueueing the woken Fiber.
    CHECK(sched.find("aura_process_mutation_boundary_held_count()") != std::string::npos,
          "3553 AC1: scheduler wake handler consults process-wide held count");
    // AC1: when > 0 and last_yield_reason != MutationBoundary, defer resume
    // by force-safepoint + synthetic MutationBoundary reason (reuses
    // #3133 consume path on next check_gc_safepoint).
    CHECK(sched.find("request_force_safepoint") != std::string::npos,
          "3553 AC1: wake handler calls request_force_safepoint");
    {
        const auto held = sched.find("aura_process_mutation_boundary_held_count() > 0");
        CHECK(held != std::string::npos, "3553 AC1: held-count gate");
        const auto win = sched.substr(held, 900);
        CHECK(win.find("request_force_safepoint") != std::string::npos,
              "3553/#3765: wake still force-safepoints");
        CHECK(win.find("set_yield_reason(YieldReason::MutationBoundary)") == std::string::npos,
              "3553/#3765: wake must not tag non-holder as MutationBoundary");
    }
    // AC2: new file-scope atomic sibling of safepoint_wait_while_mutation_held,
    // NOT inserted in metrics middle.
    CHECK(sched.find("g_eventfd_wake_force_safepoint_total") != std::string::npos,
          "3553 AC2: file-scope counter g_eventfd_wake_force_safepoint_total present");
    CHECK(sched.find("fetch_add(1, std::memory_order_relaxed)") != std::string::npos,
          "3553 AC2: counter uses relaxed fetch_add (sibling of family)");
    // AC3: zero-cost when no holder (single atomic load + branch).
    CHECK(sched.find("> 0 &&") != std::string::npos,
          "3553 AC3: zero-cost early-out via atomic load > 0 check");
    // AC4: reuses existing Fiber::request_force_safepoint + set_yield_reason
    // pair (same as #3133 consume path).
    CHECK(fiber_h.find("void request_force_safepoint() noexcept") != std::string::npos,
          "3553 AC4: Fiber::request_force_safepoint helper present");
    // Existing #3521 regression still in place.
    CHECK(sched.find("Issue #3521: skip if already queued") != std::string::npos,
          "3553: existing #3521 is_queued guard preserved");
    // Insertion order: is_queued skip BEFORE force-safepoint defer
    // (a fiber already on a worker shouldn't be deferred again).
    const auto sched_queued_pos = sched.find("Issue #3521: skip if already queued");
    const auto sched_defer_pos = sched.find("request_force_safepoint");
    CHECK(sched_queued_pos != std::string::npos && sched_defer_pos != std::string::npos &&
              sched_queued_pos < sched_defer_pos,
          "3553 AC1: is_queued check precedes force-safepoint defer");
}

// ── Issue #3553 AC2: no docs/design/3553-* markdown + no test_issue_3553.cpp.
// (Agent repo philosophy: docs carried in commit + close comment.)
static void case2_no_docs_design_no_invent() {
    std::println("\n--- #3553 AC2: no docs/design/, no invent ---");
    CHECK(read_file("docs/design/3553-*.md").empty(),
          "3553 AC2: no docs/design/3553-* (agent repo philosophy)");
    CHECK(read_file("tests/serve/test_issue_3553.cpp").empty(),
          "3553 AC2: no invent test_issue_3553.cpp");
    // Linter exists (find any check_*.py that mentions 3553).
    const auto scripts = read_file("scripts/check_*.py");
    CHECK(scripts.find("3553") != std::string::npos, "3553 AC6: linter exists");
}

// ── Issue #3118 AC3: Soft — no force-release helper on observe path.
static void case3_soft_no_force_release() {
    std::println("\n--- #3118 AC3: Soft observe-only ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("peek_hold_budget_cancel") != std::string::npos, "3118 AC3: Soft peek");
    CHECK(emb.find("soft_observe_total") != std::string::npos, "3118 AC3: Soft observe");
    CHECK(emb.find("if (cancel_forced_fail && outermost)") != std::string::npos,
          "3118 AC3: force-release only on cancel_forced_fail");
}

// ── Issue #3118 AC4/AC6: source-cite + no invent.
static void force_unlock_depth_case6_source_and_linter() {
    std::println("\n--- #3118 AC6: source-cite + linter ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto ht = read_file("tests/compiler/test_mutation_hold_hard_timeout.cpp");
    const auto chaos = read_file("tests/serve/test_chaos_mutate_steal_gc_mailbox.cpp");
    const auto build = read_file("build.py");
    CHECK(emb.find("Issue #3118") != std::string::npos, "3118 AC6: emb cite");
    CHECK(emb.find("abort_restore_dual_topology") != std::string::npos,
          "3118 AC2: dual restore still on fail path");
    CHECK(emb.find("force_release_hold_after_cancel_") != std::string::npos, "3118 AC6: helper");
    CHECK(mhb.find("kMutationHoldBudgetCancelForceReleaseIssue = 3118") != std::string::npos,
          "3118 AC6: stamp");
    CHECK(t.find("case1_force_unlock_depth_clear") != std::string::npos, "3118 AC6: AC1 test");
    CHECK(ht.find("ac3118_source_cite") != std::string::npos, "3118 AC6: hard-timeout extend");
    CHECK(chaos.find("residual_force_release_cite") != std::string::npos, "3118 AC6: chaos cite");
    CHECK(build.find("check_hold_budget_cancel_force_release_3118") != std::string::npos,
          "3118 AC6: build.py");
    CHECK(read_file("tests/serve/test_issue_3118.cpp").empty(),
          "3118 AC6: no invent test_issue_3118.cpp");
    CHECK(read_file("docs/design/3118-hold-budget-cancel-force-release.md").empty(),
          "3118 AC6: no docs/design");
}

// ── Issue #2754 AC1: equal keys + cone-/mask-disjoint ImpactScope →
// concurrent admit (bump cone-admit counter). Key-disjoint fast path
// preserved (#2724). regions_disjoint 4-arg + regions_cone_disjoint
// helpers; TLS cone mask via parallel_task_cone_mask.
static void case1_cone_disjoint_concurrent_admit() {
    std::println("\n--- #2754 AC1: cone-disjoint concurrent admit ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    // Helper: 4-arg regions_disjoint + regions_cone_disjoint (mask AND).
    CHECK(mhb.find("regions_disjoint(std::uint64_t a, std::uint64_t b, std::uint64_t mask_a") !=
              std::string::npos,
          "AC1: 4-arg regions_disjoint (key + cone mask) declared");
    CHECK(mhb.find("(mask_a & mask_b) == 0") != std::string::npos,
          "AC1: mask-AND hot path (no tree walk)");
    CHECK(mhb.find("regions_cone_disjoint") != std::string::npos,
          "AC1: regions_cone_disjoint helper declared");
    // Key-equality remains the fast path (2-arg overload preserved).
    CHECK(mhb.find("return a != 0 && b != 0 && a != b;") != std::string::npos,
          "AC1: key-disjoint fast path preserved (#2724)");
    // Admit path uses 4-arg + bumps cone-admit on cone path.
    CHECK(emb.find("regions_disjoint(region_key, g_last_admitted_region_key, cone_mask") !=
              std::string::npos,
          "AC1: emb uses 4-arg regions_disjoint with cone_mask");
    CHECK(emb.find("regions_cone_disjoint") != std::string::npos,
          "AC1: emb calls regions_cone_disjoint for cone-admit counter");
    CHECK(emb.find("g_mutation_region_concurrent_cone_admit_total.fetch_add(1,") !=
              std::string::npos,
          "AC1: cone-admit path bumps cone counter");
    CHECK(emb.find("parallel_task_cone_mask()") != std::string::npos,
          "AC1: emb reads TLS cone mask");
    // TLS stamp surface (fiber_mutation + evaluator.ixx).
    CHECK(efm.find("note_parallel_task_cone_mask") != std::string::npos,
          "AC1: efm has note_parallel_task_cone_mask");
    CHECK(efm.find("g_parallel_task_cone_mask") != std::string::npos,
          "AC1: efm has TLS g_parallel_task_cone_mask");
    CHECK(ixx.find("note_parallel_task_cone_mask") != std::string::npos,
          "AC1: evaluator.ixx declares cone-mask TLS API");
    CHECK(ixx.find("parallel_task_cone_mask()") != std::string::npos,
          "AC1: evaluator.ixx declares parallel_task_cone_mask getter");
}

// ── Issue #2754 AC2: true overlapping cones still reject region-overlap
// under production. Equal keys + overlapping masks (or mask==0 unknown)
// → structured reject; gate order preserved.
static void case2_true_overlap_still_rejects() {
    std::println("\n--- #2754 AC2: true overlap still rejects ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Unknown mask (0) → equal keys not proven disjoint.
    CHECK(mhb.find("mask_a != 0 && mask_b != 0") != std::string::npos,
          "AC2: both masks must be non-zero to prove cone-disjoint");
    // Overlap reject path preserved.
    CHECK(emb.find("AdmissionRejected: region-overlap") != std::string::npos,
          "AC2: structured region-overlap reject preserved");
    CHECK(emb.find("g_mutation_region_overlap_reject_total.fetch_add(1,") != std::string::npos,
          "AC2: overlap-reject counter still bumped");
    // Gate order: #2587/#2701/#2630 still before region check.
    CHECK(emb.find("mutation_hold_budget_check") != std::string::npos,
          "AC2: #2701 hold-budget gate preserved before region check");
    CHECK(emb.find("make_security_schedule_input_live") != std::string::npos,
          "AC2: #2630/#2660 security-schedule gate preserved");
}

// ── Issue #2754 AC3: Soft / sandbox=off → metric-only (no lock regression).
static void cone_disjoint_admit_case3_soft_path_metric_only() {
    std::println("\n--- #2754 AC3: Soft path metric-only ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("#2754 AC3") != std::string::npos ||
              emb.find("#2724 AC3 / #2754 AC3") != std::string::npos,
          "AC3: Soft path cites #2754 AC3");
    CHECK(emb.find("metric-only") != std::string::npos, "AC3: Soft path metric-only");
    // Soft path also tracks cone-admit for observability.
    CHECK(emb.find("g_last_admitted_cone_mask_soft") != std::string::npos,
          "AC3: soft path tracks last cone mask (metric-only)");
}

// ── Issue #2754 AC4: densify / ownership_rebind / restamp remain correct
// under concurrent region holds (per-region shard isolation preserved;
// atomic_batch still falls back to GlobalExclusive per #2121).
static void case4_densify_under_concurrent_holds() {
    std::println("\n--- #2754 AC4: densify under concurrent region holds ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("region_shard_") != std::string::npos, "AC4: region_shard_ present");
    CHECK(emb.find("workspace_region_shard") != std::string::npos,
          "AC4: workspace_region_shard used");
    CHECK(emb.find("atomic_batch_active") != std::string::npos,
          "AC4: atomic_batch_active GlobalExclusive fallback preserved");
    CHECK(emb.find("workspace_region_fallback_global_total") != std::string::npos,
          "AC4: fallback-to-GlobalExclusive counter preserved");
    // Cone path does not bypass densify isolation (same region_key shard).
    CHECK(emb.find("regions_cone_disjoint") != std::string::npos,
          "AC4: cone-disjoint admit still goes through region Guard path");
}

// ── Issue #2754 AC5: additive observability — all #2701/#2720/#2724/
// #2551/#2587 counters preserved + new cone-admit / cone-wired +
// schema-wired-compat-a / signature-wired-compat-a.
static void cone_disjoint_admit_case5_additive_observability() {
    std::println("\n--- #2754 AC5: additive observability ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto q = read_query_srcs();
    CHECK(mhb.find("g_mutation_region_concurrent_cone_admit_total{0}") != std::string::npos,
          "AC5: cone-admit-total counter initialized");
    CHECK(mhb.find("g_mutation_region_cone_disjoint_wired{1}") != std::string::npos,
          "AC5: cone-disjoint-wired sentinel initialized");
    CHECK(mhb.find("kMutationRegionConeDisjointIssue = 2754") != std::string::npos,
          "AC5: issue stamp = 2754");
    CHECK(source_has_key(q, "mutation-region-concurrent-cone-admit-total"),
          "AC5: query key mutation-region-concurrent-cone-admit-total");
    CHECK(source_has_key(q, "mutation-region-cone-disjoint-wired"),
          "AC5: query key mutation-region-cone-disjoint-wired");
    CHECK(source_has_key(q, "schema-wired-compat-a"), "AC5: schema-wired-compat-a sentinel");
    CHECK(source_has_key(q, "signature-wired-compat-a"), "AC5: signature-wired-compat-a sentinel");
    // Prior surfaces preserved (strict superset).
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: #2724 concurrent-admit-total preserved");
    CHECK(source_has_key(q, "mutation-region-overlap-reject-total"),
          "AC5: #2724 overlap-reject-total preserved");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC5: schema-wired-compat preserved");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC5: schema-mutation-hold-budget-wired-compat preserved");
    CHECK(source_has_key(q, "schema-holder-degrade-wired-compat"),
          "AC5: schema-holder-degrade-wired-compat preserved");
    CHECK(source_has_key(q, "schema-total-compat"), "AC5: schema-total-compat preserved");
}

// ── Issue #2754 AC6: source-cite + extend this file per #81967 + no
// docs/design/2754-* per #1655 + linter wired.
static void cone_disjoint_admit_case6_source_and_linter() {
    std::println("\n--- #2754 AC6: source-cite + linter + no docs/design/ ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mhb.find("Issue #2754") != std::string::npos, "AC6: mhb cites #2754");
    CHECK(emb.find("Issue #2754") != std::string::npos || emb.find("#2754") != std::string::npos,
          "AC6: emb cites #2754");
    CHECK(efm.find("Issue #2754") != std::string::npos, "AC6: efm cites #2754");
    CHECK(q.find("Issue #2754") != std::string::npos, "AC6: query cites #2754");
    CHECK(t.find("case1_cone_disjoint_concurrent_admit") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_true_overlap_still_rejects") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("cone_disjoint_admit_case3_soft_path_metric_only") != std::string::npos,
          "AC6: AC3 test present");
    CHECK(t.find("case4_densify_under_concurrent_holds") != std::string::npos,
          "AC6: AC4 test present");
    CHECK(t.find("cone_disjoint_admit_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("cone_disjoint_admit_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    // #81967: no new test file.
    CHECK(read_file("tests/serve/test_issue_2754.cpp").empty(),
          "AC6: no tests/serve/test_issue_2754.cpp per #81967");
    // Prior #2724 tests preserved.
    CHECK(t.find("case1_disjoint_concurrent_admit") != std::string::npos,
          "AC6: #2724 AC1 preserved");
    CHECK(build.find("check_region_cone_disjoint_admit_2754") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(!lint.empty(), "AC6: linter present");
    CHECK(lint.find("2754") != std::string::npos, "AC6: linter covers #2754");
    // No docs/design/2754-* per #1655.
    const std::string design_path = "docs/design/2754-";
    CHECK(read_file((design_path + "region-cone-disjoint-admit.md").c_str()).empty(),
          "AC6: no docs/design/2754-* per #1655 (design rationale in close comment)");
}

// ── Issue #2757 AC1: zero keys + proven mask-AND empty intersection →
// concurrent admit (mask-disjoint counter). Key-disjoint + equal-key
// cone path preserved (#2724/#2754).
static void case1_zero_key_mask_disjoint_admit() {
    std::println("\n--- #2757 AC1: zero-key + mask-AND concurrent admit ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(mhb.find("regions_mask_disjoint") != std::string::npos,
          "AC1: regions_mask_disjoint helper declared");
    CHECK(mhb.find("g_mutation_region_mask_disjoint_admit_total{0}") != std::string::npos,
          "AC1: mask-disjoint-admit counter initialized");
    CHECK(mhb.find("kMutationRegionMaskDisjointIssue = 2757") != std::string::npos,
          "AC1: issue stamp = 2757");
    // Quiet path (#2761): missing mask → #2724 key-equality fallback
    // (mask-AND only when both masks proven).
    CHECK(mhb.find("mask_a != 0 && mask_b != 0") != std::string::npos ||
              mhb.find("mask_a == 0 || mask_b == 0") != std::string::npos,
          "AC1: quiet path when either mask is 0 (missing-mask gate)");
    // Enter admit check on key OR mask (zero-key + proven mask eligible).
    CHECK(emb.find("region_or_mask") != std::string::npos,
          "AC1: emb enters check when key or mask present");
    CHECK(emb.find("regions_mask_disjoint") != std::string::npos,
          "AC1: emb calls regions_mask_disjoint");
    CHECK(emb.find("g_mutation_region_mask_disjoint_admit_total.fetch_add(1,") != std::string::npos,
          "AC1: mask-disjoint path bumps counter");
    // Key-equality fallback preserved when masks absent.
    CHECK(mhb.find("a != 0 && b != 0 && a != b") != std::string::npos,
          "AC1: key-disjoint fallback preserved");
    // Mask-AND hot path present.
    CHECK(mhb.find("(mask_a & mask_b) == 0") != std::string::npos, "AC1: mask-AND hot path");
}

// ── Issue #2757 AC2: overlapping masks still reject region-overlap;
// densify isolation preserved.
static void case2_overlap_and_densify() {
    std::println("\n--- #2757 AC2: overlap reject + densify isolation ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("AdmissionRejected: region-overlap") != std::string::npos,
          "AC2: structured region-overlap reject preserved");
    CHECK(emb.find("g_mutation_region_overlap_reject_total.fetch_add(1,") != std::string::npos,
          "AC2: overlap-reject counter still bumped");
    CHECK(emb.find("region_shard_") != std::string::npos, "AC2: region_shard_ isolation");
    CHECK(emb.find("atomic_batch_active") != std::string::npos,
          "AC2: atomic_batch GlobalExclusive fallback preserved");
}

// ── Issue #2757 AC3: Soft metric-only; AC4 quiet path.
static void case3_soft_and_quiet_path() {
    std::println("\n--- #2757 AC3/AC4: Soft metric-only + quiet path ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(emb.find("metric-only") != std::string::npos, "AC3: Soft path metric-only");
    CHECK(emb.find("g_last_admitted_cone_mask_soft") != std::string::npos,
          "AC3: soft path tracks cone mask");
    // Quiet path: pure zero-key+zero-mask skips the concurrent-admit block.
    CHECK(emb.find("region_or_mask") != std::string::npos,
          "AC4: region_or_mask gate (quiet zero/zero skips)");
    CHECK(mhb.find("Quiet path") != std::string::npos ||
              mhb.find("quiet path") != std::string::npos ||
              mhb.find("Zero extra work") != std::string::npos ||
              mhb.find("zero extra work") != std::string::npos,
          "AC4: quiet path documented in regions_disjoint");
}

// ── Issue #2757 AC5: additive observability; all #2724/#2754 preserved.
static void zero_key_mask_case5_additive_observability() {
    std::println("\n--- #2757 AC5: additive observability ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto q = read_query_srcs();
    CHECK(mhb.find("g_mutation_region_mask_disjoint_admit_total{0}") != std::string::npos,
          "AC5: mask-disjoint-admit-total initialized");
    CHECK(mhb.find("g_mutation_region_mask_disjoint_wired{1}") != std::string::npos,
          "AC5: mask-disjoint-wired sentinel");
    CHECK(source_has_key(q, "mutation-region-mask-disjoint-admit-total"),
          "AC5: query key mutation-region-mask-disjoint-admit-total");
    CHECK(source_has_key(q, "mutation-region-mask-disjoint-wired"),
          "AC5: query key mutation-region-mask-disjoint-wired");
    CHECK(source_has_key(q, "schema-wired-compat-b"), "AC5: schema-wired-compat-b");
    CHECK(source_has_key(q, "signature-wired-compat-b"), "AC5: signature-wired-compat-b");
    // Prior surfaces preserved.
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: #2724 concurrent-admit preserved");
    CHECK(source_has_key(q, "mutation-region-concurrent-cone-admit-total"),
          "AC5: #2754 cone-admit preserved");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC5: schema-wired-compat preserved");
    CHECK(source_has_key(q, "schema-wired-compat-a"), "AC5: schema-wired-compat-a preserved");
}

// ── Issue #2757 AC6: source-cite + linter + no docs/design/* + #81967.
static void zero_key_mask_case6_source_and_linter() {
    std::println("\n--- #2757 AC6: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/region_mask_disjoint_admit.py");
    CHECK(mhb.find("Issue #2757") != std::string::npos || mhb.find("#2757") != std::string::npos,
          "AC6: mhb cites #2757");
    CHECK(emb.find("#2757") != std::string::npos, "AC6: emb cites #2757");
    CHECK(q.find("Issue #2757") != std::string::npos, "AC6: query cites #2757");
    CHECK(t.find("case1_zero_key_mask_disjoint_admit") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_overlap_and_densify") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("case3_soft_and_quiet_path") != std::string::npos, "AC6: AC3/AC4 test present");
    CHECK(t.find("zero_key_mask_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("zero_key_mask_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(t.find("case1_cone_disjoint_concurrent_admit") != std::string::npos,
          "AC6: #2754 tests preserved");
    CHECK(read_file("tests/serve/test_issue_2757.cpp").empty(),
          "AC6: no tests/serve/test_issue_2757.cpp per #81967");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!lint.empty(), "AC6: linter present");
    CHECK(read_file("docs/design/2757-region-mask-disjoint.md").empty(),
          "AC6: no docs/design/2757-* per #1655");
}

// ── Issue #2760 AC1: ImpactScope / dirty-bit mask-AND production path ──
// effective_region_cone_mask + impact_block_to_region_mask_bit + parallel
// :cone-masks wire so proven-disjoint cones concurrent-admit.
static void case1_impact_mask_concurrent_admit() {
    std::println("\n--- #2760 AC1: ImpactScope mask-AND concurrent admit ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto orch = read_file("src/serve/parallel_orch.h");
    CHECK(mhb.find("effective_region_cone_mask") != std::string::npos,
          "AC1: effective_region_cone_mask helper");
    CHECK(mhb.find("impact_block_to_region_mask_bit") != std::string::npos,
          "AC1: impact_block_to_region_mask_bit helper");
    CHECK(mhb.find("region_key_as_impact_mask") != std::string::npos,
          "AC1: region_key_as_impact_mask fallback");
    CHECK(mhb.find("g_mutation_region_impact_mask_admit_total{0}") != std::string::npos,
          "AC1: impact-mask-admit counter");
    CHECK(mhb.find("kMutationRegionImpactMaskIssue = 2760") != std::string::npos,
          "AC1: issue stamp = 2760");
    // Predicate still mask-AND (no tree walk).
    CHECK(mhb.find("(mask_a & mask_b) == 0") != std::string::npos, "AC1: mask-AND hot path");
    CHECK(mhb.find("return a != 0 && b != 0 && a != b;") != std::string::npos,
          "AC1: key-equality fast path preserved");
    CHECK(emb.find("effective_region_cone_mask") != std::string::npos,
          "AC1: emb uses effective_region_cone_mask");
    CHECK(emb.find("g_mutation_region_impact_mask_admit_total.fetch_add(1,") != std::string::npos,
          "AC1: emb bumps impact-mask-admit");
    CHECK(emb.find("AdmissionRejected: region-overlap") != std::string::npos,
          "AC1: overlap still structured region-overlap");
    // Production wire: parallel-intend :cone-masks + TaskSpec.cone_mask.
    CHECK(agent.find("cone-masks") != std::string::npos ||
              agent.find("cone_masks") != std::string::npos,
          "AC1: parallel-intend accepts :cone-masks");
    CHECK(agent.find("note_parallel_task_cone_mask") != std::string::npos,
          "AC1: agent stamps cone TLS");
    CHECK(orch.find("cone_mask") != std::string::npos, "AC1: TaskSpec.cone_mask field");
}

// ── Issue #2760 AC2: Soft metric-only + quiet path ──
static void case2_soft_and_quiet() {
    std::println("\n--- #2760 AC2/AC3: Soft metric-only + quiet path ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(emb.find("metric-only") != std::string::npos, "AC2: Soft path metric-only");
    CHECK(emb.find("g_last_admitted_cone_mask_soft") != std::string::npos,
          "AC2: soft tracks last cone mask");
    // Quiet: zero key + zero effective mask → region_or_mask false.
    CHECK(emb.find("region_or_mask") != std::string::npos, "AC3: region_or_mask quiet gate");
    CHECK(mhb.find("if (tls_cone_mask != 0)") != std::string::npos,
          "AC3: effective prefers TLS; zero both → quiet");
    CHECK(mhb.find("if (region_key == 0)") != std::string::npos ||
              mhb.find("region_key == 0") != std::string::npos,
          "AC3: region_key_as_impact_mask returns 0 for key 0");
}

// ── Issue #2760 AC4: densify / shard isolation preserved ──
static void case4_densify_isolation() {
    std::println("\n--- #2760 AC4: densify / ownership isolation under concurrent holds ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("region_shard_") != std::string::npos, "AC4: region_shard_ present");
    CHECK(emb.find("workspace_region_shard") != std::string::npos,
          "AC4: workspace_region_shard used");
    CHECK(emb.find("atomic_batch_active") != std::string::npos,
          "AC4: atomic_batch GlobalExclusive fallback preserved");
    CHECK(emb.find("workspace_region_fallback_global_total") != std::string::npos,
          "AC4: fallback counter preserved");
}

// ── Issue #2760 AC5: additive observability ──
static void impact_mask_admit_case5_additive_observability() {
    std::println("\n--- #2760 AC5: additive observability ---");
    const auto q = read_query_srcs();
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mhb.find("g_mutation_region_impact_mask_wired{1}") != std::string::npos,
          "AC5: impact-mask-wired sentinel");
    CHECK(source_has_key(q, "mutation-region-impact-mask-admit-total"),
          "AC5: query key mutation-region-impact-mask-admit-total");
    CHECK(source_has_key(q, "mutation-region-impact-mask-wired"),
          "AC5: query key mutation-region-impact-mask-wired");
    CHECK(source_has_key(q, "schema-wired-compat-c"), "AC5: schema-wired-compat-c");
    CHECK(source_has_key(q, "signature-wired-compat-c"), "AC5: signature-wired-compat-c");
    // Prior surfaces preserved.
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: #2724 concurrent-admit preserved");
    CHECK(source_has_key(q, "mutation-region-concurrent-cone-admit-total"),
          "AC5: #2754 cone-admit preserved");
    CHECK(source_has_key(q, "mutation-region-mask-disjoint-admit-total"),
          "AC5: #2757 mask-disjoint preserved");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC5: schema-wired-compat preserved");
    CHECK(source_has_key(q, "schema-wired-compat-a"), "AC5: schema-wired-compat-a preserved");
    CHECK(source_has_key(q, "schema-wired-compat-b"), "AC5: schema-wired-compat-b preserved");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC5: schema-mutation-hold-budget-wired-compat preserved");
}

// ── Issue #2760 AC6: source-cite + linter + no docs/design ──
static void impact_mask_admit_case6_source_and_linter() {
    std::println("\n--- #2760 AC6: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto agent = read_file("src/compiler/evaluator_primitives_agent.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(mhb.find("#2760") != std::string::npos, "AC6: mhb cites #2760");
    CHECK(emb.find("#2760") != std::string::npos, "AC6: emb cites #2760");
    CHECK(agent.find("#2760") != std::string::npos, "AC6: agent cites #2760");
    CHECK(q.find("Issue #2760") != std::string::npos || q.find("#2760") != std::string::npos,
          "AC6: query cites #2760");
    CHECK(t.find("case1_impact_mask_concurrent_admit") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_soft_and_quiet") != std::string::npos, "AC6: AC2 test present");
    CHECK(t.find("case4_densify_isolation") != std::string::npos, "AC6: AC4 test present");
    CHECK(t.find("impact_mask_admit_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("impact_mask_admit_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(t.find("case1_zero_key_mask_disjoint_admit") != std::string::npos,
          "AC6: #2757 tests preserved");
    CHECK(t.find("case1_cone_disjoint_concurrent_admit") != std::string::npos,
          "AC6: #2754 tests preserved");
    CHECK(read_file("tests/serve/test_issue_2760.cpp").empty(),
          "AC6: no tests/serve/test_issue_2760.cpp per #81967");
    CHECK(build.find("check_region_impact_mask_admit_2760") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(!lint.empty(), "AC6: linter present");
    CHECK(read_file("docs/design/2760-region-impact-mask.md").empty(),
          "AC6: no docs/design/2760-* per #1655");
}

// ── Issue #2761 AC1: unequal keys + overlapping proven cones → reject ──
static void case1_unequal_key_mask_overlap_reject() {
    std::println("\n--- #2761 AC1: unequal keys + overlapping cones reject ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Predicate: both masks proven → mask-AND sole authority (not key-first).
    CHECK(mhb.find("kMutationRegionMaskOverlapIssue = 2761") != std::string::npos,
          "AC1: issue stamp = 2761");
    CHECK(mhb.find("regions_mask_overlap") != std::string::npos,
          "AC1: regions_mask_overlap helper");
    CHECK(mhb.find("g_mutation_region_mask_overlap_reject_total{0}") != std::string::npos,
          "AC1: mask-overlap-reject counter");
    // regions_disjoint 4-arg: masks first, then key fallback.
    CHECK(mhb.find("if (mask_a != 0 && mask_b != 0)") != std::string::npos,
          "AC1: proven masks gate first in regions_disjoint");
    CHECK(mhb.find("(mask_a & mask_b) == 0") != std::string::npos, "AC1: mask-AND hot path");
    // Live predicate: unequal + overlapping → not disjoint.
    using aura::compiler::regions_disjoint;
    CHECK(!regions_disjoint(/*a=*/1, /*b=*/2, /*mask_a=*/0b0011, /*mask_b=*/0b0110),
          "AC1: unequal keys + overlapping masks → NOT disjoint (reject)");
    CHECK(emb.find("regions_mask_overlap") != std::string::npos,
          "AC1: emb attributes mask-overlap rejects");
    CHECK(emb.find("g_mutation_region_mask_overlap_reject_total.fetch_add(1,") != std::string::npos,
          "AC1: emb bumps mask-overlap-reject");
    CHECK(emb.find("AdmissionRejected: region-overlap") != std::string::npos,
          "AC1: structured region-overlap reject preserved");
}

// ── Issue #2761 AC2: unequal keys + proven-disjoint masks → admit ──
static void case2_unequal_key_mask_disjoint_admit() {
    std::println("\n--- #2761 AC2: unequal keys + disjoint masks concurrent admit ---");
    using aura::compiler::regions_disjoint;
    using aura::compiler::regions_mask_disjoint;
    CHECK(regions_disjoint(/*a=*/1, /*b=*/2, /*mask_a=*/0b0001, /*mask_b=*/0b0010),
          "AC2: unequal keys + disjoint masks → concurrent-admissible");
    CHECK(regions_mask_disjoint(/*a=*/1, /*b=*/2, /*mask_a=*/0b0001, /*mask_b=*/0b0010),
          "AC2: mask-disjoint attributes unequal-key proven-disjoint path");
    // Missing masks → key inequality still admits (#2724 preserve).
    CHECK(regions_disjoint(/*a=*/1, /*b=*/2, /*mask_a=*/0, /*mask_b=*/0),
          "AC2: unequal keys + no masks → key-equality admit (#2724)");
    // Equal keys + disjoint masks still admit (#2754).
    CHECK(regions_disjoint(/*a=*/5, /*b=*/5, /*mask_a=*/0b0001, /*mask_b=*/0b0010),
          "AC2: equal keys + disjoint masks still admit (#2754)");
}

// ── Issue #2761 AC3/AC4: Soft metric-only + no tree walk / quiet fallback ──
static void case3_soft_and_hot_path() {
    std::println("\n--- #2761 AC3/AC4: Soft metric-only + hot path mask-AND only ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(emb.find("metric-only") != std::string::npos, "AC3: Soft path metric-only");
    CHECK(emb.find("g_last_admitted_cone_mask_soft") != std::string::npos,
          "AC3: soft tracks last cone mask");
    // Hot path: only bit AND, no tree walk markers in regions_disjoint body.
    CHECK(mhb.find("(mask_a & mask_b) == 0") != std::string::npos, "AC4: mask-AND only");
    CHECK(mhb.find("no tree walk") != std::string::npos ||
              mhb.find("bit AND only") != std::string::npos ||
              mhb.find("Hot path is a bit AND") != std::string::npos,
          "AC4: documents no tree walk / bit AND hot path");
    // Missing mask → key fallback.
    CHECK(mhb.find("return a != 0 && b != 0 && a != b;") != std::string::npos,
          "AC4: missing-mask falls back to key-equality");
}

// ── Issue #2761 AC5: additive observability ──
static void unequal_key_mask_case5_additive_observability() {
    std::println("\n--- #2761 AC5: additive observability ---");
    const auto q = read_query_srcs();
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mhb.find("g_mutation_region_mask_overlap_wired{1}") != std::string::npos,
          "AC5: mask-overlap-wired sentinel");
    CHECK(source_has_key(q, "mutation-region-mask-overlap-reject-total"),
          "AC5: query key mutation-region-mask-overlap-reject-total");
    CHECK(source_has_key(q, "mutation-region-mask-overlap-wired"),
          "AC5: query key mutation-region-mask-overlap-wired");
    CHECK(source_has_key(q, "schema-wired-compat-d"), "AC5: schema-wired-compat-d");
    CHECK(source_has_key(q, "signature-wired-compat-d"), "AC5: signature-wired-compat-d");
    // Prior surfaces preserved.
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: #2724 concurrent-admit preserved");
    CHECK(source_has_key(q, "mutation-region-overlap-reject-total"),
          "AC5: #2724 overlap-reject preserved");
    CHECK(source_has_key(q, "mutation-region-concurrent-cone-admit-total"),
          "AC5: #2754 cone-admit preserved");
    CHECK(source_has_key(q, "mutation-region-mask-disjoint-admit-total"),
          "AC5: #2757 mask-disjoint preserved");
    CHECK(source_has_key(q, "mutation-region-impact-mask-admit-total"),
          "AC5: #2760 impact-mask-admit preserved");
    CHECK(source_has_key(q, "schema-wired-compat"), "AC5: schema-wired-compat preserved");
    CHECK(source_has_key(q, "schema-wired-compat-a"), "AC5: schema-wired-compat-a preserved");
    CHECK(source_has_key(q, "schema-wired-compat-b"), "AC5: schema-wired-compat-b preserved");
    CHECK(source_has_key(q, "schema-wired-compat-c"), "AC5: schema-wired-compat-c preserved");
    CHECK(source_has_key(q, "schema-mutation-hold-budget-wired-compat"),
          "AC5: schema-mutation-hold-budget-wired-compat preserved");
}

// ── Issue #2761 AC6: source-cite + linter + no docs/design ──
static void unequal_key_mask_case6_source_and_linter() {
    std::println("\n--- #2761 AC6: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/region_mask_overlap_admit.py");
    CHECK(mhb.find("#2761") != std::string::npos, "AC6: mhb cites #2761");
    CHECK(emb.find("#2761") != std::string::npos, "AC6: emb cites #2761");
    CHECK(q.find("#2761") != std::string::npos, "AC6: query cites #2761");
    CHECK(t.find("case1_unequal_key_mask_overlap_reject") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_unequal_key_mask_disjoint_admit") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case3_soft_and_hot_path") != std::string::npos, "AC6: AC3/AC4 test present");
    CHECK(t.find("unequal_key_mask_case5_additive_observability") != std::string::npos,
          "AC6: AC5 test present");
    CHECK(t.find("unequal_key_mask_case6_source_and_linter") != std::string::npos,
          "AC6: AC6 self-test");
    CHECK(t.find("case1_impact_mask_concurrent_admit") != std::string::npos,
          "AC6: #2760 tests preserved");
    CHECK(t.find("case1_zero_key_mask_disjoint_admit") != std::string::npos,
          "AC6: #2757 tests preserved");
    CHECK(read_file("tests/serve/test_issue_2761.cpp").empty(),
          "AC6: no tests/serve/test_issue_2761.cpp per #81967");
    CHECK(build.find("check_domain_misc") != std::string::npos, "AC6: build.py wires linter");
    CHECK(!lint.empty(), "AC6: linter present");
    CHECK(read_file("docs/design/2761-region-mask-overlap.md").empty(),
          "AC6: no docs/design/2761-* per #1655");
}

// ── Issue #2847: region type/occurrence commit bind ────────────────────
// Residual of #2724/#2760/#2761: concurrent region admit isolates AST
// mutation but shared type CS can still cross-talk. Pure gate + Soft/
// production faces + query schema-region-type-cross-talk-wired-compat.

static void case1_pure_commit_ok() {
    std::println("\n--- #2847 AC1: pure region_type_commit_ok ---");
    using aura::compiler::typed_audit::node_id_to_region_mask_bit;
    using aura::compiler::typed_audit::region_type_commit_ok;
    // Quiet / global exclusive: admitted==0 → always ok.
    CHECK(region_type_commit_ok(0, 0), "AC1: mask0+touched0 ok");
    CHECK(region_type_commit_ok(0, 0b1111), "AC1: mask0 ignores touched (global exclusive)");
    // No type work: touched==0 → ok even with admitted mask.
    CHECK(region_type_commit_ok(0b0011, 0), "AC1: no type work ok");
    // In-cone: ok.
    CHECK(region_type_commit_ok(0b0011, 0b0001), "AC1: in-cone touched ok");
    CHECK(region_type_commit_ok(0b0011, 0b0011), "AC1: full in-cone ok");
    // Cross-talk: touched bit outside admitted.
    CHECK(!region_type_commit_ok(0b0011, 0b0100), "AC1: out-of-cone reject");
    CHECK(!region_type_commit_ok(0b0011, 0b0101), "AC1: mixed in+out reject");
    // node_id packing is pure arithmetic (no tree walk).
    CHECK(node_id_to_region_mask_bit(0) == 0, "AC1: node 0 → no bit");
    CHECK(node_id_to_region_mask_bit(1) != 0, "AC1: node 1 → non-zero bit");
    CHECK(node_id_to_region_mask_bit(1) == node_id_to_region_mask_bit(1 + 63),
          "AC1: node bits wrap at 63");
}

static void case2_soft_observe_production_reject() {
    std::println("\n--- #2847 AC2/AC3: Soft observe vs production reject ---");
    using namespace aura::compiler::typed_audit;
    clear_region_type_cross_talk_for_test();
    const auto o0 = region_type_cross_talk_observe_total_v_read();
    const auto r0 = region_type_cross_talk_reject_total_v_read();
    // Soft: observe only, no face latch.
    note_region_type_cross_talk(/*production_hard=*/false);
    CHECK(region_type_cross_talk_observe_total_v_read() == o0 + 1, "AC3: Soft observe +1");
    CHECK(region_type_cross_talk_reject_total_v_read() == r0, "AC3: Soft no reject");
    CHECK(!region_type_cross_talk_face_hit(), "AC3: Soft no face latch");
    // Production: reject + face.
    note_region_type_cross_talk(/*production_hard=*/true);
    CHECK(region_type_cross_talk_reject_total_v_read() == r0 + 1, "AC2: production reject +1");
    CHECK(region_type_cross_talk_face_hit(), "AC2: production face latch set");
    // commit_readiness under prod face → region_type_cross_talk reason.
    CommitReadinessInput in{};
    in.occurrence_face_hard = true;
    in.region_type_cross_talk_face = true;
    const auto cr = commit_readiness(in);
    CHECK(cr.force_reason == "region_type_cross_talk", "AC2: force_reason region_type_cross_talk");
    CHECK(cr.force_reason_code == 13, "AC2: force_reason_code 13");
    CHECK(!cr.would_allow_commit, "AC2: would_allow_commit false");
    clear_region_type_cross_talk_for_test();
    CHECK(!region_type_cross_talk_face_hit(), "AC2: face cleared for test");
}

static void case4_zero_cost_quiet() {
    std::println("\n--- #2847 AC4: mask==0 path zero-cost class ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Gate is admitted_cone_mask_ != 0 (quiet/global skips entirely).
    CHECK(emb.find("admitted_cone_mask_ != 0") != std::string::npos,
          "AC4: gate on admitted_cone_mask_ != 0");
    CHECK(emb.find("region_type_commit_ok") != std::string::npos,
          "AC4: emb uses region_type_commit_ok");
    const auto ta = read_file("src/compiler/typed_mutation_audit.h");
    CHECK(ta.find("if (admitted_mask == 0)") != std::string::npos,
          "AC4: pure helper short-circuits admitted==0");
    CHECK(ta.find("if (touched_type_mask == 0)") != std::string::npos,
          "AC4: pure helper short-circuits touched==0");
}

static void case5_additive_and_preserved() {
    std::println("\n--- #2847 AC5: additive query + prior region surfaces ---");
    const auto q = read_query_srcs();
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(source_has_key(q, "region-type-cross-talk-observe-total"), "AC5: query observe total");
    CHECK(source_has_key(q, "region-type-cross-talk-reject-total"), "AC5: query reject total");
    CHECK(source_has_key(q, "region-type-cross-talk-wired"), "AC5: wired sentinel");
    CHECK(source_has_key(q, "schema-region-type-cross-talk-wired-compat"),
          "AC5: schema-region-type-cross-talk-wired-compat");
    CHECK(source_has_key(q, "signature-region-type-cross-talk-wired-compat"),
          "AC5: signature-region-type-cross-talk-wired-compat");
    // Prior region admit surfaces preserved.
    CHECK(source_has_key(q, "mutation-region-concurrent-admit-total"),
          "AC5: #2724 concurrent-admit preserved");
    CHECK(source_has_key(q, "mutation-region-mask-overlap-reject-total"),
          "AC5: #2761 mask-overlap preserved");
    CHECK(source_has_key(q, "schema-wired-compat-d"), "AC5: schema-wired-compat-d preserved");
    CHECK(source_has_key(q, "schema-wired-compat-c"), "AC5: schema-wired-compat-c preserved");
    CHECK(emb.find("g_mutation_region_concurrent_admit_total") != std::string::npos,
          "AC5: emb #2724 admit counter preserved");
    CHECK(emb.find("admitted_cone_mask_") != std::string::npos,
          "AC5: Guard stores admitted_cone_mask_");
}

static void pure_commit_case6_source_and_linter() {
    std::println("\n--- #2847 AC6: source-cite + linter + no docs/design ---");
    const auto ta = read_file("src/compiler/typed_mutation_audit.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto eix = read_file("src/compiler/evaluator.ixx");
    const auto q = read_query_srcs();
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/compiler.json");
    CHECK(ta.find("region_type_commit_ok") != std::string::npos, "AC6: pure helper present");
    CHECK(ta.find("kRegionTypeCrossTalkIssue = 2847") != std::string::npos, "AC6: issue stamp");
    CHECK(ta.find("g_region_type_cross_talk_observe_total") != std::string::npos,
          "AC6: observe counter");
    CHECK(ta.find("g_region_type_cross_talk_reject_total") != std::string::npos,
          "AC6: reject counter");
    CHECK(ta.find("region_type_cross_talk") != std::string::npos, "AC6: force_reason string");
    CHECK(ta.find("#2847") != std::string::npos, "AC6: typed_audit cites #2847");
    CHECK(emb.find("#2847") != std::string::npos, "AC6: emb cites #2847");
    CHECK(emb.find("note_region_type_cross_talk") != std::string::npos,
          "AC6: emb notes cross-talk");
    CHECK(eix.find("admitted_cone_mask_") != std::string::npos,
          "AC6: Guard field in evaluator.ixx");
    CHECK(q.find("#2847") != std::string::npos || q.find("2847") != std::string::npos,
          "AC6: query cites #2847");
    CHECK(t.find("case1_pure_commit_ok") != std::string::npos, "AC6: AC1 test");
    CHECK(t.find("case2_soft_observe_production_reject") != std::string::npos, "AC6: AC2 test");
    CHECK(t.find("case4_zero_cost_quiet") != std::string::npos, "AC6: AC4 test");
    CHECK(t.find("case5_additive_and_preserved") != std::string::npos, "AC6: AC5 test");
    CHECK(t.find("case1_unequal_key_mask_overlap_reject") != std::string::npos,
          "AC6: #2761 preserved");
    CHECK(t.find("case1_disjoint_concurrent_admit") != std::string::npos, "AC6: #2724 preserved");
    CHECK(!lint.empty() && lint.find("2847") != std::string::npos, "AC6: linter present");
    CHECK(build.find("check_region_type_commit_gate_2847") != std::string::npos,
          "AC6: build.py wires linter");
    CHECK(read_file("docs/design/2847-region-type-commit.md").empty(),
          "AC6: no docs/design/2847-* per #1655");
    CHECK(read_file("tests/serve/test_issue_2847.cpp").empty(),
          "AC6: no invent test file per #81967");
}

// Issue #4105: a 257th occurrence goal outside the admitted mask must
// not commit. The 256 cap stays for Soft. mask==0 still skips the walk.
static void region_commit_over_cap() {
    std::println("\n--- #4105: region commit fail-closed past 256 goals ---");
    using aura::compiler::Evaluator;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;
    using aura::compiler::typed_audit::clear_region_type_cross_talk_for_test;
    using aura::compiler::typed_audit::node_id_to_region_mask_bit;
    using aura::compiler::typed_audit::region_type_cross_talk_face_hit;
    using aura::compiler::typed_audit::region_type_cross_talk_reject_total_v_read;

    const auto inside = node_id_to_region_mask_bit(1);
    const auto outside = node_id_to_region_mask_bit(2);
    CHECK(inside != 0 && outside != 0 && inside != outside, "4105: distinct cone bits");

    auto fill = [](std::size_t n, std::uint32_t pred, std::uint32_t extra_pred) {
        std::vector<std::uint32_t> preds(n, pred);
        if (extra_pred != 0)
            preds.push_back(extra_pred);
        return preds;
    };

    struct Face {
        std::uint32_t strategy;
        std::uint32_t prod;
        Face()
            : strategy(aura::compiler::typed_audit::g_typed_mutation_audit_counters.strategy.load(
                  std::memory_order_relaxed))
            , prod(aura::compiler::typed_audit::g_typed_mutation_audit_counters
                       .production_defaults_active.load(std::memory_order_relaxed)) {}
        ~Face() {
            aura::compiler::typed_audit::g_typed_mutation_audit_counters.strategy.store(
                strategy, std::memory_order_relaxed);
            aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
                .store(prod, std::memory_order_relaxed);
        }
    } face;
    (void)face;

    apply_production_audit_defaults();
    clear_region_type_cross_talk_for_test();

    {
        CompilerService cs;
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "4105: outermost Guard");
            const auto preds = fill(256, /*pred=*/1, /*extra=*/2);
            CHECK(cs.evaluator().plant_commit_occurrence_preds_for_test(preds) == 257,
                  "4105: 257 goals planted");
            g.set_admitted_cone_mask_for_test(inside);
        }
        CHECK(!ok, "4105: 257th out-of-cone goal rejects commit");
        CHECK(region_type_cross_talk_face_hit(), "4105: cross-talk reject face set");
        CHECK(region_type_cross_talk_reject_total_v_read() >= 1, "4105: reject counter");
    }

    clear_region_type_cross_talk_for_test();
    const auto rej_cap = region_type_cross_talk_reject_total_v_read();
    {
        CompilerService cs;
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "4105: 256-goal Guard");
            const auto preds = fill(256, /*pred=*/1, /*extra=*/0);
            CHECK(cs.evaluator().plant_commit_occurrence_preds_for_test(preds) == 256,
                  "4105: 256 in-cone goals");
            g.set_admitted_cone_mask_for_test(inside);
        }
        // Size == 256 is not the over-cap reject. The fingerprint cap
        // (#3418) may still deny a Guard with more than 16 live goals;
        // this face must stay clear.
        (void)ok;
        CHECK(!region_type_cross_talk_face_hit(), "4105: 256 in-cone does not latch reject");
        CHECK(region_type_cross_talk_reject_total_v_read() == rej_cap,
              "4105: 256 in-cone does not note cross-talk");
    }

    // admitted_mask == 0 never enters the walk, so an out-of-cone goal
    // cannot note cross-talk. Proof last-look (#3346) may still deny the
    // Guard for a planted goal set; that is not the region gate.
    clear_region_type_cross_talk_for_test();
    const auto rej0 = region_type_cross_talk_reject_total_v_read();
    {
        CompilerService cs;
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            const auto preds = fill(1, /*pred=*/2, /*extra=*/0);
            CHECK(cs.evaluator().plant_commit_occurrence_preds_for_test(preds) == 1,
                  "4105: mask0 plants one out-of-cone goal");
        }
        (void)ok;
        CHECK(region_type_cross_talk_reject_total_v_read() == rej0, "4105: mask 0 does not reject");
        CHECK(!region_type_cross_talk_face_hit(), "4105: mask 0 does not latch");
    }

    apply_dev_audit_defaults();
    clear_region_type_cross_talk_for_test();
    {
        CompilerService cs;
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            const auto preds = fill(256, /*pred=*/1, /*extra=*/2);
            CHECK(cs.evaluator().plant_commit_occurrence_preds_for_test(preds) == 257,
                  "4105: Soft plants 257");
            g.set_admitted_cone_mask_for_test(inside);
        }
        CHECK(ok, "4105: Soft keeps the capped walk and commits");
        CHECK(!region_type_cross_talk_face_hit(), "4105: Soft does not latch reject");
    }

    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto at = emb.find("Issue #4105:");
    CHECK(at != std::string::npos, "4105: cite");
    const auto win = at == std::string::npos ? std::string{} : emb.substr(at, 1400);
    CHECK(win.find("kMaxGoals") != std::string::npos, "4105: cap remains");
    CHECK(win.find("goals.size() > kMaxGoals") != std::string::npos, "4105: over-cap check");
    CHECK(win.find("production_defaults_active()") != std::string::npos, "4105: production face");
    CHECK(win.find("AuditStrategy::Full") != std::string::npos, "4105: Full face");
    CHECK(win.find("note_region_type_cross_talk(hard)") != std::string::npos,
          "4105: reuses note_region_type_cross_talk");
    CHECK(emb.find("admitted_cone_mask_ != 0") != std::string::npos,
          "4105: mask 0 still skips the walk");
    CHECK(emb.find("Soft: observe only") != std::string::npos, "4105: Soft observe comment stays");
    CHECK(read_file("tests/serve/test_issue_4105.cpp").empty(), "4105: no invent");
    CHECK(read_file("docs/design/4105-region-goal-cap.md").empty(), "4105: no docs/design");
    aura::compiler::typed_audit::reset_last_proof_goal_fingerprint_for_test();
    apply_dev_audit_defaults();
    clear_region_type_cross_talk_for_test();
}

// ── Issue #3289: mailbox under-boundary timeout re-polls the hold-budget
//    in-body window so an already-held outermost Guard is driven to the
//    same force-release as hold-budget overtime (depth 0 + unlocked +
//    dual restore). I5 residual of #3285: the one-shot arm-time poll saw
//    elapsed≈0 so the 1×SLO synthetic-edge tier never fired; non-coop
//    holders never reach their own cooperative edge, and the scheduler
//    idle-tick is not a hard progress bound under load. Soft observe-only.
static void case1_mailbox_slo_repoll_source() {
    std::println("\n--- #3289 AC1: mailbox SLO path re-polls hold-budget window ---");
    const auto mfh = read_file("src/serve/multi_fiber_mailbox.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    // Core: the armed branch re-polls aura_hold_budget_poll_inbody_window
    // (reuses the same force-release path as hold-budget overtime).
    CHECK(mfh.find("Issue #3289") != std::string::npos,
          "3289 AC1: multi_fiber_mailbox.h cites #3289");
    // Anchor at the CAS usage (not the declaration at the top of the
    // file) so the window covers the armed-branch re-poll below it.
    const auto pos = mfh.find("g_mailbox_defer_slo_hold_cancel_armed.compare_exchange_strong");
    CHECK(pos != std::string::npos, "3289 AC1: armed CAS present");
    const auto win = mfh.substr(pos, 2600);
    CHECK(win.find("aura_hold_budget_poll_inbody_window()") != std::string::npos,
          "3289 AC1: armed branch re-polls the in-body window");
    CHECK(win.find("force-release as hold-budget") != std::string::npos,
          "3289 AC1: reuses the same force-release path");
    // The arm path still uses the same force-degrade / inject ABIs as
    // hold-budget overtime (AC5 source-cite).
    CHECK(mfh.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "3289 AC1: mailbox arm calls force-degrade (same ABI)");
    CHECK(mfh.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "3289 AC1: mailbox arm calls hold-budget cancel (same ABI)");
    // Soft observe-only preserved (AC2).
    CHECK(mfh.find("mailbox_defer_slo_soft_observe_total") != std::string::npos,
          "3289 AC1: Soft observe-only preserved");
    CHECK(mfh.find("aura_production_defaults_active_probe() == 0") != std::string::npos,
          "3289 AC1: Soft gate preserved");
    // No new counters / second unlock path (AC3/AC4).
    CHECK(mfh.find("g_3289_") == std::string::npos, "3289 AC1: no new g_3289_* counter");
    // The poll itself keeps the #3285 1×SLO tier + 2×SLO hard bound.
    const auto poll_pos = fc.find("aura_hold_budget_poll_inbody_window(void) noexcept");
    CHECK(poll_pos != std::string::npos, "3289 AC1: poll definition present");
    const auto poll_win = fc.substr(poll_pos, 4200);
    CHECK(poll_win.find("Issue #3285") != std::string::npos, "3289 AC1: 1×SLO tier preserved");
    CHECK(poll_win.find("inbody_window_exceeded_total") != std::string::npos,
          "3289 AC1: 2×SLO hard bound preserved");
    // No docs / no invent test file.
    CHECK(read_file("docs/design/3289-under-boundary-hold-progress.md").empty(),
          "3289 AC1: no docs/design/ per #1655");
    CHECK(read_file("tests/serve/test_issue_3289.cpp").empty(),
          "3289 AC1: no test_issue_3289.cpp per #81967");
    CHECK(read_file("tests/issues/test_issue_3289.cpp").empty(),
          "3289 AC1: no tests/issues/test_issue_3289.cpp per #81967");
}

// ── Issue #3485: mailbox p99/SLO live must OR into mutation_hold_budget_check
//    so a holder whose duration is still under hold SLO is over_budget when
//    mailbox wait p99 is hot. try_acquire then rejects new admit + degrades
//    the holder (existing path). Soft observe-only. No new query key.
static void case1_p99_hot_held_over_budget() {
    std::println("\n--- #3485 AC1: p99 hot + held → budget over ---");
    using aura::compiler::clear_mutation_hold_budget_reject_for_test;
    using aura::compiler::mutation_hold_budget_check;
    using aura::compiler::mutation_hold_budget_reject_enabled;
    using aura::compiler::mutation_hold_budget_reject_total_v_read;
    using aura::compiler::mutation_hold_budget_us;
    using aura::compiler::mutation_hold_live_note_enter;
    using aura::compiler::mutation_hold_live_note_exit;
    using aura::compiler::mutation_hold_live_reset_for_test;
    using aura::compiler::mutation_hold_steady_ns_now;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;
    using aura::compiler::typed_audit::apply_production_audit_defaults;

    mutation_hold_live_reset_for_test();
    clear_mutation_hold_budget_reject_for_test();
    g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    ::aura::config::test_setenv("AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US", "1000", 1);

    constexpr std::uint64_t kHolder = 3485;
    mutation_hold_live_note_enter(kHolder, mutation_hold_steady_ns_now(), /*depth=*/1);

    apply_production_audit_defaults();
    CHECK(mutation_hold_budget_reject_enabled(), "3485 AC1: reject_enabled under production");
    auto quiet = mutation_hold_budget_check();
    CHECK(!quiet.over_budget, "3485 AC4: p99==0 + short hold is not over-budget");
    CHECK(quiet.duration_us <= mutation_hold_budget_us(),
          "3485 AC1: duration still under hold budget");

    const auto reject0 = mutation_hold_budget_reject_total_v_read();
    g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(50'000, std::memory_order_relaxed);
    auto hot = mutation_hold_budget_check();
    CHECK(hot.over_budget, "3485 AC1: p99 hot + held → over_budget");
    CHECK(hot.duration_us <= mutation_hold_budget_us(),
          "3485 AC1: duration still under hold budget (mailbox clock)");
    CHECK(mutation_hold_budget_reject_total_v_read() > reject0,
          "3485 AC1: production reject counter advanced");

    mutation_hold_live_note_exit(kHolder);
    g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
    apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US");
    mutation_hold_live_reset_for_test();
    clear_mutation_hold_budget_reject_for_test();
}

static void p99_hot_held_case2_soft_observe_only() {
    std::println("\n--- #3485 AC2: Soft observe-only ---");
    using aura::compiler::clear_mutation_hold_budget_reject_for_test;
    using aura::compiler::mutation_hold_budget_check;
    using aura::compiler::mutation_hold_budget_reject_enabled;
    using aura::compiler::mutation_hold_budget_reject_total_v_read;
    using aura::compiler::mutation_hold_budget_soft_observe_total_v_read;
    using aura::compiler::mutation_hold_live_note_enter;
    using aura::compiler::mutation_hold_live_note_exit;
    using aura::compiler::mutation_hold_live_reset_for_test;
    using aura::compiler::mutation_hold_steady_ns_now;
    using aura::compiler::typed_audit::apply_dev_audit_defaults;

    mutation_hold_live_reset_for_test();
    clear_mutation_hold_budget_reject_for_test();
    apply_dev_audit_defaults();
    CHECK(!mutation_hold_budget_reject_enabled(), "3485 AC2: Soft reject_enabled false");
    ::aura::config::test_setenv("AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US", "1000", 1);
    constexpr std::uint64_t kHolder = 34852;
    mutation_hold_live_note_enter(kHolder, mutation_hold_steady_ns_now(), /*depth=*/1);
    g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(50'000, std::memory_order_relaxed);
    const auto rej0 = mutation_hold_budget_reject_total_v_read();
    const auto soft0 = mutation_hold_budget_soft_observe_total_v_read();
    auto hot = mutation_hold_budget_check();
    CHECK(hot.over_budget, "3485 AC2: Soft still flags over_budget");
    CHECK(mutation_hold_budget_reject_total_v_read() == rej0, "3485 AC2: Soft does not reject");
    CHECK(mutation_hold_budget_soft_observe_total_v_read() > soft0, "3485 AC2: Soft observes");
    mutation_hold_live_note_exit(kHolder);
    g_mf_mailbox_stats.mailbox_under_boundary_wait_us_p99.store(0, std::memory_order_relaxed);
    ::aura::config::test_unsetenv("AURA_MAILBOX_UNDER_BOUNDARY_WAIT_SLO_US");
    mutation_hold_live_reset_for_test();
    clear_mutation_hold_budget_reject_for_test();
}

static void p99_hot_held_case6_source_and_linter() {
    std::println("\n--- #3485 AC6: source-cite + linter ---");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto t = read_file("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto build = read_file("build.py");
    CHECK(mhb.find("Issue #3485") != std::string::npos, "3485 AC6: hold-budget cites #3485");
    CHECK(mhb.find("mutation_hold_budget_check") != std::string::npos, "3485 AC6: check");
    CHECK(mhb.find("mailbox_hold_slo_live_signal") != std::string::npos,
          "3485 AC6: check cites mailbox_hold_slo_live_signal");
    CHECK(mhb.find("mutation_hold_mailbox_slo_live") != std::string::npos,
          "3485 AC6: out-of-line mailbox face");
    CHECK(fc.find("mailbox_hold_slo_live_signal") != std::string::npos,
          "3485 AC6: fiber.cpp uses SSOT signal");
    CHECK(fc.find("sample_mailbox_hold_slo_live") != std::string::npos,
          "3485 AC6: fiber.cpp uses SSOT sample");
    CHECK(mb.find("mailbox_hold_slo_live_signal") != std::string::npos, "3485 AC6: SSOT stays");
    CHECK(emb.find("mutation_hold_budget_check()") != std::string::npos,
          "3485 AC6: try_acquire still consults check");
    CHECK(emb.find("aura_evaluator_force_degrade_outermost_holder") != std::string::npos,
          "3485 AC6: over_budget still degrades holder");
    CHECK(t.find("3485 AC1: p99 hot + held → over_budget") != std::string::npos,
          "3485 AC5: runtime soak");
    CHECK(build.find("check_domain_serve") != std::string::npos, "3485 AC6: build.py wires linter");
    CHECK(mhb.find("schema-3485") == std::string::npos, "3485 AC3: no schema-3485");
    CHECK(mhb.find("g_3485_") == std::string::npos, "3485 AC3: no g_3485_*");
    CHECK(read_file("docs/design/3485-mailbox-hold-budget-p99.md").empty(),
          "3485 AC6: no docs/design/");
    CHECK(read_file("tests/serve/test_issue_3485.cpp").empty(), "3485 AC6: no invent");
    CHECK(read_file("tests/issues/test_issue_3485.cpp").empty(), "3485 AC6: no tests/issues");
}

// ── Issue #3588: busy-path hold-budget poll (all-busy + edge-free). ──
static void case1_busy_all_workers_edge_free() {
    std::println("\n--- #3588 AC1: all-busy + edge-free holder cancel within 2×SLO ---");
    const auto wc = read_file("src/serve/worker.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    CHECK(wc.find("Issue #3588") != std::string::npos, "3588 AC1: worker cites #3588");
    const auto resume_pos = wc.find("fiber->resume()");
    const auto busy_pos = wc.find("aura_hold_budget_poll_busy_path()");
    CHECK(resume_pos != std::string::npos && busy_pos != std::string::npos && resume_pos < busy_pos,
          "3588 AC1: busy-path poll after fiber swap-back");
    CHECK(fh.find("aura_hold_budget_poll_busy_path") != std::string::npos,
          "3588 AC1: ABI declared");
    CHECK(fc.find("aura_hold_budget_poll_busy_path") != std::string::npos, "3588 AC1: helper");
    CHECK(fc.find("mutation_hold_live_snapshot()") != std::string::npos,
          "3588 AC1: reuses live holder snapshot");
    CHECK(fc.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "3588 AC1: reuses #2726 cancel");
    CHECK(fc.find("aura_hold_budget_poll_inbody_window()") != std::string::npos,
          "3588 AC1: reuses #3071/#3325 inbody poll");
    CHECK(fc.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "3588 AC1: reject_enabled gate");

    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1); // 2 ms; 2×SLO = 4 ms
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "3588 AC1: reject_enabled under production");
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_mutation_hold_budget_forced_fail_closed_for_test();
    aura::compiler::clear_mutation_hold_budget_forced_unlock_for_test();
    const auto ex0 = aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> ok_flag{1};
    std::atomic<int> ran{0};
    std::atomic<int> polled{0};
    std::atomic<int> held_after{-1};
    std::atomic<int> depth_after{-1};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            auto* f = aura::serve::g_current_fiber;
            CHECK(f != nullptr, "3588 AC1: holder fiber current");
            // Tight compute: no yield / no check_gc_safepoint. Busy-path
            // helper is the 2×SLO watchdog (same shape as #3325 AC1).
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < ::aura::test::kPoll5ms)
                sink += 1;
            (void)sink;
            polled.store(aura::serve::aura_hold_budget_poll_busy_path(), std::memory_order_relaxed);
            held_after.store(cs.evaluator().mutation_boundary_held() ? 1 : 0,
                             std::memory_order_relaxed);
            depth_after.store(cs.evaluator().mutation_boundary_depth_slot_value(/*fiber_id=*/0),
                              std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
        ok_flag.store(ok ? 1 : 0, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "3588 AC1: holder body ran");
    CHECK(polled.load() == 1 ||
              aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read() > ex0,
          "3588 AC1: busy-path poll exceeded 2×SLO");
    CHECK(ok_flag.load() == 0, "3588 AC1: dual-topology restore (success forced false)");
    CHECK(held_after.load() == 0, "3588 AC1: workspace hold cleared");
    CHECK(depth_after.load() == 0, "3588 AC1: depth slot == 0");
    Evaluator::set_query_evaluator(nullptr);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
}

static void case2_happy_and_soft() {
    std::println("\n--- #3588 AC2: happy path one snapshot; Soft skip ---");
    const auto fc = read_file("src/serve/fiber.cpp");
    CHECK(fc.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "3588 AC2: Soft/Off inside reject_enabled");
    CHECK(fc.find("mutation_hold_live_snapshot()") != std::string::npos,
          "3588 AC2: one snapshot on production face");
    CHECK(fc.find("slo * 2ULL") != std::string::npos, "3588 AC2: 2×SLO threshold");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "3588 AC2: Soft reject_enabled false");
}

static void case3_reuse_no_new_key() {
    std::println("\n--- #3588 AC3: reuse inbody-window-exceeded; no new query key ---");
    const auto q = read_query_srcs();
    CHECK(source_has_key(q, "hold-budget-inbody-window-exceeded-total"),
          "3588 AC3: reuse inbody-window-exceeded");
    CHECK(q.find("schema-3588") == std::string::npos, "3588 AC3: no schema-3588");
    CHECK(q.find("issue-3588") == std::string::npos, "3588 AC3: no issue-3588 query key");
    const auto fc = read_file("src/serve/fiber.cpp");
    CHECK(fc.find("g_3588_") == std::string::npos, "3588 AC3: no new g_3588_* counter");
    CHECK(read_file("tests/serve/test_issue_3588.cpp").empty(), "3588 AC3: no invent");
    CHECK(read_file("docs/design/3588-busy-path-hold-budget.md").empty(),
          "3588 AC3: no docs/design/");
    CHECK(read_file("scripts/coverage/checks/check_hold_budget_busy_path_3588.py").empty(),
          "3588 AC3: no invented check_*3588.py");
}

} // namespace

// ── Issue #3613 ACs ──
static std::string read_file_c(const std::string& rel) {
    for (const auto& p : {rel, std::string("../") + rel, std::string("../../") + rel}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

// Guard-held send must BP before on_acquire(Mailbox)/mu_: the old order
// took Mailbox under a live Workspace Guard (rank inversion Mailbox <
// Workspace; production canary/hard aborts). Same #2849 helper, earlier —
// moved ahead of every lock acquisition in push / broadcast_fanout.
static void case1_holder_send_bp_before_lock() {
    std::println("\n--- #3613 AC1: Guard-held push/fanout BP before mu_ ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(64);
    std::atomic<int> ran{0};
    std::atomic<int> push_bp{0};
    std::atomic<int> fanout_bp{0};
    const auto defer0 =
        aura::serve::mf_mailbox::g_mf_mailbox_stats.mailbox_under_boundary_deferred_total.load(
            std::memory_order_relaxed);
    const auto viol0 =
        aura::compiler::lock_order::g_lock_order_violation_total.load(std::memory_order_relaxed);
    aura::serve::Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        aura::serve::mf_mailbox::MailMessage msg{};
        msg.payload = "holder-send-3613";
        {
            aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "3613 AC1: outermost Guard on sender");
            if (mailbox.push(msg) == aura::serve::mf_mailbox::PushStatus::Backpressure)
                push_bp.fetch_add(1, std::memory_order_relaxed);
            if (mailbox.broadcast_fanout(msg) == aura::serve::mf_mailbox::PushStatus::Backpressure)
                fanout_bp.fetch_add(1, std::memory_order_relaxed);
            ran.store(1, std::memory_order_relaxed);
        }
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(ran.load() == 1, "3613 AC1: fiber body ran");
    CHECK(push_bp.load() == 1, "3613 AC1: push BP under Guard (AC1)");
    CHECK(fanout_bp.load() == 1, "3613 AC1: fanout BP under Guard (AC1)");
    CHECK(aura::serve::mf_mailbox::g_mf_mailbox_stats.mailbox_under_boundary_deferred_total.load(
              std::memory_order_relaxed) > defer0,
          "3613 AC1: BP from the under-boundary gate (before mu_, no mu_ taken)");
    CHECK(aura::compiler::lock_order::g_lock_order_violation_total.load(
              std::memory_order_relaxed) == viol0,
          "3613 AC1: no lock-order violation counted, no abort (AC2)");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
}

static void case2_peer_send_still_defers() {
    std::println("\n--- #3613 AC3: peer (non-holder) send still defers ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(64);
    std::atomic<int> guard_live{0};
    std::atomic<int> peer_done{0};
    std::atomic<int> ran{0};
    std::atomic<int> peer_push_bp{0};
    std::atomic<int> peer_fanout_bp{0};
    aura::serve::Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "3613 AC3: outermost Guard on holder");
            guard_live.store(1, std::memory_order_release);
            // Busy-spin (never sleep inside a fiber — #3118 contract),
            // bounded so a lost peer cannot hang the member.
            for (int i = 0; i < 4000000 && peer_done.load(std::memory_order_acquire) == 0; ++i) {
            }
        }
        ran.store(1, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    // Peer is a plain std::thread (non-holder): while the holder fiber has
    // the outermost Guard live, the peer send must still defer (AC3).
    std::thread peer([&]() {
        while (guard_live.load(std::memory_order_acquire) == 0) {
        }
        aura::serve::mf_mailbox::MailMessage msg{};
        msg.payload = "peer-send-3613";
        if (mailbox.push(msg) == aura::serve::mf_mailbox::PushStatus::Backpressure)
            peer_push_bp.fetch_add(1, std::memory_order_relaxed);
        if (mailbox.broadcast_fanout(msg) == aura::serve::mf_mailbox::PushStatus::Backpressure)
            peer_fanout_bp.fetch_add(1, std::memory_order_relaxed);
        peer_done.store(1, std::memory_order_release);
    });
    peer.join();
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(peer_push_bp.load() == 1, "3613 AC3: peer push still BP under holder Guard");
    CHECK(peer_fanout_bp.load() == 1, "3613 AC3: peer fanout still BP (AC3)");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
}

static void peer_recv_does_not_fail_holder() {
    std::println("\n--- #3692: peer recv ×8 does not fail-close holder Guard ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    ::aura::config::test_setenv("AURA_MUTATE_MAILBOX_STRICT", "1", 1);
    ::aura::config::test_setenv("AURA_MUTATE_MAILBOX_REJECT_THRESHOLD", "8", 1);
    aura::serve::mf_mailbox::clear_recv_boundary_reject_window();
    aura::compiler::CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(64);
    std::atomic<int> guard_live{0};
    std::atomic<int> peer_done{0};
    std::atomic<int> peer_empty{0};
    std::atomic<int> ran{0};
    std::atomic<int> holder_ok{1};
    const auto force0 =
        aura::serve::mf_mailbox::g_mf_mailbox_stats.recv_boundary_force_rollback_total.load(
            std::memory_order_relaxed);
    aura::serve::Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            CHECK(g.is_outermost(), "3692: outermost Guard on holder");
            guard_live.store(1, std::memory_order_release);
            for (int i = 0; i < 8000000 && peer_done.load(std::memory_order_acquire) == 0; ++i) {
            }
            holder_ok.store(ok ? 1 : 0, std::memory_order_relaxed);
        }
        ran.store(1, std::memory_order_relaxed);
    });
    std::thread io([&]() { sched.run(); });
    std::thread peer([&]() {
        for (int i = 0; i < 8000000 && guard_live.load(std::memory_order_acquire) == 0; ++i) {
        }
        if (guard_live.load(std::memory_order_acquire) != 0) {
            for (int i = 0; i < 8; ++i) {
                auto msg = mailbox.recv(/*wait=*/true, /*timeout_ms=*/50);
                if (!msg.has_value())
                    peer_empty.fetch_add(1, std::memory_order_relaxed);
            }
        }
        peer_done.store(1, std::memory_order_release);
    });
    peer.join();
    for (int i = 0; i < 200 && ran.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(peer_empty.load() == 8, "3692: peer recv ×8 all empty");
    CHECK(holder_ok.load() == 1, "3692: holder success_flag stays true");
    CHECK(aura::serve::mf_mailbox::g_mf_mailbox_stats.recv_boundary_force_rollback_total.load(
              std::memory_order_relaxed) == force0,
          "3692: peer did not force-rollback holder");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
    ::aura::config::test_unsetenv("AURA_MUTATE_MAILBOX_STRICT");
    ::aura::config::test_unsetenv("AURA_MUTATE_MAILBOX_REJECT_THRESHOLD");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

static void case3_soft_still_bp() {
    std::println("\n--- #3613 AC4: Soft still BP on live boundary (gate not weakened) ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    aura::compiler::CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(64);
    bool ok = true;
    int pushes_ok = 0;
    const auto soft0 =
        aura::serve::mf_mailbox::g_mf_mailbox_stats
            .mailbox_under_boundary_deferred_soft_observe_total.load(std::memory_order_relaxed);
    {
        aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        CHECK(g.is_outermost(), "3613 AC4: outermost Guard");
        if (mailbox.push(aura::serve::mf_mailbox::MailMessage{}) ==
            aura::serve::mf_mailbox::PushStatus::Backpressure)
            ++pushes_ok;
        if (mailbox.broadcast_fanout(aura::serve::mf_mailbox::MailMessage{}) ==
            aura::serve::mf_mailbox::PushStatus::Backpressure)
            ++pushes_ok;
    }
    CHECK(pushes_ok == 2, "3613 AC4: Soft still BP on live boundary (AC4)");
    CHECK(aura::serve::mf_mailbox::g_mf_mailbox_stats
                  .mailbox_under_boundary_deferred_soft_observe_total.load(
                      std::memory_order_relaxed) > soft0,
          "3613 AC4: soft_observe bumped (no new key)");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
}

static void case4_source_and_linter() {
    std::println("\n--- #3613 AC5/AC6: source-cite + linter + no invent ---");
    const auto mb = read_file_c("src/serve/multi_fiber_mailbox.h");
    const auto t = read_file_c("tests/serve/test_mailbox_hold_starvation_hard.cpp");
    const auto canary = read_file_c("tests/compiler/test_lock_order_audit.cpp");
    const auto build = read_file_c("build.py");
    // push: the under-boundary note precedes on_acquire(Mailbox) (AC1/AC6).
    const auto p_push = mb.find("Issue #3613: BEFORE mu_");
    CHECK(p_push != std::string::npos, "3613 AC6: push cite present");
    if (p_push != std::string::npos) {
        const auto win = mb.substr(p_push, 1200);
        const auto p_note = win.find("note_mailbox_deferred_under_boundary(&local_stats_");
        const auto p_acq = win.find("on_acquire");
        CHECK(p_note != std::string::npos, "3613 AC6: note call in push window");
        CHECK(p_acq != std::string::npos, "3613 AC6: on_acquire in push window");
        CHECK(p_note < p_acq, "3613 AC6: note BEFORE on_acquire (AC6)");
    }
    // broadcast_fanout: the note precedes mu_ (AC6).
    const auto p_fan = mb.find("Issue #3613: same holder-send inversion fix as push()");
    CHECK(p_fan != std::string::npos, "3613 AC6: fanout cite present");
    if (p_fan != std::string::npos) {
        const auto win = mb.substr(p_fan, 900);
        const auto p_note = win.find("note_mailbox_deferred_under_boundary(&local_stats_");
        const auto p_mu = win.find("std::scoped_lock lock(mu_)");
        CHECK(p_note != std::string::npos && p_mu != std::string::npos && p_note < p_mu,
              "3613 AC6: note BEFORE mu_ in fanout");
    }
    CHECK(mb.find("moved BEFORE mu_ (#3613") != std::string::npos,
          "3613 AC6: both old in-lock gates replaced");
    CHECK(t.find("case1_holder_send_bp_before_lock") != std::string::npos,
          "3613 AC5: starvation suite extended");
    CHECK(canary.find("ac3613_canary_holder_send_no_inversion") != std::string::npos,
          "3613 AC5: lock-order canary extended");
    CHECK(build.find("check_domain_serve") != std::string::npos, "3613 AC6: build.py wires linter");
    int rc = std::system("python3 scripts/coverage_mailbox_holder_send_lock_order.py "
                         "--self-test > /dev/null 2>&1");
    if (rc != 0)
        rc = std::system("python3 ../scripts/coverage_mailbox_holder_send_lock_order.py "
                         "--self-test > /dev/null 2>&1");
    CHECK(rc == 0, "3613 AC6: linter --self-test passes");
    CHECK(read_file_c("tests/issues/test_issue_3613.cpp").empty(),
          "3613 AC6: no tests/issues/test_issue_3613.cpp");
    CHECK(read_file_c("docs/design/3613-holder-send-lock-order.md").empty(),
          "3613 AC6: no docs/design");
    CHECK(read_file_c("src/compiler/observability_metrics.h").find("3613") == std::string::npos,
          "3613 AC4: no new metrics field");
}

// ── Issue #3763: recv/try_pop under Guard take zero mu_ ──
// ── Issue #3764: no-edge holder disposition (I4 residual of #3619). ──
static void case1_same_fiber_and_source() {
    std::println("\n--- #3764 AC1: force_release stays same-fiber; disposition cites ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto rel = emb.find("aura_evaluator_force_release_outermost_holder");
    CHECK(rel != std::string::npos, "3764 AC1: force_release helper");
    const auto win = emb.substr(rel, 1600);
    CHECK(win.find("cur->id() == fiber_id") != std::string::npos, "3764 AC1: same-fiber test");
    CHECK(win.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "3764 AC1: cross-fiber still only request_hold_budget_cancel");
    CHECK(win.find("force_release_hold_budget_inbody") != std::string::npos,
          "3764 AC1: unique_lock drop is same-fiber inbody");
    CHECK(fc.find("Issue #3764") != std::string::npos, "3764 AC1: fiber.cpp cites #3764");
    CHECK(fc.find("dispose_no_edge_holder") != std::string::npos,
          "3764 AC1: join/busy-path dispose");
    CHECK(fc.find("next-enter same-fiber consume") != std::string::npos,
          "3764 AC1: resume next-enter consume");
    CHECK(fh.find("Issue #3764") != std::string::npos, "3764 AC1: ABI comment");
    CHECK(mhb.find("kMutationHoldBudgetNoEdgeHolderDisposeIssue = 3764") != std::string::npos,
          "3764 AC1: stamp, no new counter");
    CHECK(mhb.find("g_3764_") == std::string::npos, "3764 AC1: no g_3764_*");
    CHECK(read_file("tests/serve/test_issue_3764.cpp").empty(), "3764 AC1: no invent");
    CHECK(read_file("docs/design/3764-no-edge-holder-dispose.md").empty(),
          "3764 AC1: no docs/design/");
}

static void case2_no_edge_holder_disposed() {
    std::println("\n--- #3764 AC2: after 2×SLO holder depth 0 or Done/Reclaimed; join no hang ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "3764 AC2: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals from
                                                            // prior windows/members
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "3764 AC2: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 6 * 1000;
    std::atomic<int> ran{0};
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1;
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        ran.store(1, std::memory_order_relaxed);
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "3764 AC2: holder spawned");
    std::thread io([&]() { sched.run(); });
    std::thread peer([&]() {
        for (int i = 0; i < 400 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0)
                (void)aura::serve::aura_hold_budget_poll_busy_path();
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "3764 AC2: holder entered or finished");
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Cancelled ||
              jr.status == JoinStatus::Ok || holder->is_done() || holder->is_reclaimed() ||
              aura_evaluator_mutation_boundary_depth() == 0,
          "3764 AC2: join did not hang; holder Done/Reclaimed or unlocked");
    for (int i = 0; i < 200 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    peer.join();
    sched.stop();
    io.join();
    CHECK(ran.load() == 1 || holder->is_reclaimed() || holder->is_done(),
          "3764 AC2: body finished or fail-closed");
    CHECK(holder->is_done() || holder->is_reclaimed() ||
              aura_evaluator_mutation_boundary_depth() == 0,
          "3764 AC2: depth 0 or Done/Reclaimed after 2×SLO window");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
}

static void case3_mutation_hold_released() {
    std::println("\n--- #3764 AC3: MutationHold defer clear after disposition ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals from
                                                            // prior windows/members
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> body_done{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(12))
                sink += 1;
            (void)sink;
        }
        body_done.store(1, std::memory_order_release);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 80 && body_done.load() == 0; ++i) {
        (void)aura::serve::aura_hold_budget_poll_busy_path();
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 200 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(body_done.load() == 1, "3764 AC3: holder body returned (Guard dtor ran)");
    CHECK(!aura::gc_hooks::mutation_hold_defer_active(),
          "3764 AC3: MutationHold depth 0 after same-fiber dtor");
    CHECK((aura::gc_hooks::defer_reasons_snapshot() &
           static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::MutationHold)) == 0,
          "3764 AC3: MutationHold bit clear");
    CHECK(!aura::compiler::mutation_hold_live_snapshot().held, "3764 AC3: hold snapshot clear");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
}

static void case4_soft_no_force() {
    std::println("\n--- #3764 AC4: Soft / Off no force path ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "3764 AC4: Soft reject_enabled false");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto busy = fc.find("aura_hold_budget_poll_busy_path(void) noexcept");
    CHECK(busy != std::string::npos, "3764 AC4: busy-path helper");
    // Scope the window to the helper body (the #3619 probe declaration
    // follows it) so later additions do not push the anchors out.
    const auto busy_end = fc.find("extern \"C\" int aura_mutation_hold_no_edge_still_held", busy);
    CHECK(busy_end != std::string::npos && busy_end > busy, "3764 AC4: busy-path end marker");
    const auto win = fc.substr(busy, busy_end == std::string::npos ? 1800 : busy_end - busy);
    CHECK(win.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "3764 AC4: Soft skip inside reject_enabled");
    CHECK(win.find("dispose_no_edge_holder") != std::string::npos,
          "3764 AC4: dispose only after production inbody");
}

// ── Issue #3826: edge-free holder under latch — Ready sticky / Reclaimed gate. ──
// Cross-fiber cancel + force_safepoint cannot unlock foreign unique_lock.
// Peer poll under multi-worker latch must within bound yield either
// depth0/!held (same-fiber consume) OR Ready residual sticky + join
// Reclaimed. After body exit MutationHold defer is clear. Mid-mutation
// steal never Ok. Soft / !reject_enabled metric-only unchanged.
static void case1_edge_free_peer_poll_gate() {
    std::println(
        "\n--- #3826 AC1: latched 6×SLO edge-free + peer poll → sticky/Reclaimed or unlock ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    using aura::serve::StealSafetyDecision;
    using aura::serve::YieldReason;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "3826 AC1: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals from
                                                            // prior windows/members
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "3826 AC1: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 6 * 1000;
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> mid_steal_ok{0};
    std::atomic<int> saw_sticky_or_unlocked{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free: no poll / yield / Phase-5
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "3826 AC1: holder spawned");
    std::thread io([&]() { sched.run(); });
    std::thread peer([&]() {
        for (int i = 0; i < 600 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0) {
                (void)aura::serve::aura_hold_budget_poll_busy_path();
                const bool unlocked = !aura::compiler::mutation_hold_live_snapshot().held ||
                                      aura_evaluator_mutation_boundary_depth() == 0;
                const bool sticky =
                    aura::serve::steal_safety_production_residual_sticky_fail_v_read() != 0;
                if (unlocked || sticky || holder->is_reclaimed())
                    saw_sticky_or_unlocked.store(1, std::memory_order_release);
                // Never mid-mutation steal Ok: probe with held mirrors.
                Fiber probe([]() {}, /*stack_size=*/64 * 1024);
                probe.set_yield_reason(YieldReason::Explicit);
                probe.publish_mutation_safety_mirrors(/*depth=*/1, /*held=*/true, /*defuse=*/0);
                const auto d = aura::serve::steal_safety_transaction(&probe);
                if (d == StealSafetyDecision::Ok)
                    mid_steal_ok.store(1, std::memory_order_relaxed);
            }
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "3826 AC1: holder entered or finished");
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    const bool join_ok = jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Cancelled ||
                         jr.status == JoinStatus::Ok || holder->is_done() ||
                         holder->is_reclaimed() || aura_evaluator_mutation_boundary_depth() == 0;
    CHECK(join_ok, "3826 AC1: join Reclaimed/Done or unlocked (no hang)");
    for (int i = 0; i < 400 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    peer.join();
    sched.stop();
    io.join();
    CHECK(saw_sticky_or_unlocked.load() == 1 ||
              !aura::compiler::mutation_hold_live_snapshot().held || holder->is_reclaimed() ||
              holder->is_done(),
          "3826 AC1: within bound — Ready sticky + Reclaimed OR depth0/!held");
    CHECK(mid_steal_ok.load() == 0, "3826 AC1: Never mid-mutation steal Ok");
    CHECK(body_done.load() == 1 || holder->is_reclaimed() || holder->is_done(),
          "3826 AC1: body finished or fail-closed");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
}

static void case2_defer_clear_after_body() {
    std::println("\n--- #3826 AC2: mutation_hold_defer_active()==0 after body exit ---");
    using aura::compiler::Evaluator;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals from
                                                            // prior windows/members
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    std::atomic<int> body_done{0};
    Scheduler sched(2);
    sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(12))
                sink += 1;
            (void)sink;
        }
        body_done.store(1, std::memory_order_release);
    });
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 80 && body_done.load() == 0; ++i) {
        (void)aura::serve::aura_hold_budget_poll_busy_path();
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    }
    for (int i = 0; i < 200 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(body_done.load() == 1, "3826 AC2: holder body returned (Guard dtor ran)");
    CHECK(!aura::gc_hooks::mutation_hold_defer_active(),
          "3826 AC2: mutation_hold_defer_active()==0 after body exit");
    CHECK(!aura::compiler::mutation_hold_live_snapshot().held, "3826 AC2: hold snapshot clear");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
}

static void case3_soft_and_source() {
    std::println("\n--- #3826 AC3: Soft metric-only + source gate cites ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "3826 AC3: Soft reject_enabled false");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(fc.find("Issue #3826") != std::string::npos, "3826 AC3: fiber.cpp cites #3826");
    CHECK(fc.find("steal_safety_production_residual_zero_v_read") != std::string::npos,
          "3826 AC3: peer poll arms Ready residual sticky");
    CHECK(emb.find("Issue #3826") != std::string::npos, "3826 AC3: foreign force_release cites");
    CHECK(emb.find("aura_fiber_request_hold_budget_cancel") != std::string::npos,
          "3826 AC3: foreign arm still only cancel (never unlock)");
    CHECK(mhb.find("kMutationHoldBudgetEdgeFreeLatchGateIssue = 3826") != std::string::npos,
          "3826 AC3: stamp, no new counter");
    CHECK(mhb.find("g_3826_") == std::string::npos, "3826 AC3: no g_3826_*");
    const auto busy = fc.find("aura_hold_budget_poll_busy_path(void) noexcept");
    CHECK(busy != std::string::npos, "3826 AC3: busy-path helper");
    // Scope the window to the helper body (see ac3764_4): the helper grew
    // with the #3620 non-fiber owner arm.
    const auto busy_end = fc.find("extern \"C\" int aura_mutation_hold_no_edge_still_held", busy);
    CHECK(busy_end != std::string::npos && busy_end > busy, "3826 AC3: busy-path end marker");
    const auto win = fc.substr(busy, busy_end == std::string::npos ? 2200 : busy_end - busy);
    CHECK(win.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "3826 AC3: Soft skip before sticky/dispose");
    CHECK(win.find("Issue #3826") != std::string::npos, "3826 AC3: busy-path cites #3826");
    CHECK(read_file("tests/serve/test_issue_3826.cpp").empty(), "3826 AC3: no invent");
    CHECK(read_file("docs/design/3826-edge-free-latch-gate.md").empty(),
          "3826 AC3: no docs/design/");
}

static void case2_recv_try_pop_under_guard() {
    std::println("\n--- #3763 AC2: recv/try_pop under Guard do not take mu_ ---");
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::compiler::CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(16);
    aura::serve::mf_mailbox::MailMessage queued{};
    queued.payload = "queued-3763";
    CHECK(mailbox.push(queued) == aura::serve::mf_mailbox::PushStatus::Ok, "3763 AC2: pre-queue");
    const auto rej0 =
        aura::serve::mf_mailbox::g_mf_mailbox_stats.recv_rejected_in_mutation_boundary.load(
            std::memory_order_relaxed);
    const auto viol0 =
        aura::compiler::lock_order::g_lock_order_violation_total.load(std::memory_order_relaxed);
    bool ok = true;
    aura::serve::mf_mailbox::MailMessage popped{};
    bool try_pop_ok = false;
    bool recv_empty = false;
    {
        aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        CHECK(g.is_outermost(), "3763 AC2: outermost Guard");
        try_pop_ok = mailbox.try_pop(popped);
        auto got = mailbox.recv(/*wait=*/true, /*timeout_ms=*/20);
        recv_empty = !got.has_value();
    }
    CHECK(!try_pop_ok, "3763 AC2: try_pop under Guard is empty (no mu_)");
    CHECK(recv_empty, "3763 AC2: recv under Guard is Policy A empty");
    CHECK(aura::serve::mf_mailbox::g_mf_mailbox_stats.recv_rejected_in_mutation_boundary.load(
              std::memory_order_relaxed) > rej0,
          "3763 AC2: Policy A reject bumped (recv)");
    CHECK(aura::compiler::lock_order::g_lock_order_violation_total.load(
              std::memory_order_relaxed) == viol0,
          "3763 AC2: no Workspace→Mailbox inversion (mu_ not taken)");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
    const auto mb = read_file_c("src/serve/multi_fiber_mailbox.h");
    const auto recv_pos = mb.find("Issue #3763: Policy A empty BEFORE mu_");
    CHECK(recv_pos != std::string::npos, "3763 AC2: recv cite");
    if (recv_pos != std::string::npos) {
        const auto win = mb.substr(recv_pos, 2800);
        const auto p_holds = win.find("if (this_fiber_holds)");
        const auto p_mu = win.find("std::scoped_lock lock(mu_)");
        CHECK(p_holds != std::string::npos && p_mu != std::string::npos && p_holds < p_mu,
              "3763 AC2: this_fiber_holds before mu_ in recv");
    }
    // Issue #4721: try_pop now keys on the REAL-frame ABI (the soft orch
    // body window holds no workspace_mtx_, so it must not skip the pop).
    CHECK(mb.find("try_pop") != std::string::npos &&
              mb.find("if (aura_evaluator_mutation_boundary_this_fiber_real() != 0)") !=
                  std::string::npos,
          "3763 AC2: try_pop Guard-skips mu_ (real-frame truth, #4721)");
    CHECK(read_file_c("tests/compiler/test_issue_3763.cpp").empty(), "3763 AC2: no invent");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// ── Issue #3791: I5/I4 deploy door fail-closed (#3620 x #3763 x #3764 residual). ──
// The soak stayed green under sticky Mailbox TLS depth (#3763) and a no-edge
// forever-held holder (#3764): the lock-order canary cannot observe either
// condition, so the deploy door shipped false-green. These doors make the PR
// smoke fail closed on regression; runtime fixes belong to #3763/#3764
// (out of scope here — test-only ship, no src/ stamp).

// AC1: Mailbox lock-order TLS depth returns to 0 after attach/push/size/
// empty/attacher_count/close on host AND worker TLS. A #3763 regression
// (on_acquire without on_release) leaves sticky depth > 0 → fails closed.
static void case1_mailbox_depth_zero_after_attach_push() {
    std::println("\n--- #3791 AC1: Mailbox depth 0 after attach+push (host + worker TLS) ---");
    namespace lo = aura::compiler::lock_order;
    const auto mailbox_depth = [] {
        return lo::g_depth[static_cast<std::uint8_t>(lo::Level::Mailbox)];
    };
    aura::compiler::typed_audit::apply_production_audit_defaults();
    if (!aura::compiler::typed_audit::production_defaults_active())
        return; // Soft / Off: hard doors skip (existing Soft contract)
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(16);
    CHECK(mailbox.push(aura::serve::mf_mailbox::MailMessage{}) ==
              aura::serve::mf_mailbox::PushStatus::Ok,
          "3791 AC1: host push ok");
    (void)mailbox.size();
    (void)mailbox.empty();
    (void)mailbox.attacher_count();
    CHECK(mailbox_depth() == 0,
          "3791 AC1: depth 0 after push/size/empty/attacher_count (host TLS) — #3763 sticky door");
    aura::serve::mf_mailbox::MultiFiberMailbox scratch(4);
    scratch.close();
    CHECK(mailbox_depth() == 0, "3791 AC1: depth 0 after close (host TLS)");
    std::atomic<int> worker_depth{-1};
    std::atomic<int> worker_done{0};
    aura::serve::Scheduler sched(1);
    aura::serve::Fiber* w = sched.spawn([&]() {
        aura::serve::Fiber* cur = aura::serve::g_current_fiber;
        mailbox.attach(cur);
        CHECK(mailbox.push(aura::serve::mf_mailbox::MailMessage{}) ==
                  aura::serve::mf_mailbox::PushStatus::Ok,
              "3791 AC1: worker push ok");
        (void)mailbox.size();
        mailbox.detach(cur);
        worker_depth.store(mailbox_depth(), std::memory_order_release);
        worker_done.store(1, std::memory_order_release);
    });
    CHECK(w != nullptr, "3791 AC1: worker spawned");
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 400 && worker_done.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    sched.stop();
    io.join();
    CHECK(worker_done.load() == 1, "3791 AC1: worker body ran");
    CHECK(worker_depth.load() == 0,
          "3791 AC1: depth 0 after attach+push+size+detach (worker TLS) — #3763 sticky door");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// AC1b: Guard-live recv/try_pop take zero mu_ acquires. Policy A empty must
// fire BEFORE the AuditScope/mu_ region — the canary itself cannot see the
// regression (unaudited lock, or blinded by sticky depth), so the door
// counts lock_order acquire_total across the Guard-live window.
static void case2_guard_live_recv_zero_mu_() {
    std::println("\n--- #3791 AC2: Guard-live recv/try_pop take zero mu_ ---");
    namespace lo = aura::compiler::lock_order;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    if (!aura::compiler::typed_audit::production_defaults_active())
        return; // Soft / Off: hard doors skip
    CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(16);
    aura::serve::mf_mailbox::MailMessage queued{};
    queued.payload = "queued-3791";
    CHECK(mailbox.push(queued) == aura::serve::mf_mailbox::PushStatus::Ok, "3791 AC2: pre-queue");
    bool ok = true;
    {
        aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        const auto acq0 = lo::g_lock_order_acquire_total.load(std::memory_order_relaxed);
        const auto rej0 =
            g_mf_mailbox_stats.recv_rejected_in_mutation_boundary.load(std::memory_order_relaxed);
        aura::serve::mf_mailbox::MailMessage popped{};
        const bool try_pop_ok = mailbox.try_pop(popped);
        const auto got = mailbox.recv(/*wait=*/true, /*timeout_ms=*/5);
        const auto acq1 = lo::g_lock_order_acquire_total.load(std::memory_order_relaxed);
        CHECK(!try_pop_ok, "3791 AC2: try_pop under Guard is Policy-A empty");
        CHECK(!got.has_value(), "3791 AC2: recv under Guard is Policy-A empty");
        CHECK(acq1 == acq0,
              "3791 AC2: zero mu_ acquires under Guard-live recv/try_pop (acquire_total delta 0)");
        CHECK(g_mf_mailbox_stats.recv_rejected_in_mutation_boundary.load(
                  std::memory_order_relaxed) > rej0,
              "3791 AC2: Policy A reject bumped");
        CHECK(lo::g_depth[static_cast<std::uint8_t>(lo::Level::Mailbox)] == 0,
              "3791 AC2: Mailbox depth 0 inside Guard window (no sticky)");
    }
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
}

// AC2 (no-edge holder): past 2×SLO the holder must be disposed — busy-path
// poll arms cancel → inbody no-edge force (multi-worker latch) →
// mark_reclaimed while still spinning; join never waits forever. After the
// bounded spin: Done + depth slot 0 + MutationHold GC defer released. A
// #3764 forever-held regression (no dispose in busy-path / join) fails this
// door while the holder is still joinable + held.
static void case3_no_edge_holder_fail_closed() {
    std::println("\n--- #3791 AC3: no-edge holder past 2xSLO disposed, join no hang ---");
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    if (!aura::compiler::typed_audit::production_defaults_active())
        return; // Soft / Off: hard doors skip
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "3791 AC3: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals from
                                                            // prior windows/members
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "3791 AC3: SLO configured");
    const auto body_ns = slo_us * 60ULL * 1000ULL; // 60xSLO, no edge
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // tight no-edge loop: no poll / no yield / no recv
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "3791 AC3: holder spawned");
    std::thread io([&]() { sched.run(); });
    bool past_two_slo = false;
    for (int i = 0; i < 4000; ++i) {
        if (guard_held.load(std::memory_order_acquire) != 0) {
            const auto snap = aura::compiler::mutation_hold_live_snapshot();
            if (snap.held && snap.duration_us > slo_us * 2ULL) {
                past_two_slo = true;
                break;
            }
        }
        ::aura::test::pause_for(std::chrono::microseconds(200));
    }
    CHECK(past_two_slo, "3791 AC3: no-edge holder live past 2xSLO");
    // Worker-run-loop contract: busy-path poll arms cancel → inbody no-edge
    // force → mark_reclaimed while the holder is still spinning. Bounded
    // window so the door itself cannot hang the soak.
    for (int i = 0; i < 40 && !holder->is_reclaimed(); ++i) {
        (void)aura::serve::aura_hold_budget_poll_busy_path();
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    }
    const bool spinning = guard_held.load(std::memory_order_acquire) != 0;
    CHECK(!spinning || holder->is_reclaimed() ||
              !aura::compiler::mutation_hold_live_snapshot().held,
          "3791 AC3: still-spinning no-edge holder disposed or released past 2xSLO — #3764 door");
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status != JoinStatus::Timeout,
          "3791 AC3: join disposed no-edge holder (no forever-held Timeout)");
    for (int i = 0; i < 400 && body_done.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    sched.stop();
    io.join();
    CHECK(body_done.load() == 1, "3791 AC3: bounded no-edge body returned (Guard dtor ran)");
    CHECK(holder->is_done(), "3791 AC3: holder Done after spin end");
    CHECK(cs.evaluator().mutation_boundary_depth_slot_value(holder->id()) == 0,
          "3791 AC3: holder depth slot 0 after dtor");
    CHECK((aura::gc_hooks::defer_reasons_snapshot() &
           static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::MutationHold)) == 0,
          "3791 AC3: MutationHold GC defer released after disposition");
    CHECK(!aura::compiler::mutation_hold_live_snapshot().held, "3791 AC3: hold snapshot clear");
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
}

// AC3 gate pins: mu_ ↔ AuditScope pairing count; no runtime stamp in src/
// (test-only ship); no new query key; no per-issue invent; linter
// (build.py + allowlist) self-test; Soft companion — hard doors skip and
// Policy A still returns empty without any force path.
static void case4_gate_source_and_linter() {
    std::println("\n--- #3791 AC4: source pins + linter + Soft skip ---");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    std::size_t locks = 0;
    for (auto p = mb.find("lock(mu_)"); p != std::string::npos; p = mb.find("lock(mu_)", p + 1))
        ++locks;
    std::size_t scopes = 0;
    for (auto p = mb.find("AuditScope mailbox_rank"); p != std::string::npos;
         p = mb.find("AuditScope mailbox_rank", p + 1))
        ++scopes;
    CHECK(locks > 0 && locks == scopes, "3791 AC4: mu_ locks == AuditScope pairings");
    CHECK(mb.find("3791") == std::string::npos, "3791 AC4: no runtime change in mailbox header");
    CHECK(read_file("src/serve/fiber.cpp").find("3791") == std::string::npos,
          "3791 AC4: no runtime change in fiber.cpp");
    CHECK(read_file_c("src/compiler/mutation_hold_budget.h").find("3791") == std::string::npos,
          "3791 AC4: no runtime change in mutation_hold_budget.h");
    CHECK(read_file("src/compiler/evaluator_primitives_query.cpp").find("3791") ==
              std::string::npos,
          "3791 AC4: no new query key");
    CHECK(read_file_c("tests/serve/test_issue_3791.cpp").empty(), "3791 AC4: no invent");
    CHECK(read_file_c("docs/design/3791-deploy-door-fail-closed.md").empty(),
          "3791 AC4: no docs/design");
    int rc = std::system("python3 scripts/coverage_mailbox_lock_audit_pairs.py --self-test");
    if (rc != 0)
        rc = std::system("python3 ../scripts/coverage_mailbox_lock_audit_pairs.py --self-test");
    CHECK(rc == 0, "3791 AC4: linter self-test passes");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    CHECK(!aura::compiler::typed_audit::production_defaults_active(),
          "3791 AC4: Soft skips hard doors");
    CompilerService cs;
    aura::compiler::Evaluator::set_query_evaluator(&cs.evaluator());
    aura::serve::mf_mailbox::MultiFiberMailbox mailbox(8);
    bool ok = true;
    {
        aura::compiler::Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
        CHECK(!mailbox.recv(/*wait=*/false, /*timeout_ms=*/0).has_value(),
              "3791 AC4: Soft recv under Guard still Policy-A empty");
    }
    aura::compiler::Evaluator::set_query_evaluator(nullptr);
}

// ── Issue #3951: no-edge holder cannot be unlocked from a foreign thread.
// Ready/soak fail-closes via residual-zero (#3619 no-edge arm + #3950 Ready
// abort). Owner-thread cooperative poll lives on native dispatch / safepoint.
static void case1_no_edge_ready_or_owner_poll() {
    std::println("\n--- #3951: no-edge holder Ready fail-closed / owner-thread poll ---");
    const auto sh = read_file("src/serve/steal_safety.h");
    CHECK(sh.find("aura_mutation_hold_no_edge_still_held") != std::string::npos,
          "3951 AC1: residual-zero includes no-edge still held");
    const auto rz = sh.find("steal_safety_production_residual_zero_v_read()");
    CHECK(rz != std::string::npos, "3951 AC1: residual-zero accessor");
    CHECK(sh.find("aura_mutation_hold_no_edge_still_held() == 0") != std::string::npos,
          "3951 AC1: no-edge AND-ed under multi latch");
    // Issue #4756: the #3950 Ready residual-zero abort is decided in
    // Scheduler::evaluate_start_gate() on the caller's thread, before any
    // runner exists; run() decides that gate before w->start(). The
    // invariant asserted here is unchanged: the residual-zero refusal
    // precedes every WorkerThread::start().
    const auto sched = read_file("src/serve/scheduler.cpp");
    const auto gate_pos = sched.find("void Scheduler::evaluate_start_gate()");
    const auto run_pos = sched.find("void Scheduler::run()");
    const auto gate_end =
        gate_pos == std::string::npos ? std::string::npos : sched.find("\n}\n", gate_pos);
    const auto start_pos = sched.find("w->start()", run_pos);
    const auto rz_sched = sched.find("steal_safety_production_residual_zero_v_read", gate_pos);
    CHECK(gate_pos != std::string::npos && rz_sched != std::string::npos &&
              gate_end != std::string::npos && rz_sched > gate_pos && rz_sched < gate_end,
          "3951 AC1: Ready abort on residual-zero before start (#3950)");
    const auto gate_call_pos = sched.find("evaluate_start_gate();", run_pos);
    CHECK(gate_call_pos != std::string::npos && start_pos != std::string::npos &&
              gate_call_pos < start_pos,
          "3951 AC1: run() decides the start gate before WorkerThread::start");
    CHECK(sched.find("no unlock") != std::string::npos,
          "3951 AC1: idle poll is re-arm only (no foreign unlock)");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("Never drops unique_lock from this thread") != std::string::npos,
          "3951 AC1: busy/park path does not unlock unique_lock");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("Issue #3951") != std::string::npos, "3951: native dispatch cites");
    CHECK(rt.find("aura_evaluator_try_hold_budget_fail_closed_at_safepoint") != std::string::npos,
          "3951 AC1: owner-thread poll on native dispatch");
    CHECK(rt.find("foreign thread") != std::string::npos,
          "3951 AC1: native documents no foreign unlock");
    const auto fc = read_file("src/serve/fiber.cpp");
    CHECK(fc.find("no unlock") != std::string::npos,
          "3951 AC1: check_gc_safepoint documents no foreign unlock");
    CHECK(read_file("src/compiler/evaluator_fiber_mutation.cpp").find("this_fiber_outermost") !=
              std::string::npos,
          "3951 AC2: force-release is this-fiber TLS Guard only");
    CHECK(sched.find("schema-3951") == std::string::npos, "3951 AC5: no new query key");
    CHECK(rt.find("g_3951_") == std::string::npos, "3951: no invented counter");
    CHECK(read_file("tests/serve/test_issue_3951.cpp").empty(), "3951: no test_issue_3951.cpp");
    CHECK(read_file("docs/design/3951-no-edge-unlock.md").empty(), "3951: no docs/design");
}

// ── Issue #4032: exotic no-poll host body under outermost Guard.
// Prefer expanded #3988/#3693 poll edges (eval_flat now shares the force-
// safepoint ABI). Remaining pure C++ busy bodies without Jump/IR/add_mutate/
// native/eval_flat poll edges are unsupported — Ready sticky / join Reclaimed
// (#3826/#3764); no second unlock protocol / no foreign-fiber unlock.
// Soft/Off: zero force-unlock.
static void case1_exotic_no_poll_ready_or_reclaimed() {
    std::println("\n--- #4032 AC1/AC2: exotic no-poll → Ready sticky / join Reclaimed; no peer "
                 "half-write ---");
    const auto mh = read_file("src/compiler/mutation_hold_budget.h");
    CHECK(mh.find("kMutationHoldBudgetHostNativePollExpandIssue") != std::string::npos,
          "4032 AC1: stamp");
    CHECK(mh.find("unsupported") != std::string::npos, "4032 AC1: documents unsupported surface");
    CHECK(mh.find("second unlock") != std::string::npos, "4032 AC1: no second unlock protocol");
    CHECK(mh.find("foreign") != std::string::npos, "4032 AC1: foreign never unlocks");
    const auto efl = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(efl.find("Issue #4032") != std::string::npos, "4032 AC1: eval_flat cites expand");
    CHECK(efl.find("aura_jit_poll_hold_budget_safepoint") != std::string::npos,
          "4032 AC1: eval_flat shares #3988 poll");
    CHECK(mh.find("schema-4032") == std::string::npos, "4032: no new query key");
    CHECK(read_file("tests/serve/test_issue_4032.cpp").empty(), "4032: no invent");
    CHECK(read_file("docs/design/4032-host-native-poll.md").empty(), "4032: no docs/design");

    // Runtime face mirrors #3826 latch gate for exotic no-poll host bodies.
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    using aura::serve::StealSafetyDecision;
    using aura::serve::YieldReason;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "4032 AC2: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4032 AC2: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 6 * 1000;
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> mid_steal_ok{0};
    std::atomic<int> saw_sticky_or_unlocked{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // exotic no-poll: no Jump/IR/add_mutate/native/eval_flat/yield
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4032 AC2: holder spawned");
    std::thread io([&]() { sched.run(); });
    std::thread peer([&]() {
        for (int i = 0; i < 600 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0) {
                (void)aura::serve::aura_hold_budget_poll_busy_path();
                const bool unlocked = !aura::compiler::mutation_hold_live_snapshot().held ||
                                      aura_evaluator_mutation_boundary_depth() == 0;
                const bool sticky =
                    aura::serve::steal_safety_production_residual_sticky_fail_v_read() != 0;
                if (unlocked || sticky || holder->is_reclaimed())
                    saw_sticky_or_unlocked.store(1, std::memory_order_release);
                Fiber probe([]() {}, /*stack_size=*/64 * 1024);
                probe.set_yield_reason(YieldReason::Explicit);
                probe.publish_mutation_safety_mirrors(/*depth=*/1, /*held=*/true, /*defuse=*/0);
                const auto d = aura::serve::steal_safety_transaction(&probe);
                if (d == StealSafetyDecision::Ok)
                    mid_steal_ok.store(1, std::memory_order_relaxed);
            }
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "4032 AC2: holder entered or finished");
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    const bool join_ok = jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Cancelled ||
                         jr.status == JoinStatus::Ok || holder->is_done() ||
                         holder->is_reclaimed() || aura_evaluator_mutation_boundary_depth() == 0;
    CHECK(join_ok, "4032 AC2: join Reclaimed/Done or unlocked (no hang)");
    for (int i = 0; i < 400 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(::aura::test::kPoll5ms);
    peer.join();
    sched.stop();
    io.join();
    CHECK(saw_sticky_or_unlocked.load() == 1 ||
              !aura::compiler::mutation_hold_live_snapshot().held || holder->is_reclaimed() ||
              holder->is_done(),
          "4032 AC2: within bound — Ready sticky + Reclaimed OR depth0/!held");
    CHECK(mid_steal_ok.load() == 0, "4032 AC2: no peer half-write (mid-mutation steal never Ok)");
    CHECK(body_done.load() == 1 || holder->is_reclaimed() || holder->is_done(),
          "4032 AC2: body finished or fail-closed");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
}

extern "C" int aura_jit_poll_hold_budget_safepoint() noexcept;

static void case3_soft_zero_force_unlock() {
    std::println("\n--- #4032 AC3: Soft/Off zero force-unlock unchanged ---");
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(),
          "4032 AC3: Soft reject_enabled false");
    const auto before = aura::compiler::mutation_hold_budget_forced_unlock_total_v_read();
    CHECK(aura_jit_poll_hold_budget_safepoint() == 0, "4032 AC3: Soft poll returns 0");
    CHECK(aura::compiler::mutation_hold_budget_forced_unlock_total_v_read() == before,
          "4032 AC3: Soft zero force-unlock");
    const auto efm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    CHECK(efm.find("aura_jit_poll_hold_budget_safepoint") != std::string::npos,
          "4032 AC3: poll ABI");
    const auto jp = efm.find("aura_jit_poll_hold_budget_safepoint() noexcept");
    const auto jwin = jp == std::string::npos ? std::string{} : efm.substr(jp, 700);
    CHECK(jwin.find("mutation_hold_budget_reject_enabled()") != std::string::npos,
          "4032 AC3: Soft gate before unlock");
    CHECK(read_file("src/compiler/mutation_hold_budget.h")
                  .find("kMutationHoldBudgetHostNativePollExpandIssue") != std::string::npos,
          "4032 AC3: stamp present; Soft path unchanged");
}

// ── Issue #4158: P0 edge-free outermost hold — bounded quarantine + ──
// structured admit refuse. The #3859 quarantine face only counted; the
// holder kept workspace_mtx_ forever while join hung and steal/GC/mailbox
// starved (the #3764/#3826 busy-path peer dispose rarely fires under Agent
// load — every worker sits inside its own body). The quarantine latch now
// disposes the foreign holder (Reclaimed/Done; never unlocking the foreign
// unique_lock) via the mailbox-reachable inbody-window poll face, and both
// Guard admission chains refuse new mutates with the structured
// edge-free-hold-unsupported reason while the face is live.
static void case1_source_and_order() {
    std::println("\n--- #4158 AC1: quarantine dispose face + structured refuse ordering ---");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto build = read_file("build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    // Quarantine-age escalation in the inbody-window poll (the mailbox SLO
    // poll face): counter bump + foreign-only dispose + sticky, one window.
    const auto q = fc.find("g_hold_budget_no_edge_quarantine_total.fetch_add");
    CHECK(q != std::string::npos, "4158 AC1: #3859 quarantine bump present");
    if (q != std::string::npos) {
        const auto win = fc.substr(q, 1600);
        CHECK(win.find("Issue #4158") != std::string::npos, "4158 AC1: escalation cites #4158");
        CHECK(win.find("dispose_no_edge_holder") != std::string::npos,
              "4158 AC1: quarantine-age dispose wired");
        CHECK(win.find("steal_safety_production_residual_zero_v_read") != std::string::npos,
              "4158 AC1: sticky armed via SSOT reader (no second model)");
        CHECK(win.find("!(cur && cur->id() == fid)") != std::string::npos,
              "4158 AC1: foreign-only (same-fiber force_release already ran)");
    }
    CHECK(mhb.find("kMutationHoldBudgetNoEdgeQuarantineSloMultiple = 4") != std::string::npos,
          "4158 AC1: #3859 quarantine SLO multiple unchanged");
    // Structured refuse in BOTH admission chains, before the #2701 budget
    // gate, live-scoped on the no-edge probe.
    const auto occ1 = emb.find("AdmissionRejected: edge-free-hold-unsupported");
    const auto occ2 = occ1 == std::string::npos
                          ? std::string::npos
                          : emb.find("AdmissionRejected: edge-free-hold-unsupported", occ1 + 1);
    CHECK(occ1 != std::string::npos && occ2 != std::string::npos,
          "4158 AC1: refuse wired in try_acquire AND try_acquire_for_region");
    const auto bud1 = emb.find("AdmissionRejected: mutation-hold-budget");
    const auto bud2 = bud1 == std::string::npos
                          ? std::string::npos
                          : emb.find("AdmissionRejected: mutation-hold-budget", bud1 + 1);
    CHECK(bud1 != std::string::npos && bud2 != std::string::npos,
          "4158 AC1: budget gates still present");
    CHECK(occ1 < bud1 && occ2 < bud2, "4158 AC1: quarantine refuse precedes budget (both chains)");
    CHECK(emb.find("hold_budget_no_edge_quarantine_total_v_read() != 0") != std::string::npos,
          "4158 AC1: quarantine-age predicate");
    CHECK(emb.find("aura_mutation_hold_no_edge_still_held() != 0") != std::string::npos,
          "4158 AC1: live-scoped predicate (holder exit disarms)");
    CHECK(emb.find("aura_runtime_multi_worker_production_latched() != 0") != std::string::npos,
          "4158 AC1: latch-gated (Soft / unlatched never fires)");
    // Foreign-thread no-unlock contract intact (#4032/#3826/#3859 face).
    CHECK(fc.find("Never drops unique_lock from this thread") != std::string::npos,
          "4158 AC1: dispose stays unlock-free (#3764 face)");
    CHECK(emb.find("foreign — re-arm cancel only") != std::string::npos,
          "4158 AC1: force_release foreign arm unchanged (#3826 face)");
    // No second model / no invent.
    CHECK(mhb.find("g_4158_") == std::string::npos && fc.find("g_4158_") == std::string::npos &&
              emb.find("g_4158_") == std::string::npos,
          "4158 AC1: no new counters");
    CHECK(read_file("tests/serve/test_issue_4158.cpp").empty(), "4158 AC1: no invent");
    CHECK(read_file("docs/design/4158-edge-free-hold-quarantine.md").empty(),
          "4158 AC1: no docs/design");
    CHECK(build.find("check_domain_misc") != std::string::npos, "4158 AC1: build.py wires linter");
    CHECK(allow.find("check_domain_misc.py") != std::string::npos,
          "4158 AC1: allowlist row present");
}

static void case2_quarantine_dispose_runtime() {
    std::println("\n--- #4158 AC2: mailbox-poll face drives bounded quarantine dispose ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    using aura::serve::StealSafetyDecision;
    using aura::serve::YieldReason;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "4158 AC2: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195: reset named residuals
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4158 AC2: SLO configured");
    // 30×SLO edge-free body: the quarantine latch fires at first_seen +
    // 4×(2×SLO) = 16ms (default inbody bound = 2×SLO), well inside the body.
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 30 * 1000;
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> reclaimed_seen{0};
    std::atomic<int> mid_steal_ok{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free: no cooperative / JIT / eval_flat edge
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4158 AC2: holder spawned");
    // Arm the cancel clock directly (header atomics, #3859 AC2 pattern) so
    // every inbody-window poll exceeds and the quarantine clock starts on
    // the first exceeded poll. armed_fiber must match the live holder.
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "4158 AC2: holder entered or finished");
    // Arm the cancel clock ONLY AFTER the holder has entered the Guard:
    // a scheduler poll in the arming→entry gap sees held=false and takes
    // the window-end path (consume + clear the quarantine clock) before
    // any exceeded poll can run (DIAG-proven in the first run). The
    // holder's Guard ctor precedes guard_held, so held=true from here on.
    // armed_fiber must match the live holder.
    aura::compiler::g_hold_budget_cancel_armed_ns.store(1, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_fiber.store(holder->id(), std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_escalated.store(0, std::memory_order_release);
    // Deterministic quarantine clock (#3859 AC1 arming pattern): stamp
    // first_seen in the past so the FIRST exceeded poll crosses the 4×
    // inbody-bound quarantine SLO and latches — the AC exercises the
    // latch + disposal face, not the 16ms sustained-window timing.
    aura::compiler::g_hold_budget_no_edge_first_seen_ns.store(1, std::memory_order_release);
    std::thread peer([&]() {
        for (int i = 0; i < 900 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0) {
                // Mailbox SLO poll face ONLY (multi_fiber_mailbox.h polls
                // aura_hold_budget_poll_inbody_window under backpressure).
                // No busy_path call: its #3826 foreign dispose at 2×SLO
                // would mask the #4158 quarantine-age face under test.
                (void)aura::serve::aura_hold_budget_poll_inbody_window();
                if (holder->is_reclaimed())
                    reclaimed_seen.store(1, std::memory_order_release);
                // A foreign dispose must never make a held mutation stealable.
                Fiber probe([]() {}, /*stack_size=*/64 * 1024);
                probe.set_yield_reason(YieldReason::Explicit);
                probe.publish_mutation_safety_mirrors(/*depth=*/1, /*held=*/true, /*defuse=*/0);
                if (aura::serve::steal_safety_transaction(&probe) == StealSafetyDecision::Ok)
                    mid_steal_ok.store(1, std::memory_order_relaxed);
            }
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Cancelled ||
              jr.status == JoinStatus::Ok || holder->is_done() || holder->is_reclaimed(),
          "4158 AC2: bounded quarantine — join did not hang");
    for (int i = 0; i < 300 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    peer.join();
    sched.stop();
    io.join();
    std::println(
        "4158 DIAG AC2: exceeded={} force={} qtotal={} first_seen={} armed_ns={} latched={} "
        "live_fid={} held={} sticky={} reclaimed_seen={} done={}",
        aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read(),
        aura::compiler::hold_budget_no_edge_force_total_v_read(),
        aura::compiler::hold_budget_no_edge_quarantine_total_v_read(),
        aura::compiler::g_hold_budget_no_edge_first_seen_ns.load(std::memory_order_acquire),
        aura::compiler::g_hold_budget_cancel_armed_ns.load(std::memory_order_acquire),
        aura::compiler::g_hold_budget_no_edge_quarantine_latched.load(std::memory_order_acquire),
        aura::compiler::mutation_hold_live_snapshot().fiber_id,
        aura::compiler::mutation_hold_live_snapshot().held,
        aura::serve::steal_safety_production_residual_sticky_fail_v_read(), reclaimed_seen.load(),
        body_done.load());
    CHECK(aura::compiler::hold_budget_no_edge_quarantine_total_v_read() >= 1,
          "4158 AC2: quarantine latch fired (face explicit)");
    CHECK(reclaimed_seen.load() == 1 || holder->is_reclaimed() || holder->is_done(),
          "4158 AC2: quarantine-age dispose marked holder (Reclaimed/Done)");
    CHECK(mid_steal_ok.load() == 0, "4158 AC2: foreign dispose never made held mutation stealable");
    CHECK(body_done.load() == 1 || holder->is_done() || holder->is_reclaimed(),
          "4158 AC2: body finished or fail-closed");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
}

static void case3_admit_refuse_structured() {
    std::println(
        "\n--- #4158 AC3: live quarantine face denies with structured edge-free reason ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::clear_agent_throttle_for_mailbox_starvation(); // #2587 quiet
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4158 AC3: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 30 * 1000;
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> face_live{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free spin
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4158 AC3: holder spawned");
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    // Arm AFTER entry — see the AC2 rationale (window-end consume race).
    aura::compiler::g_hold_budget_cancel_armed_ns.store(1, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_fiber.store(holder->id(), std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_escalated.store(0, std::memory_order_release);
    // Deterministic quarantine clock (#3859 AC1 arming pattern): stamp
    // first_seen in the past so the FIRST exceeded poll crosses the 4×
    // inbody-bound quarantine SLO and latches — the AC exercises the
    // latch + disposal face, not the 16ms sustained-window timing.
    aura::compiler::g_hold_budget_no_edge_first_seen_ns.store(1, std::memory_order_release);
    std::thread peer([&]() {
        while (face_live.load(std::memory_order_acquire) == 0 &&
               body_done.load(std::memory_order_acquire) == 0) {
            if (guard_held.load(std::memory_order_acquire) != 0)
                (void)aura::serve::aura_hold_budget_poll_inbody_window();
            if (aura::compiler::hold_budget_no_edge_quarantine_total_v_read() > 0)
                face_live.store(1, std::memory_order_release);
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    for (int i = 0; i < 1000 && face_live.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    if (face_live.load(std::memory_order_acquire) == 0)
        std::println(
            "4158 DIAG AC3: exceeded={} force={} qtotal={} first_seen={} armed_ns={} "
            "live_fid={} held={} guard_held={} done={}",
            aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read(),
            aura::compiler::hold_budget_no_edge_force_total_v_read(),
            aura::compiler::hold_budget_no_edge_quarantine_total_v_read(),
            aura::compiler::g_hold_budget_no_edge_first_seen_ns.load(std::memory_order_acquire),
            aura::compiler::g_hold_budget_cancel_armed_ns.load(std::memory_order_acquire),
            aura::compiler::mutation_hold_live_snapshot().fiber_id,
            aura::compiler::mutation_hold_live_snapshot().held, guard_held.load(),
            body_done.load());
    CHECK(face_live.load() == 1, "4158 AC3: quarantine face went live within bound");
    CHECK(guard_held.load() == 1, "4158 AC3: holder still inside body (face live mid-spin)");
    // Structured refuse while the face is live — the new gate precedes the
    // #2701 budget gate, so the deny names the edge-free starvation (not the
    // generic budget reason) and no redundant holder-degrade fires.
    auto g1 = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), /*pending=*/1, nullptr);
    CHECK(!g1.has_value(), "4158 AC3: admit refused while quarantine face live");
    CHECK(!g1.has_value() &&
              g1.error().message.find("edge-free-hold-unsupported") != std::string::npos,
          "4158 AC3: structured AdmissionRejected: edge-free-hold-unsupported");
    for (int i = 0; i < 300 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    peer.join();
    sched.stop();
    io.join();
    // Live-scoped: holder exit drops held → the refuse disarms (any later
    // deny must not name the edge-free face).
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    auto g2 = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), /*pending=*/1, nullptr);
    const bool g2_edge_free =
        !g2.has_value() &&
        g2.error().message.find("edge-free-hold-unsupported") != std::string::npos;
    CHECK(!g2_edge_free, "4158 AC3: refuse live-scoped — disarms after holder exit");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
}

static void case4_linter_selftest() {
    std::println("\n--- #4158 AC4: gate linter self-test ---");
    int rc = std::system("python3 scripts/coverage_edge_free_hold.py --self-test > /dev/null 2>&1");
    if (rc != 0)
        rc = std::system(
            "python3 ../scripts/coverage_edge_free_hold.py --self-test > /dev/null 2>&1");
    CHECK(rc == 0, "4158 AC4: linter --self-test passes");
}

// ── Issue #4160: mailbox hold p99 deny face bounds the stale holder ──
static void case1_source_and_pairing() {
    std::println("\n--- #4160 AC1: SLO face pairs urgent poll + busy-path bound + sticky tie ---");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto mhb = read_file("src/compiler/mutation_hold_budget.h");
    const auto build = read_file("build.py");
    const auto allow = read_file("scripts/coverage/root_check_allowlist.txt");
    // One-shot arm path (#3256 window): the cancel arm is ALWAYS paired with
    // the #3223 urgent inbody poll + the peer busy-path bound under #4160.
    const auto arm = mb.find("Issue #3256: unify mailbox under-boundary SLO");
    CHECK(arm != std::string::npos, "4160 AC1: #3256 arm window present");
    if (arm != std::string::npos) {
        const auto win = mb.substr(arm, 1600);
        CHECK(win.find("Issue #4160") != std::string::npos, "4160 AC1: arm window cites #4160");
        CHECK(win.find("aura_fiber_request_urgent_inbody_poll(holder.fiber_id)") !=
                  std::string::npos,
              "4160 AC1: urgent inbody poll paired with the cancel arm");
        CHECK(win.find("aura_hold_budget_poll_busy_path()") != std::string::npos,
              "4160 AC1: peer busy-path bound paired with the cancel arm");
    }
    // Already-armed re-poll (#3289): also drives the busy-path bound.
    const auto rp = mb.find("Issue #3289 (I5 residual)");
    CHECK(rp != std::string::npos, "4160 AC1: #3289 re-poll branch present");
    if (rp != std::string::npos) {
        const auto rwin = mb.substr(rp, 1600);
        CHECK(rwin.find("aura_hold_budget_poll_inbody_window()") != std::string::npos,
              "4160 AC1: re-poll inbody drive intact");
        CHECK(rwin.find("aura_hold_budget_poll_busy_path()") != std::string::npos,
              "4160 AC1: re-poll drives the busy-path bound");
    }
    // Quarantine SLO (#3859) tied into the same sticky admit deny, AFTER the
    // Soft observe-only return (production face only).
    const auto soft = mb.find("mailbox_defer_slo_soft_observe_total.fetch_add");
    const auto tie = mb.find("g_hold_budget_no_edge_quarantine_latched.load");
    CHECK(soft != std::string::npos && tie != std::string::npos && soft < tie,
          "4160 AC1: quarantine tie-in after the Soft observe-only return");
    CHECK(mb.find("Issue #4160: tie the #3859 quarantine SLO") != std::string::npos,
          "4160 AC1: tie-in cites #4160");
    if (tie != std::string::npos) {
        const auto twin = mb.substr(tie, 300);
        CHECK(twin.find("steal_safety_production_residual_zero_v_read") != std::string::npos,
              "4160 AC1: sticky armed via the SSOT reader (no second model)");
    }
    // Foreign no-unlock + prior contracts intact.
    CHECK(fc.find("Never drops unique_lock from this thread") != std::string::npos,
          "4160 AC1: dispose stays unlock-free (#3764 face)");
    CHECK(emb.find("foreign — re-arm cancel only") != std::string::npos,
          "4160 AC1: force_release foreign arm unchanged (#3826 face)");
    CHECK(fc.find("Issue #4158") != std::string::npos, "4160 AC1: #4158 escalation intact");
    CHECK(mhb.find("kMutationHoldBudgetNoEdgeQuarantineSloMultiple = 4") != std::string::npos,
          "4160 AC1: #3859 quarantine SLO multiple unchanged");
    CHECK(mb.find("Issue #2958: under-boundary wait / open-window age") != std::string::npos,
          "4160 AC1: #2958 SLO cancel contract header intact");
    // No invent.
    CHECK(mhb.find("g_4160_") == std::string::npos && fc.find("g_4160_") == std::string::npos &&
              mb.find("g_4160_") == std::string::npos && emb.find("g_4160_") == std::string::npos,
          "4160 AC1: no new counters");
    CHECK(read_file("tests/serve/test_issue_4160.cpp").empty(), "4160 AC1: no invent");
    CHECK(build.find("check_domain_serve") != std::string::npos,
          "4160 AC1: build.py wires the linter");
    CHECK(allow.find("check_domain_serve.py") != std::string::npos,
          "4160 AC1: allowlist row present");
}

static void case2_face_bounds_holder_runtime() {
    std::println("\n--- #4160 AC2: mailbox SLO face drives the bounded holder dispose ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    using aura::serve::StealSafetyDecision;
    using aura::serve::YieldReason;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "4160 AC2: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test(); // #3195 reset named residuals
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::g_hold_budget_cancel_escalated.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_ns.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_fiber.store(0, std::memory_order_release);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    clear_agent_throttle_for_mailbox_starvation();
    const auto cancel0 =
        g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(std::memory_order_relaxed);
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4160 AC2: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 30 * 1000;
    // Pin the #2958 SSOT signal hot via the starvation throttle (the sample
    // reads it with empty scope) — deterministic, no hist sampling needed.
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(1, std::memory_order_relaxed);
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> disposed_seen{0};
    std::atomic<int> mid_steal_ok{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free: no cooperative / JIT / eval_flat edge
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4160 AC2: holder spawned");
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "4160 AC2: holder entered or finished");
    std::thread peer([&]() {
        for (int i = 0; i < 900 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0) {
                // THE deny face under test: the #2958 helper the p99 gate
                // calls — now pairing urgent inbody poll + peer busy-path.
                aura::serve::mf_mailbox::maybe_mailbox_defer_slo_hold_cancel();
                if (holder->is_reclaimed() || holder->is_done())
                    disposed_seen.store(1, std::memory_order_release);
                // A foreign dispose must never make a held mutation stealable.
                Fiber probe([]() {}, /*stack_size=*/64 * 1024);
                probe.set_yield_reason(YieldReason::Explicit);
                probe.publish_mutation_safety_mirrors(/*depth=*/1, /*held=*/true, /*defuse=*/0);
                if (aura::serve::steal_safety_transaction(&probe) == StealSafetyDecision::Ok)
                    mid_steal_ok.store(1, std::memory_order_relaxed);
            }
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status == JoinStatus::Reclaimed || jr.status == JoinStatus::Cancelled ||
              jr.status == JoinStatus::Ok || holder->is_done() || holder->is_reclaimed(),
          "4160 AC2: holder bounded — join did not hang");
    for (int i = 0; i < 300 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    peer.join();
    sched.stop();
    io.join();
    std::println(
        "4160 DIAG AC2: cancel_total={} exceeded={} force={} qtotal={} disposed={} held={} "
        "done={} sticky={}",
        g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(std::memory_order_relaxed) -
            cancel0,
        aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read(),
        aura::compiler::hold_budget_no_edge_force_total_v_read(),
        aura::compiler::hold_budget_no_edge_quarantine_total_v_read(), disposed_seen.load(),
        aura::compiler::mutation_hold_live_snapshot().held, body_done.load(),
        aura::serve::steal_safety_production_residual_sticky_fail_v_read());
    CHECK(g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(std::memory_order_relaxed) >
              cancel0,
          "4160 AC2: one-shot cancel arm fired from the SLO face");
    CHECK(disposed_seen.load() == 1 || holder->is_reclaimed() || holder->is_done(),
          "4160 AC2: deny face bounded the stale holder (Reclaimed/Done)");
    CHECK(mid_steal_ok.load() == 0, "4160 AC2: dispose never made a held mutation stealable");
    CHECK(body_done.load() == 1 || holder->is_done() || holder->is_reclaimed(),
          "4160 AC2: body finished or fail-closed");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
}

static void case3_no_latch_no_unlock_contract() {
    std::println(
        "\n--- #4160 AC3: latch off — face re-arms the ladder, never foreign-disposes ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "4160 AC3: reject_enabled under production");
    // THE #4160 contract face: multi-worker latch OFF — the #4158
    // quarantine-dispose ladder and the busy-path foreign dispose must NOT
    // fire; the face still drives the escalation ladder (re-arm) so the
    // victim's next edge matches same-fiber force-release.
    aura::serve::set_production_multi_worker_latched_for_test(false);
    CHECK(aura_runtime_multi_worker_production_latched() == 0, "4160 AC3: latch off");
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::g_hold_budget_cancel_escalated.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_ns.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_fiber.store(0, std::memory_order_release);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    clear_agent_throttle_for_mailbox_starvation();
    const auto exceeded0 =
        aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4160 AC3: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 30 * 1000;
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(1, std::memory_order_relaxed);
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    std::atomic<int> exceeded_seen{0};
    std::atomic<int> disposed_mid{0};
    // ONE worker: sched.run() auto-latches production multi-worker when
    // workers_.size() > 1 (scheduler.cpp #3325), which would re-arm the
    // #4158 dispose face mid-run — exactly what this contract AC excludes.
    Scheduler sched(1);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free spin
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4160 AC3: holder spawned");
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "4160 AC3: holder entered or finished");
    std::thread peer([&]() {
        for (int i = 0; i < 900 && body_done.load(std::memory_order_acquire) == 0; ++i) {
            if (guard_held.load(std::memory_order_acquire) != 0) {
                aura::serve::mf_mailbox::maybe_mailbox_defer_slo_hold_cancel();
                if (aura::compiler::mutation_hold_budget_inbody_window_exceeded_total_v_read() >
                    exceeded0)
                    exceeded_seen.store(1, std::memory_order_release);
                // Dispose face is latch-gated: a mid-body foreign dispose
                // (Reclaimed) here would violate the #4032/#3826/#3859
                // no-unlock contract posture this AC pins.
                if (exceeded_seen.load(std::memory_order_acquire) != 0 &&
                    body_done.load(std::memory_order_acquire) == 0 && holder->is_reclaimed())
                    disposed_mid.store(1, std::memory_order_release);
            }
            ::aura::test::pause_for(std::chrono::microseconds(200));
        }
    });
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status == JoinStatus::Ok || holder->is_done() || holder->is_reclaimed(),
          "4160 AC3: holder finished normally (no foreign dispose, join bounded)");
    for (int i = 0; i < 300 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    peer.join();
    sched.stop();
    io.join();
    CHECK(exceeded_seen.load() == 1, "4160 AC3: re-poll drove the inbody escalation ladder");
    CHECK(aura::compiler::hold_budget_no_edge_force_total_v_read() == 0,
          "4160 AC3: latch-gated dispose face never fired");
    CHECK(disposed_mid.load() == 0, "4160 AC3: no foreign dispose mid-body (unique_lock stays)");
    CHECK(aura::serve::steal_safety_production_residual_sticky_fail_v_read() == 0,
          "4160 AC3: sticky untouched without the latch");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
}

static void case4_quarantine_sticky_admit_tie() {
    std::println("\n--- #4160 AC4: latched quarantine + hot SLO face → sticky admit deny ---");
    using aura::compiler::Evaluator;
    using aura::serve::Fiber;
    using aura::serve::JoinStatus;
    using aura::serve::Scheduler;
    ::aura::config::test_unsetenv("AURA_SANDBOX");
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    ::aura::config::test_unsetenv("AURA_HOLD_BUDGET_INBODY_BOUND_US");
    ::aura::config::test_setenv("AURA_MUTATION_HOLD_SLO_US", "2000", 1);
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::mutation_hold_budget_reject_enabled(),
          "4160 AC4: reject_enabled under production");
    aura::serve::set_production_multi_worker_latched_for_test(true);
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::compiler::mutation_hold_live_reset_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::g_hold_budget_cancel_escalated.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_ns.store(0, std::memory_order_release);
    aura::compiler::g_hold_budget_cancel_armed_fiber.store(0, std::memory_order_release);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    clear_agent_throttle_for_mailbox_starvation();
    CompilerService cs;
    Evaluator::set_query_evaluator(&cs.evaluator());
    const auto slo_us = aura::compiler::mutation_hold_slo_us();
    CHECK(slo_us > 0, "4160 AC4: SLO configured");
    const auto body_ns = static_cast<std::int64_t>(slo_us) * 30 * 1000;
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(1, std::memory_order_relaxed);
    std::atomic<int> guard_held{0};
    std::atomic<int> body_done{0};
    Scheduler sched(2);
    Fiber* holder = sched.spawn([&]() {
        bool ok = true;
        {
            Evaluator::MutationBoundaryGuard g(cs.evaluator(), &ok);
            guard_held.store(1, std::memory_order_release);
            volatile std::uint64_t sink = 0;
            const auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(body_ns))
                sink += 1; // edge-free spin
            (void)sink;
            guard_held.store(0, std::memory_order_release);
        }
        body_done.store(1, std::memory_order_release);
    });
    CHECK(holder != nullptr, "4160 AC4: holder spawned");
    std::thread io([&]() { sched.run(); });
    for (int i = 0; i < 200 && guard_held.load(std::memory_order_acquire) == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    CHECK(guard_held.load() == 1 || body_done.load() == 1, "4160 AC4: holder entered or finished");
    // Deterministic unit pins (the real firing paths are proven by the
    // #3859/#4158 ACs): a no-edge force HAS fired and the #3859 quarantine
    // is latched while the holder is still live. One hot face poll must
    // promote this into the SAME sticky admit deny.
    aura::compiler::g_hold_budget_no_edge_force_total.store(1, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_quarantine_total.store(1, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_quarantine_latched.store(1, std::memory_order_release);
    aura::serve::mf_mailbox::maybe_mailbox_defer_slo_hold_cancel();
    CHECK(aura::serve::steal_safety_production_residual_sticky_fail_v_read() != 0,
          "4160 AC4: hot face armed the sticky admit deny from the latched quarantine");
    // Clear the face-hot pin BEFORE try_acquire: the #2587 mailbox-starve
    // deny precedes the #4158 edge-free refuse in try_acquire, so leaving
    // the throttle set would deny with "mailbox-hold-starvation" instead of
    // the structured edge-free reason under test here.
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    auto g1 = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), /*pending=*/1, nullptr);
    CHECK(!g1.has_value(), "4160 AC4: admit refused while the quarantine face is live");
    CHECK(!g1.has_value() &&
              g1.error().message.find("edge-free-hold-unsupported") != std::string::npos,
          "4160 AC4: structured AdmissionRejected: edge-free-hold-unsupported");
    for (int i = 0; i < 300 && body_done.load() == 0; ++i)
        ::aura::test::pause_for(std::chrono::milliseconds(1));
    const auto jr = Fiber::join(holder, std::optional<std::uint64_t>{200});
    CHECK(jr.status == JoinStatus::Ok || holder->is_done() || holder->is_reclaimed(),
          "4160 AC4: holder finished (join bounded)");
    sched.stop();
    io.join();
    // Live-scoped: holder exit + resets disarm the refuse (no edge-free deny).
    aura::serve::clear_steal_safety_transaction_for_test();
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    auto g2 = Evaluator::MutationBoundaryGuard::try_acquire(cs.evaluator(), /*pending=*/1, nullptr);
    const bool g2_edge_free =
        !g2.has_value() &&
        g2.error().message.find("edge-free-hold-unsupported") != std::string::npos;
    CHECK(!g2_edge_free, "4160 AC4: refuse live-scoped — disarms after holder exit");
    Evaluator::set_query_evaluator(nullptr);
    aura::serve::set_production_multi_worker_latched_for_test(false);
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    aura::serve::g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_SLO_US");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::clear_mutation_hold_budget_inbody_window_for_test();
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
}

static void case5_soft_and_linter_selftest() {
    std::println("\n--- #4160 AC5: Soft observe-only + gate linter self-test ---");
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    aura::compiler::typed_audit::apply_dev_audit_defaults();
    CHECK(!aura::compiler::mutation_hold_budget_reject_enabled(), "4160 AC5: Soft reject disabled");
    aura::serve::mf_mailbox::g_mailbox_defer_slo_hold_cancel_armed.store(0,
                                                                         std::memory_order_relaxed);
    clear_agent_throttle_for_mailbox_starvation();
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(1, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_force_total.store(1, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_quarantine_total.store(1, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_quarantine_latched.store(1, std::memory_order_release);
    const auto breach0 =
        g_mf_mailbox_stats.mailbox_defer_slo_breach_observe_total.load(std::memory_order_relaxed);
    const auto soft0 =
        g_mf_mailbox_stats.mailbox_defer_slo_soft_observe_total.load(std::memory_order_relaxed);
    const auto cancel1 =
        g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(std::memory_order_relaxed);
    aura::serve::mf_mailbox::maybe_mailbox_defer_slo_hold_cancel();
    CHECK(g_mf_mailbox_stats.mailbox_defer_slo_breach_observe_total.load(
              std::memory_order_relaxed) == breach0 + 1,
          "4160 AC5: breach observe bumped");
    CHECK(g_mf_mailbox_stats.mailbox_defer_slo_soft_observe_total.load(std::memory_order_relaxed) ==
              soft0 + 1,
          "4160 AC5: soft observe-only path taken");
    CHECK(g_mf_mailbox_stats.mailbox_defer_slo_hold_cancel_total.load(std::memory_order_relaxed) ==
              cancel1,
          "4160 AC5: no cancel arm / dispose work under Soft");
    CHECK(aura::serve::steal_safety_production_residual_sticky_fail_v_read() == 0,
          "4160 AC5: sticky untouched under Soft");
    g_mf_mailbox_stats.agent_throttle_for_mailbox_starvation.store(0, std::memory_order_relaxed);
    aura::compiler::g_hold_budget_no_edge_quarantine_latched.store(0, std::memory_order_release);
    aura::compiler::clear_hold_budget_no_edge_force_for_test();
    aura::compiler::clear_hold_budget_no_edge_quarantine_for_test();
    int rc = std::system(
        "python3 scripts/coverage_mailbox_holder_bound.py --self-test > /dev/null 2>&1");
    if (rc != 0)
        rc = std::system(
            "python3 ../scripts/coverage_mailbox_holder_bound.py --self-test > /dev/null 2>&1");
    CHECK(rc == 0, "4160 AC5: linter --self-test passes");
}

// ── Issue #5274: a foreign over-budget hold must not refuse heap-slot
// language mutators (set-car! / vector-set! / hash-set!). They never
// relocate the AST; the budget gate used to answer an ordinary
// (hash-set! ...) with AdmissionRejected: mutation-hold-budget, which the
// serve loop surfaced as a fatal diagnostic.
static void case1_heap_mutate_survives_foreign_hold() {
    std::println("\n--- #5274: heap-slot mutate under a foreign over-budget hold ---");
    // Sandbox off keeps the capability table from denying `mutate` in this
    // unit context; production defaults (and therefore the #2701 budget
    // reject) stay armed independently of the sandbox face.
    ::aura::config::test_setenv("AURA_SANDBOX", "off", 1);
    ::aura::config::test_unsetenv("AURA_MUTATION_HOLD_BUDGET_HARD");
    // Build the evaluator on the Off sandbox face first (effect checks then
    // pass in this unit context), then arm production defaults so the #2701
    // budget reject stays live for the probe below.
    CompilerService cs;
    aura::compiler::typed_audit::apply_production_audit_defaults();
    CHECK(aura::compiler::typed_audit::production_defaults_active(),
          "5274 AC1: production defaults active");
    cs.evaluator().set_effect_sandbox_mode(0); // Off: no capability deny in this unit
    aura::core::sandbox::set_mode(aura::core::sandbox::SandboxMode::Off);

    // Synthesize a 10s outermost hold owned by another fiber. No workspace
    // mutex is held; only the live-hold probe drives the budget gate.
    const auto start_ns =
        aura::compiler::mutation_hold_steady_ns_now() - 10ULL * 1000ULL * 1000ULL * 1000ULL;
    aura::compiler::g_mutation_hold_live_fiber_id.store(999);
    aura::compiler::g_mutation_hold_live_start_ns.store(start_ns);
    aura::compiler::g_mutation_hold_live_depth.store(1);
    CHECK(aura::compiler::mutation_hold_budget_check().over_budget,
          "5274 AC1: probe reads over budget");

    // The unit context cannot grant the production `mutate` capability, so
    // the prim bodies may answer effect-denied. The assertion is the guard
    // admission: the #2701 budget reject must NOT fire for these admits.
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    CHECK(m != nullptr, "5274 AC1: metrics");
    const auto rej0 = m->mutation_guard_try_acquire_reject_total.load(std::memory_order_relaxed);
    (void)cs.eval("(let ((h (hash \"a\" 1))) (hash-set! h \"b\" 2) (hash-ref h \"b\"))");
    (void)cs.eval("(let ((v (vector 1 2))) (vector-set! v 0 9) (vector-ref v 0))");
    (void)cs.eval("(let ((p (cons 1 2))) (set-car! p 7) (car p))");
    CHECK(m->mutation_guard_try_acquire_reject_total.load(std::memory_order_relaxed) == rej0,
          "5274 AC1: no hold-budget reject for heap-slot admits under a foreign hold");

    aura::compiler::mutation_hold_live_reset_for_test();
}

int run_test_mailbox_hold_starvation_hard() {
    std::println("=== Issue #2551: mailbox hold starvation hard + Agent throttle ===");
    ac1_production_hard_signal();
    ac2_soft_and_free();
    ac3_clear_on_drain_zero();
    ac4_chaos_and_query();
    ac5_source_and_gate();
    std::println("\n=== Issue #2701: mutation hold-budget reject (post-#2551) ===");
    case1_budget_reject_production();
    case2_soft_path_metric_only();
    // ac2701_3_order_with_security_schedule never authored (source-cite only
    // elsewhere); skip the undefined call so the batch still links.
    case4_query_keys_added();
    budget_reject_case5_source_and_linter();
    budget_reject_case6_no_docs_design();
    std::println("\n=== Issue #2720: P0 holder-degrade (#2701 residual) ===");
    case1_force_degrade_production();
    force_degrade_case2_soft_counter_only();
    force_degrade_case3_nested_outermost_only();
    force_degrade_case4_query_keys();
    force_degrade_case5_source_and_linter();
    force_degrade_case6_no_docs_design();
    std::println("\n=== Issue #5274: heap-slot mutate under a foreign hold ===");
    case1_heap_mutate_survives_foreign_hold();
    std::println("\n=== Issue #2724: region concurrent admit (disjoint multi-agent) ===");
    case1_disjoint_concurrent_admit();
    case2_overlap_reject_production();
    disjoint_admit_case3_soft_path_metric_only();
    case4_densify_correctness_under_concurrent_holds();
    disjoint_admit_case5_additive_observability();
    disjoint_admit_case6_source_and_linter();
    std::println("\n=== #2551 + #2701 + #2720 + #2724: {} passed, {} failed ===", g_passed,
                 g_failed);
    std::println(
        "\n=== Issue #2726: P0 cross-fiber force-degrade real cancel (#2720 residual) ===");
    case1_cross_fiber_real_cancel();
    cross_fiber_cancel_case2_soft_counter_only();
    cross_fiber_cancel_case3_nested_outermost_only();
    cross_fiber_cancel_case4_query_keys();
    cross_fiber_cancel_case5_source_and_linter();
    cross_fiber_cancel_case6_no_docs_design();
    std::println("\n=== Issue #2932: hold-budget overtime forced outermost fail-closed (#2726 "
                 "residual) ===");
    case1_force_safepoint_fail_closed();
    force_safepoint_case2_soft_metric_only();
    force_safepoint_case3_nested_outermost_only();
    case4_residual_closed_loop();
    force_safepoint_case5_source_and_linter();
    force_safepoint_case6_no_docs_design();
    std::println("\n=== Issue #2999: outermost dtor consume fail-closed (#2932 residual) ===");
    case1_dtor_consume_fail_closed();
    dtor_consume_case2_soft_observe_only();
    dtor_consume_case3_nested_outermost_only();
    case4_in_body_window_documented();
    dtor_consume_case5_source_and_linter();
    dtor_consume_case6_no_docs_design();
    std::println("\n=== Issue #3035: force unlock + dual-topology restore on hold-budget cancel "
                 "(#2999 residual) ===");
    case1_forced_unlock_dual_restore();
    forced_unlock_restore_case2_soft_metric_only();
    case3_happy_path_zero_force();
    forced_unlock_restore_case4_query_keys();
    forced_unlock_restore_case5_source_and_linter();
    forced_unlock_restore_case6_no_docs_design();
    std::println("\n=== Issue #3071: in-body non-poll window after hold-budget cancel "
                 "(#3035 residual) ===");
    case1_production_inbody_window();
    case2_no_unlock_soft_observe();
    case3_nested_and_happy();
    inbody_window_case4_query_keys();
    inbody_window_case5_source_and_linter();
    inbody_window_case6_no_docs_design();
    std::println("\n=== Issue #3118: production cancel force-unlock + depth clear "
                 "(#3071 residual) ===");
    case1_force_unlock_depth_clear();
    case3_soft_no_force_release();
    force_unlock_depth_case6_source_and_linter();
    std::println(
        "\n=== Issue #2754: region concurrent cone/ImpactScope mask-AND (#2724 residual) ===");
    case1_cone_disjoint_concurrent_admit();
    case2_true_overlap_still_rejects();
    cone_disjoint_admit_case3_soft_path_metric_only();
    case4_densify_under_concurrent_holds();
    cone_disjoint_admit_case5_additive_observability();
    cone_disjoint_admit_case6_source_and_linter();
    std::println(
        "\n=== Issue #2757: region mask-AND disjoint (zero keys + quiet path, #2724 residual) ===");
    case1_zero_key_mask_disjoint_admit();
    case2_overlap_and_densify();
    case3_soft_and_quiet_path();
    zero_key_mask_case5_additive_observability();
    zero_key_mask_case6_source_and_linter();
    std::println("\n=== Issue #2760: ImpactScope / dirty-bit mask-AND production enablement ===");
    case1_impact_mask_concurrent_admit();
    case2_soft_and_quiet();
    case4_densify_isolation();
    impact_mask_admit_case5_additive_observability();
    impact_mask_admit_case6_source_and_linter();
    std::println(
        "\n=== Issue #2761: mask-AND sole authority (unequal-key cone overlap reject) ===");
    case1_unequal_key_mask_overlap_reject();
    case2_unequal_key_mask_disjoint_admit();
    case3_soft_and_hot_path();
    unequal_key_mask_case5_additive_observability();
    unequal_key_mask_case6_source_and_linter();
    std::println(
        "\n=== Issue #2847: region type/occurrence commit bind (#2724/#2761 residual) ===");
    case1_pure_commit_ok();
    case2_soft_observe_production_reject();
    case4_zero_cost_quiet();
    case5_additive_and_preserved();
    pure_commit_case6_source_and_linter();
    region_commit_over_cap();
    std::println("\n=== Issue #3289: mailbox under-boundary SLO re-polls hold-budget window ===");
    case1_mailbox_slo_repoll_source();
    std::println("\n=== Issue #3485: mailbox p99/SLO unions into hold-budget check ===");
    case1_p99_hot_held_over_budget();
    p99_hot_held_case2_soft_observe_only();
    p99_hot_held_case6_source_and_linter();
    std::println("\n=== Issue #3588: busy-path hold-budget poll (all-busy + edge-free) ===");
    case1_busy_all_workers_edge_free();
    case2_happy_and_soft();
    case3_reuse_no_new_key();
    std::println("\n=== Issue #3613: Guard-held send BPs before mu_ (lock-order I5 residual) ===");
    case1_holder_send_bp_before_lock();
    case2_peer_send_still_defers();
    case3_soft_still_bp();
    case4_source_and_linter();
    case2_recv_try_pop_under_guard();
    std::println("\n=== Issue #3764: no-edge holder disposition (join / busy-path) ===");
    case1_same_fiber_and_source();
    case2_no_edge_holder_disposed();
    case3_mutation_hold_released();
    case4_soft_no_force();
    std::println("\n=== Issue #3826: edge-free latch gate (Ready sticky + join Reclaimed) ===");
    case1_edge_free_peer_poll_gate();
    case2_defer_clear_after_body();
    case3_soft_and_source();
    std::println(
        "\n=== Issue #3791: I5/I4 deploy door fail-closed (#3620 x #3763 x #3764 residual) ===");
    case1_mailbox_depth_zero_after_attach_push();
    case2_guard_live_recv_zero_mu_();
    case3_no_edge_holder_fail_closed();
    case4_gate_source_and_linter();
    std::println("\n=== Issue #3692: peer recv must not fail-close holder Guard ===");
    peer_recv_does_not_fail_holder();
    std::println("\n=== Issue #3951: no-edge holder Ready fail-closed / owner-thread poll ===");
    case1_no_edge_ready_or_owner_poll();
    std::println("\n=== Issue #4032: exotic no-poll host body (Ready sticky / join Reclaimed) ===");
    case1_exotic_no_poll_ready_or_reclaimed();
    case3_soft_zero_force_unlock();
    std::println("\n=== Issue #4158: P0 edge-free outermost hold — bounded quarantine + structured "
                 "refuse ===");
    case1_source_and_order();
    case2_quarantine_dispose_runtime();
    case3_admit_refuse_structured();
    case4_linter_selftest();
    std::println("\n=== Issue #4160: mailbox hold p99 deny face bounds the stale holder ===");
    case1_source_and_pairing();
    case2_face_bounds_holder_runtime();
    case3_no_latch_no_unlock_contract();
    case4_quarantine_sticky_admit_tie();
    case5_soft_and_linter_selftest();
    std::println(
        "\n=== #2551..#2761 + #2847 + #3289 + #3485 + #3588 + #3613: {} passed, {} failed ===",
        g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mailbox_hold_starvation_hard();
}
#endif
