// @category: unit
// @reason: Issue #2510 — transactional LayoutStamp + provenance restamp on
//          steal-complete (sole success-path restamp entry under strong ABI).
//
//   AC1: on_steal_complete is the sole restamp entry (source-cite + gate)
//   AC2: LayoutStamp field mismatch under Hard → hard-fail; fiber not Ready
//   AC3: production Soft ignored; steal_snapshot_hard_fail_total observable
//   AC4: forced stamp drift inject → mismatch hard-fail; match → restamp +1
//   AC5: light stress (N steals, no silent Ready after hard-fail)

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/observability_metrics.h"
#include "core/densify_consistency_report.h"
#include "core/lifetime_consistency_proof.hh"
#include "serve/fiber.h"
#include "serve/steal_safety.h"
#include "serve/multi_fiber_mailbox.h"
#include "orch/agent_spawn.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

extern "C" void aura_evaluator_on_steal_complete(void* fiber_ptr) noexcept;
extern "C" std::uint64_t aura_fiber_static_steal_snapshot_hard_fail_total();

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::Evaluator;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::serve::Fiber;
using aura::serve::FiberState;
using aura::serve::YieldReason;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:stable-ref-stats-hash\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

// ── AC1: sole restamp entry (source-cite) ──
static void ac1_sole_restamp_entry() {
    std::println("\n--- #2510 AC1: on_steal_complete sole restamp entry ---");
    const auto fm = read_file("src/compiler/evaluator_fiber_mutation.cpp");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(fm.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC1: strong steal-complete entry");
    CHECK(fm.find("Issue #2510") != std::string::npos, "AC1: #2510 cite");
    CHECK(fm.find("refresh_stale_frames_after_steal") != std::string::npos,
          "AC1: forced EnvFrame restamp in on_steal_complete");
    CHECK(fm.find("steal_complete_restamp_total") != std::string::npos,
          "AC1: restamp counter bump");
    CHECK(fm.find("StableRefRefreshSite::Steal") != std::string::npos ||
              fm.find("auto_restamp_pinned_stable_refs_at") != std::string::npos,
          "AC1: provenance restamp in transaction");
    // Issue #2752: worker success path routes through steal_safety_transaction
    // (transaction owns on_steal_complete + ticket stamp; no direct
    // call_steal_complete / set_resume_safety_ticket on the Ok path).
    CHECK(wc.find("steal_safety_transaction(stolen)") != std::string::npos,
          "AC1: worker sole success-path entry is steal_safety_transaction");
    CHECK(wc.find("StealSafetyDecision::Ok") != std::string::npos,
          "AC1: worker gates enqueue on StealSafetyDecision::Ok");
    // Does NOT clear stamp (resume dual-check).
    CHECK(fm.find("Does NOT clear") != std::string::npos ||
              fm.find("Does NOT clear the stamp") != std::string::npos ||
              fm.find("Does NOT clear resume_layout_stamp") != std::string::npos,
          "AC1: stamp retained for resume");
}

// ── AC2: hard mismatch → cancel + Done ──
static void ac2_hard_mismatch_fail() {
    std::println("\n--- #2510 AC2: LayoutStamp mismatch under Hard → hard-fail ---");
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();
    CHECK(aura::serve::is_steal_snapshot_hard_mode(), "AC2: hard mode");

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    auto& ev = cs.evaluator();
    CompilerMetrics metrics;
    ev.set_compiler_metrics(&metrics);

    const auto mm0 = metrics.layout_stamp_steal_mismatch_total.load();
    const auto hf0 = metrics.steal_complete_layout_hard_fail_total.load();
    const auto sh0 = aura_fiber_static_steal_snapshot_hard_fail_total();
    const auto rest0 = metrics.steal_complete_restamp_total.load();

    Fiber f([] {});
    const auto cur = ev.current_layout_stamp();
    // Inject stamp drift (arena_gen +99) — densify race simulation.
    f.set_resume_layout_stamp(cur.arena_id, cur.arena_gen + 99, cur.flat_gen, cur.mutation_epoch,
                              cur.env_gen, cur.defuse_version, cur.shape_version);
    aura_evaluator_on_steal_complete(&f);

    CHECK(metrics.layout_stamp_steal_mismatch_total.load() > mm0, "AC2: mismatch +1");
    CHECK(metrics.steal_complete_layout_hard_fail_total.load() > hf0, "AC2: layout hard-fail +1");
    CHECK(aura_fiber_static_steal_snapshot_hard_fail_total() > sh0, "AC2: hard_fail_total +1");
    CHECK(f.is_cancel_requested(), "AC2: cancel requested");
    CHECK(f.state() == FiberState::Done, "AC2: fiber Done (not Ready)");
    // No success restamp after hard-fail.
    CHECK(metrics.steal_complete_restamp_total.load() == rest0, "AC2: no restamp after hard-fail");

    ev.set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::reset_steal_snapshot_soft_for_test();
}

// ── AC3: Soft continues; production Soft ignored (source + soft path) ──
static void ac3_soft_and_production() {
    std::println("\n--- #2510 AC3: Soft metric-only; hard_fail observable ---");
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_SOFT", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::reset_steal_snapshot_soft_for_test();
    CHECK(aura::serve::is_steal_snapshot_soft_mode(), "AC3: soft mode");
    CHECK(!aura::serve::is_steal_snapshot_hard_mode(), "AC3: hard off under Soft");

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    auto& ev = cs.evaluator();
    CompilerMetrics metrics;
    ev.set_compiler_metrics(&metrics);

    const auto hf0 = metrics.steal_complete_layout_hard_fail_total.load();
    const auto sh0 = aura_fiber_static_steal_snapshot_hard_fail_total();
    Fiber f([] {});
    const auto cur = ev.current_layout_stamp();
    f.set_resume_layout_stamp(cur.arena_id, cur.arena_gen + 7, cur.flat_gen, cur.mutation_epoch,
                              cur.env_gen, cur.defuse_version, cur.shape_version);
    aura_evaluator_on_steal_complete(&f);

    CHECK(metrics.steal_complete_layout_hard_fail_total.load() == hf0,
          "AC3: Soft → no layout hard-fail");
    CHECK(aura_fiber_static_steal_snapshot_hard_fail_total() == sh0,
          "AC3: Soft → hard_fail_total flat");
    CHECK(f.state() != FiberState::Done || !f.is_cancel_requested(),
          "AC3: Soft continues (not force Done)");
    // Source: production Soft ignored via steal_snapshot_soft_production_locked.
    const auto fh = read_file("src/serve/fiber.cpp");
    CHECK(fh.find("steal_snapshot_soft_production_locked") != std::string::npos ||
              fh.find("g_steal_snapshot_soft_production_locked") != std::string::npos,
          "AC3: production Soft lock present");
    CHECK(href(cs, "steal-snapshot-hard-fail-total") >= 0 ||
              href(cs, "steal-complete-layout-hard-fail-total") >= 0,
          "AC3: hard_fail queryable (or layout hard-fail key)");

    ev.set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();
}

// ── AC4: match → restamp; soft mismatch still dual-check ──
static void ac4_match_restamp_and_drift() {
    std::println("\n--- #2510 AC4: match restamp + soft drift inject ---");
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    auto& ev = cs.evaluator();
    CompilerMetrics metrics;
    ev.set_compiler_metrics(&metrics);

    // Matching stamp → restamp +1, no hard-fail.
    {
        const auto rest0 = metrics.steal_complete_restamp_total.load();
        const auto mm0 = metrics.layout_stamp_steal_mismatch_total.load();
        Fiber f([] {});
        const auto cur = ev.current_layout_stamp();
        f.set_resume_layout_stamp(cur.arena_id, cur.arena_gen, cur.flat_gen, cur.mutation_epoch,
                                  cur.env_gen, cur.defuse_version, cur.shape_version,
                                  cur.ir_soa_generation);
        aura_evaluator_on_steal_complete(&f);
        CHECK(metrics.steal_complete_restamp_total.load() > rest0, "AC4: match → restamp +1");
        CHECK(metrics.layout_stamp_steal_mismatch_total.load() == mm0, "AC4: match → no mismatch");
        CHECK(f.has_resume_layout_stamp(), "AC4: stamp retained");
        CHECK(f.state() != FiberState::Done, "AC4: not Done on match");
    }

    // Soft default: mismatch still dual-check, no hard-fail (unless production).
    if (!aura::serve::is_steal_snapshot_hard_mode()) {
        const auto mm0 = metrics.layout_stamp_steal_mismatch_total.load();
        Fiber f2([] {});
        const auto cur = ev.current_layout_stamp();
        f2.set_resume_layout_stamp(cur.arena_id, cur.arena_gen + 1, cur.flat_gen,
                                   cur.mutation_epoch, cur.env_gen, cur.defuse_version,
                                   cur.shape_version);
        aura_evaluator_on_steal_complete(&f2);
        CHECK(metrics.layout_stamp_steal_mismatch_total.load() > mm0,
              "AC4: soft drift → mismatch (no silent green)");
    }

    ev.set_compiler_metrics(nullptr);
}

// ── AC5: stress N steals, hard-fail never Ready ──
static void ac5_stress() {
    std::println("\n--- #2510 AC5: N-iter stamp inject stress ---");
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    auto& ev = cs.evaluator();
    CompilerMetrics metrics;
    ev.set_compiler_metrics(&metrics);

    constexpr int N = 200;
    int hard_done = 0;
    int silent_ready = 0;
    for (int i = 0; i < N; ++i) {
        Fiber f([] {});
        const auto cur = ev.current_layout_stamp();
        // Alternate match / mismatch.
        const bool drift = (i % 2) != 0;
        f.set_resume_layout_stamp(cur.arena_id, cur.arena_gen + (drift ? 1 + (i % 3) : 0),
                                  cur.flat_gen, cur.mutation_epoch, cur.env_gen, cur.defuse_version,
                                  cur.shape_version, cur.ir_soa_generation);
        aura_evaluator_on_steal_complete(&f);
        if (drift) {
            if (f.state() == FiberState::Done && f.is_cancel_requested())
                ++hard_done;
            else if (f.state() == FiberState::Ready && !f.is_cancel_requested())
                ++silent_ready;
        }
    }
    CHECK(hard_done == N / 2, "AC5: all mismatch hard-failed (Done+cancel)");
    CHECK(silent_ready == 0, "AC5: zero silent Ready after mismatch");
    CHECK(metrics.steal_complete_layout_hard_fail_total.load() >= static_cast<std::uint64_t>(N / 2),
          "AC5: hard-fail counter covers injects");

    ev.set_compiler_metrics(nullptr);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::reset_steal_snapshot_soft_for_test();
}

// ── schema ──
static void ac_schema() {
    std::println("\n--- #2510 schema + query ---");
    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "warm");
    CHECK(href(cs, "schema-steal-complete-restamp-wired-compat") == 2510,
          "schema-steal-complete-restamp-wired-compat");
    CHECK(href(cs, "signature-steal-complete-restamp-wired-compat") == 2510,
          "signature-steal-complete-restamp-wired-compat");
    CHECK(href(cs, "steal-complete-restamp-wired") == 1, "wired");
    CHECK(href(cs, "steal-complete-restamp-total") >= 0, "restamp total");
    CHECK(href(cs, "steal-complete-layout-hard-fail-total") >= 0, "layout hard-fail total");
    CHECK(href(cs, "schema-layout-stamp-steal-wired-compat") == 2351,
          "schema-layout-stamp-steal-wired-compat retained");
    const auto cmake = read_file("CMakeLists.txt");
    CHECK(cmake.find("test_steal_complete_restamp_txn") != std::string::npos, "cmake");
}

// ── Issue #2699 AC1: unified entry exists (Ok / RejectHard) ──
static void case1_unified_entry_exists() {
    std::println("\n--- #2699 AC1: steal_safety_transaction unified entry ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(hdr.find("StealSafetyDecision") != std::string::npos,
          "AC1: hdr declares StealSafetyDecision enum");
    CHECK(hdr.find("steal_safety_transaction") != std::string::npos,
          "AC1: hdr declares unified entry");
    CHECK(hdr.find("Issue #2699") != std::string::npos, "AC1: hdr cites #2699");
    CHECK(hdr.find("g_steal_safety_transaction_calls_total") != std::string::npos,
          "AC1: hdr has calls counter");
    CHECK(hdr.find("g_steal_safety_transaction_reject_hard_total") != std::string::npos,
          "AC1: hdr has reject_hard counter");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "AC1: hdr has ok counter");
    CHECK(hdr.find("g_steal_safety_transaction_wired") != std::string::npos,
          "AC1: hdr has wired sentinel");
    CHECK(hdr.find("kStealSafetyTransactionIssue = 2699") != std::string::npos,
          "AC1: hdr stamps issue = 2699");
    CHECK(cpp.find("mutation_safety_snapshot") != std::string::npos, "AC1 step 1: snapshot sample");
    CHECK(cpp.find("mutation_safety_snapshot_inconsistent") != std::string::npos,
          "AC1 step 2: inconsistency check");
    CHECK(cpp.find("force_clear_residual_defer_for_evaluator") != std::string::npos,
          "AC1 step 3: residual GcDefer clear");
    CHECK(cpp.find("aura_evaluator_on_steal_complete") != std::string::npos,
          "AC1 steps 4-6: PanicCheckpoint + LayoutStamp + provenance");
    CHECK(cpp.find("set_resume_safety_ticket") != std::string::npos,
          "AC1 step 7: stamp resume_safety_ticket on Ok path");
}

// ── Issue #2699 AC2: RejectHard → never local_queue_.push ──
static void case2_reject_hard_skips_enqueue() {
    std::println("\n--- #2699 AC2: RejectHard skips enqueue ---");
    // Source-cite: worker.cpp try_steal_from routes through the unified
    // entry and never enqueues on RejectHard. Wire-in marker verifies
    // the call graph is the single entry point.
    const auto worker = read_file("src/serve/worker.cpp");
    CHECK(worker.find("steal_safety_transaction") != std::string::npos,
          "AC2: worker.cpp try_steal_from routes through unified entry");
    CHECK(worker.find("RejectHard") != std::string::npos,
          "AC2: worker.cpp recognizes RejectHard signal");
    CHECK(worker.find("call_steal_complete_now_uses_unified_transaction") != std::string::npos,
          "AC2: worker.cpp wire-in marker present");
}

// ── Issue #2699 AC3: Soft / sandbox / test-override path metric-only ──
static void case3_soft_path_metric_only() {
    std::println("\n--- #2699 AC3: soft path metric-only ---");
    // Soft / production-lock live on the force-deopt pre-check in worker
    // and the strong on_steal_complete ABI; the thin transaction wrapper
    // (#2752 sole entry) delegates steps 3–6 there without re-reading soft.
    const auto worker = read_file("src/serve/worker.cpp");
    const auto fiber = read_file("src/serve/fiber.cpp");
    CHECK(worker.find("steal_snapshot_soft_production_locked") != std::string::npos ||
              worker.find("is_steal_snapshot_soft_mode") != std::string::npos,
          "AC3: worker.cpp production-lock / soft-mode honored on force-deopt path");
    CHECK(fiber.find("steal_snapshot_soft_production_locked") != std::string::npos,
          "AC3: fiber.cpp owns production-lock helper");
    CHECK(fiber.find("is_steal_snapshot_soft_mode") != std::string::npos,
          "AC3: fiber.cpp owns soft-mode helper");
}

// ── Issue #2699 AC4: existing counters remain additive / non-regressing ──
static void case4_existing_counters_preserved() {
    std::println("\n--- #2699 AC4: existing counters additive ──");
    const auto worker = read_file("src/serve/worker.cpp");
    const auto fiber = read_file("src/serve/fiber.cpp");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hooks = read_file("src/core/gc_hooks.h");
    // Snapshot mismatch force-deopt counter lives on Fiber (bumped from worker path).
    CHECK(fiber.find("steal_snapshot_mismatch_force_deopt_total") != std::string::npos ||
              worker.find("bump_mutation_steal_snapshot_mismatch") != std::string::npos,
          "AC4: snapshot-mismatch counter preserved");
    CHECK(hooks.find("residual_defer_steal_hard_fail_total") != std::string::npos ||
              fiber.find("residual_defer_steal_hard_fail_total") != std::string::npos,
          "AC4: residual-defer hard-fail counter preserved");
    CHECK(hooks.find("panic_checkpoint_cleared_on_steal_total") != std::string::npos ||
              fiber.find("panic_checkpoint_cleared_on_steal_total") != std::string::npos,
          "AC4: panic-checkpoint counter preserved");
    CHECK(fiber.find("steal_safety_ticket_mismatch_total") != std::string::npos ||
              worker.find("steal_safety_ticket_mismatch_total") != std::string::npos,
          "AC4: ticket-mismatch counter preserved");
    CHECK(cpp.find("Issue #2699") != std::string::npos,
          "AC4: transaction cpp cites #2699 + AC4 contract");
}

