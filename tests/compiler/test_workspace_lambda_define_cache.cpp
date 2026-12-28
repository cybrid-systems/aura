// @category: unit
// @reason: Issue #6299 — is_workspace_lambda_define caches a complete name
// set per workspace epoch so tw_tier_binding_ok cannot O(n)-scan the flat
// AST on every closure apply (seed HTTP livelock).
//
// Workspace population must go through (set-code ...): bare svc.eval of a
// multi-form Begin does not install workspace_flat_ (only a single Define
// root does, and only when workspace is still null).

#include "test_harness.hpp"

#include <chrono>
#include <cstdint>
#include <print>
#include <string>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

std::string set_code_cmd(std::string_view inner) {
    std::string out;
    out.reserve(inner.size() + 16);
    out += "(set-code \"";
    out += inner;
    out += "\")";
    return out;
}

} // namespace

int main() {
    CompilerService svc;

    std::string inner;
    inner.reserve(64 * 1024);
    constexpr int kDefs = 256;
    for (int i = 0; i < kDefs; ++i) {
        inner += "(define (wl";
        inner += std::to_string(i);
        inner += " x) (+ x ";
        inner += std::to_string(i);
        inner += "))";
        inner.push_back(' ');
    }
    auto def = svc.eval(set_code_cmd(inner));
    CHECK(def.has_value(), "bulk workspace lambda defines via set-code succeed");

    const auto rebuilds0 = svc.ws_lambda_define_cache_rebuilds_for_test();

    CHECK(svc.is_workspace_lambda_define("wl0"), "wl0 is a workspace lambda");
    CHECK(svc.is_workspace_lambda_define("wl255"), "wl255 is a workspace lambda");
    CHECK(!svc.is_workspace_lambda_define("missing-name"), "missing name is false");
    CHECK(!svc.is_workspace_lambda_define("cons"), "primitive name is not a workspace lambda");

    const auto rebuilds1 = svc.ws_lambda_define_cache_rebuilds_for_test();
    CHECK(rebuilds1 >= rebuilds0 + 1, "first probes trigger at least one rebuild");

    const auto t0 = std::chrono::steady_clock::now();
    for (int n = 0; n < 20000; ++n) {
        const auto name = "wl" + std::to_string(n % kDefs);
        if (!svc.is_workspace_lambda_define(name)) {
            CHECK(false, "cached positive lookup");
            break;
        }
        if (svc.is_workspace_lambda_define("nope")) {
            CHECK(false, "cached negative lookup");
            break;
        }
    }
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    const auto rebuilds2 = svc.ws_lambda_define_cache_rebuilds_for_test();
    CHECK(rebuilds2 == rebuilds1, "hot probes do not rebuild the cache");
    CHECK(ms < 500, "20000 cached probes finish under 500ms");

    // Sugar redefine + explicit (define f (lambda ...)) in one set-code.
    auto reb = svc.eval(set_code_cmd(
        "(define (wl0 x) (+ x 1000)) (define wl-new (lambda (x) x)) (define (wl-sugar y) y)"));
    CHECK(reb.has_value(), "redefine / add workspace lambdas via set-code succeeds");
    CHECK(svc.is_workspace_lambda_define("wl0"), "wl0 still a workspace lambda after redefine");
    CHECK(svc.is_workspace_lambda_define("wl-new"), "wl-new explicit lambda is a workspace lambda");
    CHECK(svc.is_workspace_lambda_define("wl-sugar"),
          "wl-sugar define-sugar is a workspace lambda");
    CHECK(!svc.is_workspace_lambda_define("wl255"),
          "removed wl255 is no longer a workspace lambda");
    CHECK(svc.ws_lambda_define_cache_rebuilds_for_test() >= rebuilds2 + 1,
          "workspace change forces a rebuild");

    // eval-current / call through workspace after set-code.
    auto r1 = svc.eval("(begin (eval-current) (wl0 7))");
    CHECK(r1.has_value() && is_int(*r1) && as_int(*r1) == 1007, "wl0 returns 1007");
    auto r2 = svc.eval("(wl-new 3)");
    CHECK(r2.has_value() && is_int(*r2) && as_int(*r2) == 3, "wl-new returns 3");
    auto r3 = svc.eval("(wl-sugar 9)");
    CHECK(r3.has_value() && is_int(*r3) && as_int(*r3) == 9, "wl-sugar returns 9");

    svc.quiesce_background_workers();

    std::println("test_workspace_lambda_define_cache_6299: {}/{} passed", g_passed,
                 g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
