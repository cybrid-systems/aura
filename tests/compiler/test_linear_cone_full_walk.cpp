// @category: issue
// @reason: Issue #5880 — a post-mutate cone that carries a linear binding
// now forces the full ownership walk under Hard/Production; the dirty-only
// re-sim cannot see a flow that leaves the cone (closure-captured helper).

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
using aura::compiler::types::as_int;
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

static void install(CompilerService& cs, const std::string& src) {
    CHECK(cs.eval("(set-code \"" + lisp_literal(src) + "\")").has_value(), "AC0: set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current");
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: typecheck");
}

static int run_test_linear_cone_full_walk() {
    std::println("=== Issue #5880: linear cone forces the full ownership walk ===");
    aura::compiler::mutate_type_gate::set_mode(
        aura::compiler::mutate_type_gate::MutateTypeGate::Hard);

    // -- AC1: a linear move in the cone forces the full walk --
    {
        std::println("\n--- AC1: linear cone triggers the full walk ---");
        CompilerService cs;
        install(cs, "(define (h x) (begin (move x) 1))\n(define c (h 1))\n");
        const auto before = href(cs, "linear-cone-full-walk-total");
        CHECK(before >= 0, "AC1: counter readable");
        auto r = cs.eval("(mutate :rebind \"h\" \"(lambda (x) (begin (move x) 2))\" \"t\")");
        CHECK(r.has_value(), "AC1: linear rebind reported");
        const auto after = href(cs, "linear-cone-full-walk-total");
        std::println("  before={} after={}", before, after);
        CHECK(after >= before + 1,
              std::format("AC1: full walk ran (before={} after={})", before, after));
    }

    // -- AC3: query surface --
    {
        std::println("\n--- AC3: schema-linear-cone-full-walk-wired-compat query keys ---");
        CompilerService cs;
        CHECK(href(cs, "schema-linear-cone-full-walk-wired-compat") == 5880,
              "AC3: schema-linear-cone-full-walk-wired-compat");
        CHECK(href(cs, "signature-linear-cone-full-walk-wired-compat") == 5880,
              "AC3: signature-linear-cone-full-walk-wired-compat");
        CHECK(href(cs, "linear-cone-full-walk-wired") == 1, "AC3: wired");
    }

    std::println("\n=== #5880 linear cone full walk: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_linear_cone_full_walk();
}
#endif