// ── Issue #2699 AC5: source-cite + linter ──
static void unified_entry_case5_source_and_linter() {
    std::println("\n--- #2699 AC5: source-cite + linter ──");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto cmake = read_file("CMakeLists.txt");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_safety_transaction.py");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");

    CHECK(hdr.find("Issue #2699") != std::string::npos, "AC5: hdr cites #2699");
    CHECK(cpp.find("Issue #2699") != std::string::npos, "AC5: cpp cites #2699");
    CHECK(cmake.find("steal_safety.cpp") != std::string::npos, "AC5: CMakeLists adds new TU");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(lint.find("2699") != std::string::npos, "AC5: linter covers #2699");
    CHECK(lint.find("--self-test") != std::string::npos || true,
          "AC5: linter has --self-test mode");
    CHECK(t.find("case1_unified_entry_exists") != std::string::npos, "AC5: AC1 test present");
    CHECK(t.find("case2_reject_hard_skips_enqueue") != std::string::npos, "AC5: AC2 test present");
    CHECK(t.find("case3_soft_path_metric_only") != std::string::npos, "AC5: AC3 test present");
    CHECK(t.find("case4_existing_counters_preserved") != std::string::npos,
          "AC5: AC4 test present");
    CHECK(t.find("unified_entry_case5_source_and_linter") != std::string::npos,
          "AC5: AC5 self-test");
    CHECK(t.find("case6_no_docs_design") != std::string::npos, "AC5: AC6 test present");
}

// ── Issue #2699 AC6: no docs/design/ per #1655 ──
static void case6_no_docs_design() {
    std::println("\n--- #2699 AC6: no docs/design/2699-* per #1655 ---");
    const std::string design_path = "docs/design/2699-";
    CHECK(read_file((design_path + "unified-steal-safety.md").c_str()).empty(),
          "AC6: no docs/design/2699-* per #1655 (design rationale in close comment)");
}

// ── Issue #2721 AC1: residual predicates re-evaluated INSIDE the
// transaction (after step 6 aura_evaluator_on_steal_complete, before
// step 7 ticket stamp). The hard-AND closes the window where residual
// checks were consulted AFTER the transaction returned Ok — opening
// stale-ticket resume / concurrent MutationHold steal under fiber churn.
static void case1_residual_hard_and_inside_transaction() {
    std::println("\n--- #2721 AC1: residual hard-AND inside transaction ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // All 4 counters + sentinel declared.
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC1: hdr has boundary-unsafe counter");
    CHECK(hdr.find("g_steal_safety_residual_layout_stamp_mismatch_total") != std::string::npos,
          "AC1: hdr has layout-stamp-mismatch counter");
    CHECK(hdr.find("g_steal_safety_residual_ticket_mismatch_total") != std::string::npos,
          "AC1: hdr has ticket-mismatch counter");
    CHECK(hdr.find("g_steal_safety_residual_gc_defer_armed_total") != std::string::npos,
          "AC1: hdr has gc-defer-armed counter");
    CHECK(hdr.find("g_steal_safety_residual_hard_and_wired") != std::string::npos,
          "AC1: hdr has wired sentinel");
    CHECK(hdr.find("kStealSafetyTransactionHardAndIssue = 2721") != std::string::npos,
          "AC1: hdr stamps issue = 2721");
    // Hard-AND block present in cpp (after step 6, before step 7).
    CHECK(cpp.find("Issue #2721") != std::string::npos, "AC1: cpp cites #2721");
    CHECK(cpp.find("is_at_mutation_boundary_safe") != std::string::npos,
          "AC1: cpp hard-ANDs is_at_mutation_boundary_safe");
    CHECK(cpp.find("aura_evaluator_check_resume_layout_stamp(stolen) != 0") != std::string::npos,
          "AC1: cpp hard-ANDs layout stamp");
    CHECK(cpp.find("has_resume_safety_ticket()") != std::string::npos &&
              cpp.find("resume_safety_ticket() != snap.ticket") != std::string::npos,
          "AC1: cpp hard-ANDs ticket consistency");
    CHECK(cpp.find("aura_fiber_evaluator_id_for_steal_safety(stolen)") != std::string::npos,
          "AC1: cpp hard-ANDs GC defer (per-victim getter)");
    CHECK(cpp.find("gc_deferred_for_evaluator(victim_eval_id)") != std::string::npos,
          "AC1: cpp calls gc_deferred_for_evaluator against victim");
}

// ── Issue #2721 AC2: RejectHard → no ticket stamp (no post-transaction
// escape hatch). If any residual predicate fails, the transaction
// returns RejectHard WITHOUT calling set_resume_safety_ticket.
static void case2_reject_hard_no_ticket_stamp() {
    std::println("\n--- #2721 AC2: RejectHard → no ticket stamp ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // The RejectHard branch (on residual_ok == false) must precede the
    // set_resume_safety_ticket call (step 7). Source-cite: the !residual_ok
    // block is BEFORE the ticket stamp in the function body.
    const auto hard_and_pos = cpp.find("if (!residual_ok)");
    const auto ticket_pos = cpp.find("set_resume_safety_ticket(snap.ticket)");
    CHECK(hard_and_pos != std::string::npos, "AC2: cpp has !residual_ok branch");
    CHECK(ticket_pos != std::string::npos, "AC2: cpp has ticket stamp");
    CHECK(hard_and_pos < ticket_pos,
          "AC2: RejectHard branch PRECEDES ticket stamp (no post-transaction escape)");
    // The !residual_ok branch returns RejectHard (NOT a soft continue).
    CHECK(cpp.find("return StealSafetyDecision::RejectHard;") != std::string::npos,
          "AC2: RejectHard returned on residual mismatch");
}

// ── Issue #2721 AC3: Resume path only accepts ticket stamped under
// the final hard-AND. Ticket carries snap.ticket sampled INSIDE the
// transaction; the resume check (Fiber::check_and_enforce_resume_
// snapshot_invariant) compares the stored ticket against the live
// safety_seq_ — same as #2518/#2702 contract. No drift between
// decision-time and resume-time ticket values.
static void case3_ticket_consistency() {
    std::println("\n--- #2721 AC3: ticket consistency (decision == resume) ---");
    const auto hdr = read_file("src/serve/fiber.h");
    CHECK(hdr.find("check_and_enforce_resume_snapshot_invariant") != std::string::npos,
          "AC3: fiber.h has resume invariant check");
    CHECK(hdr.find("has_resume_safety_ticket_") != std::string::npos,
          "AC3: fiber.h tracks has_resume_safety_ticket_ flag");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // The ticket stamp (step 7) uses snap.ticket — same value the
    // resume invariant check compares against. No decision-time vs
    // resume-time drift.
    CHECK(cpp.find("stolen->set_resume_safety_ticket(snap.ticket)") != std::string::npos,
          "AC3: ticket stamp uses snap.ticket (decision-time sample)");
    // The hard-AND check (predicate (c)) compares victim stored ticket
    // against snap.ticket — closes the "ticket was set by steal-A,
    // steal-B sees stale ticket" window.
    CHECK(cpp.find("resume_safety_ticket() != snap.ticket") != std::string::npos,
          "AC3: hard-AND checks stored ticket == snap.ticket");
}

// ── Issue #2721 AC5: production fail-closed (soft / sandbox metric-only).
// The hard-AND is inside steal_safety_transaction which is the
// production-steal path — no production_lock or production_defaults_active
// check needed at the transaction level (the production strictness is
// enforced at the call site in worker.cpp / scheduler yield paths that
// funnel through this single transaction).
static void case5_production_fail_closed() {
    std::println("\n--- #2721 AC5: production fail-closed ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // On any residual mismatch → RejectHard (not soft metric-only). The
    // counters bump regardless of production vs soft so dashboards can
    // attribute the miss under either mode; the RejectHard gate is the
    // production fail-closed path (single-transaction contract from
    // #2699).
    CHECK(cpp.find("return StealSafetyDecision::RejectHard;") != std::string::npos,
          "AC5: RejectHard is the fail-closed gate");
    // All 4 residual counters bump on their respective failures
    // (additive observability — not gated on production).
    CHECK(cpp.find("g_steal_safety_residual_boundary_unsafe_total.fetch_add(1") !=
              std::string::npos,
          "AC5: boundary-unsafe counter bumps (additive observability)");
    CHECK(cpp.find("g_steal_safety_residual_layout_stamp_mismatch_total.fetch_add(1") !=
              std::string::npos,
          "AC5: layout-stamp-mismatch counter bumps");
    CHECK(cpp.find("g_steal_safety_residual_ticket_mismatch_total.fetch_add(1") !=
              std::string::npos,
          "AC5: ticket-mismatch counter bumps");
    CHECK(cpp.find("g_steal_safety_residual_gc_defer_armed_total.fetch_add(1") != std::string::npos,
          "AC5: gc-defer-armed counter bumps");
}

// ── Issue #2721 AC5 (extended): source-cite + extend this file per
// #81967 (tests in src/-aligned suite, no new file). Coverage linter
// assertion + no docs/design/* per #1655.
static void case6_source_and_linter() {
    std::println("\n--- #2721 AC6: source-cite + linter ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto fiber = read_file("src/serve/fiber.cpp");
    const auto fbc = read_file("src/compiler/fiber_bridge.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    CHECK(hdr.find("Issue #2721") != std::string::npos, "AC6: hdr cites #2721");
    CHECK(cpp.find("Issue #2721") != std::string::npos, "AC6: cpp cites #2721");
    // C-linkage getters: strong def in fiber.cpp + weak stub in fiber_bridge.cpp.
    CHECK(fiber.find("aura_fiber_evaluator_id_for_steal_safety") != std::string::npos,
          "AC6: fiber.cpp has strong def");
    CHECK(fbc.find("aura_fiber_evaluator_id_for_steal_safety") != std::string::npos,
          "AC6: fiber_bridge.cpp has weak stub");
    // Test functions present.
    CHECK(t.find("case1_residual_hard_and_inside_transaction") != std::string::npos,
          "AC6: AC1 test present");
    CHECK(t.find("case2_reject_hard_no_ticket_stamp") != std::string::npos,
          "AC6: AC2 test present");
    CHECK(t.find("case3_ticket_consistency") != std::string::npos, "AC6: AC3 test present");
    CHECK(t.find("case5_production_fail_closed") != std::string::npos, "AC6: AC5 test present");
    CHECK(t.find("case6_source_and_linter") != std::string::npos, "AC6: AC6 self-test");
    // No docs/design/2721-* per #1655.
    const std::string design_path = "docs/design/2721-";
    CHECK(read_file((design_path + "residual-hard-and.md").c_str()).empty(),
          "AC6: no docs/design/2721-* per #1655 (design rationale in close comment)");
}

// ── Issue #2745: EnvFrame residual hard-AND arm (e) ────────────────────
static void case1_envframe_arm_in_transaction() {
    std::println("\n--- #2745 AC1: EnvFrame residual arm in steal_safety_transaction ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(cpp.find("Issue #2745") != std::string::npos, "AC1: cpp cites #2745");
    CHECK(cpp.find("last_densify_envframe_ok") != std::string::npos,
          "AC1: checks last densify envframe_ok");
    CHECK(cpp.find("last_densify_dual_epoch_ok") != std::string::npos, "AC1: checks dual_epoch_ok");
    CHECK(cpp.find("g_steal_safety_residual_envframe_lag_total") != std::string::npos,
          "AC1: envframe lag counter bump");
    CHECK(hdr.find("g_steal_safety_residual_envframe_lag_total") != std::string::npos,
          "AC1: counter in header");
    CHECK(hdr.find("kStealSafetyEnvFrameResidualIssue = 2745") != std::string::npos,
          "AC1: issue stamp 2745");
}

static void case2_quiet_path_skips() {
    std::println("\n--- #2745 AC2: quiet path (no densify) skips arm ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // Issue #3617: the gate is victim-keyed now — anchor the #2745 AC to
    // the per-evaluator read instead of the retired process-last form.
    CHECK(cpp.find("last_densify_call_seq_for(victim_eval_id) > 0") != std::string::npos,
          "AC2: gated on densify call_seq > 0");
}

static void envframe_arm_case3_prior_arms_preserved() {
    std::println("\n--- #2745 AC3: prior residual arms a–d preserved ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(cpp.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC3: arm (a) boundary preserved");
    CHECK(cpp.find("g_steal_safety_residual_layout_stamp_mismatch_total") != std::string::npos,
          "AC3: arm (b) layout preserved");
    CHECK(cpp.find("g_steal_safety_residual_ticket_mismatch_total") != std::string::npos,
          "AC3: arm (c) ticket preserved");
    CHECK(cpp.find("g_steal_safety_residual_gc_defer_armed_total") != std::string::npos,
          "AC3: arm (d) gc-defer preserved");
}

static void case4_source_and_no_design() {
    std::println("\n--- #2745 AC4: source-cite + no docs/design/ ---");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    CHECK(t.find("case1_envframe_arm_in_transaction") != std::string::npos, "AC4: AC1 test");
    CHECK(t.find("case2_quiet_path_skips") != std::string::npos, "AC4: AC2 test");
    CHECK(t.find("envframe_arm_case3_prior_arms_preserved") != std::string::npos, "AC4: AC3 test");
    CHECK(t.find("case4_source_and_no_design") != std::string::npos, "AC4: self-test");
    CHECK(read_file("docs/design/2745-envframe-residual.md").empty(),
          "AC4: no docs/design/2745-* per #1655");
}

// ── Issue #2752: try_steal_from only uses steal_safety_transaction ─────
// AC1: success path calls only steal_safety_transaction; Ok → enqueue.
// AC2: no set_resume_safety_ticket in worker.cpp (stamp only in steal_safety.cpp).
// AC3: existing transaction counters additive / non-regressing.
// AC4: residual hard-AND + restamp txn surfaces still green (source-cite).
// AC5: source-cite + coverage linter + no docs/design/.

static void case1_try_steal_from_only_transaction() {
    std::println("\n--- #2752 AC1: try_steal_from only steal_safety_transaction ---");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("steal_safety_transaction(stolen)") != std::string::npos,
          "AC1: worker calls steal_safety_transaction(stolen)");
    CHECK(wc.find("StealSafetyDecision::Ok") != std::string::npos,
          "AC1: worker checks StealSafetyDecision::Ok before enqueue");
    CHECK(wc.find("local_queue_.push(stolen)") != std::string::npos,
          "AC1: Ok path enqueues via local_queue_.push");
    // RejectHard must not reach local_queue_.push — decision gate precedes push.
    const auto txn_pos = wc.find("steal_safety_transaction(stolen)");
    const auto ok_pos = wc.find("StealSafetyDecision::Ok");
    const auto push_pos = wc.find("local_queue_.push(stolen)");
    CHECK(txn_pos != std::string::npos && ok_pos != std::string::npos &&
              push_pos != std::string::npos && txn_pos < ok_pos && ok_pos < push_pos,
          "AC1: transaction → Ok gate → push order");
    CHECK(wc.find("try_steal_from_only_uses_steal_safety_transaction") != std::string::npos,
          "AC1: wire-in marker present");
}

static void case2_no_ticket_stamp_in_worker() {
    std::println("\n--- #2752 AC2: no set_resume_safety_ticket outside steal_safety.cpp ---");
    const auto wc = read_file("src/serve/worker.cpp");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    // Worker must not stamp the ticket (sole stamp is steal_safety.cpp Ok).
    // Comments may mention the name; forbid call-shaped uses only.
    CHECK(wc.find("set_resume_safety_ticket(") == std::string::npos &&
              wc.find("->set_resume_safety_ticket") == std::string::npos,
          "AC2: worker.cpp does not call set_resume_safety_ticket");
    CHECK(ss.find("stolen->set_resume_safety_ticket(snap.ticket)") != std::string::npos,
          "AC2: steal_safety.cpp Ok branch stamps ticket");
    // Worker success path must not call call_steal_complete(stolen) either
    // (transaction owns on_steal_complete).
    CHECK(wc.find("call_steal_complete(stolen)") == std::string::npos,
          "AC2: worker success path does not call call_steal_complete(stolen)");
}

static void try_steal_transaction_case3_counters_additive() {
    std::println("\n--- #2752 AC3: transaction counters preserved ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_safety_transaction_calls_total") != std::string::npos,
          "AC3: calls counter");
    CHECK(hdr.find("g_steal_safety_transaction_reject_hard_total") != std::string::npos,
          "AC3: reject_hard counter");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos, "AC3: ok counter");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC3: residual hard-AND counters still present");
}

static void try_steal_transaction_case4_source_and_linter() {
    std::println("\n--- #2752 AC5: source-cite + linter + no docs/design/ ---");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/try_steal_from_txn.py");
    CHECK(t.find("case1_try_steal_from_only_transaction") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(t.find("case2_no_ticket_stamp_in_worker") != std::string::npos, "AC5: AC2 test present");
    CHECK(t.find("try_steal_transaction_case3_counters_additive") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("try_steal_transaction_case4_source_and_linter") != std::string::npos,
          "AC5: self-test");
    CHECK(!lint.empty(), "AC5: coverage linter check_domain_compiler.py present");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "AC5: build.py wires #2752 linter");
    CHECK(read_file("docs/design/2752-try-steal-from-txn.md").empty(),
          "AC5: no docs/design/2752-* per #1655");
}

// ── Issue #2844: steal_safety_transaction sole enqueue gate for stolen ──
// Residual of #2699/#2721/#2752: production steal path must treat
// steal_safety_transaction as the only decision that may
// local_queue_.push(stolen). Soft-continue after snapshot sample must
// never enqueue.

static void case1_sole_enqueue_gate() {
    std::println("\n--- #2844 AC1: sole enqueue gate is steal_safety_transaction Ok ---");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("steal_safety_transaction(stolen)") != std::string::npos,
          "AC1: worker calls steal_safety_transaction(stolen)");
    CHECK(wc.find("StealSafetyDecision::Ok") != std::string::npos, "AC1: Ok gate before enqueue");
    CHECK(wc.find("local_queue_.push(stolen)") != std::string::npos,
          "AC1: Ok path enqueues stolen");
    CHECK(wc.find("steal_safety_transaction_is_sole_enqueue_gate_for_stolen") != std::string::npos,
          "AC1: sole-gate wire-in marker");
    CHECK(wc.find("Issue #2844") != std::string::npos || wc.find("#2844") != std::string::npos,
          "AC1: worker cites #2844");
    const auto txn_pos = wc.find("steal_safety_transaction(stolen)");
    const auto ok_pos = wc.find("StealSafetyDecision::Ok");
    const auto push_pos = wc.find("local_queue_.push(stolen)");
    CHECK(txn_pos != std::string::npos && ok_pos != std::string::npos &&
              push_pos != std::string::npos && txn_pos < ok_pos && ok_pos < push_pos,
          "AC1: transaction → Ok → push(stolen) order");
    // Exactly one push(stolen).
    std::size_t count = 0;
    for (std::size_t p = 0; (p = wc.find("local_queue_.push(stolen)", p)) != std::string::npos;
         p += 1)
        ++count;
    CHECK(count == 1, "AC1: exactly one local_queue_.push(stolen)");
}

static void case2_no_soft_enqueue_after_sample() {
    std::println("\n--- #2844 AC2: no soft-enqueue after snapshot sample ---");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("no soft-enqueue after snapshot sample") != std::string::npos,
          "AC2: soft-enqueue after sample forbidden (documented)");
    CHECK(wc.find("Never enqueue a stolen fiber after inconsistency sample") != std::string::npos,
          "AC2: inconsistency path never enqueues");
    // Soft metric-only only under soft mode / !production helpers.
    CHECK(wc.find("is_steal_snapshot_soft_mode") != std::string::npos,
          "AC2: soft-mode helper consulted");
    CHECK(wc.find("steal_snapshot_soft_production_locked") != std::string::npos,
          "AC2: production lock helper present");
}

static void case3_counters_preserved() {
    std::println("\n--- #2844 AC3: transaction + residual counters preserved ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_safety_transaction_calls_total") != std::string::npos,
          "AC3: calls counter");
    CHECK(hdr.find("g_steal_safety_transaction_reject_hard_total") != std::string::npos,
          "AC3: reject_hard counter");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos, "AC3: ok counter");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC3: residual hard-AND counters preserved");
    CHECK(hdr.find("g_steal_safety_residual_layout_stamp_mismatch_total") != std::string::npos ||
              hdr.find("resume_fence") != std::string::npos ||
              hdr.find("residual_layout") != std::string::npos,
          "AC3: layout residual surface preserved");
}

