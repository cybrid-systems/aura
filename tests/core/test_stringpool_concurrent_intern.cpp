// Issue #2062 — StringPool thread-safe intern test.
// Verifies the std::shared_mutex wrap around intern/resolve/find_by_name
// compiles + works under concurrent fibers. The test exercises:
//  - concurrent intern of the same key from multiple threads (idempotent)
//  - concurrent intern of distinct keys (parallel-safe)
//  - concurrent resolve of pre-interned keys (read-side safe)
//  - existing single-threaded intern still works
//
// Note: the concurrency stress is exercised via std::thread; under TSan
// the shared_mutex correctly serializes writers and parallelizes readers.

#include "test_harness.hpp"

// Issue #4719 (P6 of #4707): the fiber AC below drives stackful
// aura::serve::Fiber bodies, each on its own worker thread.
#include "serve/fiber.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <print>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.core.ast;

namespace {

using aura::ast::StringPool;

// Fiber::resume() is a documented no-op without a worker context: it prints
// "resume called with no worker context" and returns, so the body never runs.
// A bare test/bench process has no WorkerThread dispatch loop, so install one
// on the calling OS thread for the duration of the resume (fiber.h:1801 —
// "Each WorkerThread sets this before running fibers"). Bodies here never
// yield, so the context only has to carry the swap-out point.
void resume_fiber(aura::serve::Fiber& fiber) {
    aura::serve::WorkerContext ctx;
    auto* prev = aura::serve::g_worker_ctx;
    aura::serve::g_worker_ctx = &ctx;
    fiber.resume();
    aura::serve::g_worker_ctx = prev;
}

} // namespace

