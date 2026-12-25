// @category: issue
// @reason: Issue #5879 (limit) — the #2279 production lock / soft-override
// pair was process-global, and the per-instance alarm mirror
// CompilerMetrics::mutate_type_gate_soft_in_production_alarm_total was declared
// but never bumped. A workspace now states its own lock / soft-override for
// the duration of its post-mutate typecheck, the alarms it raises land on its
// own metrics, and the process state is restored.

#include "test_harness.hpp"
#include "compiler/mutate_type_gate.hh"
#include "compiler/observability_metrics.h"

#include <atomic>
#include <cstdint>
#include <format>
#include <print>
#include <string>
#include <thread>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::is_bool;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string lisp_literal(const std::string& src) {
    std::string out;
    out.reserve(src.size() + 16);
    for (char c : src) {
        switch (c) {
            case '\\':
                out += "\\\\";
                break;
            case '"':
                out += "\\\"";
                break;
            case '\n':
                out += "\\n";
                break;
            default:
                out += c;
                break;
        }
    }
    return out;
}

static void install(CompilerService& cs) {
    const std::string src = "(define g (lambda (x) (+ x 1)))\n"
                            "(define c (lambda (y) (+ (g y) 1)))\n";
    CHECK(cs.eval("(set-code \"" + lisp_literal(src) + "\")").has_value(), "AC0: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current");
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: typecheck");
}

// One body-only rebind: enough to cross the post-mutate typecheck entry.
static void run_rebind(CompilerService& cs) {
    (void)cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 1))\" \"t\")");
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !aura::compiler::types::is_int(*r))
        return -1;
    return aura::compiler::types::as_int(*r);
}

static std::uint64_t alarm_mirror(CompilerService& cs) {
    auto* m = static_cast<aura::compiler::CompilerMetrics*>(cs.evaluator().compiler_metrics());
    return m ? m->mutate_type_gate_soft_in_production_alarm_total.load(std::memory_order_relaxed)
             : 0;
}

static int run_test_mutate_gate_per_eval_lock() {
    std::println("=== Issue #5879 (limit): per-Evaluator production lock + alarm ===");
    namespace mtg = aura::compiler::mutate_type_gate;
    mtg::reset_for_test();
    mtg::set_mode(mtg::MutateTypeGate::Soft);

    // -- AC1: a workspace that states its own lock raises its own alarm --
    {
        std::println("\n--- AC1: per-workspace forced lock accounts the alarm ---");
        CompilerService cs;
        install(cs);
        const auto before = alarm_mirror(cs);
        CHECK(!mtg::production_locked(), "AC1: process lock starts off");
        cs.evaluator().set_mutate_gate_production_locked(1); // force on
        cs.evaluator().set_mutate_type_gate_override(1);     // Soft (alarm condition)
        run_rebind(cs);
        CHECK(alarm_mirror(cs) >= before + 1, "AC1: this workspace recorded the alarm");
        CHECK(!mtg::production_locked(), "AC1: process lock restored after the boundary");
    }

    // -- AC2: a workspace that states "not locked" stays silent under a locked process --
    {
        std::println("\n--- AC2: forced-off lock suppresses the alarm for that workspace ---");
        mtg::set_mode(mtg::MutateTypeGate::Soft);
        mtg::set_production_locked(true);
        CompilerService cs;
        install(cs);
        const auto before = alarm_mirror(cs);
        cs.evaluator().set_mutate_gate_production_locked(2); // force off
        cs.evaluator().set_mutate_type_gate_override(1);     // Soft
        run_rebind(cs);
        CHECK(alarm_mirror(cs) == before, "AC2: forced-off workspace raised no alarm");
        CHECK(mtg::production_locked(), "AC2: process lock still on after the boundary");
    }

    // -- AC3: the default path (no override) still accounts on the workspace --
    {
        std::println("\n--- AC3: default path accounts on the workspace mirror ---");
        mtg::set_mode(mtg::MutateTypeGate::Soft);
        mtg::set_production_locked(true);
        CompilerService cs;
        install(cs);
        const auto before = alarm_mirror(cs);
        run_rebind(cs);
        CHECK(alarm_mirror(cs) >= before + 1, "AC3: no-override workspace recorded the alarm");
    }

    // -- AC4: process state fully restored, workspace state readable --
    {
        std::println("\n--- AC4: process state restored, workspace state readable ---");
        mtg::set_mode(mtg::MutateTypeGate::Soft);
        mtg::set_production_locked(false);
        mtg::set_soft_override_allowed(false);
        CompilerService cs;
        install(cs);
        cs.evaluator().set_mutate_gate_production_locked(1);
        cs.evaluator().set_mutate_gate_soft_override_allowed(2);
        run_rebind(cs);
        CHECK(!mtg::production_locked(), "AC4: process lock restored");
        CHECK(!mtg::allow_soft_override(), "AC4: process soft-override restored");
        CHECK(mtg::mode() == mtg::MutateTypeGate::Soft, "AC4: process mode restored");
        CHECK(cs.evaluator().mutate_gate_production_locked() == 1, "AC4: lock state readable");
        CHECK(cs.evaluator().mutate_gate_soft_override_allowed() == 2,
              "AC4: soft-override state readable");
    }

    // -- AC5: query surface --
    {
        std::println("\n--- AC5: query:type-incremental-fidelity-stats keys ---");
        mtg::set_production_locked(false);
        CompilerService cs;
        install(cs);
        CHECK(href(cs, "mutate-gate-per-eval-lock-wired") == 1, "AC5: per-eval lock key");
        CHECK(href(cs, "schema-5879-per-eval") == 5879, "AC5: schema key");
        CHECK(href(cs, "signature-mutate-gate-per-eval-lock-wired-compat") == 5879,
              "AC5: issue key");
        CHECK(href(cs, "mutate_type_gate_soft_in_production_alarm_total") >= 0,
              "AC5: per-instance alarm mirror key");
    }

    // -- AC6: a workspace's gate never leaks into another thread's view --
    {
        std::println("\n--- AC6: concurrent workspace does not re-gate this thread ---");
        mtg::set_mode(mtg::MutateTypeGate::Soft);
        mtg::set_production_locked(false);
        mtg::set_soft_override_allowed(false);
        CompilerService cs;
        install(cs);
        cs.evaluator().set_mutate_type_gate_override(2);     // Hard
        cs.evaluator().set_mutate_gate_production_locked(1); // locked
        std::atomic<bool> done{false};
        std::thread worker([&] {
            for (int i = 0; i < 40; ++i)
                run_rebind(cs);
            done.store(true, std::memory_order_release);
        });
        bool saw_hard = false;
        bool saw_locked = false;
        while (!done.load(std::memory_order_acquire)) {
            if (mtg::mode() != mtg::MutateTypeGate::Soft)
                saw_hard = true;
            if (mtg::production_locked())
                saw_locked = true;
        }
        worker.join();
        CHECK(!saw_hard, "AC6: another thread never observed the workspace's Hard mode");
        CHECK(!saw_locked, "AC6: another thread never observed the workspace's lock");
        CHECK(mtg::mode() == mtg::MutateTypeGate::Soft, "AC6: process mode untouched");
        CHECK(!mtg::production_locked(), "AC6: process lock untouched");
    }

    std::println("\n=== #5879 per-eval lock: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutate_gate_per_eval_lock();
}
#endif
