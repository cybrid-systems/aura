// @category: unit
// @reason: Issue #6068 — global Tier JIT ineligible cache shares negative
// judgments across worker threads and invalidates on bind generation change.

#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <print>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

} // namespace

int main() {
    CompilerService svc;

    // 1. Cross-thread global ineligible cache hit & kind isolation
    int fake_flat_a = 0;
    int fake_flat_b = 0;
    const void* flat_a = &fake_flat_a;
    const void* flat_b = &fake_flat_b;

    CHECK(!svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 0), "fresh key is not ineligible");

    svc.record_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 0);
    CHECK(svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 0),
          "recorded key hits on recording thread");
    CHECK(!svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 1),
          "different kind does not collide");
    CHECK(!svc.is_tw_ineligible_for_test_6068(flat_b, 42, 7, 1, 0),
          "different flat does not collide");
    CHECK(!svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 2, 0),
          "advanced bind generation invalidates old entry");

    // 2. Multiple worker threads concurrently read & populate their TLS L1 cache
    std::atomic<int> hits{0};
    std::atomic<int> misses_on_new_gen{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < 100; ++i) {
                if (svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 0))
                    hits.fetch_add(1, std::memory_order_relaxed);
                if (!svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 2, 0))
                    misses_on_new_gen.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& w : workers)
        w.join();
    CHECK(hits.load() == 800, "all 8 worker threads hit shared ineligible cache");
    CHECK(misses_on_new_gen.load() == 800, "all 8 worker threads miss on advanced generation");

    // 3. Recording on new generation clears stale entries and keeps new entry live
    svc.record_tw_ineligible_for_test_6068(flat_a, 99, 8, 2, 1);
    CHECK(svc.is_tw_ineligible_for_test_6068(flat_a, 99, 8, 2, 1), "new generation key is cached");
    bool fresh_thread_saw_stale = true;
    std::thread check_evict([&]() {
        fresh_thread_saw_stale = svc.is_tw_ineligible_for_test_6068(flat_a, 42, 7, 1, 0);
    });
    check_evict.join();
    CHECK(!fresh_thread_saw_stale, "stale generation entry was evicted from global cache");

    // 4. End-to-end eval sanity: define -> call -> redefine -> call
    auto r0 = svc.eval("(define (inelig-fn x) (let ((f (lambda (y) (+ y 1)))) (f x)))");
    CHECK(r0.has_value(), "define inelig-fn succeeds");
    auto r1 = svc.eval("(inelig-fn 10)");
    CHECK(r1.has_value() && is_int(*r1) && as_int(*r1) == 11, "inelig-fn returns 11");
    auto r2 = svc.eval("(define (inelig-fn x) (+ x 42))");
    CHECK(r2.has_value(), "redefine inelig-fn succeeds");
    auto r3 = svc.eval("(inelig-fn 5)");
    CHECK(r3.has_value() && is_int(*r3) && as_int(*r3) == 47, "redefined inelig-fn returns 47");

    svc.quiesce_background_workers();

    std::println("test_tier_ineligible_cache_6068: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
