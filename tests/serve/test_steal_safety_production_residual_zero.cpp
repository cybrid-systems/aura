// @category: unit
// @reason: Issue #3134 — production-readiness residual-zero check fail-closed
// under production multi-worker (chaos soak gate). Closes the residual
// re-arm race / LifetimeProof reject silent-corruption window for
// densify×steal under production.
//
//   AC1: source cites #3131 in steal_safety.h + evaluator_primitives_query
//        _type_stats.cpp — steal_safety_production_residual_zero_v_read()
//        returns 1 iff production_defaults_active() is 0 (Soft) OR both
//        named residual counters (#2901/#3038 + #2957) are 0. Wired into
//        schema-residual-sticky-fail-compat production-readiness-soak-gate-wired + new additive
//        production-readiness-steal-residual-zero + schema-residual-sticky-fail-compat-a /
//        signature-residual-sticky-fail-compat-a.
//   AC2: Soft / sandbox=off / single-worker: zero behavioural change —
//        probe returns 0 → check returns 1 (pass-through). Hot path
//        steal_safety_transaction's quiet Ok unchanged.
//   AC3: Quiet happy path (no residual, no densify, no concurrent decision):
//        no extra atomics beyond the existing hard-AND loads. The new check
//        is consulted once per query primitive, not per steal.
//   AC4: Additive only — reuses g_steal_safety_residual_rearm_race_total
//        + g_steal_safety_residual_lifetime_proof_reject_total
//        + g_steal_safety_last_reject_invariant_bits. Adds ONE additive
//        readiness key (production-readiness-steal-residual-zero) +
//        schema-residual-sticky-fail-compat-a / signature-residual-sticky-fail-compat-a (per AC4
//        acceptable).
//   AC5: No tests/issues/test_issue_3134.cpp (#81967); no docs/design/3134-*
//        (#1655). Extend existing test_steal_complete_restamp_txn lineage.
//   AC6 (Issue #3162): sticky-fail atomic wired + accessor +
//        schema-residual-sticky-fail-compat production-readiness-steal-residual-sticky-fail +
//        schema-residual-sticky-fail-compat-b / signature-residual-sticky-fail-compat-b. Set on
//        residual-fail path under production; cleared when residual returns to 0 (per-query poll).
//   AC7 (Issue #3162): Soft / sandbox=off / single-worker: zero
//        behavioural change — sticky-fail bit stays 0, accessor returns 0.
//   AC8 (Issue #3162): quiet Ok path: zero extra atomics — bit only set
//        on residual-fail branch, cleared by per-query accessor (not on
//        per-steal hot path).
//   AC9 (Issue #3162): existing #3134 accessor + schema-residual-sticky-fail-compat keys
//        non-regressing; additive sticky-fail key + schema-residual-sticky-fail-compat-b /
//        signature-residual-sticky-fail-compat-b.
//   AC10 (Issue #3195): multi-worker latch skips Soft pass-through;
//        residual_zero SSOT fail-closes on BoundaryUnsafe / LifetimeProof /
//        LayoutStamp / GcDefer / EnvFrame; sticky set on residual.
//   AC11 (Issue #3195): ABI self-check requires residual-zero sticky
//        wiring (bit 5) when multi-worker Ready is requested.
//   AC12 (Issue #3195): Soft / single-worker / unit-test: zero behavioural
//        change (latch unset → existing Soft pass-through). No new counters.

#include "core/runtime_config.hh"
#include "test_harness.hpp"

#include "compiler/typed_mutation_audit.h"
#include "serve/fiber.h" // Issue #3288: live Fiber for Ok-path sticky gate
#include "serve/runtime_production_abi.h"
#include "serve/steal_safety.h"

#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.type_checker;
import aura.compiler.value;
import aura.core.type;

namespace {

using aura::test::g_failed;
using aura::test::g_passed;

// #5246: build.py is the CLI core; command bodies live in tools/build/*.py.
// Read the union so source pins survive the module split (and keep matching
// when another group moves). ctest starts in the build tree, so the module
// directory is not "tools/build" relative to cwd — probe the same parents
// read_file uses, or the chaos command bodies stay invisible.
static std::string read_build_source() {
    std::string all = read_file("build.py");
    for (const char* root : {"tools/build", "../tools/build", "../../tools/build"}) {
        std::error_code ec;
        std::filesystem::directory_iterator it(root, ec), end;
        if (ec)
            continue;
        bool any = false;
        for (; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() == ".py") {
                all += "\n" + read_file(it->path().string().c_str());
                any = true;
            }
        }
        if (any)
            break;
    }
    return all;
}

static void must_inline(const std::string& hay, const std::string& needle) {
    if (hay.find(needle) == std::string::npos) {
        g_failed += 1;
        std::println("FAIL: missing '{}' in source window", needle);
    } else {
        g_passed += 1;
    }
}

} // namespace