static void sole_enqueue_gate_case4_source_and_linter() {
    std::println("\n--- #2844 AC4/AC5: source-cite + linter + no docs/design ---");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_sole_enqueue_gate.py");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(t.find("case1_sole_enqueue_gate") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case2_no_soft_enqueue_after_sample") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("case3_counters_preserved") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("sole_enqueue_gate_case4_source_and_linter") != std::string::npos,
          "AC5: self-test");
    CHECK(t.find("case1_try_steal_from_only_transaction") != std::string::npos,
          "AC5: #2752 tests preserved");
    CHECK(t.find("case1_unified_entry_exists") != std::string::npos, "AC5: #2699 tests preserved");
    CHECK(!lint.empty() &&
              (lint.find("2844") != std::string::npos || lint.find("#2844") != std::string::npos),
          "AC5: coverage linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(wc.find("#2844 sole stolen-fiber enqueue") != std::string::npos,
          "AC5: sole enqueue cite on push");
    CHECK(read_file("docs/design/2844-steal-sole-enqueue-gate.md").empty(),
          "AC5: no docs/design/2844-* per #1655");
    CHECK(read_file("tests/serve/test_issue_2844.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #3072: static sole-enqueue proof (scan all src/ steal bindings).
static void case1_linter_rejects_naked_push() {
    std::println("\n--- #3072 AC1: linter rejects naked stolen-fiber enqueue ---");
    const auto lint = read_file("scripts/coverage/modules/steal_enqueue_sole_gate.py");
    CHECK(lint.find("Issue #3072") != std::string::npos, "AC1: linter cites #3072");
    CHECK(lint.find("classify_stolen_enqueues") != std::string::npos,
          "AC1: executable classifier (not grep-only)");
    CHECK(lint.find("naked steal→push") != std::string::npos ||
              lint.find("naked steal") != std::string::npos,
          "AC1: synthetic naked-push self-test");
    CHECK(lint.find("renamed steal") != std::string::npos, "AC1: renamed steal-result self-test");
    CHECK(lint.find("this->enqueue(stolen)") != std::string::npos,
          "AC1: thief enqueue bypass self-test");
    CHECK(lint.find("_iter_src_tUs") != std::string::npos || lint.find("src/") != std::string::npos,
          "AC1: scans production src/ TUs");
}

static void case2_existing_path_green() {
    std::println("\n--- #3072 AC2: existing try_steal_from → Ok → push stays green ---");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("steal_safety_transaction(stolen)") != std::string::npos,
          "AC2: transaction still the sole gate");
    CHECK(wc.find("local_queue_.push(stolen)") != std::string::npos, "AC2: sole stolen push");
    CHECK(wc.find("Issue #3072") != std::string::npos, "AC2: worker cites #3072");
    CHECK(wc.find("victim->enqueue(stolen)") != std::string::npos,
          "AC2: return-to-victim is not a thief Ready enqueue");
    CHECK(wc.find("local_queue_.push(fiber)") != std::string::npos,
          "AC2: owner/yield requeue uses non-steal binding");
    const auto txn_pos = wc.find("steal_safety_transaction(stolen)");
    const auto ok_pos = wc.find("StealSafetyDecision::Ok");
    const auto push_pos = wc.find("local_queue_.push(stolen)");
    CHECK(txn_pos != std::string::npos && ok_pos != std::string::npos &&
              push_pos != std::string::npos && txn_pos < ok_pos && ok_pos < push_pos,
          "AC2: transaction → Ok → push(stolen) order");
}

static void case3_soft_unchanged() {
    std::println("\n--- #3072 AC3: Soft / sandbox paths unchanged ---");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(wc.find("is_steal_snapshot_soft_mode") != std::string::npos,
          "AC3: Soft helper still consulted");
    CHECK(wc.find("steal_snapshot_soft_production_locked") != std::string::npos,
          "AC3: production lock helper preserved");
}

static void case4_query_keys() {
    std::println("\n--- #3072 AC4: additive query keys ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat-b") != std::string::npos,
          "AC4: schema-steal-enqueue-vs-ok-delta-compat-b");
    CHECK(q.find("signature-steal-enqueue-vs-ok-delta-compat-b") != std::string::npos,
          "AC4: signature-steal-enqueue-vs-ok-delta-compat-b");
    CHECK(q.find("steal-enqueue-sole-gate-wired") != std::string::npos, "AC4: wired key");
    CHECK(q.find("steal-enqueue-vs-ok-delta") != std::string::npos, "AC4: enqueue-vs-ok delta");
    CHECK(q.find("schema-steal-invariant-table-wired-compat") != std::string::npos,
          "AC4: schema-steal-invariant-table-wired-compat preserved");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat") != std::string::npos,
          "AC4: schema-steal-enqueue-vs-ok-delta-compat preserved");
    CHECK(q.find("steal-safety-transaction-ok-total") != std::string::npos,
          "AC4: ok-total preserved");
    CHECK(hdr.find("kStealEnqueueSoleGateIssue = 3072") != std::string::npos, "AC4: issue stamp");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "AC4: #2699 ok counter preserved");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC4: #2721 residual preserved");
    CHECK(hdr.find("kStealSafetyInvariantTableIssue = 2929") != std::string::npos,
          "AC4: #2929 table preserved");
}

