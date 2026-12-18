// @category: unit
// @reason: Issue #6069 — verify O(1) linear invariant audit fast-path when no
// linear ownership state exists, exact detection once linear Moved state is
// injected, and concurrent sharded hash-set! / hash-ref correctness.

#include "test_harness.hpp"
#include "compiler/typed_mutation_audit.h"

#include <array>
#include <atomic>
#include <print>
#include <span>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

} // namespace

int main() {
    CompilerService svc;
    auto& ev = svc.evaluator();

    // 1. Before any linear state is written, fast path returns clean without scanning.
    {
        const auto sweep = ev.linear_post_mutate_enforce_all();
        CHECK(sweep.all_safe, "linear_post_mutate_enforce_all clean before linear state");
        aura::compiler::typed_audit::InvariantAuditResult res{};
        const bool escaped = ev.hard_block_cross_batch_linear_escape(res);
        CHECK(!escaped, "hard_block_cross_batch_linear_escape clean before linear state");
        CHECK(!res.cross_batch_linear_escape, "no cross_batch_linear_escape flag before linear");
    }

    // 2. Multi-threaded sharded hash-set! + hash-ref across 8 distinct tables
    //    (each growing past load factor 0.7) plus a shared contested table.
    {
        auto hash_set = ev.primitives().lookup("hash-set!");
        auto hash_ref = ev.primitives().lookup("hash-ref");
        CHECK(hash_set.has_value() && hash_ref.has_value(), "hash-set! and hash-ref registered");

        std::vector<EvalValue> tables;
        for (int t = 0; t < 8; ++t) {
            auto h = svc.eval("(hash)");
            CHECK(h.has_value() && is_hash(*h), "make-hash succeeds");
            tables.push_back(*h);
        }
        auto shared_h = svc.eval("(hash)");
        CHECK(shared_h.has_value() && is_hash(*shared_h), "shared make-hash succeeds");

        std::atomic<int> ok_threads{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t]() {
                constexpr int kN = 128;
                const EvalValue h = tables[static_cast<std::size_t>(t)];
                for (int i = 0; i < kN; ++i) {
                    const std::array<EvalValue, 3> sargs{h, make_int(i), make_int(i * 3 + t)};
                    (void)(*hash_set)(std::span<const EvalValue>(sargs));
                    const std::array<EvalValue, 3> sh_args{*shared_h, make_int(t * 1000 + i),
                                                           make_int(i)};
                    (void)(*hash_set)(std::span<const EvalValue>(sh_args));
                }
                bool all_ok = true;
                for (int i = 0; i < kN; ++i) {
                    const std::array<EvalValue, 3> rargs{h, make_int(i), make_int(-1)};
                    const EvalValue v = (*hash_ref)(std::span<const EvalValue>(rargs));
                    if (!is_int(v) || as_int(v) != i * 3 + t)
                        all_ok = false;
                }
                if (all_ok)
                    ok_threads.fetch_add(1, std::memory_order_relaxed);
            });
        }
        for (auto& w : workers)
            w.join();
        CHECK(ok_threads.load() == 8,
              "all 8 worker threads passed concurrent sharded hash-set!/hash-ref");
    }

    // 3. Injecting a Moved linear root must immediately arm the full audit path
    //    and report the escape (zero semantic weakening).
    {
        ev.inject_cross_batch_linear_escape_for_test();
        aura::compiler::typed_audit::InvariantAuditResult res{};
        const bool escaped = ev.hard_block_cross_batch_linear_escape(res);
        CHECK(escaped, "hard_block_cross_batch_linear_escape catches injected Moved root");
        CHECK(res.cross_batch_linear_escape, "cross_batch_linear_escape flag set on Moved root");
    }

    svc.quiesce_background_workers();
    std::println("test_mutation_audit_fastpath: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
