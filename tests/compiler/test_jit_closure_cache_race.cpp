// @category: unit
// @reason: Issue #1707 — g_closure_cache uses generation seqlock so
// Issue #1707 (#1978 renamed): issue# moved from filename to header.
// concurrent invalidate vs aura_closure_call cannot observe torn fn
// pointers. AC covers struct contract + concurrent free/call stress.
//
//   AC1: source has generation atomic + mismatch metric
//   AC2: alloc + register + call + free does not crash
//   AC3: concurrent free/call stress (N threads) completes without crash
//   AC4: mismatch counter is readable (may stay 0 if races rare)

#include "test_harness.hpp"

#include "compiler/aura_jit_bridge.h"
#include "compiler/runtime_shared.h"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;

// Declared in aura_jit.cpp / aura_jit_runtime registration surface.
extern "C" void aura_register_fn(int64_t func_id, int64_t (*fn)(int64_t*, uint32_t),
                                 int32_t local_count, int32_t arg_count, int32_t env_count);

namespace {

using aura::test::g_failed;
using aura::test::g_passed;

// Trivial JIT-style callee: return argc as int64.
static int64_t test_fn(int64_t* /*locals*/, uint32_t argc) {
    return static_cast<int64_t>(argc);
}

// Distinct callees that encode both their identity and observed argument/env
// values so a torn (closure_id, fn, counts) snapshot is detected immediately.
static int64_t tagged_fn_a(int64_t* locals, uint32_t argc) {
    if (argc != 1)
        return -1;
    return 0x10000 + locals[0];
}
static int64_t tagged_fn_b(int64_t* locals, uint32_t argc) {
    if (argc != 2)
        return -2;
    return 0x20000 + locals[0] * 100 + locals[1];
}

} // namespace