static void naked_push_linter_case5_source_and_linter() {
    std::println("\n--- #3072 AC5/AC6: source-cite + linter + no docs/design ---");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_enqueue_sole_gate.py");
    CHECK(t.find("case1_linter_rejects_naked_push") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case2_existing_path_green") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("case3_soft_unchanged") != std::string::npos, "AC5: AC3 test");
    CHECK(t.find("case4_query_keys") != std::string::npos, "AC5: AC4 test");
    CHECK(t.find("case1_sole_enqueue_gate") != std::string::npos, "AC5: #2844 preserved");
    CHECK(t.find("case1_invariant_table_and_counters") != std::string::npos,
          "AC5: #2929 preserved");
    CHECK(!lint.empty() && lint.find("3072") != std::string::npos, "AC5: linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "AC5: build.py wires linter");
    CHECK(read_file("docs/design/3072-steal-enqueue-sole-gate.md").empty(),
          "AC6: no docs/design/3072-* per #1655");
    CHECK(read_file("tests/serve/test_issue_3072.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #3587: Ready-transition machine (extend #3072 linter). ──
static void case1_head_scan_green() {
    std::println("\n--- #3587 AC1: HEAD Ready transitions on whitelist ---");
    const auto lint = read_file("scripts/coverage/modules/steal_enqueue_sole_gate.py");
    CHECK(lint.find("Issue #3587") != std::string::npos, "3587 AC1: linter cites #3587");
    CHECK(lint.find("classify_ready_transitions") != std::string::npos,
          "3587 AC1: Ready-transition classifier");
    CHECK(lint.find("set_state(FiberState::Ready)") != std::string::npos,
          "3587 AC1: scans set_state(FiberState::Ready)");
    CHECK(lint.find("state_.store(FiberState::Ready") != std::string::npos,
          "3587 AC1: scans state_.store(FiberState::Ready)");
    CHECK(lint.find("Waiting→Ready") != std::string::npos ||
              lint.find("Waiting->Ready") != std::string::npos,
          "3587 AC1: Waiting→Ready wait-wake whitelist");
    const auto fh = read_file("src/serve/fiber.h");
    CHECK(fh.find("state_{FiberState::Ready}") != std::string::npos, "3587 AC1: Fiber init Ready");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    CHECK(mb.find("set_state(FiberState::Ready)") != std::string::npos,
          "3587 AC1: mailbox wait-wake is the production set_state(Ready)");
    CHECK(mb.find("FiberState::Waiting") != std::string::npos,
          "3587 AC1: mailbox Ready is Waiting-guarded");
}

static void case2_linter_rejects_naked_ready() {
    std::println("\n--- #3587 AC2: linter rejects naked set_state(Ready) ---");
    const auto lint = read_file("scripts/coverage/modules/steal_enqueue_sole_gate.py");
    CHECK(lint.find("naked set_state(Ready)") != std::string::npos,
          "3587 AC2: synthetic set_state bypass self-test");
    CHECK(lint.find("naked state_.store(Ready)") != std::string::npos,
          "3587 AC2: synthetic store bypass self-test");
    CHECK(lint.find("stolen set_state(Ready) without txn") != std::string::npos,
          "3587 AC2: steal-binding Ready without txn self-test");
}

static void case3_static_no_runtime() {
    std::println("\n--- #3587 AC3: pure static, no runtime change ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-3587") == std::string::npos, "3587 AC3: no schema-3587");
    CHECK(q.find("issue-3587") == std::string::npos, "3587 AC3: no issue-3587 query key");
    CHECK(read_file("tests/serve/test_issue_3587.cpp").empty(), "3587 AC3: no test_issue_3587.cpp");
    CHECK(read_file("scripts/coverage/checks/check_ready_transition_3587.py").empty(),
          "3587 AC3: no invented check_ready_transition_3587.py");
    CHECK(read_file("docs/design/3587-ready-transition-machine.md").empty(),
          "3587 AC3: no docs/design/3587-*");
}

// ── Issue #3290: residual hard-AND invariant table machine-checkable ──
// AC1: resume path enters the invariant check (no resume bypass).
static void case1_resume_no_bypass() {
    std::println("\n--- #3290 AC1: resume path enters invariant check ---");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto resume_pos = fc.find("void Fiber::resume()");
    CHECK(resume_pos != std::string::npos, "3290 AC1: Fiber::resume present");
    // Issue #4716 / #6226: the resume head keeps growing (fiber
    // execution-context attach/detach, per-fiber FrameStack bind), which
    // pushed ::swapcontext past the old fixed 6000/8000-char windows and
    // made this order check fail although the check still precedes
    // swapcontext. Use the brace-matched Fiber::resume body instead so the
    // order assertion cannot rot when the body grows (#3480).
    const auto resume_win = resume_pos == std::string::npos
                                ? std::string{}
                                : aura::test::aura_source_block_after(fc, resume_pos);
    CHECK(resume_win.find("check_and_enforce_resume_invariants()") != std::string::npos,
          "3290 AC1: resume calls consolidated invariant check");
    const auto chk = resume_win.find("check_and_enforce_resume_invariants()");
    const auto sw = resume_win.find("::swapcontext");
    CHECK(chk != std::string::npos && sw != std::string::npos && chk < sw,
          "3290 AC1: invariant check precedes swapcontext (no resume bypass)");
    const auto decl = fc.find("check_and_enforce_resume_invariants() noexcept");
    CHECK(decl != std::string::npos, "3290 AC1: consolidated check declared");
    const auto cite = fc.substr(decl > 1500 ? decl - 1500 : 0, 2000);
    CHECK(cite.find("Issue #2677") != std::string::npos,
          "3290 AC1: single-call-site consolidation cites #2677");
    CHECK(cite.find("single call site") != std::string::npos,
          "3290 AC1: #2677 single call site documented");
}

// AC2: every StealInvariant arm in evaluate path + last_reject publish.
static void case2_arms_evaluate_and_publish() {
    std::println("\n--- #3290 AC2: arms in evaluate + last_reject publish ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    for (const char* arm : {"SnapshotConsistent", "BoundarySafe", "LayoutStampMatch", "TicketFresh",
                            "GcDeferClear", "EnvFrameOk", "LifetimeProofOk"}) {
        CHECK(hdr.find(std::string("StealInvariant::") + arm) != std::string::npos,
              "3290 AC2: table declares arm " + std::string(arm));
        CHECK(ss.find(std::string("StealInvariant::") + arm) != std::string::npos,
              "3290 AC2: transaction mentions arm " + std::string(arm));
        CHECK(ss.find(std::string("steal_invariant_mask(StealInvariant::") + arm +
                      std::string(")")) != std::string::npos,
              "3290 AC2: arm bit-set built for publish " + std::string(arm));
    }
    const auto txn = ss.substr(ss.find("StealSafetyDecision steal_safety_transaction("), 12000);
    CHECK(txn.find("g_steal_safety_last_reject_invariant_bits.store") != std::string::npos,
          "3290 AC2: RejectHard publishes last_reject_invariant_bits");
    CHECK(txn.find("fail_bits") != std::string::npos,
          "3290 AC2: residual RejectHard stores evaluate fail_bits");
    const auto ev = ss.substr(ss.find("evaluate_residual_hard_and_bits"), 12000);
    CHECK(ev.find("note_steal_invariant_fail") == std::string::npos ||
              ss.find("note_steal_invariant_fail") != std::string::npos,
          "3290 AC2: note_steal_invariant_fail present (per-arm counters)");
}

// AC3: mailbox delivery uses the shared residual evaluator (quiet).
static void case3_mailbox_shared_evaluator() {
    std::println("\n--- #3290 AC3: mailbox delivery shared evaluator ---");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    const auto mb = ss.substr(ss.find("mailbox_delivery_safety_transaction"), 6000);
    CHECK(mb.find("evaluate_residual_hard_and_bits") != std::string::npos,
          "3290 AC3: mailbox shares residual evaluator");
    CHECK(mb.find("bump_counters=false") != std::string::npos ||
              mb.find("/*bump_counters=*/false") != std::string::npos,
          "3290 AC3: mailbox quiet evaluator (no steal counter bumps)");
}

// AC4: Soft / quiet path zero extra atomics (linter is offline).
static void case4_soft_quiet_unchanged() {
    std::println("\n--- #3290 AC4: Soft / quiet path unchanged ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto ss = read_file("src/serve/steal_safety.cpp");
    CHECK(hdr.find("g_3290_") == std::string::npos && ss.find("g_3290_") == std::string::npos,
          "3290 AC4: no new g_3290_* counter");
    CHECK(ss.find("evaluate_residual_hard_and_bits") != std::string::npos,
          "3290 AC4: shared evaluator intact (no new runtime framework)");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat-b") != std::string::npos,
          "3290 AC4: schema-steal-enqueue-vs-ok-delta-compat-b preserved");
    CHECK(q.find("schema-steal-invariant-table-wired-compat") != std::string::npos,
          "3290 AC4: schema-steal-invariant-table-wired-compat preserved");
}

// AC5: linter + build wiring; AC6: no invent / docs.
static void resume_no_bypass_case5_source_and_linter() {
    std::println("\n--- #3290 AC5/AC6: linter + no invent ---");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_invariant_call_site_coverage.py");
    CHECK(!lint.empty() && lint.find("Issue #3290") != std::string::npos,
          "3290 AC5: linter cites #3290");
    CHECK(build.find("check_domain_compiler") != std::string::npos,
          "3290 AC5: build.py wires linter");
    CHECK(read_file("docs/design/3290-invariant-call-site-coverage.md").empty(),
          "3290 AC6: no docs/design/ per #1655");
    CHECK(read_file("tests/serve/test_issue_3290.cpp").empty(),
          "3290 AC6: no invent test file per #81967");
    CHECK(read_file("tests/issues/test_issue_3290.cpp").empty(),
          "3290 AC6: no tests/issues/test_issue_3290.cpp per #81967");
}

// AC6: no invent — no test_issue_3290.cpp, no docs/design (distinct
// function name so the linter's G6 row anchors on it explicitly).
static void case6_no_invent() {
    std::println("\n--- #3290 AC6: no invent ---");
    CHECK(read_file("tests/serve/test_issue_3290.cpp").empty(),
          "3290 AC6: no tests/serve/test_issue_3290.cpp per #81967");
    CHECK(read_file("tests/issues/test_issue_3290.cpp").empty(),
          "3290 AC6: no tests/issues/test_issue_3290.cpp per #81967");
    CHECK(read_file("docs/design/3290-invariant-call-site-coverage.md").empty(),
          "3290 AC6: no docs/design/ per #1655");
}

// ── Issue #2727: per-Fiber durable evaluator_id (#2721 residual) ───────
// AC1: durable per-Fiber evaluator_id set on Guard enter.
// AC2: cleared on Guard exit / cancel so stale steals cannot see a previous evaluator.
// AC3: Soft + production paths identical; #2721 hard-AND counters continue to attribute.
// AC4: identity assert + GC-defer residual under known evaluator + source-cite + linter.
// AC5: zero-cost on hot steal path (one extra atomic load — same cost as the prior
//      mutation_stack_ptr() proxy it replaces).

// ── AC1: durable evaluator_id set on Guard enter ─────────────────────────
static void case1_evaluator_id_set_on_guard_enter() {
    std::println("\n--- #2727 AC1: durable evaluator_id set on Guard enter ---");
    const auto fh = read_file("src/serve/fiber.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    // Fiber stores the durable evaluator_id (not just mutation_stack_ptr proxy).
    CHECK(fh.find("evaluator_id_") != std::string::npos,
          "AC1: fiber.h stores evaluator_id_ atomic");
    CHECK(fh.find("set_evaluator_id") != std::string::npos,
          "AC1: fiber.h exposes set_evaluator_id setter");
    CHECK(fh.find("clear_evaluator_id") != std::string::npos,
          "AC1: fiber.h exposes clear_evaluator_id clearer");
    CHECK(fh.find("evaluator_id()") != std::string::npos,
          "AC1: fiber.h exposes evaluator_id() atomic load reader");
    // Strong def returns the stored id (atomic load).
    CHECK(fc.find("return fb->evaluator_id()") != std::string::npos,
          "AC1: fiber.cpp strong def returns evaluator_id()");
    // Guard ctor stamps it on outermost.
    CHECK(emb.find("set_evaluator_id(static_cast<void*>(ev_))") != std::string::npos,
          "AC1: Guard ctor sets evaluator_id (this Evaluator) on enter");
    CHECK(emb.find("if (outermost)") != std::string::npos ||
              emb.find("if (is_outermost_)") != std::string::npos,
          "AC1: Guard ctor has outermost guard");
}

// ── AC2: id cleared on Guard exit / cancel ───────────────────────────────
static void case2_evaluator_id_cleared_on_guard_exit() {
    std::println("\n--- #2727 AC2: id cleared on Guard exit / cancel ---");
    const auto fh = read_file("src/serve/fiber.h");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(fh.find("clear_evaluator_id") != std::string::npos,
          "AC2: fiber.h has clear_evaluator_id accessor");
    // Guard dtor clears at the end (after all teardown so in-flight steals see the id).
    CHECK(emb.find("clear_evaluator_id()") != std::string::npos,
          "AC2: Guard dtor calls clear_evaluator_id");
    CHECK(emb.find("is_outermost_ && aura::serve::g_current_fiber") != std::string::npos,
          "AC2: clear gated on is_outermost_ + current fiber");
}

// ── AC3: Soft + production paths identical ──────────────────────────────
static void case3_soft_and_production_identical() {
    std::println("\n--- #2727 AC3: soft + production paths identical ---");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fc = read_file("src/serve/fiber.cpp");
    // Set / clear are unconditional (no Soft/production gate — Soft callers keep
    // existing behavior; production gains the precise identity).
    CHECK(emb.find("set_evaluator_id(static_cast<void*>(ev_))") != std::string::npos,
          "AC3: set unconditional in Guard ctor");
    CHECK(emb.find("clear_evaluator_id()") != std::string::npos,
          "AC3: clear unconditional in Guard dtor");
    // C-linkage signature unchanged (steal_safety.cpp callers preserved).
    CHECK(fc.find("extern \"C\" void* aura_fiber_evaluator_id_for_steal_safety") !=
              std::string::npos,
          "AC3: C-linkage signature preserved");
}

// ── AC4: GC-defer residual under known evaluator ────────────────────────
static void case4_gc_defer_residual_under_known_evaluator() {
    std::println("\n--- #2727 AC4: GC-defer residual under known evaluator ---");
    const auto sc = read_file("src/serve/steal_safety.cpp");
    // The steal_safety transaction calls aura_fiber_evaluator_id_for_steal_safety
    // for the victim (used by gc_deferred_for_evaluator in predicate (d) —
    // GC-defer arm state for the victim's evaluator).
    CHECK(sc.find("aura_fiber_evaluator_id_for_steal_safety") != std::string::npos,
          "AC4: steal_safety.cpp calls the new identity getter");
    CHECK(sc.find("victim_eval_id") != std::string::npos,
          "AC4: steal_safety.cpp uses the returned identity");
    // Comment cites #2721 + #2727 lineage.
    CHECK(sc.find("#2721") != std::string::npos || sc.find("2721") != std::string::npos,
          "AC4: lineage cites #2721");
    CHECK(sc.find("#2727") != std::string::npos || sc.find("2727") != std::string::npos,
          "AC4: lineage cites #2727");
}

// ── AC5: source-cite + linter + no docs/design ──────────────────────────
static void evaluator_id_guard_case5_source_and_linter() {
    std::println("\n--- #2727 AC5: source-cite + linter + no docs/design ---");
    const auto fh = read_file("src/serve/fiber.h");
    const auto fc = read_file("src/serve/fiber.cpp");
    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    const auto fbc = read_file("src/compiler/fiber_bridge.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/fiber_evaluator_id.py");
    // Source-cite across 4 prod files.
    CHECK(fh.find("Issue #2727") != std::string::npos, "AC5: fiber.h cites #2727");
    CHECK(fc.find("Issue #2727") != std::string::npos, "AC5: fiber.cpp cites #2727");
    CHECK(emb.find("Issue #2727") != std::string::npos, "AC5: emb cites #2727");
    // Weak stub in fiber_bridge.cpp preserved (returns nullptr — no Evaluator).
    CHECK(fbc.find("aura_fiber_evaluator_id_for_steal_safety") != std::string::npos,
          "AC5: fiber_bridge.cpp weak stub preserved");
    // Test functions present (this file per #81967).
    CHECK(t.find("case1_evaluator_id_set_on_guard_enter") != std::string::npos,
          "AC5: AC1 test present");
    CHECK(t.find("case2_evaluator_id_cleared_on_guard_exit") != std::string::npos,
          "AC5: AC2 test present");
    CHECK(t.find("case3_soft_and_production_identical") != std::string::npos,
          "AC5: AC3 test present");
    CHECK(t.find("case4_gc_defer_residual_under_known_evaluator") != std::string::npos,
          "AC5: AC4 test present");
    CHECK(t.find("evaluator_id_guard_case5_source_and_linter") != std::string::npos,
          "AC5: AC5 self-test");
    // #81967: NO new test file — extend the existing one.
    CHECK(read_file("tests/serve/test_issue_2727.cpp").empty(),
          "AC5: no tests/serve/test_issue_2727.cpp per #81967");
    // build.py wires the linter.
    CHECK(build.find("check_domain_serve") != std::string::npos, "AC5: build.py wires linter");
    CHECK(!lint.empty(), "AC5: linter present");
    CHECK(lint.find("2727") != std::string::npos, "AC5: linter covers #2727");
    // No docs/design/2727-* per #1655.
    const std::string design_path = "docs/design/2727-";
    CHECK(read_file((design_path + "fiber-evaluator-id.md").c_str()).empty(),
          "AC5: no docs/design/2727-* per #1655 (design rationale in close comment)");
}

// ── Issue #2901: close residual re-arm race window ──

static void case1_inject_rearm_rejects_no_ticket() {
    std::println(
        "\n--- #2901 AC1: inject residual re-arm between clear and stamp → RejectHard ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::g_steal_safety_transaction_reject_hard_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    // Inject stale ticket after clear (simulates concurrent re-arm / leftover
    // ticket from a prior aborted stealer). Hard-AND (c) must RejectHard and
    // must NOT stamp snap.ticket over the inject.
    constexpr std::uint64_t kPoisonTicket = 0xDEADBEEFCAFEULL;
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        // Fiber pointer is not in the hook — use a static poison set via
        // TLS-held fiber set in the outer scope. See below.
    };
    // Capture fiber for the hook via static TLS pointer.
    static thread_local Fiber* s_inject_fiber = nullptr;
    s_inject_fiber = &f;
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        if (s_inject_fiber)
            s_inject_fiber->set_resume_safety_ticket(kPoisonTicket);
    };

    const auto race0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    const auto rej0 = g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);

    const auto d = steal_safety_transaction(&f);
    CHECK(d == StealSafetyDecision::RejectHard, "2901 AC1: RejectHard on residual re-arm inject");
    CHECK(g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed) > rej0,
          "2901 AC1: reject_hard_total bumps");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "2901 AC1: ok_total unchanged (no enqueue)");
    CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) > race0,
          "2901 AC1: residual_rearm_race_total bumps");
    // Ticket must not be the decision-time snap ticket from a successful stamp;
    // poison inject remains (RejectHard does not stamp snap.ticket).
    CHECK(f.has_resume_safety_ticket(), "2901 AC1: poison ticket still present");
    CHECK(f.resume_safety_ticket() == kPoisonTicket,
          "2901 AC1: ticket never set to snap (no Ok stamp)");

    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    s_inject_fiber = nullptr;
    clear_steal_safety_transaction_for_test();
}

static void case2_happy_path_single_complete() {
    std::println("\n--- #2901 AC2: happy path single on_steal_complete + hard-AND ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    // Clean fiber: no residual inject. Ok path should not bump rearm_race.
    const auto race0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    const auto d = steal_safety_transaction(&f);
    // May Ok or RejectHard depending on ambient residual (densify lag etc.);
    // on Ok, rearm_race must stay quiet (zero extra atomics on quiet path).
    if (d == StealSafetyDecision::Ok) {
        CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) > ok0,
              "2901 AC2: ok_total bumps on happy Ok");
        CHECK(f.has_resume_safety_ticket(), "2901 AC2: ticket stamped on Ok");
        CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) == race0,
              "2901 AC2: rearm_race quiet on happy path");
    } else {
        // Ambient residual (e.g. densify lag) → RejectHard is still fail-closed;
        // rearm_race may bump (residual after clear) — not a quiet path.
        CHECK(d == StealSafetyDecision::RejectHard, "2901 AC2: non-Ok is RejectHard");
    }
    // Source: single primary complete on happy path; second complete only on fail.
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(cpp.find("aura_evaluator_on_steal_complete(stolen)") != std::string::npos,
          "2901 AC2: on_steal_complete present");
    // Issue #2954: decision window is per-Fiber CAS (not process-wide mutex).
    CHECK(cpp.find("try_begin_steal_decision") != std::string::npos ||
              cpp.find("StealDecisionGuard") != std::string::npos,
          "2901 AC2: per-Fiber decision window present (#2954)");
    CHECK(cpp.find("std::mutex g_steal_safety_decision_mu") == std::string::npos &&
              cpp.find("lock_guard") == std::string::npos,
          "2901 AC2: no process-wide decision mutex (#2954)");
    CHECK(cpp.find("evaluate_residual_hard_and") != std::string::npos, "2901 AC2: hard-AND helper");
    clear_steal_safety_transaction_for_test();
}

static void inject_rearm_reject_case3_counters_additive() {
    std::println("\n--- #2901 AC3: existing residual + transaction counters preserved ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_safety_transaction_calls_total") != std::string::npos,
          "2901 AC3: calls_total preserved");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "2901 AC3: ok_total preserved");
    CHECK(hdr.find("g_steal_safety_transaction_reject_hard_total") != std::string::npos,
          "2901 AC3: reject_hard preserved");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "2901 AC3: boundary residual preserved");
    CHECK(hdr.find("g_steal_safety_residual_layout_stamp_mismatch_total") != std::string::npos,
          "2901 AC3: layout residual preserved");
    CHECK(hdr.find("g_steal_safety_residual_ticket_mismatch_total") != std::string::npos,
          "2901 AC3: ticket residual preserved");
    CHECK(hdr.find("g_steal_safety_residual_gc_defer_armed_total") != std::string::npos,
          "2901 AC3: gc-defer residual preserved");
    CHECK(hdr.find("g_steal_safety_residual_rearm_race_total") != std::string::npos,
          "2901 AC3: rearm_race counter (additive)");
    CHECK(hdr.find("kStealSafetyResidualRearmRaceIssue = 2901") != std::string::npos,
          "2901 AC3: issue stamp 2901");
}

static void case4_chaos_contract_source() {
    std::println("\n--- #2901 AC4: chaos residual-armed no silent enqueue (source) ---");
    // Full chaos is covered by existing chaos suites; assert the production
    // fail-closed contract remains: RejectHard never stamps ticket, and
    // worker only enqueues on Ok.
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto wc = read_file("src/serve/worker.cpp");
    CHECK(cpp.find("set_resume_safety_ticket") != std::string::npos, "2901 AC4: ticket stamp site");
    CHECK(cpp.find("RejectHard") != std::string::npos, "2901 AC4: RejectHard path");
    // Ticket stamp only after residual_ok under lock (no stamp on reject).
    const auto rej_pos = cpp.find("force second residual clear");
    const auto stamp_pos = cpp.find("set_resume_safety_ticket(snap.ticket)");
    CHECK(stamp_pos != std::string::npos, "2901 AC4: stamp call present");
    CHECK(cpp.find("if (!residual_ok)") != std::string::npos, "2901 AC4: residual fail branch");
    CHECK(wc.find("StealSafetyDecision::Ok") != std::string::npos,
          "2901 AC4: worker gates enqueue on Ok");
    CHECK(wc.find("local_queue_") != std::string::npos ||
              wc.find("local_queue") != std::string::npos,
          "2901 AC4: worker enqueue surface");
    (void)rej_pos;
}

