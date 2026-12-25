// @category: issue
// @reason: Issue #5877 — Hard-gate full re-infer after the selective pass is
// skipped for plain body mutations whose SOLVED selective delta needs no
// second whole-workspace walk. ADT/match mutations keep the historical full
// infer + exhaustiveness walk (and still hard-reject non-exhaustive matches).
//
//   AC1: body-only same-signature rebind under Hard -> skipped counter grows,
//        after_selective does not, semantics preserved.
//   AC2: a mutation whose body contains a match -> full infer runs.
//   AC3: non-exhaustive match rebind still rejected under Hard.
//   AC4: query surface exposes schema-mutate-full-infer-skip-wired-compat.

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

static constexpr int kCallers = 200;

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

static std::int64_t eval_int(CompilerService& cs, const std::string& expr) {
    auto r = cs.eval(expr);
    if (!r || !is_int(*r))
        return -999999;
    return as_int(*r);
}

static int run_test_mutate_full_infer_skip() {
    std::println("=== Issue #5877: Hard full-infer skip for body-only mutates ===");
    aura::compiler::mutate_type_gate::set_mode(
        aura::compiler::mutate_type_gate::MutateTypeGate::Hard);

    {
        // One live CompilerService at a time: a second service is constructed
        // only after this one is destroyed (the evaluator registry is
        // process-global).
        CompilerService cs;
        {
            std::string src = "(define g (lambda (x) (+ x 1)))\n";
            for (int i = 0; i < kCallers; ++i) {
                src += "(define c" + std::to_string(i) + " (lambda (x) (+ (g x) " +
                       std::to_string(i) + ")))\n";
            }
            CHECK(cs.eval("(set-code \"" + lisp_literal(src) + "\")").has_value(), "AC0: set-code");
            CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current");
            CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: warm typecheck");
        }

        // Warm rebind learns the steady-state shape (mirror baseline), then the
        // measured rebind is a plain body change with a SOLVED selective delta.
        CHECK(cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 2))\" \"t\")").has_value(),
              "AC0: warm rebind");

        // -- AC1: body-only rebind skips the Hard full infer --
        {
            std::println("\n--- AC1: body-only rebind skips the full infer ---");
            const auto skipped0 = href(cs, "post-mutate-full-infer-skipped-total");
            const auto after0 = href(cs, "post-mutate-full-infer-after-selective-total");
            CHECK(skipped0 >= 0 && after0 >= 0, "AC1: counters readable");

            CHECK(cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 3))\" \"t\")").has_value(),
                  "AC1: body-only rebind committed");

            const auto skipped_delta = href(cs, "post-mutate-full-infer-skipped-total") - skipped0;
            const auto after_delta =
                href(cs, "post-mutate-full-infer-after-selective-total") - after0;
            std::println("  skipped delta={} after_selective delta={}", skipped_delta, after_delta);
            CHECK(skipped_delta >= 1,
                  std::format("AC1: full infer skipped (delta={})", skipped_delta));
            CHECK(after_delta <= 1,
                  std::format("AC1: no repeated full infer (delta={})", after_delta));
            CHECK(eval_int(cs, "(c199 1)") == 203, "AC1: c199 sees the new body = 203");
        }
    } // service scope

    // -- AC2/AC3: ADT/match mutations keep the full walk and still reject --
    {
        std::println("\n--- AC2/AC3: match-bearing rebind keeps the full infer ---");
        // Fresh service: replacing a 200-define workspace with an ADT one in
        // the same embed evaluator is not the shape under test.
        CompilerService cs2;
        const std::string adt_src = "(datatype (T) (A) (B))\n"
                                    "(define (pick x) (match x (A 1) (B 2)))\n"
                                    "(define probe (pick (A)))\n";
        CHECK(cs2.eval("(set-code \"" + lisp_literal(adt_src) + "\")").has_value(),
              "AC2: ADT workspace installed");
        CHECK(cs2.eval("(eval-current)").has_value(), "AC2: eval ADT workspace");
        CHECK(cs2.eval("(typecheck-current)").has_value(), "AC2: warm ADT typecheck");

        const auto after0 = href(cs2, "post-mutate-full-infer-after-selective-total");
        auto rej =
            cs2.eval("(let ((m (mutate :rebind \"pick\" \"(lambda (x) (match x (A 1)))\" \"t\")))"
                     "  (and (pair? m) (equal? (car m) \"mutation-failed\")))");
        const auto after_delta = href(cs2, "post-mutate-full-infer-after-selective-total") - after0;
        std::println("  after_selective delta={}", after_delta);
        CHECK(after_delta >= 1, std::format("AC2: full infer ran for ADT (delta={})", after_delta));
        CHECK(rej && is_bool(*rej) && as_bool(*rej),
              "AC3: non-exhaustive match rebind still rejected");
    }

    // -- AC4: query surface --
    {
        CompilerService cs;
        std::println("\n--- AC4: schema-mutate-full-infer-skip-wired-compat query keys ---");
        CHECK(href(cs, "schema-mutate-full-infer-skip-wired-compat") == 5877,
              "AC4: schema-mutate-full-infer-skip-wired-compat");
        CHECK(href(cs, "signature-mutate-full-infer-skip-wired-compat") == 5877,
              "AC4: signature-mutate-full-infer-skip-wired-compat");
        CHECK(href(cs, "mutate-full-infer-skip-wired") == 1, "AC4: wired");
        CHECK(href(cs, "post-mutate-full-infer-skipped-total") >= 0, "AC4: skipped counter");
        CHECK(href(cs, "post-mutate-full-infer-after-selective-total") >= 0, "AC4: after counter");
    }

    std::println("\n=== #5877 full-infer skip: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_mutate_full_infer_skip();
}
#endif
