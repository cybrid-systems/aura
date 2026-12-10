// @category: issue
// @reason: Issue #5879 — the mutate type gate was process-global. A per-
// Evaluator override now applies to that workspace's post-mutate typecheck
// and restores the process mode, so two workspaces can differ.

#include "test_harness.hpp"
#include "compiler/mutate_type_gate.hh"

#include <cstdint>
#include <format>
#include <print>
#include <string>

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

// #t when the mutate did NOT come back as (mutation-failed ...).
static bool mutate_committed(CompilerService& cs, std::string_view body) {
    auto r = cs.eval(std::format("(let ((m (mutate :rebind \"g\" \"{}\" \"t\")))"
                                 "  (not (and (pair? m) (equal? (car m) \"mutation-failed\"))))",
                                 body));
    return r && is_bool(*r) && as_bool(*r);
}

static int run_test_mutate_gate_override() {
    std::println("=== Issue #5879: per-Evaluator mutate type gate override ===");
    aura::compiler::mutate_type_gate::set_mode(
        aura::compiler::mutate_type_gate::MutateTypeGate::Soft);

    // -- AC1: process Soft (light rebind path) commits an ill-typed body --
    {
        std::println("\n--- AC1: process Soft commits the small rebind ---");
        CompilerService cs;
        install(cs);
        CHECK(mutate_committed(cs, "(lambda (x) (string-append \\\"s\\\" x))"),
              "AC1: Soft light path commits (historical behaviour)");
    }

    // -- AC2: per-Evaluator Hard override rejects the same body --
    {
        std::println("\n--- AC2: per-Evaluator Hard override rejects ---");
        CompilerService cs2;
        install(cs2);
        cs2.evaluator().set_mutate_type_gate_override(2); // Hard
        CHECK(!mutate_committed(cs2, "(lambda (x) (string-append \\\"s\\\" x))"),
              "AC2: Hard override rejects the ill-typed rebind");
        CHECK(cs2.evaluator().mutate_type_gate_override() == 2, "AC2: override readable");
    }

    // -- AC3: the override does not leak into the process mode --
    {
        std::println("\n--- AC3: process mode restored after the boundary ---");
        CHECK(aura::compiler::mutate_type_gate::mode() ==
                  aura::compiler::mutate_type_gate::MutateTypeGate::Soft,
              "AC3: process mode still Soft after an override boundary");
    }

    std::println("\n=== #5879 gate override: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutate_gate_override();
}
#endif
