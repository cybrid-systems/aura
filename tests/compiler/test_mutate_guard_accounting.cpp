// @category: unit
// @reason: Review 2026-12-10 — Guard enter/exit bookkeeping. Two refusals used
// to leave state behind: a mutate refused because (eval-current) holds a
// shared pin still charged one mutation-quota unit (the used counter is
// monotone, nothing refunds it), and every on-fiber boundary decremented a
// TLS depth slot it never incremented (the fiber's mutation stack is the
// on-fiber SSOT), leaving the slot negative.

#include "core/gc_hooks.h"
#include "test_harness.hpp"

#include <cstdint>
#include <format>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
// The Evaluator type is module-internal; name it through the accessor.
using EvalT = std::remove_reference_t<decltype(std::declval<CompilerService&>().evaluator())>;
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
    const std::string src = "(define g (lambda (x) (+ x 1)))\n";
    CHECK(cs.eval("(set-code \"" + lisp_literal(src) + "\")").has_value(), "AC0: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current");
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: typecheck");
}

static std::uint64_t quota_used(CompilerService& cs) {
    return cs.evaluator().mutation_quota_used();
}

static int run_test_mutate_guard_accounting() {
    std::println("=== Review 2026-12-10: Guard enter/exit bookkeeping ===");

    // -- AC1: a refused entry does not consume a quota unit --
    {
        std::println("\n--- AC1: shared-pin refusal refunds the quota charge ---");
        CompilerService cs;
        install(cs);
        cs.evaluator().reset_mutation_quota_used();
        cs.evaluator().set_resource_quota_mutations(5);
        EvalT::note_eval_current_shared_enter();
        auto r = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 2))\" \"t\")");
        EvalT::note_eval_current_shared_exit();
        CHECK(quota_used(cs) == 0,
              std::format("AC1: refused entry left the quota at {} (want 0)", quota_used(cs)));
        // The refusal is real: the mutate did not go through.
        const bool refused = !(r && is_bool(*r) && as_bool(*r));
        CHECK(refused, "AC1: the mutate was refused under the shared pin");
        // And the budget is still fully available afterwards.
        auto ok = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 3))\" \"t\")");
        CHECK(ok.has_value(), "AC1: a later mutate still runs");
        // One rebind may open more than one boundary (set-body + eval), so the
        // charge is "at least one, inside the budget", not an exact count.
        CHECK(quota_used(cs) >= 1 && quota_used(cs) <= 5,
              std::format("AC1: the real mutate charged within budget (got {})", quota_used(cs)));
        cs.evaluator().set_resource_quota_mutations(0);
    }

    // -- AC2: the budget still refuses a real mutation past the limit --
    {
        std::println("\n--- AC2: a real mutate past the limit is still refused ---");
        CompilerService cs;
        install(cs);
        cs.evaluator().reset_mutation_quota_used();
        cs.evaluator().set_resource_quota_mutations(1);
        auto first = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 1))\" \"t\")");
        CHECK(first.has_value(), "AC2: first mutate within budget");
        CHECK(quota_used(cs) == 1, "AC2: one unit charged");
        auto second = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 2))\" \"t\")");
        CHECK(!(second && is_bool(*second) && as_bool(*second)),
              "AC2: the over-budget mutate is refused");
        CHECK(quota_used(cs) == 1, "AC2: a refused charge never happened (still 1)");
        cs.evaluator().set_resource_quota_mutations(0);
    }

    // -- AC3: an on-fiber boundary leaves the host depth slot untouched --
    {
        std::println("\n--- AC3: fiber boundary does not corrupt the host depth slot ---");
        CompilerService cs;
        install(cs);
        cs.evaluator().reset_mutation_quota_used();
        auto r = cs.eval("(fiber:join (fiber:spawn (lambda () "
                         "(mutate :rebind \"g\" \"(lambda (x) (+ x 4))\" \"t\"))))");
        CHECK(r.has_value(), "AC3: the fiber body ran");
        CHECK(cs.evaluator().mutation_boundary_depth_slot_value(0) == 0,
              std::format("AC3: host depth slot stayed 0 (got {})",
                          cs.evaluator().mutation_boundary_depth_slot_value(0)));
        CHECK(!cs.evaluator().any_active_mutation_boundary(),
              "AC3: no boundary left active after the fiber joined");
        // A host mutation right after still enters as an outermost boundary.
        auto host = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 5))\" \"t\")");
        CHECK(host.has_value(), "AC3: the host mutate still runs afterwards");
        CHECK(cs.evaluator().mutation_boundary_depth_slot_value(0) == 0,
              "AC3: host depth slot back to 0 after its own boundary");
    }

    // -- AC4: the process-wide MutationHold defer is balanced again --
    {
        std::println("\n--- AC4: MutationHold defer depth returns to 0 ---");
        CompilerService cs;
        install(cs);
        CHECK(aura::gc_hooks::mutation_hold_defer_depth() == 0,
              "AC4: no stray MutationHold defer before the boundary");
        auto r = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 6))\" \"t\")");
        CHECK(r.has_value(), "AC4: the mutate ran");
        CHECK(aura::gc_hooks::mutation_hold_defer_depth() == 0,
              std::format("AC4: defer depth back to 0 after a boundary (got {})",
                          aura::gc_hooks::mutation_hold_defer_depth()));
        CHECK(!aura::gc_hooks::should_defer_destructive_gc() ||
                  aura::gc_hooks::defer_reasons_snapshot() !=
                      static_cast<std::uint32_t>(aura::gc_hooks::GcDeferReason::MutationHold),
              "AC4: the MutationHold bit is not left armed");
    }

    std::println("\n=== guard accounting: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutate_guard_accounting();
}
#endif
