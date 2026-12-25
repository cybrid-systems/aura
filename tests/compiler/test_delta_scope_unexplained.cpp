// @category: issue
// @reason: Issue #5878 — an out-of-scope TypeError that is NOT explained by
// the pre-mutation baseline means the delta scope under-marked a dependent.
// It now bumps a dedicated counter and fails closed under production defaults
// instead of being silently dropped.

#include "test_harness.hpp"
#include "compiler/mutate_type_gate.hh"

#include <cstdint>
#include <format>
#include <print>
#include <string>
#include <string_view>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_int;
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

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static int run_test_delta_scope_unexplained() {
    std::println("=== Issue #5878: unexplained out-of-scope TypeError counter ===");
    aura::compiler::mutate_type_gate::set_mode(
        aura::compiler::mutate_type_gate::MutateTypeGate::Hard);

    CompilerService cs;
    {
        std::string src = "(define g (lambda (x) (+ x 1)))\n";
        for (int i = 0; i < 50; ++i) {
            src += "(define c" + std::to_string(i) + " (lambda (x) (+ (g x) " + std::to_string(i) +
                   ")))\n";
        }
        CHECK(cs.eval("(set-code \"" + lisp_literal(src) + "\")").has_value(), "AC0: set-code");
        CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current");
        CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: warm typecheck");
    }

    // -- AC1: a clean body rebind does not trip the counter --
    {
        std::println("\n--- AC1: no false positive on a clean rebind ---");
        const auto before = href(cs, "unexplained-out-of-scope-typeerror-total");
        CHECK(before >= 0, "AC1: counter readable");
        CHECK(cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 2))\" \"t\")").has_value(),
              "AC1: rebind committed");
        const auto after = href(cs, "unexplained-out-of-scope-typeerror-total");
        CHECK(after == before,
              std::format("AC1: no unexplained drop (before={} after={})", before, after));
    }

    // -- AC2: an in-scope type error is rejected and is not counted as
    //         unexplained (it was never dropped) --
    {
        std::println("\n--- AC2: in-scope error still rejects, counter stays ---");
        const auto before = href(cs, "unexplained-out-of-scope-typeerror-total");
        auto rej = cs.eval(
            "(let ((m (mutate :rebind \"g\" \"(lambda (x) (string-append \\\"s\\\" x))\" \"t\")))"
            "  (pair? m))");
        CHECK(rej && is_bool(*rej) && as_bool(*rej), "AC2: bad rebind reported");
        const auto after = href(cs, "unexplained-out-of-scope-typeerror-total");
        CHECK(after == before, "AC2: in-scope rejects are not unexplained drops");
    }

    // -- AC3: query surface --
    {
        std::println("\n--- AC3: schema-delta-scope-unexplained-wired-compat query keys ---");
        CHECK(href(cs, "schema-delta-scope-unexplained-wired-compat") == 5878,
              "AC3: schema-delta-scope-unexplained-wired-compat");
        CHECK(href(cs, "signature-delta-scope-unexplained-wired-compat") == 5878,
              "AC3: signature-delta-scope-unexplained-wired-compat");
        CHECK(href(cs, "delta-scope-unexplained-wired") == 1, "AC3: wired");
        CHECK(href(cs, "unexplained-out-of-scope-typeerror-total") >= 0, "AC3: counter present");
    }

    std::println("\n=== #5878 delta-scope unexplained: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_delta_scope_unexplained();
}
#endif