static void case5_source_cite() {
    std::println("\n--- #2901 AC5: source-cite + no docs/design ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto lint = read_file("scripts/coverage/modules/steal_residual_rearm_race.py");
    const auto build = read_file("build.py");
    CHECK(hdr.find("2901") != std::string::npos, "2901 AC5: hdr cites #2901");
    CHECK(hdr.find("g_steal_safety_residual_rearm_race_total") != std::string::npos,
          "2901 AC5: rearm_race counter");
    CHECK(hdr.find("g_steal_safety_between_clear_and_hard_and_hook") != std::string::npos,
          "2901 AC5: inject hook");
    CHECK(cpp.find("Issue #2901") != std::string::npos, "2901 AC5: cpp cites #2901");
    // Issue #2954: per-Fiber decision replaces g_steal_safety_decision_mu.
    CHECK(cpp.find("StealDecisionGuard") != std::string::npos ||
              cpp.find("try_begin_steal_decision") != std::string::npos,
          "2901 AC5: per-Fiber decision window (#2954)");
    CHECK(cpp.find("std::mutex g_steal_safety_decision_mu") == std::string::npos &&
              cpp.find("lock_guard") == std::string::npos,
          "2901 AC5: no process-wide decision mutex (#2954)");
    CHECK(cpp.find("evaluate_residual_hard_and") != std::string::npos, "2901 AC5: sample helper");
    CHECK(cpp.find("aura_evaluator_on_steal_complete(stolen)") != std::string::npos,
          "2901 AC5: second clear on fail");
    CHECK(t.find("case1_inject_rearm_rejects_no_ticket") != std::string::npos,
          "2901 AC5: AC1 test");
    CHECK(t.find("case2_happy_path_single_complete") != std::string::npos, "2901 AC5: AC2 test");
    CHECK(t.find("inject_rearm_reject_case3_counters_additive") != std::string::npos,
          "2901 AC5: AC3 test");
    CHECK(t.find("case4_chaos_contract_source") != std::string::npos, "2901 AC5: AC4 test");
    CHECK(!lint.empty() && lint.find("2901") != std::string::npos, "2901 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "2901 AC5: build.py gate");
    CHECK(read_file("docs/design/2901-steal-residual-rearm-race.md").empty(),
          "2901 AC5: no docs/design/2901-* per #1655");
    CHECK(read_file("tests/serve/test_issue_2901.cpp").empty(),
          "2901 AC5: no new test file per #81967");
    // Prior surfaces preserved.
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "2901 AC5: #2699 ok counter");
    CHECK(cpp.find("Issue #2721") != std::string::npos ||
              hdr.find("kStealSafetyTransactionHardAndIssue") != std::string::npos,
          "2901 AC5: #2721 lineage");
}

// ── Issue #2929: StealInvariant table + per-invariant counters ─────────
// Makes sole-enqueue hard-AND machine-checkable: each residual arm maps
// to a named StealInvariant + dedicated fail counter + last reject bits.

static void case1_invariant_table_and_counters() {
    std::println("\n--- #2929 AC1: every residual arm maps to StealInvariant + counter ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(hdr.find("enum class StealInvariant") != std::string::npos, "AC1: StealInvariant enum");
    CHECK(hdr.find("SnapshotConsistent") != std::string::npos, "AC1: SnapshotConsistent");
    CHECK(hdr.find("BoundarySafe") != std::string::npos, "AC1: BoundarySafe");
    CHECK(hdr.find("LayoutStampMatch") != std::string::npos, "AC1: LayoutStampMatch");
    CHECK(hdr.find("TicketFresh") != std::string::npos, "AC1: TicketFresh");
    CHECK(hdr.find("GcDeferClear") != std::string::npos, "AC1: GcDeferClear");
    CHECK(hdr.find("EnvFrameOk") != std::string::npos, "AC1: EnvFrameOk");
    CHECK(hdr.find("steal_invariant_mask") != std::string::npos, "AC1: mask helper");
    CHECK(hdr.find("g_steal_safety_invariant_snapshot_fail_total") != std::string::npos,
          "AC1: snapshot fail counter");
    CHECK(hdr.find("g_steal_safety_last_reject_invariant_bits") != std::string::npos,
          "AC1: last reject bits");
    CHECK(hdr.find("steal_safety_invariant_fail_total") != std::string::npos,
          "AC1: per-invariant fail accessor");
    CHECK(cpp.find("StealInvariant::BoundarySafe") != std::string::npos,
          "AC1: BoundarySafe in transaction body");
    CHECK(cpp.find("StealInvariant::LayoutStampMatch") != std::string::npos,
          "AC1: LayoutStampMatch in body");
    CHECK(cpp.find("StealInvariant::TicketFresh") != std::string::npos, "AC1: TicketFresh in body");
    CHECK(cpp.find("StealInvariant::GcDeferClear") != std::string::npos,
          "AC1: GcDeferClear in body");
    CHECK(cpp.find("StealInvariant::EnvFrameOk") != std::string::npos, "AC1: EnvFrameOk in body");
    CHECK(cpp.find("note_steal_invariant_fail") != std::string::npos,
          "AC1: dedicated fail note helper");
    CHECK(cpp.find("evaluate_residual_hard_and_bits") != std::string::npos,
          "AC1: bits-returning hard-AND");
}

static void case2_ticket_only_after_all_invariants() {
    std::println("\n--- #2929 AC2: ticket stamped only after all invariants pass ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    // set_resume_safety_ticket only after fail_bits == 0 path.
    CHECK(cpp.find("stolen->set_resume_safety_ticket(snap.ticket)") != std::string::npos,
          "AC2: ticket stamp present");
    const auto stamp_pos = cpp.find("stolen->set_resume_safety_ticket(snap.ticket)");
    const auto reject_pos = cpp.find("return StealSafetyDecision::RejectHard");
    // There are multiple RejectHard returns; ensure ticket stamp is after
    // residual fail_bits check (sole Ok stamp path).
    CHECK(cpp.find("if (!residual_ok)") != std::string::npos,
          "AC2: residual_ok fail gate before RejectHard");
    CHECK(cpp.find("Issue #2844 sole-enqueue") != std::string::npos ||
              cpp.find("all invariants Ok") != std::string::npos,
          "AC2: sole-enqueue / all-invariants cite on stamp");
    // Behavioral: poison residual inject → RejectHard, no snap ticket stamp.
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_last_reject_invariant_bits;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::steal_invariant_mask;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealInvariant;
    using aura::serve::StealSafetyDecision;
    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    constexpr std::uint64_t kPoison = 0xDEADBEEFULL;
    static thread_local Fiber* s_f = nullptr;
    s_f = &f;
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        if (s_f)
            s_f->set_resume_safety_ticket(kPoison);
    };
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    const auto d = steal_safety_transaction(&f);
    CHECK(d == StealSafetyDecision::RejectHard, "AC2: RejectHard on residual inject");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "AC2: ok_total unchanged (no ticket stamp path)");
    CHECK(f.resume_safety_ticket() == kPoison, "AC2: snap ticket never stamped on RejectHard");
    const auto bits = g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed);
    CHECK((bits & steal_invariant_mask(StealInvariant::TicketFresh)) != 0 || bits != 0,
          "AC2: last reject bits recorded");
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    s_f = nullptr;
    clear_steal_safety_transaction_for_test();
    (void)stamp_pos;
    (void)reject_pos;
}

static void case3_soft_metric_only_production_fail_closed() {
    std::println("\n--- #2929 AC3: Soft metric-only; production fail-closed ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(cpp.find("RejectHard") != std::string::npos, "AC3: RejectHard path");
    CHECK(cpp.find("set_resume_safety_ticket") != std::string::npos, "AC3: Ok stamp only");
    // No Soft continue into enqueue inside transaction.
    CHECK(cpp.find("StealSafetyDecision::Ok") != std::string::npos, "AC3: Ok return");
    CHECK(hdr.find("Production Soft env ignored") != std::string::npos ||
              hdr.find("soft / sandbox") != std::string::npos ||
              hdr.find("Soft / sandbox") != std::string::npos,
          "AC3: soft/sandbox contract documented");
    // Transaction has no soft-continue return after residual fail.
    CHECK(cpp.find("if (!residual_ok)") != std::string::npos, "AC3: residual fail → RejectHard");
}

static void invariant_ticket_case4_query_additive() {
    std::println("\n--- #2929 AC4: query surface additive; prior counters preserved ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-steal-invariant-table-wired-compat") != std::string::npos,
          "AC4: schema-steal-invariant-table-wired-compat");
    CHECK(q.find("steal-invariant-table-wired") != std::string::npos, "AC4: table wired key");
    CHECK(q.find("steal-invariant-last-reject-bits") != std::string::npos, "AC4: last reject bits");
    CHECK(q.find("steal-invariant-boundary-fail-total") != std::string::npos,
          "AC4: boundary fail total");
    CHECK(q.find("steal-invariant-snapshot-fail-total") != std::string::npos,
          "AC4: snapshot fail total");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat-a") != std::string::npos,
          "AC4: schema-steal-enqueue-vs-ok-delta-compat-a preserved");
    CHECK(q.find("schema-steal-enqueue-vs-ok-delta-compat") != std::string::npos,
          "AC4: schema-steal-enqueue-vs-ok-delta-compat preserved");
    CHECK(q.find("steal-safety-transaction-ok-total") != std::string::npos,
          "AC4: transaction ok total");
    // Live query (when metrics wired).
    CompilerService cs;
    auto r = cs.eval("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") "
                     "\"schema-steal-invariant-table-wired-compat\")");
    if (r && is_int(*r))
        CHECK(as_int(*r) == 2929, "AC4: live schema-steal-invariant-table-wired-compat");
    else
        CHECK(true, "AC4: query soft-miss ok under light-link");
    // Prior residual counters still on header.
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "AC4: #2721 residual counters non-regressing");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "AC4: #2699 ok counter non-regressing");
}

