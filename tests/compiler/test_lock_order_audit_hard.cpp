// @category: unit
// @reason: Issue #2354 — debug lock-order audit for workspace / closures /
// module / wait_map / scheduler / fiber_registry.
//
//   AC1: Audit off → zero atomics on acquire (TLS depth still tracked —
//        required for OrderedUniqueLock::acquire_if_needed nest safety).
//   AC1b: Audit off + nested acquire_if_needed does NOT deadlock
//         (regression: #2354 zero-TLS-depth bug → EDEADLK).
//   AC2: Soft audit + correct order → passes (no inversion).
//   AC3: Soft audit + reverse order → detected (hard canary aborts; soft
//        bumps counters — tested via soft + deliberate reverse).
//   AC4: Rank table documented; source-cite instrumented locks.
//   AC5: Self-test (this file) + coverage linter.

#include "test_harness.hpp"

#include "compiler/lock_order_audit.h"
#include "serve/multi_fiber_mailbox.h"

#include <atomic>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <print>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

import std;

namespace {

using aura::compiler::lock_order::apply_production_lock_order_default;
using aura::compiler::lock_order::AuditedMutexLock;
using aura::compiler::lock_order::AuditScope;
using aura::compiler::lock_order::force_audit_mode_for_test;
using aura::compiler::lock_order::g_lock_inversion_detected_total;
using aura::compiler::lock_order::g_lock_order_acquire_total;
using aura::compiler::lock_order::g_lock_order_violation_total;
using aura::compiler::lock_order::is_held;
using aura::compiler::lock_order::kLockOrderHardDefaultBuild;
using aura::compiler::lock_order::Level;
using aura::compiler::lock_order::level_name;
using aura::compiler::lock_order::lock_order_audit_enabled;
using aura::compiler::lock_order::lock_order_canary_enabled;
using aura::compiler::lock_order::lock_order_mode;
using aura::compiler::lock_order::lock_order_production_soft_active;
using aura::compiler::lock_order::on_acquire;
using aura::compiler::lock_order::on_release;
using aura::compiler::lock_order::OrderedUniqueLock;
using aura::compiler::lock_order::reset_tls_for_test;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

// ── AC1: audit off → no acquire counters (TLS depth still tracked) ──
static void ac1_audit_off_zero_cost() {
    std::println("\n--- AC1: audit off → zero atomics (depth tracked) ---");
    force_audit_mode_for_test(1); // off
    reset_tls_for_test();
    CHECK(!lock_order_audit_enabled(), "AC1: audit disabled");
    const auto a0 = g_lock_order_acquire_total.load();
    CHECK(on_acquire(Level::Workspace), "AC1: on_acquire returns true when off");
    CHECK(is_held(Level::Workspace), "AC1: TLS depth set when audit off (nest safety)");
    CHECK(on_acquire(Level::Orphan), "AC1: second acquire true when off");
    CHECK(g_lock_order_acquire_total.load() == a0, "AC1: acquire_total unchanged when audit off");
    on_release(Level::Workspace);
    on_release(Level::Orphan);
    CHECK(!is_held(Level::Workspace), "AC1: depth cleared on release");
    CHECK(g_lock_order_acquire_total.load() == a0, "AC1: still unchanged after release");
}

// ── AC1b: audit off + nested acquire_if_needed must not EDEADLK ──
static void ac1b_nested_acquire_if_needed_no_deadlock() {
    std::println("\n--- AC1b: audit off + nested acquire_if_needed ---");
    force_audit_mode_for_test(1); // production default OFF
    reset_tls_for_test();
    std::shared_mutex mtx;
    {
        OrderedUniqueLock<std::shared_mutex> outer(mtx, Level::Mutate);
        CHECK(outer.owns_lock(), "AC1b: outer owns mutate lock");
        CHECK(is_held(Level::Mutate), "AC1b: is_held(Mutate) under outer");
        // Nested path used by CompilerService invalidate — must skip re-lock.
        auto inner = OrderedUniqueLock<std::shared_mutex>::acquire_if_needed(mtx, Level::Mutate);
        CHECK(!inner.owns_lock(), "AC1b: inner inactive (already held)");
        CHECK(outer.owns_lock(), "AC1b: outer still owns after nested skip");
    }
    CHECK(!is_held(Level::Mutate), "AC1b: depth cleared after outer release");
    // Fresh acquire still works after nest.
    {
        auto again = OrderedUniqueLock<std::shared_mutex>::acquire_if_needed(mtx, Level::Mutate);
        CHECK(again.owns_lock(), "AC1b: re-acquire after release owns lock");
    }
    reset_tls_for_test();
}

// ── AC2: soft audit + correct order ──
static void ac2_correct_order() {
    std::println("\n--- AC2: soft audit + correct order ---");
    force_audit_mode_for_test(2);
    reset_tls_for_test();
    CHECK(lock_order_audit_enabled(), "AC2: audit enabled");
    const auto inv0 = g_lock_inversion_detected_total.load();
    // Canonical scheduler order: Orphan → WaitMap → Joiner → OwnedFibers
    CHECK(on_acquire(Level::Orphan), "AC2: Orphan ok");
    CHECK(on_acquire(Level::WaitMap), "AC2: WaitMap after Orphan ok");
    CHECK(on_acquire(Level::Joiner), "AC2: Joiner ok");
    CHECK(on_acquire(Level::OwnedFibers), "AC2: OwnedFibers ok");
    CHECK(on_acquire(Level::FiberRegistry), "AC2: FiberRegistry ok");
    CHECK(g_lock_inversion_detected_total.load() == inv0, "AC2: no inversion");
    on_release(Level::FiberRegistry);
    on_release(Level::OwnedFibers);
    on_release(Level::Joiner);
    on_release(Level::WaitMap);
    on_release(Level::Orphan);
    // Workspace then Closures then Module
    CHECK(on_acquire(Level::Workspace), "AC2: Workspace ok");
    CHECK(on_acquire(Level::Closures), "AC2: Closures after Workspace ok");
    CHECK(on_acquire(Level::Module), "AC2: Module ok");
    CHECK(g_lock_inversion_detected_total.load() == inv0, "AC2: still no inversion");
    on_release(Level::Module);
    on_release(Level::Closures);
    on_release(Level::Workspace);
    reset_tls_for_test();
    force_audit_mode_for_test(1);
}

// ── AC3: reverse order detected ──
static void ac3_reverse_order_detected() {
    std::println("\n--- AC3: reverse order → inversion metric ---");
    force_audit_mode_for_test(2); // soft (no abort)
    reset_tls_for_test();
    const auto inv0 = g_lock_inversion_detected_total.load();
    const auto viol0 = g_lock_order_violation_total.load();
    // Reverse scheduler order: OwnedFibers then WaitMap (lower while higher held)
    CHECK(on_acquire(Level::OwnedFibers), "AC3: OwnedFibers first");
    const bool ok = on_acquire(Level::WaitMap); // WaitMap < OwnedFibers → inversion
    CHECK(!ok, "AC3: reverse WaitMap after OwnedFibers → !ok");
    CHECK(g_lock_inversion_detected_total.load() > inv0, "AC3: inversion counter bumped");
    CHECK(g_lock_order_violation_total.load() > viol0, "AC3: violation counter bumped");
    on_release(Level::WaitMap);
    on_release(Level::OwnedFibers);
    // Mailbox while Closures held
    CHECK(on_acquire(Level::Closures), "AC3: Closures held");
    CHECK(!on_acquire(Level::Mailbox), "AC3: Mailbox under Closures → inversion");
    on_release(Level::Mailbox);
    on_release(Level::Closures);
    reset_tls_for_test();
    force_audit_mode_for_test(1);
}

// ── AC3b: AuditedMutexLock reverse order ──
static void ac3b_audited_mutex_reverse() {
    std::println("\n--- AC3b: AuditedMutexLock reverse order ---");
    force_audit_mode_for_test(2);
    reset_tls_for_test();
    std::mutex m1, m2;
    const auto inv0 = g_lock_inversion_detected_total.load();
    {
        AuditedMutexLock a(m1, Level::OwnedFibers);
        AuditedMutexLock b(m2, Level::WaitMap); // reverse
        CHECK(g_lock_inversion_detected_total.load() > inv0,
              "AC3b: AuditedMutexLock reverse detected");
    }
    reset_tls_for_test();
    force_audit_mode_for_test(1);
}

// ── AC4: rank table + source-cite instrumented sites ──
static void ac4_rank_table_and_source_cite() {
    std::println("\n--- AC4: rank table + source-cite ---");
    const auto h = read_file("src/compiler/lock_order_audit.h");
    CHECK(h.find("Issue #2354") != std::string::npos, "AC4: header cites #2354");
    CHECK(h.find("Orphan = 7") != std::string::npos, "AC4: Orphan = 7");
    CHECK(h.find("WaitMap = 8") != std::string::npos, "AC4: WaitMap = 8");
    CHECK(h.find("Joiner = 9") != std::string::npos, "AC4: Joiner = 9");
    CHECK(h.find("OwnedFibers = 10") != std::string::npos, "AC4: OwnedFibers = 10");
    CHECK(h.find("FiberRegistry = 11") != std::string::npos, "AC4: FiberRegistry = 11");
    CHECK(h.find("Closures = 12") != std::string::npos, "AC4: Closures = 12");
    CHECK(h.find("Module = 13") != std::string::npos, "AC4: Module = 13");
    CHECK(h.find("ParkDeadline = 14") != std::string::npos, "AC4: ParkDeadline = 14");
    // Issue #5727: the socket-readiness waiter map is a leaf level.
    CHECK(h.find("SocketWait = 15") != std::string::npos, "AC4: SocketWait = 15");
    CHECK(h.find("kCount = 16") != std::string::npos, "AC4: kCount = 16");
    CHECK(h.find("AURA_LOCK_ORDER_AUDIT") != std::string::npos, "AC4: AUDIT env");
    CHECK(h.find("AuditedMutexLock") != std::string::npos, "AC4: AuditedMutexLock");
    CHECK(h.find("AuditScope") != std::string::npos, "AC4: AuditScope");
    CHECK(std::string_view(level_name(Level::Orphan)) == "Orphan", "AC4: level_name Orphan");
    CHECK(std::string_view(level_name(Level::WaitMap)) == "WaitMap", "AC4: level_name WaitMap");
    CHECK(std::string_view(level_name(Level::ParkDeadline)) == "ParkDeadline",
          "AC4: level_name ParkDeadline");
    CHECK(std::string_view(level_name(Level::SocketWait)) == "SocketWait",
          "AC4: level_name SocketWait");

    const auto sch = read_file("src/serve/scheduler.cpp");
    CHECK(sch.find("Level::Orphan") != std::string::npos, "AC4: scheduler Orphan wire");
    CHECK(sch.find("Level::WaitMap") != std::string::npos, "AC4: scheduler WaitMap wire");
    CHECK(sch.find("Level::Joiner") != std::string::npos, "AC4: scheduler Joiner wire");
    CHECK(sch.find("Level::OwnedFibers") != std::string::npos, "AC4: scheduler OwnedFibers wire");
    CHECK(sch.find("AuditedMutexLock") != std::string::npos, "AC4: scheduler AuditedMutexLock");
    CHECK(sch.find("lock_order_audit.h") != std::string::npos, "AC4: scheduler includes audit");

    const auto wk = read_file("src/serve/worker.cpp");
    CHECK(wk.find("Level::FiberRegistry") != std::string::npos, "AC4: worker FiberRegistry");
    CHECK(wk.find("lock_order_audit.h") != std::string::npos, "AC4: worker includes audit");

    const auto emb = read_file("src/compiler/evaluator_mutation_boundary.cpp");
    CHECK(emb.find("Level::Workspace") != std::string::npos, "AC4: Phase5 Workspace wired");

    const auto gc = read_file("src/compiler/evaluator_gc.cpp");
    CHECK(gc.find("Level::Closures") != std::string::npos, "AC4: closures instrumented");

    const auto ml = read_file("src/compiler/evaluator_module_loader.cpp");
    CHECK(ml.find("Level::Module") != std::string::npos, "AC4: module instrumented");
}

// ── AC5: env gate docs ──
static void ac5_env_and_mode() {
    std::println("\n--- AC5: mode helpers ---");
    force_audit_mode_for_test(1);
    CHECK(lock_order_mode() == 1, "AC5: mode off == 1");
    force_audit_mode_for_test(2);
    CHECK(lock_order_mode() == 2, "AC5: mode soft == 2");
    force_audit_mode_for_test(3);
    CHECK(lock_order_mode() == 3, "AC5: mode hard == 3");
    force_audit_mode_for_test(1);
    {
        AuditScope scope(Level::Workspace); // compiles + zero-cost when off
        (void)scope;
    }
    CHECK(true, "AC5: AuditScope RAII compiles under audit off");
}

// Issue #3119: production defaults arm lock_order Hard (not Soft).
static void ac3119_production_defaults_hard() {
    std::println("\n--- #3119: production defaults → Hard ---");
    apply_production_lock_order_default(/*sandbox_off=*/false);
    reset_tls_for_test();
    CHECK(lock_order_mode() == 3, "3119 AC1: production mode Hard (3)");
    CHECK(lock_order_canary_enabled(), "3119 AC1: Hard abort face armed");
    CHECK(lock_order_audit_enabled(), "3119 AC1: audit enabled");
    CHECK(!lock_order_production_soft_active(), "3119 AC1: not Soft-default");
    // Correct order stays zero extra abort (same atomics as Soft).
    CHECK(on_acquire(Level::Workspace), "3119 AC4: Workspace ok");
    CHECK(on_acquire(Level::Closures), "3119 AC4: Closures after Workspace ok");
    on_release(Level::Closures);
    on_release(Level::Workspace);
    apply_production_lock_order_default(/*sandbox_off=*/true);
    if constexpr (kLockOrderHardDefaultBuild) {
        // Issue #6140: test/sanitizer builds keep Hard even with sandbox=off.
        CHECK(lock_order_mode() == 3, "6140 AC3: test/sanitizer sandbox=off → Hard");
        CHECK(lock_order_canary_enabled(), "6140 AC3: Hard canary stays armed");
        force_audit_mode_for_test(1);
        reset_tls_for_test();
    }
    CHECK(lock_order_mode() == 1, "3119 AC3: sandbox=off → Off");
    CHECK(!lock_order_audit_enabled(), "3119 AC3: audit off under sandbox=off");
    const auto h = read_file("src/compiler/lock_order_audit.h");
    CHECK(h.find("Issue #3119") != std::string::npos || h.find("#3119") != std::string::npos,
          "3119 AC2: header cites Hard production default");
    CHECK(h.find("sandbox != off → hard") != std::string::npos ||
              h.find("→ hard (3)") != std::string::npos,
          "3119 AC2: mode table documents production Hard");
    CHECK(h.find("std::abort()") != std::string::npos, "3119 AC2: inversion fail-closed");
    CHECK(read_file("tests/compiler/test_issue_3119.cpp").empty(),
          "3119 AC6: no invent test_issue_3119.cpp");
    CHECK(read_file("docs/design/3119-lock-order-production-hard.md").empty(),
          "3119 AC6: no docs/design");
    force_audit_mode_for_test(1);
    reset_tls_for_test();
}

// ── Issue #3763: Mailbox AuditScope pairing; Workspace→Mailbox still visible ──
static void ac3763_1_audit_scope_pairs_mu() {
    std::println("\n--- #3763 AC1: every mu_ is AuditScope-paired ---");
    const auto mb = read_file("src/serve/multi_fiber_mailbox.h");
    CHECK(mb.find("Issue #3763") != std::string::npos, "3763 AC1: mailbox cites #3763");
    std::size_t n_scope = 0, n_lock = 0, pos = 0;
    while ((pos = mb.find("AuditScope mailbox_rank", pos)) != std::string::npos) {
        ++n_scope;
        ++pos;
    }
    pos = 0;
    while ((pos = mb.find("std::scoped_lock lock(mu_)", pos)) != std::string::npos) {
        ++n_lock;
        ++pos;
    }
    CHECK(n_scope == n_lock && n_scope >= 12,
          "3763 AC1: each mu_ lock_guard has an AuditScope on the same region");
    CHECK(mb.find("(void)::aura::compiler::lock_order::on_acquire") == std::string::npos,
          "3763 AC1: no unpaired on_acquire(Mailbox) (AuditScope owns the pair)");
}

static void ac3763_3_depth_zero_and_workspace_then_mailbox() {
    std::println(
        "\n--- #3763 AC3: Mailbox depth 0 after size; Workspace then Mailbox detected ---");
    force_audit_mode_for_test(2); // soft: detect without abort
    reset_tls_for_test();
    aura::serve::mf_mailbox::MultiFiberMailbox box(/*high_water=*/8);
    CHECK(!is_held(Level::Mailbox), "3763 AC3: depth 0 before size");
    CHECK(box.size() == 0, "3763 AC3: size under audit");
    CHECK(!is_held(Level::Mailbox), "3763 AC3: Mailbox depth 0 after size returns");
    CHECK(box.empty(), "3763 AC3: empty");
    CHECK(!is_held(Level::Mailbox), "3763 AC3: depth 0 after empty returns");
    CHECK(on_acquire(Level::Workspace), "3763 AC3: Workspace held");
    const auto inv0 = g_lock_inversion_detected_total.load();
    (void)box.size(); // AuditScope Mailbox while Workspace held
    CHECK(g_lock_inversion_detected_total.load() > inv0,
          "3763 AC3: Workspace then Mailbox inversion is visible (canary would abort)");
    CHECK(!is_held(Level::Mailbox), "3763 AC3: sticky depth gone after size returns");
    on_release(Level::Workspace);
    reset_tls_for_test();
    force_audit_mode_for_test(3);
    reset_tls_for_test();
    const pid_t pid = ::fork();
    if (pid == 0) {
        force_audit_mode_for_test(3);
        reset_tls_for_test();
        (void)on_acquire(Level::Workspace);
        aura::serve::mf_mailbox::MultiFiberMailbox child(/*high_water=*/8);
        (void)child.size();
        ::_exit(0);
    }
    CHECK(pid > 0, "3763 AC3: forked canary child");
    int st = 0;
    if (pid > 0)
        ::waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
          "3763 AC3: production canary aborts Workspace then Mailbox");
    force_audit_mode_for_test(1);
    reset_tls_for_test();
}

} // namespace

int run_test_lock_order_audit_hard() {
    std::println("=== Issue #2354: debug lock-order audit (scheduler/workspace/closures) ===");
    ac4_rank_table_and_source_cite();
    ac1_audit_off_zero_cost();
    ac1b_nested_acquire_if_needed_no_deadlock();
    ac2_correct_order();
    ac3_reverse_order_detected();
    ac3b_audited_mutex_reverse();
    ac5_env_and_mode();
    ac3119_production_defaults_hard();
    ac3763_1_audit_scope_pairs_mu();
    ac3763_3_depth_zero_and_workspace_then_mailbox();
    force_audit_mode_for_test(1);
    reset_tls_for_test();
    std::println("\n=== #2354: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_lock_order_audit_hard();
}
#endif
