// @category: unit
// @reason: Issue #6137 - caches and meters parked in thread_local state must be
// bound to the owning Evaluator/context. A worker thread reused across
// CompilerService instances (or a fresh FlatAST reusing an old address) must
// not replay another Evaluator's FastISite/TwMeta/closure cache or flush a
// destroyed Evaluator's pending meter.
//
// Covers:
// - ContextLocal<T> resets on owner generation changes and retains on match
// - sequential Evaluators on the same thread produce their own values
// - a worker thread reused across services produces per-service values
// - same-shaped programs with different constants do not cross-contaminate
#include "test_harness.hpp"

#include "compiler/context_local.hh"

#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <thread>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

std::int64_t eval_loop(CompilerService& cs, std::int64_t base) {
    const std::string src =
        std::format("(let loop ((i 0) (s 0)) (if (< i 20) (loop (+ i 1) (+ s {})) s))", base);
    auto r = cs.eval(src);
    if (!r.has_value() || !is_int(*r))
        return std::numeric_limits<std::int64_t>::min();
    return as_int(*r);
}

void ac1_context_local_owner_reset() {
    std::println("\n--- #6137 AC1: ContextLocal owner generation ---");
    struct State {
        int value = 0;
    };
    aura::compiler::ContextLocal<State> local;
    auto& a = local.get(11);
    a.value = 42;
    CHECK(local.get(11).value == 42, "same owner keeps cached state");
    auto& b = local.get(12);
    CHECK(b.value == 0, "new owner resets cached state");
    b.value = 7;
    CHECK(local.try_get(11) == nullptr, "old owner cannot read new state");
    CHECK(local.get(11).value == 0, "switching back resets again");
}

void ac2_sequential_services_same_thread() {
    std::println("\n--- #6137 AC2: sequential services on one thread ---");
    for (int round = 0; round < 8; ++round) {
        const std::int64_t base = (round % 2 == 0) ? 1 : 7;
        auto cs = std::make_unique<CompilerService>();
        const auto got = eval_loop(*cs, base);
        CHECK(got == base * 20, std::format("round {} base {} => {}", round, base, got));
    }
}

void ac3_worker_thread_reuse() {
    std::println("\n--- #6137 AC3: worker thread reused across services ---");
    std::thread worker([] {
        for (int round = 0; round < 6; ++round) {
            const std::int64_t base = (round % 3 == 0) ? 5 : 9;
            auto cs = std::make_unique<CompilerService>();
            const auto got = eval_loop(*cs, base);
            CHECK(got == base * 20, std::format("worker round {} base {} => {}", round, base, got));
        }
    });
    worker.join();
}

void ac4_interleaved_services_same_thread() {
    std::println("\n--- #6137 AC4: interleaved services keep their own program state ---");
    auto a = std::make_unique<CompilerService>();
    auto b = std::make_unique<CompilerService>();
    CHECK(eval_loop(*a, 2) == 40, "service A base 2");
    CHECK(eval_loop(*b, 3) == 60, "service B base 3");
    CHECK(eval_loop(*a, 4) == 80, "service A base 4 after B");
    CHECK(eval_loop(*b, 6) == 120, "service B base 6 after A");
}

} // namespace

int main() {
    std::println("=== #6137: TLS context isolation ===");
    ac1_context_local_owner_reset();
    ac2_sequential_services_same_thread();
    ac3_worker_thread_reuse();
    ac4_interleaved_services_same_thread();
    std::println("\n=== #6137 results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}