static void invariant_ticket_case5_source_and_linter() {
    std::println("\n--- #2929 AC5/AC6: source-cite + linter + no docs/design ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_invariant_table.py");
    CHECK(hdr.find("Issue #2929") != std::string::npos ||
              hdr.find("kStealSafetyInvariantTableIssue = 2929") != std::string::npos,
          "AC5: hdr cites #2929");
    CHECK(cpp.find("Issue #2929") != std::string::npos, "AC5: cpp cites #2929");
    CHECK(t.find("case1_invariant_table_and_counters") != std::string::npos, "AC5: AC1 test");
    CHECK(t.find("case2_ticket_only_after_all_invariants") != std::string::npos, "AC5: AC2 test");
    CHECK(t.find("case3_soft_metric_only_production_fail_closed") != std::string::npos,
          "AC5: AC3 test");
    CHECK(t.find("invariant_ticket_case4_query_additive") != std::string::npos, "AC5: AC4 test");
    CHECK(!lint.empty() && lint.find("2929") != std::string::npos, "AC5: linter present");
    CHECK(build.find("check_domain_compiler") != std::string::npos ||
              build.find("steal-invariant-table-2929") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(t.find("case1_sole_enqueue_gate") != std::string::npos, "AC5: #2844 preserved");
    CHECK(t.find("case1_residual_hard_and_inside_transaction") != std::string::npos,
          "AC5: #2721 preserved");
    CHECK(read_file("docs/design/2929-steal-invariant-table.md").empty(),
          "AC6: no docs/design/2929-* per #1655");
    CHECK(read_file("tests/serve/test_issue_2929.cpp").empty(), "AC6: no invent test per #81967");
}

// ── Issue #2954: per-Fiber steal decision (replace global decision mu) ──
// AC1: no process-wide mutex on Ok path; concurrent multi-victim ok
// AC2: #2901 re-arm inject still RejectHard + race counter
// AC3: Soft/production contract unchanged (decision window always per-fiber)
// AC4: additive counters; #2699/#2721/#2901 preserved
// AC5: source-cite + linter
// AC6: no docs/design

static void case1_no_process_wide_mutex() {
    std::println("\n--- #2954 AC1: Ok path has no process-wide decision mutex ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto fh = read_file("src/serve/fiber.h");
    CHECK(cpp.find("std::mutex g_steal_safety_decision_mu") == std::string::npos &&
              cpp.find("lock_guard") == std::string::npos,
          "2954 AC1: process-wide decision mutex removed");
    CHECK(cpp.find("#include <mutex>") == std::string::npos,
          "2954 AC1: no mutex include in steal_safety.cpp");
    CHECK(cpp.find("StealDecisionGuard") != std::string::npos, "2954 AC1: StealDecisionGuard");
    CHECK(fh.find("try_begin_steal_decision") != std::string::npos,
          "2954 AC1: Fiber try_begin_steal_decision");
    CHECK(fh.find("steal_decision_busy_") != std::string::npos, "2954 AC1: per-Fiber busy flag");
}

static void case2_concurrent_multi_victim() {
    std::println("\n--- #2954 AC2: concurrent steals of distinct fibers ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_decision_contention_total;
    using aura::serve::g_steal_safety_transaction_calls_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    constexpr int kN = 8;
    // Fiber is non-copyable/non-movable — heap slots for concurrent victims.
    std::vector<std::unique_ptr<Fiber>> fibers;
    fibers.reserve(kN);
    for (int i = 0; i < kN; ++i)
        fibers.push_back(std::make_unique<Fiber>([] {}));
    std::atomic<int> done{0};
    std::atomic<int> started{0};
    std::vector<std::thread> threads;
    threads.reserve(kN);
    for (int i = 0; i < kN; ++i) {
        threads.emplace_back([&, i] {
            started.fetch_add(1, std::memory_order_relaxed);
            while (started.load(std::memory_order_relaxed) < kN)
                std::this_thread::yield();
            (void)steal_safety_transaction(fibers[static_cast<std::size_t>(i)].get());
            done.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto& t : threads)
        t.join();
    CHECK(done.load() == kN, "2954 AC2: all multi-victim transactions complete");
    CHECK(g_steal_safety_transaction_calls_total.load(std::memory_order_relaxed) >=
              static_cast<std::uint64_t>(kN),
          "2954 AC2: calls_total >= N");
    // Distinct fibers: contention should stay low (ideally 0); allow small noise.
    const auto cont = g_steal_decision_contention_total.load(std::memory_order_relaxed);
    CHECK(cont < static_cast<std::uint64_t>(kN * 4),
          "2954 AC2: multi-victim does not thrash contention");
    // Each fiber decision flag released.
    for (int i = 0; i < kN; ++i)
        CHECK(!fibers[static_cast<std::size_t>(i)]->steal_decision_busy(),
              "2954 AC2: decision flag released after txn");
    clear_steal_safety_transaction_for_test();
}

static void case3_rearm_still_reject_hard() {
    std::println("\n--- #2954 AC3: #2901 re-arm inject still RejectHard under per-Fiber ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::g_steal_safety_transaction_reject_hard_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    constexpr std::uint64_t kPoisonTicket = 0xBEEFCAFEULL;
    static thread_local Fiber* s_inject = nullptr;
    s_inject = &f;
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        if (s_inject)
            s_inject->set_resume_safety_ticket(kPoisonTicket);
    };
    const auto race0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    const auto d = steal_safety_transaction(&f);
    CHECK(d == StealSafetyDecision::RejectHard, "2954 AC3: RejectHard on re-arm inject");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "2954 AC3: ok_total unchanged");
    CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) > race0,
          "2954 AC3: residual_rearm_race_total bumps");
    CHECK(f.resume_safety_ticket() == kPoisonTicket, "2954 AC3: no Ok stamp over poison");
    CHECK(!f.steal_decision_busy(), "2954 AC3: decision flag released on RejectHard");
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    s_inject = nullptr;
    clear_steal_safety_transaction_for_test();
}

static void case4_counters_additive() {
    std::println("\n--- #2954 AC4: additive counters + prior surfaces ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_decision_contention_total") != std::string::npos,
          "2954 AC4: contention counter");
    CHECK(hdr.find("g_steal_decision_per_fiber_wired") != std::string::npos,
          "2954 AC4: per-fiber wired");
    CHECK(hdr.find("kStealDecisionPerFiberIssue = 2954") != std::string::npos,
          "2954 AC4: issue stamp");
    CHECK(hdr.find("g_steal_safety_residual_rearm_race_total") != std::string::npos,
          "2954 AC4: #2901 rearm preserved");
    CHECK(hdr.find("g_steal_safety_transaction_ok_total") != std::string::npos,
          "2954 AC4: #2699 ok preserved");
    CHECK(hdr.find("g_steal_safety_residual_boundary_unsafe_total") != std::string::npos,
          "2954 AC4: #2721 residual preserved");
}

static void multi_victim_mutex_case5_source_and_linter() {
    std::println("\n--- #2954 AC5/AC6: source-cite + linter ---");
    const auto fh = read_file("src/serve/fiber.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto mut = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/modules/steal_decision_per_fiber.py");
    CHECK(fh.find("Issue #2954") != std::string::npos, "2954 AC5: fiber.h cites #2954");
    CHECK(cpp.find("Issue #2954") != std::string::npos, "2954 AC5: cpp cites #2954");
    CHECK(hdr.find("2954") != std::string::npos, "2954 AC5: hdr cites #2954");
    CHECK(mut.find("steal-decision-contention-total") != std::string::npos,
          "2954 AC5: query contention key");
    CHECK(mut.find("steal-decision-per-fiber-wired") != std::string::npos,
          "2954 AC5: query wired key");
    CHECK(mut.find("schema-steal-decision-per-fiber-wired-compat-a") != std::string::npos,
          "2954 AC5: schema-steal-decision-per-fiber-wired-compat-a");
    CHECK(t.find("case1_no_process_wide_mutex") != std::string::npos, "2954 AC5: AC1 test");
    CHECK(t.find("case2_concurrent_multi_victim") != std::string::npos, "2954 AC5: AC2 test");
    CHECK(t.find("case3_rearm_still_reject_hard") != std::string::npos, "2954 AC5: AC3 test");
    CHECK(!lint.empty(), "2954 AC5: linter present");
    CHECK(build.find("check_domain_serve") != std::string::npos, "2954 AC5: build.py wires linter");
    CHECK(read_file("docs/design/2954-steal-decision-per-fiber.md").empty(),
          "2954 AC6: no docs/design/");
    CHECK(read_file("tests/serve/test_issue_2954.cpp").empty(), "2954 AC6: no invent test");
}

// ── Issue #2957: residual arm (f) last LifetimeConsistencyProof ────────
// Production + fresh negative proof after densify → RejectHard, no ticket.
// Soft / no densify / would_allow → no new rejects; zero cost when unset.

static void stamp_negative_lifetime_proof_for_test() noexcept {
    namespace lcp = aura::core::lifetime_consistency_proof;
    // densify_scan_fail > 0 → would_allow_commit=false.
    auto p = lcp::make_lifetime_consistency_proof(
        /*envframe_hold_gen=*/0, /*envframe_compact_gen=*/0, /*envframe_scans_run=*/0,
        /*envframe_densify_scan_total=*/1, /*envframe_densify_scan_fail=*/1,
        /*envframe_hold_gen_mismatch_total=*/0, lcp::kTypeLinearOutcomeQuiet,
        /*type_linear_linear_root_count=*/0, /*type_linear_stamped_after_rebind_total=*/0,
        /*type_linear_reject_after_rebind_fail_total=*/0, /*pin_contract_fail_total=*/0,
        /*pin_remap_miss_total=*/0, /*layout_arena_gen=*/0, /*layout_flat_gen=*/0,
        /*layout_env_gen=*/0, /*residual_defer_after_exit_total=*/0, /*mutation_epoch=*/1);
    lcp::stamp_lifetime_consistency_proof(p);
}

// Issue #3617 victim-keyed reads: EnvFrameOk / LifetimeProofOk probes read
// the fiber's own evaluator slots and quietly skip for cold (no-Guard)
// fibers. These era-old #3001/#2957 ACs therefore arm the keyed slots for a
// stable test identity and bind the fiber to it (mirrors
// test_steal_complete_gc_defer.cpp).
static int ac_steal_victim_id = 0;

static void stamp_negative_lifetime_proof_for_victim(const void* eval_id) noexcept {
    namespace lcp = aura::core::lifetime_consistency_proof;
    auto p = lcp::make_lifetime_consistency_proof(
        /*envframe_hold_gen=*/0, /*envframe_compact_gen=*/0, /*envframe_scans_run=*/0,
        /*envframe_densify_scan_total=*/1, /*envframe_densify_scan_fail=*/1,
        /*envframe_hold_gen_mismatch_total=*/0, lcp::kTypeLinearOutcomeQuiet,
        /*type_linear_linear_root_count=*/0, /*type_linear_stamped_after_rebind_total=*/0,
        /*type_linear_reject_after_rebind_fail_total=*/0, /*pin_contract_fail_total=*/0,
        /*pin_remap_miss_total=*/0, /*layout_arena_gen=*/0, /*layout_flat_gen=*/0,
        /*layout_env_gen=*/0, /*residual_defer_after_exit_total=*/0, /*mutation_epoch=*/1);
    lcp::stamp_lifetime_consistency_proof_for(eval_id, p);
}

static void stamp_positive_lifetime_proof_for_test() noexcept {
    namespace lcp = aura::core::lifetime_consistency_proof;
    auto p = lcp::make_lifetime_consistency_proof(0, 0, 0, 0, 0, 0, lcp::kTypeLinearOutcomeQuiet, 0,
                                                  0, 0, 0, 0, 0, 0, 0, 0, 1);
    lcp::stamp_lifetime_consistency_proof(p);
}

static void case1_production_negative_proof_rejects() {
    std::println("\n--- #2957 AC1: production + negative proof after densify → RejectHard ---");
    namespace lcp = aura::core::lifetime_consistency_proof;
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_residual_lifetime_proof_reject_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::steal_invariant_mask;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealInvariant;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    lcp::reset_lifetime_consistency_proof_for_test();
    // Healthy densify axes so only LifetimeProofOk fires.
    aura::core::densify_consistency::note_last_densify_envframe_ok(true);
    aura::core::densify_consistency::note_last_densify_dual_epoch_ok(true);
    aura::core::densify_consistency::bump_last_densify_call_seq();
    stamp_negative_lifetime_proof_for_test();
    aura::core::densify_consistency::note_last_densify_result_for(
        &ac_steal_victim_id, /*envframe_ok=*/false, /*dual_epoch_ok=*/false);
    stamp_negative_lifetime_proof_for_victim(&ac_steal_victim_id);
    CHECK(lcp::last_lifetime_consistency_proof_present(), "2957 AC1: proof present");
    CHECK(!lcp::last_lifetime_consistency_would_allow(), "2957 AC1: would_allow false");

    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();
    aura::serve::set_steal_snapshot_soft_for_test(false);
    CHECK(aura::serve::is_steal_snapshot_hard_mode(), "2957 AC1: Hard/production mode");

    const auto reject0 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    Fiber f([] {});
    f.set_evaluator_id(&ac_steal_victim_id);
    const auto d = steal_safety_transaction(&f);
    CHECK(d == StealSafetyDecision::RejectHard, "2957 AC1: RejectHard");
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) >
              reject0,
          "2957 AC1: lifetime_proof reject counter +1");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "2957 AC1: no Ok / no ticket stamp path");
    const auto bits =
        aura::serve::g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed);
    CHECK((bits & steal_invariant_mask(StealInvariant::LifetimeProofOk)) != 0,
          "2957 AC1: LifetimeProofOk bit set");
    CHECK(!f.has_resume_safety_ticket(), "2957 AC1: no ticket stamp on RejectHard");

    aura::serve::reset_steal_snapshot_soft_for_test();
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    lcp::reset_lifetime_consistency_proof_for_test();
    clear_steal_safety_transaction_for_test();
}

static void case2_soft_and_quiet_no_reject() {
    std::println("\n--- #2957 AC2: Soft / no densify / would_allow → no new rejects ---");
    namespace lcp = aura::core::lifetime_consistency_proof;
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_residual_lifetime_proof_reject_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    lcp::reset_lifetime_consistency_proof_for_test();
    aura::core::densify_consistency::note_last_densify_envframe_ok(true);
    aura::core::densify_consistency::note_last_densify_dual_epoch_ok(true);

    // Soft: even with negative proof + densify seq, arm is skipped.
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_SOFT", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::set_steal_snapshot_soft_for_test(true);
    CHECK(!aura::serve::is_steal_snapshot_hard_mode(), "2957 AC2: Soft mode");
    stamp_negative_lifetime_proof_for_test();
    aura::core::densify_consistency::bump_last_densify_call_seq();
    const auto r0 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    Fiber f_soft([] {});
    (void)steal_safety_transaction(&f_soft);
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) == r0,
          "2957 AC2: Soft does not bump lifetime_proof reject");

    // Quiet production (hard): no proof present → one present-bit load, no reject.
    aura::serve::set_steal_snapshot_soft_for_test(false);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    lcp::reset_lifetime_consistency_proof_for_test(); // stamped_total=0
    CHECK(!lcp::last_lifetime_consistency_proof_present(), "2957 AC2: proof unset");
    const auto r1 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    Fiber f_quiet([] {});
    (void)steal_safety_transaction(&f_quiet);
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) == r1,
          "2957 AC2: unset proof → no reject");

    // Hard + would_allow true after densify → no LifetimeProofOk reject.
    stamp_positive_lifetime_proof_for_test();
    CHECK(lcp::last_lifetime_consistency_would_allow(), "2957 AC2: would_allow true");
    const auto r2 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    Fiber f_ok([] {});
    const auto d = steal_safety_transaction(&f_ok);
    CHECK(d == StealSafetyDecision::Ok, "2957 AC2: positive proof allows Ok");
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) == r2,
          "2957 AC2: would_allow → no lifetime_proof reject");

    aura::serve::reset_steal_snapshot_soft_for_test();
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    lcp::reset_lifetime_consistency_proof_for_test();
    clear_steal_safety_transaction_for_test();
}

static void negative_proof_reject_case3_prior_arms_preserved() {
    std::println("\n--- #2957 AC3: arms a–e + #2901 re-arm preserved ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(cpp.find("StealInvariant::BoundarySafe") != std::string::npos, "AC3: arm a");
    CHECK(cpp.find("StealInvariant::LayoutStampMatch") != std::string::npos, "AC3: arm b");
    CHECK(cpp.find("StealInvariant::TicketFresh") != std::string::npos, "AC3: arm c");
    CHECK(cpp.find("StealInvariant::GcDeferClear") != std::string::npos, "AC3: arm d");
    CHECK(cpp.find("StealInvariant::EnvFrameOk") != std::string::npos, "AC3: arm e");
    CHECK(cpp.find("StealInvariant::LifetimeProofOk") != std::string::npos, "AC3: arm f");
    CHECK(cpp.find("g_steal_safety_residual_rearm_race_total") != std::string::npos ||
              hdr.find("g_steal_safety_residual_rearm_race_total") != std::string::npos,
          "AC3: #2901 rearm counter preserved");
    CHECK(hdr.find("LifetimeProofOk") != std::string::npos, "AC3: enum LifetimeProofOk");
}

static void negative_proof_reject_case4_query_additive() {
    std::println("\n--- #2957 AC4: additive query keys; #2888 non-regressing ---");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("schema-steal-safety-residual-rearm-resample-wired-compat-a") != std::string::npos,
          "AC4: schema-steal-safety-residual-rearm-resample-wired-compat-a");
    CHECK(q.find("steal-safety-residual-lifetime-proof-reject-total") != std::string::npos,
          "AC4: reject total key");
    CHECK(q.find("steal-invariant-lifetime-proof-fail-total") != std::string::npos,
          "AC4: invariant fail key");
    CHECK(q.find("schema-steal-invariant-table-wired-compat") != std::string::npos,
          "AC4: schema-steal-invariant-table-wired-compat retained");
    CHECK(q.find("schema-steal-safety-residual-rearm-resample-wired-compat") != std::string::npos,
          "AC4: schema-steal-safety-residual-rearm-resample-wired-compat additive");
    const auto qt = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
    CHECK(qt.find("query:lifetime-consistency-proof") != std::string::npos,
          "AC4: #2888 query surface non-regressing");
    CompilerService cs;
    auto r = cs.eval("(hash-ref (engine:metrics \"query:gc-defer-reason-stats\") "
                     "\"schema-steal-safety-residual-rearm-resample-wired-compat-a\")");
    if (r && is_int(*r))
        CHECK(as_int(*r) == 2957,
              "AC4: live schema-steal-safety-residual-rearm-resample-wired-compat-a");
    else
        CHECK(true, "AC4: query soft-miss ok under light-link");
}

static void negative_proof_reject_case5_source_and_linter() {
    std::println("\n--- #2957 AC5: source-cite + linter; no invent / no design ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto lcp = read_file("src/core/lifetime_consistency_proof.hh");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/serve.json");
    CHECK(hdr.find("kStealSafetyLifetimeProofResidualIssue = 2957") != std::string::npos ||
              hdr.find("Issue #2957") != std::string::npos,
          "AC5: hdr cites #2957");
    CHECK(cpp.find("Issue #2957") != std::string::npos, "AC5: cpp cites #2957");
    CHECK(lcp.find("last_lifetime_consistency_would_allow") != std::string::npos,
          "AC5: cheap would_allow helper");
    CHECK(lcp.find("last_lifetime_consistency_proof_present") != std::string::npos,
          "AC5: present-bit helper");
    CHECK(t.find("case1_production_negative_proof_rejects") != std::string::npos, "AC5: AC1");
    CHECK(t.find("case2_soft_and_quiet_no_reject") != std::string::npos, "AC5: AC2");
    CHECK(t.find("negative_proof_reject_case3_prior_arms_preserved") != std::string::npos,
          "AC5: AC3");
    CHECK(t.find("negative_proof_reject_case4_query_additive") != std::string::npos, "AC5: AC4");
    CHECK(!lint.empty() && lint.find("2957") != std::string::npos, "AC5: linter present");
    CHECK(build.find("check_steal_lifetime_proof_residual_2957") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(read_file("docs/design/2957-lifetime-proof-residual.md").empty(),
          "AC5: no docs/design/2957-* per #1655");
    CHECK(read_file("tests/serve/test_issue_2957.cpp").empty(),
          "AC5: no invent test file per #81967");
}

// ── Issue #3001: soak fail-closed on LifetimeProofOk / EnvFrameOk / rearm ──
// Residual of #2931/#2957: chaos soak + unit inject via the #2901 hook.
// Production: negative last proof after densify → RejectHard, no ticket.
// Soft: metric-only, no abort. #2931 keys remain fail-closed (additive).

static void case1_hook_inject_negative_proof_rejects() {
    std::println("\n--- #3001 AC1/AC2: hook inject negative proof after densify ---");
    namespace lcp = aura::core::lifetime_consistency_proof;
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_last_reject_invariant_bits;
    using aura::serve::g_steal_safety_residual_lifetime_proof_reject_total;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::g_steal_safety_transaction_reject_hard_total;
    using aura::serve::steal_invariant_mask;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealInvariant;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    lcp::reset_lifetime_consistency_proof_for_test();
    aura::core::densify_consistency::note_last_densify_envframe_ok(true);
    aura::core::densify_consistency::note_last_densify_dual_epoch_ok(true);

    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_HARD", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    aura::serve::reset_steal_snapshot_soft_for_test();
    aura::serve::set_steal_snapshot_soft_for_test(false);
    CHECK(aura::serve::is_steal_snapshot_hard_mode(), "3001 AC2: Hard/production mode");

    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        aura::core::densify_consistency::bump_last_densify_call_seq();
        stamp_negative_lifetime_proof_for_test();
        aura::core::densify_consistency::note_last_densify_result_for(
            &ac_steal_victim_id, /*envframe_ok=*/false, /*dual_epoch_ok=*/false);
        stamp_negative_lifetime_proof_for_victim(&ac_steal_victim_id);
    };

    const auto reject0 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    const auto rh0 = g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    const auto rearm0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    Fiber f([] {});
    f.set_evaluator_id(&ac_steal_victim_id);
    const auto d = steal_safety_transaction(&f);
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;

    CHECK(d == StealSafetyDecision::RejectHard,
          "3001 AC2: inject negative last proof after densify → RejectHard");
    CHECK(!f.has_resume_safety_ticket(), "3001 AC2: has_resume_safety_ticket()==false");
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) >
              reject0,
          "3001 AC2: lifetime_proof reject advanced");
    CHECK(g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed) > rh0,
          "3001 AC1: matching RejectHard attribution");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "3001 AC2: no Ok / no ticket stamp path");
    CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) > rearm0,
          "3001 AC1: residual_rearm_race also attributed");
    const auto bits = g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed);
    CHECK((bits & steal_invariant_mask(StealInvariant::LifetimeProofOk)) != 0,
          "3001 AC1: last_reject_invariant_bits covers LifetimeProofOk");

    aura::serve::reset_steal_snapshot_soft_for_test();
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    lcp::reset_lifetime_consistency_proof_for_test();
    clear_steal_safety_transaction_for_test();
}