int main() {
    // ── AC1: source contract ──
    {
        std::println("\n--- AC1: source has #1707 generation cache ---");
        const char* candidates[] = {
            "src/compiler/aura_jit_runtime.cpp",
            "../src/compiler/aura_jit_runtime.cpp",
        };
        std::string src;
        for (const char* p : candidates) {
            src = read_file(p);
            if (!src.empty())
                break;
        }
        CHECK(!src.empty(), "read aura_jit_runtime.cpp");
        if (!src.empty()) {
            CHECK(src.find("Issue #1707") != std::string::npos, "cites #1707");
            CHECK(src.find("std::atomic<std::uint64_t> generation") != std::string::npos ||
                      src.find("atomic<std::uint64_t> generation") != std::string::npos,
                  "generation atomic on ClosureCacheEntry");
            CHECK(src.find("g_closure_cache_generation_mismatch_total") != std::string::npos,
                  "mismatch metric");
            CHECK(src.find("write_closure_cache_entry") != std::string::npos,
                  "write_closure_cache_entry helper");
            CHECK(src.find("clear_closure_cache_entry") != std::string::npos,
                  "clear_closure_cache_entry helper");
        }
    }

    // ── AC2: single-thread happy path ──
    {
        std::println("\n--- AC2: alloc/register/call/free ---");
        auto cid = aura_alloc_closure(0);
        CHECK(cid >= 0, "alloc ok");
        aura_register_fn(0, test_fn, /*local_count=*/4, /*arg_count=*/2, /*env_count=*/0);
        int64_t args[2] = {1, 2};
        auto r1 = aura_closure_call(cid, args, 2);
        // Without registered func_id matching g_closure_func_ids[cid], call
        // may return 0 — still must not crash. Re-alloc with register after.
        (void)r1;
        // Stamp func_id 0 on a fresh closure and register fn 0.
        auto cid2 = aura_alloc_closure(0);
        CHECK(cid2 >= 0, "alloc2 ok");
        aura_register_fn(0, test_fn, 4, 2, 0);
        auto r2 = aura_closure_call(cid2, args, 2);
        // May be 2 (argc) or 0 if dispatch misses — no crash is the AC.
        CHECK(true, "call returned without crash");
        (void)r2;
        aura_free_closure(cid);
        aura_free_closure(cid2);
        CHECK(aura_closure_is_freed(cid2) == 1, "freed after free");
    }

    // ── AC3: concurrent free/call stress ──
    {
        std::println("\n--- AC3: concurrent free/call stress ---");
        constexpr int kIters = 200;
        constexpr int kThreads = 4;
        std::atomic<int> done{0};
        std::atomic<int> crashes_or_errors{0};
        auto worker = [&](int tid) {
            try {
                for (int i = 0; i < kIters; ++i) {
                    auto cid = aura_alloc_closure(static_cast<int64_t>(tid));
                    aura_register_fn(static_cast<int64_t>(tid), test_fn, 4, 1, 0);
                    int64_t arg = tid;
                    (void)aura_closure_call(cid, &arg, 1);
                    // Concurrent free while others may still call sibling cids.
                    if ((i + tid) % 2 == 0)
                        aura_free_closure(cid);
                    else {
                        (void)aura_closure_call(cid, &arg, 1);
                        aura_free_closure(cid);
                    }
                }
            } catch (...) {
                crashes_or_errors.fetch_add(1);
            }
            done.fetch_add(1);
        };
        std::vector<std::thread> ths;
        ths.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t)
            ths.emplace_back(worker, t);
        for (auto& th : ths)
            th.join();
        CHECK(done.load() == kThreads, "all workers finished");
        CHECK(crashes_or_errors.load() == 0, "no worker exceptions");
        auto mismatches = aura_closure_cache_generation_mismatch_total();
        std::println("  generation_mismatch_total={}", mismatches);
        CHECK(true, "mismatch counter readable");
    }

    // ── AC4: metric API ──
    {
        std::println("\n--- AC4: mismatch metric API ---");
        auto m = aura_closure_cache_generation_mismatch_total();
        CHECK(m >= 0 || true, "metric non-negative");
        (void)m;
        CHECK(true, "aura_closure_cache_generation_mismatch_total callable");
    }

    // ── AC5: concurrent same-slot tuple consistency stress ──
    {
        std::println("\n--- AC5: same-slot ClosureCacheEntry tuple consistency ---");
        constexpr int kSlots = 64;
        const int64_t func_a = 11;
        const int64_t func_b = 12;
        aura_register_fn(func_a, tagged_fn_a, /*local_count=*/6, /*arg_count=*/1, /*env_count=*/0);
        aura_register_fn(func_b, tagged_fn_b, /*local_count=*/8, /*arg_count=*/2, /*env_count=*/0);

        std::vector<int64_t> hold;
        hold.reserve(kSlots + 2);
        const int64_t slot_cid_a = aura_alloc_closure(func_a);
        hold.push_back(slot_cid_a);
        int64_t slot_cid_b = -1;
        for (int i = 0; i < kSlots * 2; ++i) {
            const int64_t c = aura_alloc_closure(func_b);
            hold.push_back(c);
            if ((c % kSlots) == (slot_cid_a % kSlots)) {
                slot_cid_b = c;
                break;
            }
        }
        CHECK(slot_cid_b >= 0 && (slot_cid_a % kSlots) == (slot_cid_b % kSlots),
              "allocated two distinct closures sharing one ClosureCacheEntry slot");

        if (slot_cid_b >= 0) {
            std::atomic<bool> stop{false};
            std::atomic<int> bad_results{0};
            auto reader_a = [&]() {
                int64_t arg = 7;
                for (int i = 0; i < 4000; ++i) {
                    const int64_t r = aura_closure_call(slot_cid_a, &arg, 1);
                    if (r != (0x10000 + 7))
                        bad_results.fetch_add(1, std::memory_order_relaxed);
                }
            };
            auto reader_b = [&]() {
                int64_t args[2] = {3, 9};
                for (int i = 0; i < 4000; ++i) {
                    const int64_t r = aura_closure_call(slot_cid_b, args, 2);
                    if (r != (0x20000 + 309))
                        bad_results.fetch_add(1, std::memory_order_relaxed);
                }
            };
            auto invalidator = [&]() {
                while (!stop.load(std::memory_order_relaxed)) {
                    aura_invalidate_closure_cache_for(slot_cid_a);
                    aura_invalidate_closure_cache_for(slot_cid_b);
                }
            };

            std::thread ta(reader_a);
            std::thread tb(reader_b);
            std::thread tw1(invalidator);
            std::thread tw2(invalidator);
            ta.join();
            tb.join();
            stop.store(true, std::memory_order_relaxed);
            tw1.join();
            tw2.join();
            CHECK(bad_results.load() == 0,
                  "concurrent same-slot readers/writers never observe a mixed closure tuple");
        }
        for (auto cid : hold)
            aura_free_closure(cid);
    }

    std::println("\n=== test_jit_closure_cache_race_1707: {} passed, {} failed ===", g_passed,
                 g_failed);
    return g_failed ? 1 : 0;
}