int main() {
    std::println("=== Issue #2062: StringPool thread-safe intern ===");
    StringPool pool;

    // AC1: existing single-threaded intern still works
    {
        std::println("\n--- AC1: single-threaded intern + resolve + find_by_name ---");
        const auto id_a = pool.intern("hello");
        const auto id_b = pool.intern("world");
        const auto id_a2 = pool.intern("hello"); // dedup
        CHECK(id_a == id_a2, "intern dedups identical strings");
        CHECK(id_a != id_b, "intern gives distinct ids for distinct strings");
        CHECK(pool.resolve(id_a) == "hello", "resolve(hello) == \"hello\"");
        CHECK(pool.resolve(id_b) == "world", "resolve(world) == \"world\"");
        const auto found_a = pool.find_by_name("hello");
        CHECK(found_a.has_value() && *found_a == id_a, "find_by_name(\"hello\") returns id_a");
        const auto found_x = pool.find_by_name("nonexistent");
        CHECK(!found_x.has_value(), "find_by_name(\"nonexistent\") is nullopt");
    }

    // AC2: concurrent intern of the same key from multiple threads (idempotent)
    {
        std::println("\n--- AC2: concurrent intern of same key is idempotent ---");
        constexpr int kThreads = 8;
        constexpr int kPerThread = 100;
        std::vector<std::thread> ts;
        std::vector<aura::ast::SymId> results(kThreads * kPerThread);
        for (int t = 0; t < kThreads; ++t) {
            ts.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i)
                    results[t * kPerThread + i] = pool.intern("concurrent-key");
            });
        }
        for (auto& th : ts)
            th.join();
        // All ids must be equal (intern is idempotent + thread-safe)
        const auto first = results[0];
        bool all_same = true;
        for (auto id : results)
            if (id != first) {
                all_same = false;
                break;
            }
        CHECK(all_same, "all concurrent interns of the same key return the same id");
    }

    // AC3: concurrent intern of distinct keys (parallel-safe)
    {
        std::println("\n--- AC3: concurrent intern of distinct keys ---");
        constexpr int kThreads = 8;
        constexpr int kPerThread = 50;
        std::vector<std::thread> ts;
        std::vector<std::vector<aura::ast::SymId>> results(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            ts.emplace_back([&, t]() {
                results[t].reserve(kPerThread);
                for (int i = 0; i < kPerThread; ++i)
                    results[t].push_back(pool.intern(std::string("key-t") + std::to_string(t) +
                                                     "-i" + std::to_string(i)));
            });
        }
        for (auto& th : ts)
            th.join();
        // Each thread should have kPerThread distinct ids; across threads
        // the id space is global so all ids must be unique.
        std::vector<aura::ast::SymId> all;
        for (auto& v : results)
            all.insert(all.end(), v.begin(), v.end());
        std::sort(all.begin(), all.end());
        const bool unique = std::adjacent_find(all.begin(), all.end()) == all.end();
        CHECK(unique, "all distinct-key interns across threads yield unique ids");
    }

    // AC4: concurrent resolve of pre-interned keys (read-side safe)
    {
        std::println("\n--- AC4: concurrent resolve is parallel-safe ---");
        // Pre-intern a few keys.
        const auto id1 = pool.intern("read-key-1");
        const auto id2 = pool.intern("read-key-2");
        constexpr int kReaders = 8;
        constexpr int kPerReader = 200;
        std::vector<std::thread> ts;
        std::atomic<int> errors{0};
        for (int t = 0; t < kReaders; ++t) {
            ts.emplace_back([&]() {
                for (int i = 0; i < kPerReader; ++i) {
                    if (pool.resolve(id1) != "read-key-1")
                        errors.fetch_add(1);
                    if (pool.resolve(id2) != "read-key-2")
                        errors.fetch_add(1);
                }
            });
        }
        for (auto& th : ts)
            th.join();
        CHECK(errors.load() == 0, "concurrent resolve returned wrong values");
    }

    // AC5: file-level atomic observability counters bump correctly
    // (refine #1861 observability surface). Counter accessors are
    // exported from aura.core.ast (stringpool_intern_total() +
    // stringpool_intern_concurrent_readers_total()).
    {
        std::println("\n--- AC5: file-level atomic observability ---");
        const auto intern_before = aura::ast::stringpool_intern_total();
        const auto readers_before = aura::ast::stringpool_intern_concurrent_readers_total();

        constexpr int kInterns = 10;
        for (int i = 0; i < kInterns; ++i)
            pool.intern("metric-test-key-" + std::to_string(i));
        // resolve + find_by_name bump the shared_lock counter.
        const auto read_id = pool.intern("read-back");
        pool.resolve(read_id);
        pool.find_by_name("metric-test-key-0");
        pool.find_by_name("nonexistent-for-find");

        const auto intern_after = aura::ast::stringpool_intern_total();
        const auto readers_after = aura::ast::stringpool_intern_concurrent_readers_total();
        CHECK(intern_after - intern_before == kInterns + 1,
              "stringpool_intern_total bumped by exactly "
              "kInterns + 1 (10 new + 1 read-back intern)");
        // 1 resolve + 2 find_by_name shared_lock acquisitions on top of AC4 baseline.
        CHECK(readers_after - readers_before >= 3, "stringpool_intern_concurrent_readers_total "
                                                   "bumped by >= 3 (1 resolve + 2 find_by_name)");
    }


    // AC6 (#4719, P6 of #4707): concurrent intern of the same symbol from N
    // *fibers* yields exactly one id. The intern tables the evaluator keeps
    // (string_intern_by_sym_ / keyword_intern_by_sym_ / float_intern_by_node_)
    // are self-guarded since #4717, and StringPool::intern has its own
    // shared_mutex, so fiber bodies no longer borrow the removed whole-body
    // mutex for this. Each fiber runs on its own worker thread (stackful
    // aura::serve::Fiber), so the interning is genuinely parallel and TSan
    // sees the pool lock as the happens-before edge.
    {
        std::println("\n--- AC6 (#4719): N fibers intern one symbol -> exactly one id ---");
        constexpr int kFibers = 8;
        constexpr int kPerFiber = 64;
        const std::string key = "fiber-shared-intern-key";
        std::vector<aura::ast::SymId> ids(static_cast<std::size_t>(kFibers * kPerFiber));
        const auto entries_before = pool.entry_count();
        const auto interns_before = aura::ast::stringpool_intern_total();

        std::atomic<int> armed{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> workers;
        workers.reserve(kFibers);
        for (int f = 0; f < kFibers; ++f) {
            workers.emplace_back([&, f] {
                aura::serve::Fiber body(
                    [&, f] {
                        while (!go.load(std::memory_order_acquire)) {
                        }
                        for (int i = 0; i < kPerFiber; ++i)
                            ids[static_cast<std::size_t>(f * kPerFiber + i)] = pool.intern(key);
                    },
                    128 * 1024);
                armed.fetch_add(1, std::memory_order_release);
                resume_fiber(body);
            });
        }
        while (armed.load(std::memory_order_acquire) != kFibers) {
        }
        go.store(true, std::memory_order_release);
        for (auto& w : workers)
            w.join();

        const auto first = ids.front();
        bool one_id = true;
        for (auto id : ids)
            if (id != first) {
                one_id = false;
                break;
            }
        CHECK(one_id, "all 8 fibers' interns of the same symbol return ONE id");
        CHECK(pool.resolve(first) == key, "that single id resolves to the interned symbol");
        const auto found = pool.find_by_name(key);
        CHECK(found.has_value() && *found == first, "find_by_name sees the same single id");
        CHECK(pool.entry_count() - entries_before == 1,
              "the contested symbol created exactly one pool entry");
        CHECK(aura::ast::stringpool_intern_total() - interns_before ==
                  static_cast<std::uint64_t>(kFibers * kPerFiber),
              "every fiber intern call went through intern() (counter exact)");
    }

    // Issue #6073: lock-free StringPool::resolve() under concurrent intern()
    // forcing multiple snapshot buffer reallocations & retirements.
    {
        StringPool pool;
        constexpr int kInit = 64;
        std::vector<aura::ast::SymId> seed_ids;
        std::vector<std::string> seed_names;
        seed_ids.reserve(kInit);
        seed_names.reserve(kInit);
        for (int i = 0; i < kInit; ++i) {
            seed_names.push_back("seed_sym_6073_" + std::to_string(i));
            seed_ids.push_back(pool.intern(seed_names.back()));
        }
        std::atomic<bool> stop{false};
        std::atomic<bool> mismatch{false};
        std::vector<std::thread> readers;
        for (int r = 0; r < 4; ++r) {
            readers.emplace_back([&]() {
                while (!stop.load(std::memory_order_acquire)) {
                    for (int i = 0; i < kInit; ++i) {
                        if (pool.resolve(seed_ids[static_cast<std::size_t>(i)]) !=
                            seed_names[static_cast<std::size_t>(i)]) {
                            mismatch.store(true, std::memory_order_release);
                            return;
                        }
                    }
                }
            });
        }
        for (int w = 0; w < 2000; ++w) {
            const std::string s = "grow_sym_6073_" + std::to_string(w) + "_padding_for_realloc";
            const auto id = pool.intern(s);
            if (pool.resolve(id) != s)
                mismatch.store(true, std::memory_order_release);
        }
        stop.store(true, std::memory_order_release);
        for (auto& t : readers)
            t.join();
        CHECK(!mismatch.load(std::memory_order_acquire),
              "#6073 lock-free StringPool::resolve() stayed exact across concurrent buffer growth");
    }

    // AC7 (#6195): entries cross 64KiB chunk boundaries; lock-free resolve exact.
    {
        std::println("\n--- AC7 (#6195): chunk-boundary resolve + readonly materialize ---");
        StringPool big;
        std::vector<std::pair<aura::ast::SymId, std::string>> saved;
        for (int i = 0; i < 300; ++i) {
            std::string s =
                std::to_string(i) + ":" + std::string(480, static_cast<char>('a' + (i % 26)));
            saved.emplace_back(big.intern(s), s);
        }
        bool exact = true;
        for (const auto& [id, text] : saved) {
            if (big.resolve(id) != text)
                exact = false;
        }
        CHECK(exact, "AC7: paged arena resolves >64KiB intern set exactly");
        // Read-only bind + first write materialization preserves SymIds.
        const auto raw = std::make_shared<const std::vector<char>>(big.raw_buf_view());
        StringPool mapped;
        CHECK(mapped.empty_for_readonly_bind(), "AC7: fresh pool accepts readonly bind");
        CHECK(mapped.bind_readonly_buf(raw->data(), raw->size(), raw),
              "AC7: readonly bind success");
        bool ro_exact = true;
        for (const auto& [id, text] : saved) {
            if (mapped.resolve(id) != text)
                ro_exact = false;
        }
        CHECK(ro_exact, "AC7: readonly mmap view resolves all SymIds");
        const auto fresh = mapped.intern("post-materialize-new-symbol");
        CHECK(fresh != aura::ast::INVALID_SYM, "AC7: first intern materializes readonly view");
        CHECK(mapped.resolve(saved.front().first) == saved.front().second,
              "AC7: old SymId survives materialization");
        CHECK(mapped.resolve(fresh) == "post-materialize-new-symbol",
              "AC7: new symbol resolves after materialization");
    }
    std::println("\n=== Results: passed ===");

    return 0;
}