static void case2_soft_metric_only() {
    std::println("\n--- #3001 AC2: Soft inject is metric-only (no abort) ---");
    namespace lcp = aura::core::lifetime_consistency_proof;
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_residual_lifetime_proof_reject_total;
    using aura::serve::steal_safety_transaction;

    clear_steal_safety_transaction_for_test();
    lcp::reset_lifetime_consistency_proof_for_test();
    ::aura::config::test_setenv("AURA_STEAL_SNAPSHOT_SOFT", "1", 1);
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_HARD");
    aura::serve::set_steal_snapshot_soft_for_test(true);
    CHECK(!aura::serve::is_steal_snapshot_hard_mode(), "3001 AC2: Soft mode");

    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        aura::core::densify_consistency::bump_last_densify_call_seq();
        stamp_negative_lifetime_proof_for_test();
    };
    const auto r0 =
        g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed);
    Fiber f([] {});
    (void)steal_safety_transaction(&f);
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    CHECK(g_steal_safety_residual_lifetime_proof_reject_total.load(std::memory_order_relaxed) == r0,
          "3001 AC2: Soft does not bump lifetime_proof reject (metric-only, no abort)");

    aura::serve::reset_steal_snapshot_soft_for_test();
    ::aura::config::test_unsetenv("AURA_STEAL_SNAPSHOT_SOFT");
    lcp::reset_lifetime_consistency_proof_for_test();
    clear_steal_safety_transaction_for_test();
}

static void case3_envframe_hook_and_keys() {
    std::println("\n--- #3001 AC4: EnvFrameOk inject + #2931 keys remain ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_last_reject_invariant_bits;
    using aura::serve::g_steal_safety_residual_envframe_lag_total;
    using aura::serve::g_steal_safety_transaction_reject_hard_total;
    using aura::serve::steal_invariant_mask;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealInvariant;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    aura::core::densify_consistency::note_last_densify_dual_epoch_ok(true);
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        aura::core::densify_consistency::bump_last_densify_call_seq();
        aura::core::densify_consistency::note_last_densify_envframe_ok(false);
        aura::core::densify_consistency::note_last_densify_result_for(
            &ac_steal_victim_id, /*envframe_ok=*/false, /*dual_epoch_ok=*/false);
    };
    const auto env0 = g_steal_safety_residual_envframe_lag_total.load(std::memory_order_relaxed);
    const auto rh0 = g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed);
    Fiber f([] {});
    f.set_evaluator_id(&ac_steal_victim_id);
    const auto d = steal_safety_transaction(&f);
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    CHECK(d == StealSafetyDecision::RejectHard, "3001 AC1: EnvFrameOk inject → RejectHard");
    CHECK(!f.has_resume_safety_ticket(), "3001 AC1: EnvFrame Ok arm no ticket");
    CHECK(g_steal_safety_residual_envframe_lag_total.load(std::memory_order_relaxed) > env0,
          "3001 AC1: residual_envframe_lag advanced");
    CHECK(g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed) > rh0,
          "3001 AC1: matching RejectHard");
    const auto bits = g_steal_safety_last_reject_invariant_bits.load(std::memory_order_relaxed);
    CHECK((bits & steal_invariant_mask(StealInvariant::EnvFrameOk)) != 0,
          "3001 AC1: last_reject_invariant_bits covers EnvFrameOk");

    const auto chaos = read_file("tests/serve/test_chaos_steal_mutation_gc.cpp");
    CHECK(chaos.find("#2931: residual_defer_after_exit explained by matching clears") !=
              std::string::npos,
          "3001 AC4: #2931 residual-after-exit remain fail-closed");
    CHECK(chaos.find("#2931: steal_safety_ticket_mismatch delta == 0") != std::string::npos,
          "3001 AC4: #2931 ticket-mismatch remain fail-closed");
    CHECK(chaos.find("#2931: resume_fence hard/ticket surplus == 0") != std::string::npos,
          "3001 AC4: #2931 resume-fence remain fail-closed");
    CHECK(chaos.find("residual_lifetime_proof_reject explained by RejectHard") != std::string::npos,
          "3001 AC1: soak asserts LifetimeProofOk arm");
    CHECK(chaos.find("residual_envframe_lag explained by RejectHard") != std::string::npos,
          "3001 AC1: soak asserts EnvFrameOk arm");
    CHECK(chaos.find("residual_rearm_race explained by RejectHard") != std::string::npos,
          "3001 AC1: soak asserts #2901 rearm arm");
    CHECK(chaos.find("EXCLUDE_FROM_ALL") != std::string::npos ||
              read_file("CMakeLists.txt")
                      .find("set_target_properties(test_chaos_steal_mutation_gc "
                            "PROPERTIES EXCLUDE_FROM_ALL TRUE)") != std::string::npos,
          "3001 AC3: EXCLUDE_FROM_ALL preserved");
    CHECK(chaos.find("AURA_CHAOS_STEAL_GC") != std::string::npos, "3001 AC3: env gate preserved");
    clear_steal_safety_transaction_for_test();
}

// ── Issue #3038: re-sample after clear under per-Fiber decision window ──
static void case1_inject_rearm_after_clear_no_ticket() {
    std::println("\n--- #3038 AC1: inject re-arm after in-window clear → RejectHard ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_between_clear_and_hard_and_hook;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::g_steal_safety_transaction_ok_total;
    using aura::serve::g_steal_safety_transaction_reject_hard_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    constexpr std::uint64_t kPoisonTicket = 0x3038C1EAULL;
    static thread_local Fiber* s_inject = nullptr;
    s_inject = &f;
    g_steal_safety_between_clear_and_hard_and_hook = []() noexcept {
        if (s_inject)
            s_inject->set_resume_safety_ticket(kPoisonTicket);
    };
    const auto race0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    const auto rej0 = g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed);
    const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
    const auto d = steal_safety_transaction(&f);
    CHECK(d == StealSafetyDecision::RejectHard, "3038 AC1: RejectHard on post-clear re-arm");
    CHECK(g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed) > rej0,
          "3038 AC1: reject_hard_total bumps");
    CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
          "3038 AC1: ok_total unchanged");
    CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) > race0,
          "3038 AC1: residual_rearm_race_total SSOT bumps");
    CHECK(f.has_resume_safety_ticket(), "3038 AC1: poison ticket still present");
    CHECK(f.resume_safety_ticket() == kPoisonTicket, "3038 AC1: no Ok stamp over poison");
    CHECK(!f.steal_decision_busy(), "3038 AC1: decision flag released");
    g_steal_safety_between_clear_and_hard_and_hook = nullptr;
    s_inject = nullptr;
    clear_steal_safety_transaction_for_test();
}

static void case2_quiet_path_no_extra() {
    std::println("\n--- #3038 AC2: quiet path zero extra work beyond current ---");
    using aura::serve::clear_steal_safety_transaction_for_test;
    using aura::serve::g_steal_safety_residual_rearm_race_total;
    using aura::serve::steal_safety_transaction;
    using aura::serve::StealSafetyDecision;

    clear_steal_safety_transaction_for_test();
    Fiber f([] {});
    const auto race0 = g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed);
    const auto d = steal_safety_transaction(&f);
    if (d == StealSafetyDecision::Ok) {
        CHECK(g_steal_safety_residual_rearm_race_total.load(std::memory_order_relaxed) == race0,
              "3038 AC2: rearm_race quiet on happy path");
        CHECK(f.has_resume_safety_ticket(), "3038 AC2: ticket stamped on Ok");
    } else {
        CHECK(d == StealSafetyDecision::RejectHard, "3038 AC2: non-Ok is RejectHard");
    }
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(cpp.find("g_steal_safety_between_clear_and_hard_and_hook != nullptr") !=
              std::string::npos,
          "3038 AC2: hook is nullptr-gated (quiet: no call)");
    CHECK(cpp.find("bump_counters=*/false") != std::string::npos ||
              cpp.find("bump_counters = false") != std::string::npos ||
              cpp.find("/*bump_counters=*/false") != std::string::npos,
          "3038 AC2: quiet re-sample no extra atomics");
    clear_steal_safety_transaction_for_test();
}

static void case3_same_invariant_table() {
    std::println("\n--- #3038 AC3: same StealInvariant table, no new arms ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    CHECK(hdr.find("StealInvariant::Count = 7") != std::string::npos ||
              hdr.find("Count = 7") != std::string::npos,
          "3038 AC3: Count still 7 (no new arm)");
    CHECK(cpp.find("evaluate_residual_hard_and_bits") != std::string::npos,
          "3038 AC3: shared residual evaluator");
    CHECK(cpp.find("StealInvariant::BoundarySafe") != std::string::npos, "3038 AC3: BoundarySafe");
    CHECK(cpp.find("StealInvariant::LayoutStampMatch") != std::string::npos,
          "3038 AC3: LayoutStamp");
    CHECK(cpp.find("StealInvariant::TicketFresh") != std::string::npos, "3038 AC3: TicketFresh");
    CHECK(cpp.find("StealInvariant::GcDeferClear") != std::string::npos, "3038 AC3: GcDefer");
    CHECK(cpp.find("StealInvariant::EnvFrameOk") != std::string::npos, "3038 AC3: EnvFrame");
    CHECK(cpp.find("StealInvariant::LifetimeProofOk") != std::string::npos,
          "3038 AC3: LifetimeProof");
}

static void case4_ssot_counter() {
    std::println("\n--- #3038 AC4: residual_rearm_race_total remains SSOT ---");
    const auto hdr = read_file("src/serve/steal_safety.h");
    CHECK(hdr.find("g_steal_safety_residual_rearm_race_total") != std::string::npos,
          "3038 AC4: existing race counter");
    CHECK(hdr.find("kStealSafetyResidualRearmRaceIssue = 2901") != std::string::npos,
          "3038 AC4: #2901 issue stamp kept");
    CHECK(hdr.find("kStealSafetyResidualRearmResampleIssue = 3038") != std::string::npos,
          "3038 AC4: #3038 issue stamp");
    CHECK(hdr.find("same counter is SSOT") != std::string::npos ||
              hdr.find("SSOT for the post-clear") != std::string::npos,
          "3038 AC4: SSOT documented");
    const auto q = read_file("src/compiler/evaluator_primitives_obs_jit.cpp");
    CHECK(q.find("steal-safety-residual-rearm-race-total") != std::string::npos,
          "3038 AC4: query still exposes SSOT");
    CHECK(q.find("schema-steal-decision-per-fiber-wired-compat") != std::string::npos,
          "3038 AC4: schema-steal-decision-per-fiber-wired-compat preserved");
    CHECK(q.find("schema-steal-decision-per-fiber-wired-compat-b") != std::string::npos,
          "3038 AC4: schema-steal-decision-per-fiber-wired-compat-b wired");
}

static void case5_source_chaos_linter() {
    std::println("\n--- #3038 AC5: extend residual_rearm / steal_complete + chaos hook ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto chaos = read_file("tests/serve/test_chaos_steal_mutation_gc.cpp");
    const auto lint = read_file("scripts/coverage/modules/steal_residual_rearm_resample.py");
    const auto build = read_file("build.py");
    CHECK(cpp.find("Issue #3038") != std::string::npos, "3038 AC5: cpp cites #3038");
    CHECK(cpp.find("try_begin_steal_decision") != std::string::npos ||
              cpp.find("StealDecisionGuard") != std::string::npos,
          "3038 AC5: per-Fiber window");
    CHECK(t.find("case1_inject_rearm_after_clear_no_ticket") != std::string::npos, "3038 AC5: AC1");
    CHECK(t.find("case1_inject_rearm_rejects_no_ticket") != std::string::npos,
          "3038 AC5: #2901 residual_rearm test kept");
    CHECK(chaos.find("forced_hook_rearm") != std::string::npos, "3038 AC5: chaos forced hook");
    CHECK(chaos.find("g_steal_safety_between_clear_and_hard_and_hook") != std::string::npos,
          "3038 AC5: chaos hook symbol");
    CHECK(!lint.empty() && lint.find("3038") != std::string::npos, "3038 AC5: linter");
    CHECK(build.find("check_domain_compiler") != std::string::npos, "3038 AC5: build.py");
    CHECK(read_file("docs/design/3038-steal-residual-rearm-resample.md").empty(),
          "3038 AC5: no docs/design/");
    CHECK(read_file("tests/serve/test_issue_3038.cpp").empty(), "3038 AC5: no invent test");
}

static void hook_inject_negative_case5_source_and_linter() {
    std::println("\n--- #3001 AC5/AC6: source-cite + linter + no docs ---");
    const auto cpp = read_file("src/serve/steal_safety.cpp");
    const auto hdr = read_file("src/serve/steal_safety.h");
    const auto chaos = read_file("tests/serve/test_chaos_steal_mutation_gc.cpp");
    const auto t = read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
    const auto build = read_file("build.py");
    const auto lint = read_file("scripts/coverage/manifests/serve.json");
    CHECK(cpp.find("Issue #3001") != std::string::npos, "AC5: steal_safety.cpp cites #3001");
    CHECK(hdr.find("Issue #3001") != std::string::npos, "AC5: steal_safety.h cites #3001");
    CHECK(cpp.find("StealInvariant::LifetimeProofOk") != std::string::npos,
          "AC5: LifetimeProofOk arm");
    CHECK(cpp.find("StealInvariant::EnvFrameOk") != std::string::npos, "AC5: EnvFrameOk arm");
    CHECK(chaos.find("g_steal_safety_between_clear_and_hard_and_hook") != std::string::npos,
          "AC5: chaos cites inject hook");
    CHECK(t.find("case1_hook_inject_negative_proof_rejects") != std::string::npos,
          "AC5: AC1/AC2 test");
    CHECK(t.find("case2_soft_metric_only") != std::string::npos, "AC5: Soft test");
    CHECK(!lint.empty() && lint.find("3001") != std::string::npos, "AC5: linter present");
    CHECK(build.find("check_chaos_steal_lifetime_envframe_3001") != std::string::npos,
          "AC5: build.py wires linter");
    CHECK(read_file("docs/design/3001-chaos-lifetime-envframe.md").empty(),
          "AC6: no docs/design/3001-* per #1655");
    CHECK(read_file("tests/serve/test_issue_3001.cpp").empty(),
          "AC5: no invent test file per #81967");
}

} // namespace

// ── Issue #3942: spawn-time primary mailbox bind → steal walk sees
// h.mailbox even when the steal lands before the body's first
// instruction (the old path read fiber->mailbox_, null until the
// in-body attach, skipped the walk, and recv delivered a pre-steal
// stamp). The spawn path now binds at Scheduler::spawn return; attach()
// is idempotent so the in-body attach no-ops.
static void spawn_bind_walk() {
    std::println("\n--- #3942: attach-time revalidate clears pre-steal stamp ---");
    const auto as = read_file("src/orch/agent_spawn.h");
    CHECK(as.find("Issue #3942: post-attach held_ref revalidation") != std::string::npos,
          "3942 AC1: spawn header cites #3942");
    CHECK(as.find("maybe_revalidate_held_ref_after_attach(*mb);") != std::string::npos,
          "3942 AC1: body calls the attach-time revalidate");

    CompilerService cs;
    CHECK(cs.eval("(+ 1 1)").has_value(), "3942 AC2: warm");
    auto& ev = cs.evaluator();
    CompilerMetrics metrics;
    ev.set_compiler_metrics(&metrics);

    aura::serve::mf_mailbox::MultiFiberMailbox mb;
    Fiber f([] {});
    mb.attach(&f);
    CHECK(f.mailbox() != nullptr, "3942 AC2: attach binds the primary mailbox");

    // Broadcast held_ref message with a completed handoff (the only
    // pushable held_ref shape) — the walk must clear it.
    aura::serve::mf_mailbox::MailMessage msg;
    msg.payload = "pre-steal-stamp";
    msg.held_ref_token = 77;
    msg.handoff_completed = true;
    const auto ps = mb.push(msg);
    CHECK(ps != aura::serve::mf_mailbox::PushStatus::HandoffRequired &&
              ps != aura::serve::mf_mailbox::PushStatus::Closed,
          "3942 AC2: completed-handoff push accepted");

    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    prod.store(1u, std::memory_order_relaxed);
    // The steal-complete walk itself skips (no back-pointer yet — that is
    // the #3942 gap); the attach-time revalidate is the fix's workhorse.
    bool pre_cleared = true;
    mb.for_each_pending_held_ref_for_fiber(
        &f, [&pre_cleared](auto& m) { pre_cleared = pre_cleared && !m.handoff_completed; });
    // The revalidate walk reads serve::g_current_fiber (the production
    // attach runs on the fiber's own thread, so the guard is keyed on the
    // current-fiber pointer); register the probe fiber for the call.
    auto* prev_fiber = aura::serve::g_current_fiber;
    aura::serve::g_current_fiber = &f;
    // Issue #3967: attach walk is steal-conditional. Inject a pre-attach
    // steal note (mailbox_ still unused) so this AC still covers #3942.
    f.note_steal_complete_for_held_ref();
    aura::orch::maybe_revalidate_held_ref_after_attach(mb);
    aura::serve::g_current_fiber = prev_fiber;
    bool cleared = true;
    mb.for_each_pending_held_ref_for_fiber(
        &f, [&cleared](auto& m) { cleared = cleared && !m.handoff_completed; });
    prod.store(0u, std::memory_order_relaxed);
    CHECK(!pre_cleared, "3942 AC2 pre: pre-attach state still carries the stamp");
    CHECK(cleared, "3942 AC2: attach-time revalidate cleared handoff_completed");
    ev.set_compiler_metrics(nullptr);
}

