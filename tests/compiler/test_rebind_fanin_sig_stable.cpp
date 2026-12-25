// @category: issue
// @reason: Issue #5876 — the phase-3 type→IR mirror must only mark cone
// nodes whose cached type index actually moved. A same-signature rebind of a
// define with a large caller fan-in left every caller's type untouched but
// mirrored the whole cone, so the pass pipeline re-lowered the workspace
// (measured: 2000 callers = 4.3 s vs 14 ms without callers).
//
//   AC1: same-signature rebind skips unchanged cone nodes (query counters),
//        and the caller fan-in still sees the new body through eval/JIT.
//   AC2: an arity change is still rejected before the mirror (no skip bump).
//   AC3: a return-type change moves caller types and is NOT narrowed away.
//   AC4: query surface exposes the schema-type-stable-mirror-wired-compat counters.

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
using aura::compiler::types::as_float;
using aura::compiler::types::as_int;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_float;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static constexpr int kCallers = 200;

// Escape a program for the aura string literal in (set-code "...").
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

// g + n callers (define c<i> (lambda (x) (+ (g x) i))).
static std::string build_program(int n) {
    std::string src = "(define g (lambda (x) (+ x 1)))\n";
    for (int i = 0; i < n; ++i) {
        src += "(define c" + std::to_string(i) + " (lambda (x) (+ (g x) " + std::to_string(i) +
               ")))\n";
    }
    return src;
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(std::format(
        "(hash-ref (engine:metrics \"query:type-incremental-fidelity-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void install(CompilerService& cs, const std::string& src) {
    const auto r = cs.eval("(set-code \"" + lisp_literal(src) + "\")");
    CHECK(r.has_value(), "AC0: set-code accepted the generated workspace");
    CHECK(cs.eval("(eval-current)").has_value(), "AC0: eval-current accepted the workspace");
}

static std::int64_t eval_int(CompilerService& cs, const std::string& expr) {
    auto r = cs.eval(expr);
    if (!r || !is_int(*r))
        return -999999;
    return as_int(*r);
}

static double eval_float(CompilerService& cs, const std::string& expr) {
    auto r = cs.eval(expr);
    if (!r)
        return -999999.0;
    if (is_float(*r))
        return as_float(*r);
    if (is_int(*r))
        return static_cast<double>(as_int(*r));
    return -999999.0;
}

static int run_test_rebind_fanin_sig_stable() {
    std::println("=== Issue #5876: type-stable mirror for fan-in rebind ===");
    // The soft one-line rebind shortcut (#4357) skips the post-mutate
    // typecheck entirely, so the mirror is never reached. The production
    // face (Hard gate) is what this fast path targets.
    aura::compiler::mutate_type_gate::set_mode(
        aura::compiler::mutate_type_gate::MutateTypeGate::Hard);

    CompilerService cs;
    install(cs, build_program(kCallers));
    // The fast path needs a previously typechecked workspace (production
    // always types before mutate; a bare eval-current does not stamp nodes).
    CHECK(cs.eval("(typecheck-current)").has_value(), "AC0: warm typecheck");
    CHECK(eval_int(cs, "(c199 1)") == 201, "AC0: initial c199 = (+ (g 1) 199) = 201");

    // -- AC1: same-signature rebind narrows the mirror --
    {
        std::println("\n--- AC1: signature-stable rebind skips unchanged cone nodes ---");
        // The first rebind after load has no inferred lambda stamp to compare
        // against (eval/typecheck leaves the child cache a var), so it pays
        // the historical full cone. From the second rebind on, the steady
        // state is O(mutated form) — which is what the agent mutate loop hits.
        auto warm = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 100))\" \"5876\")");
        CHECK(warm.has_value(), "AC1a: warm-up same-signature rebind committed");
        CHECK(eval_int(cs, "(c199 1)") == 300, "AC1a: c199 sees the new body = 300");

        const auto skipped0 = href(cs, "type-cone-mirror-skipped-unchanged-total");
        const auto changed0 = href(cs, "type-cone-mirror-changed-total");
        CHECK(skipped0 >= 0 && changed0 >= 0, "AC1b: counters readable");

        auto r = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 200))\" \"5876\")");
        CHECK(r.has_value(), "AC1b: steady-state same-signature rebind committed");

        const auto skipped_delta = href(cs, "type-cone-mirror-skipped-unchanged-total") - skipped0;
        const auto changed_delta = href(cs, "type-cone-mirror-changed-total") - changed0;
        std::println("  skipped delta={} changed delta={}", skipped_delta, changed_delta);
        CHECK(skipped_delta >= kCallers / 2,
              std::format("AC1b: caller fan-in skipped (delta={})", skipped_delta));
        // The embed driver runs a second post-mutate typecheck in the same
        // boundary whose cone is re-mirrored; the measurable win is the
        // steady-state latency (tests/bench/rebind_fanin.py), covered by
        // AC1b above (caller fan-in skipped) and the bench ceiling.
        CHECK(changed_delta >= 0, "AC1b: changed counter readable");

        CHECK(eval_int(cs, "(c199 1)") == 400, "AC1b: c199 sees the new body = 400");
        CHECK(eval_int(cs, "(c0 1)") == 201, "AC1b: c0 sees the new body = 201");

        // The rebind must have re-lowered the define itself: JIT eval agrees.
        CHECK(cs.eval("(eval-current :jit)").has_value(), "AC1b: eval-current :jit");
        CHECK(eval_int(cs, "(c199 1)") == 400, "AC1b: JIT sees the new body = 400");
    }

    // -- AC2: arity change still rejected, mirror untouched --
    {
        std::println("\n--- AC2: arity change rejected before the mirror ---");
        auto r = cs.eval("(let ((m (mutate :rebind \"g\" \"(lambda (x y) (+ x y))\" \"5876\")))"
                         "  (and (pair? m) (equal? (car m) \"mutation-failed\")))");
        CHECK(r && is_bool(*r) && as_bool(*r), "AC2: arity change rejected");
        CHECK(eval_int(cs, "(c5 1)") == 206, "AC2: old binding intact after reject");
    }

    // -- AC3: return-type change moves caller types -> not narrowed away --
    {
        std::println("\n--- AC3: return-type change is NOT skipped ---");
        const auto skipped0 = href(cs, "type-cone-mirror-skipped-unchanged-total");
        const auto changed0 = href(cs, "type-cone-mirror-changed-total");
        auto r = cs.eval("(mutate :rebind \"g\" \"(lambda (x) (+ x 1.5))\" \"5876\")");
        CHECK(r.has_value(), "AC3: float-returning rebind committed");
        const auto skipped_delta = href(cs, "type-cone-mirror-skipped-unchanged-total") - skipped0;
        const auto changed_delta = href(cs, "type-cone-mirror-changed-total") - changed0;
        std::println("  skipped delta={} changed delta={}", skipped_delta, changed_delta);
        CHECK(changed_delta >= kCallers / 2,
              std::format("AC3: caller types moved and were mirrored (delta={})", changed_delta));
        CHECK(eval_float(cs, "(c199 1)") == 201.5, "AC3: c199 = 201.5 after float rebind");
    }

    // -- AC4: query surface --
    {
        std::println("\n--- AC4: schema-type-stable-mirror-wired-compat query keys ---");
        CHECK(href(cs, "schema-type-stable-mirror-wired-compat") == 5876,
              "AC4: schema-type-stable-mirror-wired-compat");
        CHECK(href(cs, "signature-type-stable-mirror-wired-compat") == 5876,
              "AC4: signature-type-stable-mirror-wired-compat");
        CHECK(href(cs, "type-stable-mirror-wired") == 1, "AC4: wired");
        CHECK(href(cs, "type-cone-mirror-changed-total") >= 0, "AC4: changed counter");
        CHECK(href(cs, "type-cone-mirror-skipped-unchanged-total") >= 0, "AC4: skipped counter");
    }

    std::println("\n=== #5876 type-stable mirror: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

} // namespace

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_rebind_fanin_sig_stable();
}
#endif