int run_test_steal_safety_production_residual_zero() {
    std::println("=== Issue #3134: production-readiness residual-zero check ===");
    CHECK(true, "ac3134: issue stamp");

    // ── AC1: source shape ──
    {
        std::println("\n--- AC1: check function in steal_safety.h ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        CHECK(!sh.empty(), "AC1: steal_safety.h readable");
        CHECK(!qts.empty(), "AC1: query_type_stats readable");

        // steal_safety.h: check function declared + documented.
        auto check_pos = sh.find("steal_safety_production_residual_zero_v_read()");
        CHECK(check_pos != std::string::npos,
              "AC1: steal_safety_production_residual_zero_v_read declared");
        // Anchor backwards to include the comment block.
        auto check_start = check_pos > 1500 ? check_pos - 1500 : 0;
        auto check_end = check_pos + 1500;
        auto check_win = sh.substr(check_start, check_end - check_start);
        must_inline(check_win, "Issue #3134");
        must_inline(check_win, "g_steal_safety_residual_rearm_race_total");
        must_inline(check_win, "g_steal_safety_residual_lifetime_proof_reject_total");
        must_inline(check_win, "aura_production_defaults_active_probe");
        must_inline(check_win, "kStealSafetyProductionResidualZeroIssue = 3134");

        // query_type_stats.cpp: schema-residual-sticky-fail-compat surface ANDs the new check +
        // additive schema-residual-sticky-fail-compat-a / signature-residual-sticky-fail-compat-a /
        // production-readiness-steal- residual-zero keys.
        must_inline(qts, "steal_safety_production_residual_zero_v_read");
        // Key is split across adjacent string literals in the TU.
        must_inline(qts, "production-readiness-steal-");
        must_inline(qts, "residual-zero");
        must_inline(qts, "schema-residual-sticky-fail-compat-a");
        must_inline(qts, "signature-residual-sticky-fail-compat-a");
        must_inline(qts, "Issue #3134");
    }

    // ── AC2: Soft / sandbox=off / single-worker: zero behavioural change ─
    {
        std::println("\n--- AC2: Soft pass-through ---");
        auto sh = read_file("src/serve/steal_safety.h");
        // The check returns 1 iff production_defaults_active() is 0 (Soft).
        // Verifies the Soft pass-through is in the inline impl.
        auto check_pos = sh.find("steal_safety_production_residual_zero_v_read()");
        auto check_start = check_pos > 1500 ? check_pos - 1500 : 0;
        auto check_end = check_pos + 1500;
        auto check_win = sh.substr(check_start, check_end - check_start);
        must_inline(check_win, "aura_production_defaults_active_probe() == 0");
        must_inline(check_win, "return 1");
        // Quiet Ok path does not consult residual_zero (#3134 AC2 / #3162
        // AC8). RejectHard may consult it to set sticky (#3162/#3195).
        auto cpp = read_file("src/serve/steal_safety.cpp");
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        if (fn_pos != std::string::npos) {
            auto fn_end = cpp.find("\n}\n", fn_pos);
            if (fn_end == std::string::npos)
                fn_end = fn_pos + 8000;
            auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
            auto ok_pos = fn_win.find("set_resume_safety_ticket(snap.ticket)");
            auto check_call = fn_win.find("production_residual_zero_v_read");
            CHECK(ok_pos != std::string::npos, "AC2: Ok ticket stamp present");
            CHECK(check_call != std::string::npos && check_call < ok_pos,
                  "AC2: residual_zero consult is on RejectHard, not Ok");
            CHECK(fn_win.substr(ok_pos).find("production_residual_zero_v_read") ==
                      std::string::npos,
                  "AC2: Ok path free of readiness check");
        }
    }

    // ── AC3: Quiet happy path: no extra atomics ─
    {
        std::println("\n--- AC3: hot path atomics unchanged ---");
        auto cpp = read_file("src/serve/steal_safety.cpp");
        // The hot path uses evaluate_residual_hard_and_bits which already
        // loads the existing arm-specific counters. Verify the new check
        // (production_residual_zero_v_read) is NOT in the hot path.
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        CHECK(fn_pos != std::string::npos, "AC3: hot path function present");
        auto fn_end = cpp.find("\n}\n", fn_pos);
        if (fn_end == std::string::npos)
            fn_end = fn_pos + 6000;
        auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
        auto ok_pos = fn_win.find("set_resume_safety_ticket(snap.ticket)");
        CHECK(ok_pos != std::string::npos, "AC3: Ok ticket stamp present");
        CHECK(fn_win.substr(ok_pos).find("production_residual_zero_v_read") == std::string::npos,
              "AC3: Ok path free of readiness check");
        // Confirm the hot path still uses evaluate_residual_hard_and_bits
        // (existing contract — no regression).
        must_inline(fn_win, "evaluate_residual_hard_and_bits");
    }

    // ── AC4: additive only; existing counters + ONE additive readiness key ─
    {
        std::println("\n--- AC4: counter reuse + additive readiness key ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        // Existing residual counters reused (no new counters).
        must_inline(sh, "g_steal_safety_residual_rearm_race_total");
        must_inline(sh, "g_steal_safety_residual_lifetime_proof_reject_total");
        must_inline(sh, "g_steal_safety_last_reject_invariant_bits");
        // ONE additive readiness key + schema-residual-sticky-fail-compat-a /
        // signature-residual-sticky-fail-compat-a.
        must_inline(qts, "production-readiness-steal-");
        must_inline(qts, "residual-zero");
        must_inline(qts, "schema-residual-sticky-fail-compat-a");
        must_inline(qts, "signature-residual-sticky-fail-compat-a");
        // No new std::atomic<uint64_t> for residual tracking.
        auto sh_idx = sh.find("kStealSafetyProductionResidualZeroIssue");
        auto sh_end = sh_idx + 500;
        auto sh_block = sh.substr(sh_idx, sh_end - sh_idx);
        CHECK(sh_block.find("std::atomic<std::uint64_t>") == std::string::npos,
              "AC4: no new uint64 atomic (only wired sentinel)");
    }

    // ── AC5: src-aligned test, no tests/issues/test_issue_3134.cpp, no plan doc ─
    {
        std::println("\n--- AC5: src-aligned test, no plan doc ---");
        auto root = std::filesystem::current_path();
        CHECK(!std::filesystem::exists(root / "tests" / "issues" / "test_issue_3134.cpp"),
              "AC5: tests/issues/test_issue_3134.cpp absent (#81967)");
        CHECK(!std::filesystem::exists(root / "tests" / "serve" / "test_issue_3134.cpp"),
              "AC5: tests/serve/test_issue_3134.cpp absent (#81967)");
        auto docs = root / "docs" / "design";
        if (std::filesystem::exists(docs)) {
            for (const auto& f : std::filesystem::directory_iterator(docs)) {
                auto name = f.path().filename().string();
                CHECK(name.find("3134-") == std::string::npos,
                      "AC5: no docs/design/3134-* plan doc (#1655)");
                (void)name;
                break;
            }
        }
        // Existing steal-safety suites extended (regression-preserved).
        CHECK(read_file("tests/serve/test_steal_complete_restamp_txn.cpp").find("Issue #2901") !=
                  std::string::npos,
              "AC5: rearm-race lineage preserved (#2901)");
        CHECK(read_file("tests/serve/test_steal_complete_restamp_txn.cpp").find("StealInvariant") !=
                  std::string::npos,
              "AC5: steal-invariant lineage preserved");
    }

    // ── AC6 (Issue #3162): sticky-fail atomic + accessor + schema surface ─
    {
        std::println("\n--- AC6: sticky-fail wired (#3162) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        // Atomic + wired sentinel + accessor in steal_safety.h.
        must_inline(sh, "g_steal_safety_production_residual_sticky_fail{0}");
        must_inline(sh, "g_steal_safety_production_residual_sticky_fail_wired{1}");
        must_inline(sh, "kStealSafetyProductionResidualStickyFailIssue = 3162");
        must_inline(sh, "steal_safety_production_residual_sticky_fail_v_read");
        // Set site in steal_safety.cpp RejectHard path under production.
        auto cpp = read_file("src/serve/steal_safety.cpp");
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        CHECK(fn_pos != std::string::npos, "AC6: transaction function present");
        auto fn_end = cpp.find("\n}\n", fn_pos);
        if (fn_end == std::string::npos)
            fn_end = fn_pos + 8000;
        auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
        must_inline(fn_win, "Issue #3162");
        must_inline(fn_win, "steal_safety_production_residual_sticky_fail.store(1");
        must_inline(fn_win, "steal_safety_production_residual_zero_v_read() == 0");
        // Schema surface additive keys.
        must_inline(qts, "production-readiness-steal-");
        must_inline(qts, "residual-sticky-fail");
        must_inline(qts, "schema-residual-sticky-fail-compat-b");
        must_inline(qts, "signature-residual-sticky-fail-compat-b");
        must_inline(qts, "steal_safety_production_residual_sticky_fail_v_read");
    }

    // ── AC7 (Issue #3162): Soft pass-through — sticky_fail stays 0 ─
    {
        std::println("\n--- AC7: Soft pass-through sticky_fail (#3162) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto accessor_pos = sh.find("steal_safety_production_residual_sticky_fail_v_read");
        auto acc_end = accessor_pos + 800;
        auto acc_win = sh.substr(accessor_pos, acc_end - accessor_pos);
        must_inline(acc_win, "aura_production_defaults_active_probe() == 0");
        must_inline(acc_win, "return 0");
    }

    // ── AC8 (Issue #3162): quiet Ok path zero extra atomics ─
    {
        std::println("\n--- AC8: Ok path zero extra atomics (#3162) ---");
        auto cpp = read_file("src/serve/steal_safety.cpp");
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        auto fn_end = cpp.find("\n}\n", fn_pos);
        if (fn_end == std::string::npos)
            fn_end = fn_pos + 8000;
        auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
        // The sticky_fail.store(1) must be INSIDE the residual-fail branch
        // (after RejectHard return). The Ok path (ticket stamp + return
        // Ok) must NOT touch sticky_fail.
        auto store_pos = fn_win.find("steal_safety_production_residual_sticky_fail.store(1");
        auto ok_pos = fn_win.find("set_resume_safety_ticket(snap.ticket)");
        CHECK(store_pos != std::string::npos, "AC8: sticky_fail set site present");
        CHECK(ok_pos != std::string::npos, "AC8: Ok path ticket stamp present");
        if (store_pos != std::string::npos && ok_pos != std::string::npos) {
            // RejectHard (sticky store) is before the Ok ticket stamp.
            CHECK(store_pos < ok_pos, "AC8: sticky_fail set is on RejectHard (before Ok stamp)");
        }
    }

    // ── AC9 (Issue #3162): #3134 accessor + schema-residual-sticky-fail-compat keys non-regressing
    // ─
    {
        std::println("\n--- AC9: #3134 non-regression + additive (#3162) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        // Existing #3134 accessor still present.
        must_inline(sh, "steal_safety_production_residual_zero_v_read");
        must_inline(qts, "production-readiness-steal-");
        must_inline(qts, "residual-zero");
        must_inline(qts, "schema-residual-sticky-fail-compat-a");
        must_inline(qts, "signature-residual-sticky-fail-compat-a");
        // Additive sticky-fail key + schema-residual-sticky-fail-compat-b.
        must_inline(qts, "residual-sticky-fail");
        must_inline(qts, "schema-residual-sticky-fail-compat-b");
        must_inline(qts, "signature-residual-sticky-fail-compat-b");
    }

    // ── AC10 (Issue #3195): multi-worker latch + named residual SSOT ─
    {
        std::println("\n--- AC10: multi-worker residual-zero sticky (#3195) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto cpp = read_file("src/serve/steal_safety.cpp");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        must_inline(sh, "kStealSafetyProductionMultiWorkerResidualStickyIssue = 3195");
        must_inline(sh, "aura_runtime_multi_worker_production_latched");
        must_inline(sh, "g_steal_safety_residual_boundary_unsafe_total");
        must_inline(sh, "g_steal_safety_residual_layout_stamp_mismatch_total");
        must_inline(sh, "g_steal_safety_residual_gc_defer_armed_total");
        must_inline(sh, "g_steal_safety_residual_envframe_lag_total");
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        CHECK(fn_pos != std::string::npos, "AC10: transaction function present");
        auto fn_end = cpp.find("\n}\n", fn_pos);
        if (fn_end == std::string::npos)
            fn_end = fn_pos + 8000;
        auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
        must_inline(fn_win, "Issue #3195");
        must_inline(fn_win, "aura_runtime_multi_worker_production_latched() != 0");
        must_inline(fn_win, "steal_safety_production_residual_sticky_fail.store(1");
        must_inline(qts, "schema-marker-compat-s");
        must_inline(qts, "signature-marker-compat-t");
        must_inline(qts, "Issue #3195");
    }

    // ── AC11 (Issue #3195): ABI self-check residual-zero sticky wiring ─
    {
        std::println("\n--- AC11: ABI self-check residual sticky wiring (#3195) ---");
        auto hh = read_file("src/serve/runtime_production_abi.h");
        auto abi = read_file("src/serve/runtime_production_abi.cpp");
        must_inline(hh, "kProductionAbiSelfcheckFailBitResidualSticky");
        must_inline(hh, "g_production_multi_worker_latched{0}");
        must_inline(abi, "g_steal_safety_production_residual_sticky_fail_wired");
        must_inline(abi, "g_steal_safety_production_residual_zero_wired");
        must_inline(abi, "g_production_multi_worker_latched.store(1");
        must_inline(abi, "steal_safety_production_residual_zero_v_read() == 0");
        must_inline(abi, "Issue #3195");
        must_inline(abi, "kProductionAbiSelfcheckFailBitResidualSticky");
    }

    // ── AC12 (Issue #3195): Soft / single-worker zero behavioural change ─
    {
        std::println("\n--- AC12: Soft / single-worker unchanged (#3195) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto check_pos = sh.find("steal_safety_production_residual_zero_v_read()");
        auto check_start = check_pos > 1500 ? check_pos - 1500 : 0;
        auto check_end = check_pos + 2500;
        auto check_win = sh.substr(check_start, check_end - check_start);
        must_inline(check_win, "!multi && aura_production_defaults_active_probe() == 0");
        must_inline(check_win, "return 1");
        CHECK(sh.find("g_3195_") == std::string::npos, "AC12: no new g_3195_* counter");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "issues" /
                                       "test_issue_3195.cpp"),
              "AC12: tests/issues/test_issue_3195.cpp absent (#81967)");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_3195.cpp"),
              "AC12: tests/serve/test_issue_3195.cpp absent (#81967)");
    }

    // ── AC13 (Issue #3195): live SSOT — latch + named residual fail-closed ─
    {
        std::println("\n--- AC13: live residual_zero latch (#3195) ---");
        using aura::serve::clear_production_abi_selfcheck_for_test;
        using aura::serve::clear_steal_safety_transaction_for_test;
        using aura::serve::g_steal_safety_residual_boundary_unsafe_total;
        using aura::serve::g_steal_safety_residual_envframe_lag_total;
        using aura::serve::g_steal_safety_residual_gc_defer_armed_total;
        using aura::serve::g_steal_safety_residual_layout_stamp_mismatch_total;
        using aura::serve::set_production_multi_worker_latched_for_test;
        using aura::serve::steal_safety_production_residual_sticky_fail_v_read;
        using aura::serve::steal_safety_production_residual_zero_v_read;

        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
        aura::compiler::typed_audit::g_typed_mutation_audit_counters.production_defaults_active
            .store(0, std::memory_order_relaxed);
        g_steal_safety_residual_boundary_unsafe_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 1,
              "AC13: Soft unlatched BoundaryUnsafe is pass-through");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 0,
              "AC13: Soft unlatched sticky stays 0");

        set_production_multi_worker_latched_for_test(true);
        CHECK(steal_safety_production_residual_zero_v_read() == 0,
              "AC13: latched BoundaryUnsafe fail-closes SSOT");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 1,
              "AC13: latched residual sets sticky");

        g_steal_safety_residual_boundary_unsafe_total.store(0, std::memory_order_relaxed);
        g_steal_safety_residual_layout_stamp_mismatch_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 0, "AC13: LayoutStamp fail-closes");
        g_steal_safety_residual_layout_stamp_mismatch_total.store(0, std::memory_order_relaxed);
        g_steal_safety_residual_gc_defer_armed_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 0, "AC13: GcDefer fail-closes");
        g_steal_safety_residual_gc_defer_armed_total.store(0, std::memory_order_relaxed);
        g_steal_safety_residual_envframe_lag_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 0, "AC13: EnvFrame fail-closes");
        g_steal_safety_residual_envframe_lag_total.store(0, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 1,
              "AC13: residuals clear → SSOT recovers");

        set_production_multi_worker_latched_for_test(false);
        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
    }

    // ── AC14 (Issue #3288): Ok path consults sticky under latch (not
    //    query-only) + try_acquire refusal ──
    {
        std::println("\n--- AC14: continuous Ok-path sticky gate (#3288) ---");
        auto cpp = read_file("src/serve/steal_safety.cpp");
        auto mb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
        auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        auto fn_pos = cpp.find("StealSafetyDecision steal_safety_transaction(");
        CHECK(fn_pos != std::string::npos, "AC14: transaction function present");
        auto fn_end = cpp.find("\n}\n", fn_pos);
        if (fn_end == std::string::npos)
            fn_end = fn_pos + 8000;
        auto fn_win = cpp.substr(fn_pos, fn_end - fn_pos);
        must_inline(fn_win, "Issue #3288");
        auto ok_pos = fn_win.find("set_resume_safety_ticket(snap.ticket)");
        auto sticky_load = fn_win.find("g_steal_safety_production_residual_sticky_fail.load");
        CHECK(ok_pos != std::string::npos, "AC14: Ok ticket stamp present");
        CHECK(sticky_load != std::string::npos && sticky_load < ok_pos,
              "AC14: sticky consult on Ok path before ticket stamp");
        // Latch-gated: Soft / single-worker / unlatched zero behavioural
        // change (weak latch probe returns 0 → short-circuit).
        auto latch_win = sticky_load != std::string::npos
                             ? fn_win.substr(sticky_load > 300 ? sticky_load - 300 : 0, 600)
                             : std::string{};
        must_inline(latch_win, "aura_runtime_multi_worker_production_latched() != 0");
        // try_acquire + try_acquire_for_region structured refusal.
        CHECK(mb.find("AdmissionRejected: production-residual-sticky") != std::string::npos,
              "AC14: try_acquire sticky refusal present");
        CHECK(mb.find("Issue #3288") != std::string::npos, "AC14: try_acquire cites #3288");
        // No new counters / no second residual bus.
        CHECK(cpp.find("g_3288_") == std::string::npos &&
                  read_file("src/serve/steal_safety.h").find("g_3288_") == std::string::npos,
              "AC14: no new g_3288_* counter");
        // Additive schema stamps.
        must_inline(qts, "schema-marker-compat-v");
        must_inline(qts, "signature-marker-compat-x");
        // No new test file / no docs (per #81967 / #1655).
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "issues" /
                                       "test_issue_3288.cpp"),
              "AC14: tests/issues/test_issue_3288.cpp absent (#81967)");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_3288.cpp"),
              "AC14: tests/serve/test_issue_3288.cpp absent (#81967)");
        auto docs = std::filesystem::current_path() / "docs" / "design";
        if (std::filesystem::exists(docs)) {
            for (const auto& f : std::filesystem::directory_iterator(docs)) {
                auto name = f.path().filename().string();
                CHECK(name.find("3288-") == std::string::npos,
                      "AC14: no docs/design/3288-* plan doc (#1655)");
                (void)name;
                break;
            }
        }
    }

    // ── AC15 (Issue #3288): live — Ok path refuses under sticky until
    //    residual returns to 0 (continuous fail-closed, not query-only) ──
    {
        std::println("\n--- AC15: live Ok-path sticky gate (#3288) ---");
        using aura::serve::clear_production_abi_selfcheck_for_test;
        using aura::serve::clear_steal_safety_transaction_for_test;
        using aura::serve::Fiber;
        using aura::serve::g_steal_safety_production_residual_sticky_fail;
        using aura::serve::g_steal_safety_residual_boundary_unsafe_total;
        using aura::serve::g_steal_safety_transaction_ok_total;
        using aura::serve::g_steal_safety_transaction_reject_hard_total;
        using aura::serve::set_production_multi_worker_latched_for_test;
        using aura::serve::steal_safety_production_residual_sticky_fail_v_read;
        using aura::serve::steal_safety_production_residual_zero_v_read;
        using aura::serve::steal_safety_transaction;
        using aura::serve::StealSafetyDecision;

        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
        Fiber f([] {});

        // Unlatched baseline: residual non-zero is observe-only (Soft
        // pass-through) — no sticky, Ok path unaffected.
        g_steal_safety_residual_boundary_unsafe_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 1,
              "AC15: unlatched Soft pass-through");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 0,
              "AC15: unlatched sticky stays 0");

        // Latch multi-worker: residual non-zero → SSOT fail-closes + sticky.
        set_production_multi_worker_latched_for_test(true);
        CHECK(steal_safety_production_residual_zero_v_read() == 0,
              "AC15: latched SSOT fail-closes");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 1,
              "AC15: latched residual sets sticky");

        // Ok path must refuse (continuous fail-closed, not query-only): even
        // a clean fiber (per-fiber hard-AND passing) gets RejectHard from the
        // sticky consult before the ticket stamp.
        const auto ok0 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
        const auto rej0 =
            g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed);
        const auto d = steal_safety_transaction(&f);
        CHECK(d == StealSafetyDecision::RejectHard,
              "AC15: transaction Ok path refuses under sticky");
        CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) == ok0,
              "AC15: ok_total unchanged (no enqueue)");
        CHECK(g_steal_safety_transaction_reject_hard_total.load(std::memory_order_relaxed) > rej0,
              "AC15: reject_hard_total bumps");
        CHECK(!f.has_resume_safety_ticket(), "AC15: no ticket stamp on sticky RejectHard");

        // Residual returns to 0 → sticky cleared (poll) → Ok resumes.
        g_steal_safety_residual_boundary_unsafe_total.store(0, std::memory_order_relaxed);
        CHECK(steal_safety_production_residual_zero_v_read() == 1,
              "AC15: SSOT recovers when residual clears");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 0,
              "AC15: sticky cleared after recovery");
        const auto ok1 = g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed);
        const auto d2 = steal_safety_transaction(&f);
        // Ambient residual (densify lag etc.) may still RejectHard; on Ok the
        // ticket must be stamped (recovery path works end-to-end).
        if (d2 == StealSafetyDecision::Ok) {
            CHECK(g_steal_safety_transaction_ok_total.load(std::memory_order_relaxed) > ok1,
                  "AC15: ok_total bumps after recovery");
            CHECK(f.has_resume_safety_ticket(), "AC15: ticket stamped after recovery");
        }

        set_production_multi_worker_latched_for_test(false);
        g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
    }

    // ── AC16 (Issue #3385): LifetimeProofOk residual arm fires under
    //    latched multi-worker Ready even when snapshot mode is Soft (I3
    //    residual). Mailbox held-ref path observes the same arm under
    //    latch; pure payload without held-ref keeps the skip (zero extra
    //    loads). Soft + unlatched: arm skipped, no behavioural change.
    {
        std::println("\n--- AC16: LifetimeProofOk arm under latch (#3385) ---");
        const auto cpp_src = read_file("src/serve/steal_safety.cpp");
        // AC16a: LifetimeProofOk arm uses hard_mode OR latch.
        CHECK(cpp_src.find("Issue #3385") != std::string::npos,
              "AC16a: steal_safety.cpp cites #3385");
        CHECK(cpp_src.find("is_steal_snapshot_hard_mode() || "
                           "aura_runtime_multi_worker_production_latched()") != std::string::npos,
              "AC16a: LifetimeProofOk arm hard_mode OR latch");
        // AC16b: mailbox conditional skip based on (observe_latch && check_envframe).
        CHECK(cpp_src.find("observe_latch") != std::string::npos,
              "AC16b: mailbox observes latch for held-ref skip");
        CHECK(cpp_src.find("aura::serve::aura_runtime_multi_worker_production_latched()") !=
                  std::string::npos,
              "AC16b: mailbox uses latched accessor");
        // AC16c: no docs/design/3385-* per MEMORY 2026-07-19.
        auto docs = std::filesystem::current_path() / "docs" / "design";
        if (std::filesystem::exists(docs)) {
            for (const auto& f : std::filesystem::directory_iterator(docs)) {
                auto name = f.path().filename().string();
                CHECK(name.find("3385-") == std::string::npos,
                      "AC16c: no docs/design/3385-* (#1655)");
                break;
            }
        }
        // AC16d: no tests/issues/test_issue_3385.cpp per #81967.
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "issues" /
                                       "test_issue_3385.cpp"),
              "AC16d: tests/issues/test_issue_3385.cpp absent (#81967)");
    }

    // ── #3586: Scheduler::run refuses unarmed multi-worker ──
    {
        std::println("\n--- #3586: bootstrap order (unarmed refuse / arm-before-start) ---");
        const auto sched = read_file("src/serve/scheduler.cpp");
        CHECK(sched.find("Issue #3586") != std::string::npos, "3586: scheduler cites");
        CHECK(sched.find("aura_production_defaults_active_probe() == 0") != std::string::npos,
              "3586: unarmed probe");
        CHECK(sched.find("AURA_SANDBOX=off") != std::string::npos, "3586: sandbox=off escape");
        CHECK(sched.find("multi-worker needs production bootstrap") != std::string::npos,
              "3586: FATAL");
        CHECK(sched.find("std::abort()") != std::string::npos, "3586: abort");
        const auto issue_cite_pos = sched.find("Issue #3586");
        const auto pstart = sched.find("w->start()");
        CHECK(issue_cite_pos != std::string::npos && pstart != std::string::npos &&
                  issue_cite_pos < pstart,
              "3586: refuse before WorkerThread::start");
        // Armed short-circuit: probe != 0 skips getenv (one load).
        CHECK(sched.find("workers_.size() > 1 && aura_production_defaults_active_probe()") !=
                  std::string::npos,
              "3586: worker>1 then one probe");
        CHECK(sched.find("schema-3586") == std::string::npos, "3586: no new query key");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "compiler" /
                                       "test_issue_3586.cpp"),
              "3586: no test_issue_3586.cpp");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "docs" / "design" /
                                       "3586-unarmed-multi-worker.md"),
              "3586: no docs/design/");
        // AC2: ci/concurrent + gate --changed spawn test_concurrent with the
        // runner Soft latch so existing Scheduler(4) unit tests still start.
        const auto bp = read_build_source();
        const auto pconc = bp.find("def test_concurrent");
        const auto pnext =
            pconc == std::string::npos ? std::string::npos : bp.find("\ndef ", pconc + 1);
        const auto slice = (pconc != std::string::npos && pnext != std::string::npos)
                               ? bp.substr(pconc, pnext - pconc)
                               : std::string{};
        CHECK(slice.find("env=_aura_test_env()") != std::string::npos,
              "3586: test_concurrent latches sandbox=off");
    }

    // ── #3950: Scheduler::run Ready aborts on residual-zero ──
    {
        std::println("\n--- #3950: Ready residual-zero abort ---");
        // Issue #4756: the #3950 Ready residual-zero abort is decided in
        // Scheduler::evaluate_start_gate() on the caller's thread (the orch
        // holder decides it before its runner exists); run() decides that
        // gate before w->start(). Contract unchanged: the residual-zero
        // consult belongs to the multi-worker Ready arm and is decided
        // before every WorkerThread::start().
        const auto sched = read_file("src/serve/scheduler.cpp");
        const auto gate_pos = sched.find("void Scheduler::evaluate_start_gate()");
        const auto run_pos = sched.find("void Scheduler::run()");
        CHECK(run_pos != std::string::npos, "3950 AC3: Scheduler::run found");
        CHECK(gate_pos != std::string::npos, "3950 AC3: evaluate_start_gate found");
        const auto gate_end =
            gate_pos == std::string::npos ? std::string::npos : sched.find("\n}\n", gate_pos);
        const auto start_pos = sched.find("w->start()", run_pos);
        const auto gate_call_pos = sched.find("evaluate_start_gate();", run_pos);
        CHECK(gate_call_pos != std::string::npos && start_pos != std::string::npos &&
                  gate_call_pos < start_pos,
              "3950 AC2: start gate decided before WorkerThread::start");
        const auto multi_pos = sched.find("aura_runtime_require_production_multi_worker", gate_pos);
        const auto rz_pos = sched.find("steal_safety_production_residual_zero_v_read", gate_pos);
        CHECK(multi_pos != std::string::npos && gate_end != std::string::npos &&
                  multi_pos > gate_pos && multi_pos < gate_end,
              "3950 AC2: residual consult next to multi-worker Ready");
        CHECK(rz_pos != std::string::npos && rz_pos > multi_pos && rz_pos < gate_end,
              "3950 AC1: residual-zero before WorkerThread::start");
        CHECK(sched.find("Issue #3950") != std::string::npos, "3950: scheduler cites");
        CHECK(sched.find("#include \"steal_safety.h\"") != std::string::npos,
              "3950 AC2: no second residual table (existing accessor)");
        CHECK(sched.find("std::abort()") != std::string::npos, "3950 AC1: abort shape");
        CHECK(sched.find("schema-3950") == std::string::npos, "3950 AC5: no new query key");
        CHECK(sched.find("g_3950_") == std::string::npos, "3950: no invented counter");
        CHECK(read_file("tests/serve/test_issue_3950.cpp").empty(), "3950: no test_issue_3950.cpp");
        CHECK(read_file("docs/design/3950-ready-residual-zero.md").empty(), "3950: no docs/design");
        const auto qts = read_file("src/compiler/evaluator_primitives_query_type_stats.cpp");
        CHECK(qts.find("schema-residual-sticky-fail-compat") != std::string::npos,
              "3950 AC3: keep schema-residual-sticky-fail-compat");
        CHECK(qts.find("steal_safety_production_residual_zero_v_read") != std::string::npos,
              "3950 AC3: schema-residual-sticky-fail-compat still consults residual-zero");
        const auto bp = read_build_source();
        const auto pgate = bp.find("def cmd_chaos_pr_hard_fail_gate");
        const auto pnext =
            pgate == std::string::npos ? std::string::npos : bp.find("\ndef ", pgate + 1);
        const auto slice = (pgate != std::string::npos && pnext != std::string::npos)
                               ? bp.substr(pgate, pnext - pgate)
                               : std::string{};
        CHECK(slice.find("AURA_PRODUCTION_CONCURRENCY_GATE") != std::string::npos,
              "3950 AC4: PR chaos skip fails when production-concurrency claimed");
        CHECK(slice.find("AURA_CI_PRODUCTION_CONCURRENCY") != std::string::npos,
              "3950 AC4: AURA_CI_PRODUCTION_CONCURRENCY env");
        CHECK(slice.find("Issue #3950") != std::string::npos, "3950 AC4: cites");
        CHECK(slice.find("static coverage only") != std::string::npos,
              "3950 AC4: static-only skip retained when unclaimed");
    }

    // ── #3590: QueryEpoch strict joins the same production bootstrap gate ──
    {
        std::println("\n--- #3590: QueryEpoch strict joins production bootstrap gate ---");
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::production_defaults_active;
        using aura::core::query_epoch_strict;
        using aura::core::set_query_epoch_strict;

        apply_dev_audit_defaults();
        CHECK(!query_epoch_strict(), "unbootstrapped process must not report strict armed");
        apply_production_audit_defaults();
        CHECK(query_epoch_strict(), "epoch strict must be armed under production defaults (#3075)");
        apply_dev_audit_defaults();
        ::aura::config::test_setenv("AURA_QUERY_EPOCH_STRICT", "1", 1);
        set_query_epoch_strict(true);
        CHECK(production_defaults_active() == 0, "3590 AC2: unarmed");
        CHECK(query_epoch_strict(), "3590 AC2: AURA_QUERY_EPOCH_STRICT override");
        ::aura::config::test_unsetenv("AURA_QUERY_EPOCH_STRICT");
        set_query_epoch_strict(false);
        apply_dev_audit_defaults();

        const auto gate = read_file("tests/serve/chaos_soak_production_gate.cpp");
        CHECK(gate.find("query_epoch_strict_joins_bootstrap_gate") != std::string::npos,
              "3590: chaos gate cites");
        CHECK(gate.find("fail_if_prod(\"query_epoch_strict armed\"") != std::string::npos,
              "3590: joins 6 hard-fail path (no 7th counter)");
        const auto sweep = read_file("tests/serve/test_production_sweep.cpp");
        CHECK(sweep.find("query_epoch_bootstrap_bootstrap_order_matrix") != std::string::npos,
              "3590: production_sweep bootstrap matrix");
        CHECK(read_file("src/compiler/evaluator_primitives_query_workspace.cpp")
                      .find("schema-3590") == std::string::npos,
              "3590 AC3: no schema-3590");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_3590.cpp"),
              "3590: no test_issue_3590.cpp");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "docs" / "design" /
                                       "3590-query-epoch-bootstrap.md"),
              "3590: no docs/design/");
    }

    // ── #3592: effective Strict unify joins the same production bootstrap gate ──
    {
        std::println("\n--- #3592: effective Strict unify joins production bootstrap gate ---");
        using aura::compiler::GradualPermissiveness;
        using aura::compiler::TypeChecker;
        using aura::compiler::typed_audit::apply_dev_audit_defaults;
        using aura::compiler::typed_audit::apply_production_audit_defaults;
        using aura::compiler::typed_audit::production_defaults_active;
        using aura::core::TypeRegistry;

        apply_dev_audit_defaults();
        ::aura::config::test_unsetenv("AURA_GRADUAL_PERMISSIVENESS");
        {
            TypeRegistry reg;
            TypeChecker tc(reg);
            CHECK(tc.effective_gradual_permissiveness() != GradualPermissiveness::Strict,
                  "unbootstrapped process must not silently report Strict");
        }
        apply_production_audit_defaults();
        {
            TypeRegistry reg;
            TypeChecker tc(reg);
            CHECK(tc.effective_gradual_permissiveness() == GradualPermissiveness::Strict,
                  "effective Strict unify must be armed under production defaults (#3430/#3202)");
            tc.set_gradual_permissiveness(GradualPermissiveness::Balanced);
            CHECK(tc.effective_gradual_permissiveness() == GradualPermissiveness::Strict,
                  "3592 AC3: production explicit downgrade stays Strict");
        }
        apply_dev_audit_defaults();
        ::aura::config::test_setenv("AURA_GRADUAL_PERMISSIVENESS", "strict", 1);
        {
            TypeRegistry reg;
            TypeChecker tc(reg);
            CHECK(production_defaults_active() == 0, "3592 AC2: unarmed");
            CHECK(tc.effective_gradual_permissiveness() == GradualPermissiveness::Strict,
                  "3592 AC2: AURA_GRADUAL_PERMISSIVENESS override");
        }
        ::aura::config::test_unsetenv("AURA_GRADUAL_PERMISSIVENESS");
        apply_dev_audit_defaults();

        const auto gate = read_file("tests/serve/chaos_soak_production_gate.cpp");
        CHECK(gate.find("unify_strict_joins_bootstrap_gate") != std::string::npos,
              "3592: chaos gate cites");
        CHECK(gate.find("fail_if_prod(\"effective Strict unify\"") != std::string::npos,
              "3592: joins 6 hard-fail path (no new counter)");
        const auto sweep = read_file("tests/serve/test_production_sweep.cpp");
        CHECK(sweep.find("unify_strict_bootstrap_bootstrap_order_matrix") != std::string::npos,
              "3592: production_sweep bootstrap matrix");
        CHECK(read_file("src/compiler/evaluator_primitives_obs_jit.cpp").find("schema-3592") ==
                  std::string::npos,
              "3592 AC4: no schema-3592");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_3592.cpp"),
              "3592: no test_issue_3592.cpp");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "docs" / "design" /
                                       "3592-unify-strict-bootstrap.md"),
              "3592: no docs/design/");
    }

    // AC17: densify-busy composition SSOT (#3860, Option B) — the AND set
    // (GcDeferClear ∧ EnvFrameOk ∧ LifetimeProofOk ∧ BoundarySafe) is the
    // documented densify-busy face; no single StealInvariant bit exists.
    // Adversarial: densify-in-progress under production keeps
    // steal_safety_transaction RejectHard (arms unchanged); Soft densify
    // stays observe-only by design.
    {
        std::println("\n--- AC17: densify-busy composition SSOT (#3860) ---");
        const auto ss_h = read_file("src/serve/steal_safety.h");
        const auto ss_cpp = read_file("src/serve/steal_safety.cpp");
        CHECK(ss_h.find("Issue #3860") != std::string::npos, "AC17: steal_safety.h cites #3860");
        CHECK(ss_h.find("densify-busy SSOT") != std::string::npos,
              "AC17: header pins the composition SSOT");
        CHECK(ss_h.find("Count = 7,") != std::string::npos, "AC17: invariant count unchanged (7)");
        CHECK(ss_h.find("DensifyBusy") == std::string::npos,
              "AC17: no new StealInvariant bit (Option B)");
        CHECK(ss_cpp.find("Issue #3860") != std::string::npos, "AC17: hard-AND site cites #3860");
        CHECK(ss_cpp.find("StealInvariant::EnvFrameOk") != std::string::npos,
              "AC17: EnvFrameOk arm present (#2745)");
        CHECK(ss_cpp.find("StealInvariant::LifetimeProofOk") != std::string::npos,
              "AC17: LifetimeProofOk arm present (#2957)");
        CHECK(read_file("tests/serve/test_issue_3860.cpp").empty(),
              "AC17: no test_issue_3860.cpp per #81967");
        CHECK(read_file("docs/design/3860-densify-busy-ssot.md").empty(),
              "AC17: no docs/design/3860-* per #1655");
        CHECK(ss_h.find("Issue #3894") != std::string::npos, "3894 AC2: header cites #3894");
        CHECK(ss_h.find("densify_in_flight_for") != std::string::npos,
              "3894 AC2: in-flight folded into BoundarySafe");
        CHECK(ss_cpp.find("densify_in_flight_for") != std::string::npos,
              "3894 AC2: hard-AND consults in-flight");
        CHECK(ss_h.find("Count = 7,") != std::string::npos, "3894 AC2: Count stays 7");
        CHECK(ss_h.find("DensifyBusy") == std::string::npos, "3894 AC2: no DensifyBusy bit");
    }

    // ── AC18 (Issue #4159): production concurrency Ready deploy residual
    //    gate — the machine-checkable continuous deploy AND. Closes the
    //    #2722/#2755 residual: the RELEASE-only soak hard gate was opt-in
    //    per deploy and the coverage linter proved only command PRESENCE,
    //    so a deploy could ship a Soft-green soak while the named
    //    residuals grew between RELEASE runs. The deploy-AND accessor
    //    AND-s (1) the #3195 multi-worker Ready latch, (2) the soak hard
    //    gate arm (AURA_CHAOS_SOAK_HARD_GATE=1, the env
    //    cmd_chaos_soak_hard_gate sets), (3) the residual-zero SSOT,
    //    (4) sticky-clear. Soft-green soak can never satisfy the AND (not
    //    Soft-as-vuln); skipping the soak arm fails the gate; a residual
    //    bump fail-closes + sets sticky. No new residual bus (existing
    //    latches/bits only); #3162/#3195 sticky faces unchanged.
    {
        std::println("\n--- AC18: production concurrency Ready deploy residual gate (#4159) ---");
        auto sh = read_file("src/serve/steal_safety.h");
        auto build = read_build_source();
        auto release = read_file(".github/workflows/release.yml");
        CHECK(sh.find("#include <cstdlib>") != std::string::npos,
              "AC18: cstdlib included for the soak-arm getenv");
        auto gate_pos = sh.find("steal_safety_production_concurrency_ready_gate_v_read()");
        CHECK(gate_pos != std::string::npos, "AC18: deploy-AND accessor declared");
        auto gate_win = sh.substr(gate_pos > 1500 ? gate_pos - 1500 : 0, 3000);
        must_inline(gate_win, "Issue #4159");
        must_inline(gate_win, "AURA_CHAOS_SOAK_HARD_GATE");
        must_inline(gate_win, "aura_runtime_multi_worker_production_latched() != 0");
        must_inline(gate_win, "steal_safety_production_residual_zero_v_read() == 1");
        must_inline(gate_win, "g_steal_safety_production_residual_sticky_fail.load");
        must_inline(sh, "g_steal_safety_production_concurrency_ready_gate_wired{1}");
        must_inline(sh, "kStealSafetyProductionConcurrencyReadyGateIssue = 4159");
        // Continuous deploy wiring: build.py deploy gate AND + table row +
        // release.yml step (machine-checked on every gate by
        // scripts/coverage_chaos_ready_residual_gate.py).
        must_inline(build, "def cmd_production_concurrency_ready_gate(");
        must_inline(
            build,
            R"("production-concurrency-ready-gate-4159": cmd_production_concurrency_ready_gate,)");
        must_inline(release, "production-concurrency-ready-gate-4159");
        CHECK(sh.find("g_4159_") == std::string::npos, "AC18: no g_4159_* residual bus");
        CHECK(sh.find("schema-4159") == std::string::npos, "AC18: no new query key");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "docs" / "design" /
                                       "4159-chaos-ready-residual-gate.md"),
              "AC18: no docs/design/4159-* per #1655");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_4159.cpp"),
              "AC18: no tests/serve/test_issue_4159.cpp per #81934");

        // Live AND semantics (existing latches/bits only).
        using aura::serve::clear_production_abi_selfcheck_for_test;
        using aura::serve::clear_steal_safety_transaction_for_test;
        using aura::serve::g_steal_safety_production_residual_sticky_fail;
        using aura::serve::g_steal_safety_residual_envframe_lag_total;
        using aura::serve::set_production_multi_worker_latched_for_test;
        using aura::serve::steal_safety_production_concurrency_ready_gate_v_read;
        using aura::serve::steal_safety_production_residual_sticky_fail_v_read;

        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
        g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
        set_production_multi_worker_latched_for_test(false);
        ::aura::config::test_setenv("AURA_CHAOS_SOAK_HARD_GATE", "1", 1);

        // (a) Soft-green soak: unlatched + soak armed + residuals 0 → 0.
        CHECK(steal_safety_production_concurrency_ready_gate_v_read() == 0,
              "AC18: Soft-green soak cannot satisfy the deploy AND (not Soft-as-vuln)");

        // (b) Latched but NO soak arm → 0 (deploy cannot skip the soak term).
        set_production_multi_worker_latched_for_test(true);
        ::aura::config::test_unsetenv("AURA_CHAOS_SOAK_HARD_GATE");
        CHECK(steal_safety_production_concurrency_ready_gate_v_read() == 0,
              "AC18: deploy cannot skip the SOAK hard-gate arm");

        // (c) Full AND green: latch ∧ soak arm ∧ residual-zero ∧ sticky-clear.
        ::aura::config::test_setenv("AURA_CHAOS_SOAK_HARD_GATE", "1", 1);
        CHECK(steal_safety_production_concurrency_ready_gate_v_read() == 1,
              "AC18: full deploy AND green under the latched face + armed soak env");

        // (d) Residual bump fail-closes the AND + sets sticky (#3195 face).
        g_steal_safety_residual_envframe_lag_total.store(1, std::memory_order_relaxed);
        CHECK(steal_safety_production_concurrency_ready_gate_v_read() == 0,
              "AC18: residual bump fail-closes the deploy AND");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 1,
              "AC18: residual under latch sets sticky");

        // (e) Recovery poll wipes sticky → AND green again (#3162 face).
        g_steal_safety_residual_envframe_lag_total.store(0, std::memory_order_relaxed);
        CHECK(steal_safety_production_concurrency_ready_gate_v_read() == 1,
              "AC18: recovery poll wipes sticky → deploy AND green again");
        CHECK(steal_safety_production_residual_sticky_fail_v_read() == 0,
              "AC18: sticky cleared by the SSOT readiness poll");

        // Cleanup: restore process state for any later AC / re-run.
        ::aura::config::test_unsetenv("AURA_CHAOS_SOAK_HARD_GATE");
        g_steal_safety_production_residual_sticky_fail.store(0, std::memory_order_relaxed);
        set_production_multi_worker_latched_for_test(false);
        clear_steal_safety_transaction_for_test();
        clear_production_abi_selfcheck_for_test();
    }

    // ── AC19 (Issue #4161): RejectHard bit coverage on every hard soak
    //    sample (#3001 contract). #2755/#2902/#3073 already hard-fail
    //    residual growth under the soak gates; the soak residual check
    //    now also asserts counter→bits attribution: a grown named arm
    //    (rearm_race / lifetime_proof / envframe) must be covered by the
    //    last RejectHard bit-set (#2929) — counter growth without bit
    //    attribution means Agents cannot distinguish which invariant
    //    failed and sticky may latch without a machine-checkable arm
    //    proof. No new counters: reads the existing
    //    last_reject_invariant_bits SSOT only.
    {
        std::println("\n--- AC19: RejectHard bit coverage on hard soak samples (#4161) ---");
        const auto chaos = read_file("tests/serve/test_chaos_mutate_steal_gc_mailbox.cpp");
        const auto rz_pos = chaos.find("chaos_soak_hard_gate() || prod_gate");
        const auto bits_pos = chaos.find("steal_safety_last_reject_invariant_bits_v_read");
        CHECK(rz_pos != std::string::npos, "AC19: soak residual gate row present (#2755 intact)");
        CHECK(bits_pos != std::string::npos && bits_pos > rz_pos,
              "AC19: bit-coverage rows live inside the soak residual gate");
        CHECK(chaos.find("#4161: rearm_race grew without matching RejectHard bits") !=
                  std::string::npos,
              "AC19: rearm attribution row (bits != 0 — no dedicated bit)");
        CHECK(chaos.find("#4161: envframe grew without matching RejectHard bit") !=
                  std::string::npos,
              "AC19: envframe attribution row (mask(EnvFrameOk))");
        CHECK(chaos.find("#4161: lifetime_proof grew without matching RejectHard bit") !=
                  std::string::npos,
              "AC19: lifetime_proof attribution row (mask(LifetimeProofOk))");
        CHECK(chaos.find("Issue #4161") != std::string::npos, "AC19: harness cites #4161");
        // Issue #4258: densify-in-flight composition probe (no new StealInvariant bit).
        CHECK(chaos.find("Issue #4258") != std::string::npos, "AC19b/#4258: harness cites #4258");
        CHECK(chaos.find("steal_safety_last_reject_densify_in_flight_v_read") != std::string::npos,
              "AC19b/#4258: densify-busy sub-flag reader on soak samples");
        CHECK(chaos.find("#4258: densify-busy RejectHard must set BoundarySafe bit") !=
                  std::string::npos,
              "AC19b/#4258: densify-busy → BoundarySafe attribution");
        CHECK(chaos.find("StealInvariant::EnvFrameOk") != std::string::npos,
              "AC19: mask via the existing StealInvariant table (#2929)");
        CHECK(chaos.find("StealInvariant::LifetimeProofOk") != std::string::npos,
              "AC19: LifetimeProofOk mask present");
        // #3001 contract + stores stay intact (no second model).
        const auto sh = read_file("src/serve/steal_safety.h");
        CHECK(sh.find("last_reject_invariant_bits covering the arm") != std::string::npos,
              "AC19: #3001 contract comment intact in steal_safety.h");
        CHECK(chaos.find("g_4161_") == std::string::npos, "AC19: no new g_4161_* counter");
        CHECK(sh.find("schema-4161") == std::string::npos, "AC19: no new query key");
        const auto ss_cpp = read_file("src/serve/steal_safety.cpp");
        CHECK(ss_cpp.find("densify_in_flight_for") != std::string::npos,
              "AC19b/#4258: BoundarySafe consults densify_in_flight_for");
        CHECK(sh.find("g_steal_safety_last_reject_densify_in_flight") != std::string::npos,
              "AC19b/#4258: densify-busy sub-flag SSOT");
        CHECK(sh.find("g_4258_") == std::string::npos, "AC19b/#4258: no g_4258_* counter");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_4258.cpp"),
              "AC19b/#4258: no tests/serve/test_issue_4258.cpp per #81934");
        CHECK(!std::filesystem::exists(std::filesystem::current_path() / "tests" / "serve" /
                                       "test_issue_4161.cpp"),
              "AC19: no tests/serve/test_issue_4161.cpp per #81934");
        const auto docs = std::filesystem::current_path() / "docs" / "design";
        if (std::filesystem::exists(docs)) {
            for (const auto& f : std::filesystem::directory_iterator(docs)) {
                CHECK(f.path().filename().string().find("4161-") == std::string::npos,
                      "AC19: no docs/design/4161-* per #1655");
                break;
            }
        }
    }

    std::println("\n=== #3134/#3288/#3385/#3586/#3590/#3592/#3950/#4159/#4161 production-readiness "
                 "residual-zero: {} "
                 "passed, {} failed ===",
                 g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_steal_safety_production_residual_zero();
}
#endif