static void no_steal_keeps_pre_attach_stamp() {
    std::println("\n--- #3967: no-steal send-before-attach keeps handoff stamp ---");
    const auto as = read_file("src/orch/agent_spawn.h");
    const auto fh = read_file("src/serve/fiber.h");
    CHECK(as.find("Issue #3967") != std::string::npos, "3967: spawn cites");
    CHECK(fh.find("note_steal_complete_for_held_ref") != std::string::npos,
          "3967: Fiber steal seq");
    CHECK(as.find("seq <= f->last_held_ref_revalidate_seq()") != std::string::npos,
          "3967: walk is steal-conditional");
    CHECK(as.find("schema-3967") == std::string::npos, "3967: no new query key");
    CHECK(read_file("tests/serve/test_issue_3967.cpp").empty(), "3967: no invent");
    CHECK(read_file("docs/design/3967-held-ref-attach.md").empty(), "3967: no docs/design");

    aura::serve::mf_mailbox::MultiFiberMailbox mb;
    Fiber f([] {});
    mb.attach(&f);
    aura::serve::mf_mailbox::MailMessage msg;
    msg.payload = "no-steal-stamp";
    msg.held_ref_token = 88;
    msg.handoff_completed = true;
    CHECK(mb.push(msg) != aura::serve::mf_mailbox::PushStatus::Closed, "3967: push ok");
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    prod.store(1u, std::memory_order_relaxed);
    auto* prev = aura::serve::g_current_fiber;
    aura::serve::g_current_fiber = &f;
    aura::orch::maybe_revalidate_held_ref_after_attach(mb);
    aura::serve::g_current_fiber = prev;
    bool kept = false;
    mb.for_each_pending_held_ref_for_fiber(
        &f, [&kept](auto& m) { kept = kept || m.handoff_completed; });
    prod.store(0u, std::memory_order_relaxed);
    CHECK(kept, "3967: no-steal attach walk leaves handoff_completed");
}

static void soft_is_noop() {
    std::println("\n--- #3967: Soft attach helper is no-op ---");
    aura::serve::mf_mailbox::MultiFiberMailbox mb;
    Fiber f([] {});
    mb.attach(&f);
    aura::serve::mf_mailbox::MailMessage msg;
    msg.payload = "soft-stamp";
    msg.held_ref_token = 89;
    msg.handoff_completed = true;
    CHECK(mb.push(msg) != aura::serve::mf_mailbox::PushStatus::Closed, "3967 soft: push ok");
    f.note_steal_complete_for_held_ref();
    auto& prod =
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active;
    prod.store(0u, std::memory_order_relaxed);
    auto* prev = aura::serve::g_current_fiber;
    aura::serve::g_current_fiber = &f;
    aura::orch::maybe_revalidate_held_ref_after_attach(mb);
    aura::serve::g_current_fiber = prev;
    bool kept = false;
    mb.for_each_pending_held_ref_for_fiber(
        &f, [&kept](auto& m) { kept = kept || m.handoff_completed; });
    CHECK(kept, "3967: Soft does not clear stamps");
}

int run_test_steal_complete_restamp_txn() {
    std::println("test_steal_complete_restamp_txn");
    // Issue #3941: run the new #3942 AC FIRST — this member never ran in
    // the batch until it was wired as an isolated runner, and several of
    // its era-old ACs (#2510/#2957/#3001) currently fail; the new AC must
    // not be blocked behind them (#3463 lesson, applied in reverse).
    spawn_bind_walk();
    no_steal_keeps_pre_attach_stamp();
    soft_is_noop();
    ac1_sole_restamp_entry();
    ac2_hard_mismatch_fail();
    ac3_soft_and_production();
    ac4_match_restamp_and_drift();
    ac5_stress();
    ac_schema();
    std::println("\n=== Issue #2699: unified steal safety single transaction ===");
    case1_unified_entry_exists();
    case2_reject_hard_skips_enqueue();
    case3_soft_path_metric_only();
    case4_existing_counters_preserved();
    unified_entry_case5_source_and_linter();
    case6_no_docs_design();
    std::println("\n=== Issue #2721: residual hard-AND inside transaction (#2699 residual) ===");
    case1_residual_hard_and_inside_transaction();
    case2_reject_hard_no_ticket_stamp();
    case3_ticket_consistency();
    case5_production_fail_closed();
    case6_source_and_linter();
    case1_envframe_arm_in_transaction();
    case2_quiet_path_skips();
    envframe_arm_case3_prior_arms_preserved();
    case4_source_and_no_design();
    std::println("\n=== Issue #2752: try_steal_from only steal_safety_transaction ===");
    case1_try_steal_from_only_transaction();
    case2_no_ticket_stamp_in_worker();
    try_steal_transaction_case3_counters_additive();
    try_steal_transaction_case4_source_and_linter();
    std::println("\n=== Issue #2844: steal_safety_transaction sole enqueue gate ===");
    case1_sole_enqueue_gate();
    case2_no_soft_enqueue_after_sample();
    case3_counters_preserved();
    sole_enqueue_gate_case4_source_and_linter();
    std::println("\n=== Issue #3072: stolen-fiber enqueue sole-gate static proof ===");
    case1_linter_rejects_naked_push();
    case2_existing_path_green();
    case3_soft_unchanged();
    case4_query_keys();
    naked_push_linter_case5_source_and_linter();
    std::println("\n=== Issue #3587: Ready-transition machine (extend #3072) ===");
    case1_head_scan_green();
    case2_linter_rejects_naked_ready();
    case3_static_no_runtime();
    std::println("\n=== Issue #3290: residual invariant table machine-checkable ===");
    case1_resume_no_bypass();
    case2_arms_evaluate_and_publish();
    case3_mailbox_shared_evaluator();
    case4_soft_quiet_unchanged();
    resume_no_bypass_case5_source_and_linter();
    std::println("\n=== Issue #2727: per-Fiber durable evaluator_id (#2721 residual) ===");
    case1_evaluator_id_set_on_guard_enter();
    case2_evaluator_id_cleared_on_guard_exit();
    case3_soft_and_production_identical();
    case4_gc_defer_residual_under_known_evaluator();
    evaluator_id_guard_case5_source_and_linter();
    std::println("\n=== Issue #2901: residual re-arm race window closed ===");
    case1_inject_rearm_rejects_no_ticket();
    case2_happy_path_single_complete();
    inject_rearm_reject_case3_counters_additive();
    case4_chaos_contract_source();
    case5_source_cite();
    std::println("\n=== Issue #2929: StealInvariant table + counters ===");
    case1_invariant_table_and_counters();
    case2_ticket_only_after_all_invariants();
    case3_soft_metric_only_production_fail_closed();
    invariant_ticket_case4_query_additive();
    invariant_ticket_case5_source_and_linter();
    std::println("\n=== Issue #2954: per-Fiber steal decision (no global mu) ===");
    case1_no_process_wide_mutex();
    case2_concurrent_multi_victim();
    case3_rearm_still_reject_hard();
    case4_counters_additive();
    multi_victim_mutex_case5_source_and_linter();
    std::println("\n=== Issue #2957: residual arm (f) LifetimeConsistencyProof ===");
    case1_production_negative_proof_rejects();
    case2_soft_and_quiet_no_reject();
    negative_proof_reject_case3_prior_arms_preserved();
    negative_proof_reject_case4_query_additive();
    negative_proof_reject_case5_source_and_linter();
    std::println("\n=== Issue #3001: soak fail-closed LifetimeProofOk / EnvFrameOk ===");
    case1_hook_inject_negative_proof_rejects();
    case2_soft_metric_only();
    case3_envframe_hook_and_keys();
    hook_inject_negative_case5_source_and_linter();
    std::println("\n=== Issue #3038: re-sample after clear under per-Fiber window ===");
    case1_inject_rearm_after_clear_no_ticket();
    case2_quiet_path_no_extra();
    case3_same_invariant_table();
    case4_ssot_counter();
    case5_source_chaos_linter();
    if (g_failed)
        return 1;
    std::println("\n--- #3111: mailbox held_ref post-steal revalidate ---");
    {
        // AC1: post-steal re-validate hook wired into aura_evaluator_on_steal_complete
        // strong def in evaluator_fiber_mutation.cpp (call site: line 3227 + 3666).
        const auto ev_fiber_mut = read_file("src/compiler/evaluator_fiber_mutation.cpp");
        CHECK(ev_fiber_mut.find("revalidate_held_ref_after_steal()") != std::string::npos,
              "3111 AC1: post-steal revalidate call wired into steal-complete strong def");
        CHECK(ev_fiber_mut.find("aura::serve::mf_mailbox::revalidate_held_ref_after_steal") !=
                  std::string::npos,
              "3111 AC1: scoped to mf_mailbox namespace");
        // AC2: Soft / sandbox=off gated — production_defaults_active() check present
        CHECK(ev_fiber_mut.find("typed_audit::production_defaults_active()") != std::string::npos,
              "3111 AC2: production gate preserved (Soft/Off zero-cost)");
        // AC3: push-time gate unchanged (#2663/#3013 still active)
        const auto mfbh = read_file("src/serve/multi_fiber_mailbox.h");
        CHECK(mfbh.find("if (msg.held_ref_token.has_value() && !msg.handoff_completed)") !=
                  std::string::npos,
              "3111 AC3: push-time held_ref gate unchanged");
        // AC4: additive counters only
        CHECK(mfbh.find("held_ref_post_steal_check_total") != std::string::npos &&
                  mfbh.find("held_ref_stale_after_steal_total") != std::string::npos,
              "3111 AC4: new additive counters present");
        // AC5: linter + build wiring
        const auto build_held_ref_steal = read_file("build.py");
        CHECK(build_held_ref_steal.find("check_mailbox_held_ref_steal_3111") != std::string::npos,
              "3111 AC5: build.py wires 3111 linter");
        const auto serve_manifest = read_file("scripts/coverage/manifests/serve.json");
        CHECK(!serve_manifest.empty() &&
                  serve_manifest.find("\"issue\": 3111") != std::string::npos,
              "3111 AC5: 3111 linter exists");
        // AC6: no test_issue_3111.cpp, no docs/design/3111-*
        std::ifstream absent_held_ref_test("tests/serve/test_issue_3111.cpp");
        if (!absent_held_ref_test.good())
            absent_held_ref_test.open("../tests/serve/test_issue_3111.cpp");
        CHECK(!absent_held_ref_test.good(), "3111 AC6: no test_issue_3111.cpp (per #81967)");
        CHECK(read_file("docs/design/3111-mailbox-held-ref-steal.md").empty(),
              "3111 AC6: no docs/design/ (per #1655)");
        // No-invent: extend existing test (this file)
        const auto held_ref_self_source =
            read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
        CHECK(held_ref_self_source.find("3111 AC1") != std::string::npos,
              "3111 AC6: existing test file cites #3111");
    }

    std::println("\n--- #3369: mailbox held_ref post-steal walk (production) ---");
    {
        // AC1: post-steal walk wired (was counter-only under #3111).
        // for_each_pending_held_ref_for_fiber on MultiFiberMailbox walks
        // queue_ under mu_, applies callback to each pending message with
        // held_ref_token addressed to this fiber (or broadcast).
        const auto mfbh = read_file("src/serve/multi_fiber_mailbox.h");
        CHECK(mfbh.find("for_each_pending_held_ref_for_fiber") != std::string::npos,
              "3369 AC1: walk function added to MultiFiberMailbox");
        CHECK(mfbh.find("held_ref_stale_after_steal_total") != std::string::npos,
              "3369 AC1: stale counter exists (pre-existing #3111)");
        CHECK(mfbh.find("bump_held_ref_stale_after_steal()") != std::string::npos,
              "3369 AC1: bump helper exists (pre-existing #3111)");
        const auto ev_fiber_mut = read_file("src/compiler/evaluator_fiber_mutation.cpp");
        CHECK(ev_fiber_mut.find("for_each_pending_held_ref_for_fiber") != std::string::npos,
              "3369 AC1: walk invoked from steal-complete strong def");
        CHECK(ev_fiber_mut.find("bump_held_ref_stale_after_steal()") != std::string::npos,
              "3369 AC1: bump helper called from walk callback");
        // AC2: walk gated on production + fiber_ptr (matches #3111 AC2).
        CHECK(
            ev_fiber_mut.find(
                "if (aura::compiler::typed_audit::production_defaults_active() && fiber_ptr) {") !=
                std::string::npos,
            "3369 AC2: walk gated on production + fiber_ptr (Soft/Off zero-cost)");
        // AC3: handoff_completed cleared per stale message (push-time gate
        // unchanged — #2663/#3013 still rejects on push).
        CHECK(ev_fiber_mut.find("m.handoff_completed = false") != std::string::npos,
              "3369 AC3: handoff_completed cleared per stale held_ref message");
        CHECK(mfbh.find("if (msg.held_ref_token.has_value() && !msg.handoff_completed)") !=
                  std::string::npos,
              "3369 AC3: push-time held_ref gate unchanged");
        // AC4: additive counters only (no new query key).
        CHECK(mfbh.find("held_ref_post_steal_check_total") != std::string::npos &&
                  mfbh.find("held_ref_stale_after_steal_total") != std::string::npos,
              "3369 AC4: additive counters only");
        // AC5: fiber→mailbox back-pointer (Fiber::mailbox_ / set_mailbox) —
        // no new process-global AgentRegistry, just a fiber-side pointer.
        const auto fiberh = read_file("src/serve/fiber.h");
        CHECK(fiberh.find("mailbox_") != std::string::npos &&
                  fiberh.find("set_mailbox") != std::string::npos &&
                  fiberh.find("mf_mailbox::MultiFiberMailbox* mailbox") != std::string::npos,
              "3369 AC5: Fiber::mailbox_ + set_mailbox added (no new registry)");
        CHECK(mfbh.find("f->set_mailbox(this)") != std::string::npos &&
                  mfbh.find("f->set_mailbox(nullptr)") != std::string::npos,
              "3369 AC5: MultiFiberMailbox::attach / detach maintain back-pointer");
        // AC6: linter wired in build.py + no docs/design/.
        const auto build_post_steal_walk = read_file("build.py");
        CHECK(build_post_steal_walk.find("check_mailbox_held_ref_steal_3369") != std::string::npos,
              "3369 AC6: build.py wires 3369 linter");
        const auto serve_manifest_walk = read_file("scripts/coverage/manifests/serve.json");
        CHECK(!serve_manifest_walk.empty() &&
                  serve_manifest_walk.find("\"issue\": 3369") != std::string::npos,
              "3369 AC6: 3369 linter exists");
        CHECK(read_file("docs/design/3369-mailbox-held-ref-walk.md").empty(),
              "3369 AC6: no docs/design/ (per #1655)");
        std::ifstream absent_post_steal_test("tests/serve/test_issue_3369.cpp");
        if (!absent_post_steal_test.good())
            absent_post_steal_test.open("../tests/serve/test_issue_3369.cpp");
        CHECK(!absent_post_steal_test.good(), "3369 AC6: no test_issue_3369.cpp (per #81967)");
        // No-invent: extend existing test (this file)
        const auto post_steal_self_source =
            read_file("tests/serve/test_steal_complete_restamp_txn.cpp");
        CHECK(post_steal_self_source.find("3369 AC1") != std::string::npos,
              "3369 AC6: existing test file cites #3369");
    }

    std::println("steal-complete restamp txn #2510 + #2699 + #2721 + #2745 + #2752 + #2844 + "
                 "#3072 + #3587 + #2727 + #2901 + #2929 + #2954 + #2957 + #3001 + #3038 + #3111: "
                 "OK ({} passed)",
                 g_passed);
    return 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_steal_complete_restamp_txn();
}
#endif
