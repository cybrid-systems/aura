// @category: unit
// @reason: Issue #6163 — lock-free PairTlab fast path, TLS node/context cache
// across evaluator lifetimes, and multi-fiber pair allocation correctness.

#include "test_harness.hpp"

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

std::int64_t eval_int(CompilerService& cs, std::string_view src) {
    auto r = cs.eval(src);
    CHECK(r.has_value(), "eval result exists");
    CHECK(r && is_int(*r), "eval result is int");
    return (r && is_int(*r)) ? as_int(*r) : -1;
}
} // namespace

int main() {
    // Exercise TLS fast-cache refresh/teardown across several evaluators on one
    // thread (detached nodes must not be reused after a reset).
    for (int round = 0; round < 6; ++round) {
        CompilerService cs;
        const auto n = eval_int(cs, "(let loop ((i 0) (acc (quote ())))"
                                    "  (if (< i 20000) (loop (+ i 1) (cons i acc)) (length acc)))");
        CHECK(n == 20000, "6163: TLAB fast path preserves TLAB-built list length");
        const auto hits = eval_int(cs, "(hash-ref (engine:metrics \"query:gc-pause-stats\") "
                                       "\"gc-tlab-hits\" 0)");
        CHECK(hits > 0, "6163: PairTlab fast path records hits");
    }

    // Multi-fiber pair allocation and drain: exact lengths/heads, positive TLAB
    // hits/refills, and clean shutdown.
    {
        CompilerService cs;
        const auto got = eval_int(cs, R"(
            (define (worker seed)
              (let ((i 0) (xs (quote ())))
                (while (< i 20000)
                  (set! xs (cons (+ i seed) xs))
                  (set! i (+ i 1)))
                (+ (length xs) (car xs))))
            (define fs
              (let loop ((k 0) (out (list)))
                (if (>= k 8) out
                    (loop (+ k 1)
                          (cons (fiber:spawn (lambda () (worker k))) out)))))
            (let loop ((xs fs) (sum 0))
              (if (null? xs) sum
                  (loop (cdr xs) (+ sum (fiber:join (car xs)))))))");
        CHECK(got == 320020, "6163: 8 fiber TLAB allocations preserve exact sums");
        const auto hits = eval_int(cs, "(hash-ref (engine:metrics \"query:gc-pause-stats\") "
                                       "\"gc-tlab-hits\" 0)");
        const auto refills = eval_int(cs, "(hash-ref (engine:metrics \"query:gc-pause-stats\") "
                                          "\"gc-tlab-refills\" 0)");
        CHECK(hits > 0, "6163: multi-fiber hits recorded");
        CHECK(refills > 0, "6163: multi-fiber refills recorded");
        cs.quiesce_background_workers();
    }

    std::println("test_pair_tlab_lockfree_6163: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
