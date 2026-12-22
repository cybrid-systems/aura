// @category: unit
// @reason: Issue #2651 / #2649 H9 — concurrent string_heap_ / pairs_ /
//          ASTArena allocate must not race pmr under multi-thread stress.
//          Issue #2997 — 4–8 fiber concurrent list construction + lock SLO.
//
//   AC1: N threads push_string_heap large strings → no crash
//   AC2: N threads push_pair → no crash
//   AC3: concurrent string-append via eval under eval_mutex still works
//   AC4: source-cite #2651 on string-append + ASTArena alloc lock
//   AC5: push_string_heap / cons take alloc_storage_lock_
//   AC6 (#2997): 8-thread list via slot_lookup_fast; lock-hold samples
//   AC7 (#2997): list-ref / member / math still work (no allow on those)
//   AC1-AC3 (#4714S): the string payload's index space is decoded in ONE
//                    place (Evaluator::string_at), space 0 is bit-identical
//                    to the pre-#4714 encoding, a registered peer space
//                    resolves through the same accessor, and no reader file
//                    indexes the heap directly any more.
//   AC1-AC5 (#4714): per-fiber string nursery takes no lock on the fast
//                    path (measured, with a bound-heap control), promotion
//                    on publish is copy-on-send under ONE narrow lock, the
//                    promotion cost is measured, a 10k-entry hash joins in
//                    < 2 ms, and an unpublishing exit drops the arena.

#include "test_harness.hpp"
#include "compiler/fiber_alloc_arena.hh" // Issue #4714: fresh-heap control
#include "compiler/observability_metrics.h"
#include "compiler/prim_heap_quota.hh"
#include "compiler/runtime_shared.h" // float-pool high-water (aura_jit_float_pool_size)
#include "core/epoch_arena.hh"       // Issue #6113: module epoch arena counters
#include "core/startup_arena.hh"     // Issue #6107: startup persistent arena record
#include "core/runtime_config.hh"    // 2026-12-09: test_setenv for the memo cap

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <memory_resource>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.compiler.service;
import aura.compiler.value;
import aura.core.arena;
import aura.core.ast;

namespace {

using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::types::as_bool;
using aura::compiler::types::as_float;
using aura::compiler::types::as_int;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_bool;
using aura::compiler::types::is_error;
using aura::compiler::types::is_float;
using aura::compiler::types::is_int;
using aura::compiler::types::is_module;
using aura::compiler::types::is_pair;
using aura::compiler::types::is_string;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::string read_file(const char* path) {
    for (const auto& p :
         {std::string(path), std::string("../") + path, std::string("../../") + path}) {
        std::ifstream in(p);
        if (!in)
            continue;
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return {};
}

// ── AC1: concurrent push_string_heap (bypasses eval_mutex_) ──
static void ac1_concurrent_push_string() {
    std::println("\n--- #2651 AC1: concurrent push_string_heap large strings ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr int kThreads = 8;
    constexpr int kIters = 2000;
    std::atomic<int> errors{0};
    std::vector<std::thread> ts;
    ts.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&ev, &errors, t] {
            try {
                for (int i = 0; i < kIters; ++i) {
                    // ~256-byte pad fragments (overnight uses multi-KB pads)
                    std::string s(256, static_cast<char>('a' + (t % 26)));
                    s += std::to_string(i);
                    (void)ev.push_string_heap(std::move(s));
                }
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ts)
        th.join();
    CHECK(errors.load() == 0, "AC1: 0 errors under concurrent push_string_heap");
    CHECK(ev.string_heap_size() >= static_cast<std::size_t>(kThreads * kIters),
          "AC1: all pushes visible");
}

// ── AC2: concurrent push_pair ──
static void ac2_concurrent_push_pair() {
    std::println("\n--- #2651 AC2: concurrent push_pair ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr int kThreads = 8;
    constexpr int kIters = 4000;
    std::atomic<int> errors{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&ev, &errors, t] {
            try {
                using aura::compiler::types::make_int;
                for (int i = 0; i < kIters; ++i) {
                    (void)ev.push_pair(make_int(t * kIters + i), make_int(i));
                }
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ts)
        th.join();
    CHECK(errors.load() == 0, "AC2: 0 errors under concurrent push_pair");
    CHECK(ev.pairs_size() >= static_cast<std::size_t>(kThreads * kIters), "AC2: all pairs visible");
}

// ── AC3: string-append still correct under serialized eval ──
static void ac3_string_append_correct() {
    std::println("\n--- #2651 AC3: string-append functional ---");
    CompilerService cs;
    auto r = cs.eval("(string-append \"hello\" \"-\" \"world\")");
    CHECK(r && is_string(*r), "AC3: string-append returns string");
    auto len = cs.eval("(string-length (string-append \"ab\" \"cd\" \"ef\"))");
    CHECK(len && is_int(*len) && as_int(*len) == 6, "AC3: append length 6");
}

// ── AC4: source-cite ──
static void ac4_source_cite() {
    std::println("\n--- #2651 AC4: source cites locks ---");
    const auto pair = read_file("src/compiler/evaluator_primitives_pair.cpp");
    CHECK(pair.find("#2651") != std::string::npos, "AC4: pair.cpp cites #2651");
    CHECK(pair.find("string-append") != std::string::npos &&
              pair.find("alloc_storage_lock_") != std::string::npos,
          "AC4: string-append locks");
    const auto ixx = read_file("src/compiler/evaluator.ixx");
    CHECK(ixx.find("#2651") != std::string::npos, "AC4: evaluator.ixx cites #2651");
    CHECK(ixx.find("push_string_heap") != std::string::npos, "AC4: push_string_heap present");
    const auto listp = read_file("src/compiler/evaluator_primitives_list.cpp");
    CHECK(listp.find("#2651") != std::string::npos, "AC4: list.cpp cites #2651");
    CHECK(listp.find("alloc_storage_lock_") != std::string::npos, "AC4: list locks pairs_");
}

// ── AC5: multi-thread string-append via eval (eval_mutex serializes;
//    still a smoke that locked path works under load) ──
static void ac5_concurrent_eval_append() {
    std::println("\n--- #2651 AC5: concurrent cs.eval string-append smoke ---");
    CompilerService cs;
    constexpr int kThreads = 4;
    constexpr int kIters = 200;
    std::atomic<int> errors{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&cs, &errors] {
            try {
                for (int i = 0; i < kIters; ++i) {
                    auto r = cs.eval("(string-append \"pad-\" \"xxxxxxxx\" \"yyyyyyyy\")");
                    if (!r || !is_string(*r))
                        errors.fetch_add(1, std::memory_order_relaxed);
                }
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ts)
        th.join();
    CHECK(errors.load() == 0, "AC5: concurrent eval string-append clean");
}

// ── #2997 AC1/AC4: 8-fiber concurrent list via slot_lookup_fast ──
static void ac6_concurrent_list_ctor() {
    std::println("\n--- #2997 AC1: 8-fiber concurrent list (slot_lookup_fast) ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto slot = ev.primitives().slot_for_name("list");
    CHECK(slot < ev.primitives().slot_count(), "AC1: list slot registered");
    auto fnopt = ev.primitives().slot_lookup_fast(slot);
    CHECK(fnopt.has_value(), "AC1: list slot_lookup_fast");
    if (!fnopt)
        return;
    const auto list_fn = *fnopt;

    constexpr int kThreads = 8;
    constexpr int kIters = 400;
    std::atomic<int> errors{0};
    std::atomic<int> ok{0};
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> ts;
    ts.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&list_fn, &errors, &ok] {
            try {
                const std::array<EvalValue, 6> args{make_int(1), make_int(2), make_int(3),
                                                    make_int(4), make_int(5), make_int(6)};
                for (int i = 0; i < kIters; ++i) {
                    auto r = list_fn(std::span<const EvalValue>(args));
                    if (is_error(r) || !is_pair(r))
                        errors.fetch_add(1, std::memory_order_relaxed);
                    else
                        ok.fetch_add(1, std::memory_order_relaxed);
                }
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ts)
        th.join();
    const auto wall_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
            .count());
    std::uint64_t hold = 0, samples = 0;
    if (auto* m = static_cast<CompilerMetrics*>(ev.compiler_metrics())) {
        hold = m->list_constructor_lock_hold_ns.load(std::memory_order_relaxed);
        samples = m->list_constructor_lock_samples.load(std::memory_order_relaxed);
    }
    const auto avg = samples ? (hold / samples) : 0;
    std::println("#2997 8-fiber list: wall_ns={} lock_hold_ns={} samples={} avg_hold_ns={}",
                 wall_ns, hold, samples, avg);
    CHECK(errors.load() == 0, "AC1: 0 errors under 8-fiber list");
    CHECK(ok.load() == kThreads * kIters, "AC1: all list constructions succeeded");
    CHECK(samples == 0 || samples >= static_cast<std::uint64_t>(kThreads),
          "AC4: lock-hold samples recorded");

    // Issue #4727: symbols are their own interned atom (kind 10), so a quoted
    // symbol no longer has bit identity with the String it used to be. The
    // stats hash is keyed by Strings (build_engine_metrics_hash inserts the
    // C++ field name), so the key must be a String literal - with 'lock-hold-ns
    // this lookup misses and both checks below were red at the base commit.
    auto qhold =
        cs.eval("(hash-ref (engine:metrics \"query:prim-heap-quota-stats\") \"lock-hold-ns\")");
    CHECK(qhold && is_int(*qhold) && as_int(*qhold) >= 0, "AC4: query lock-hold-ns");
    auto qrec =
        cs.eval("(hash-ref (engine:metrics \"query:prim-heap-quota-stats\") \"recommend\")");
    CHECK(qrec && is_int(*qrec), "AC4: query recommend");
}

// ── #2997 AC5: single-fiber list-ref / member / math (never call allow) ──
static void ac7_single_fiber_hotpath() {
    std::println("\n--- #2997 AC5: single-fiber list-ref / member / math ---");
    CompilerService cs;
    auto r = cs.eval("(list-ref (list 10 20 30) 1)");
    CHECK(r && is_int(*r) && as_int(*r) == 20, "AC5: list-ref");
    auto mem = cs.eval("(length (member 2 (list 1 2 3)))");
    CHECK(mem && is_int(*mem) && as_int(*mem) == 2, "AC5: member");
    auto math = cs.eval("(+ (* 3 4) 5)");
    CHECK(math && is_int(*math) && as_int(*math) == 17, "AC5: math");
    const auto listp = read_file("src/compiler/evaluator_primitives_list.cpp");
    CHECK(listp.find("ListCtorLockHold") != std::string::npos, "AC2: list uses timed lock");
    // Issue #4473 reshaped the quota face: the #2997 small-unlimited bypass
    // left list.cpp with the quota pre-checks; every builder now routes
    // through mint_pair, whose grow path is the allow() check (same bypass
    // semantics per mint, in evaluator_gc.cpp).
    CHECK(listp.find("mint_pair") != std::string::npos,
          "AC3: quota moved to per-mint mint_pair (#4473)");
    const auto hh = read_file("src/compiler/prim_heap_quota.hh");
    CHECK(hh.find("2997") != std::string::npos, "AC1: quota header notes #2997");
}

static long vm_rss_kb() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.starts_with("VmRSS:"))
            continue;
        long v = 0;
        for (char c : line) {
            if (c >= '0' && c <= '9')
                v = v * 10 + (c - '0');
        }
        return v;
    }
    return 0;
}

// Issue #4453: N calls of list must stay O(N) on the monotonic pairs
// arena. reserve(size + n) abandoned every block (10k calls → ~1.6GB).
static void ac4453_list_growth_linear() {
    std::println("\n--- #4453: list growth stays linear ---");
    std::size_t size = 0;
    std::size_t capacity = 0;
    std::uint64_t committed = 0;
    constexpr int kSteps = 100000;
    for (int i = 0; i < kSteps; ++i) {
        const auto next = aura::compiler::monotonic_pairs_reserve_cap(size, capacity, 2);
        if (next > capacity)
            committed += next;
        capacity = next;
        size += 2;
    }
    CHECK(size == static_cast<std::size_t>(kSteps) * 2, "4453: sim size");
    CHECK(capacity >= size, "4453: sim capacity covers");
    CHECK(committed <= static_cast<std::uint64_t>(size) * 3, "4453: sim commit linear");

    const auto list_src = read_file("src/compiler/evaluator_primitives_list.cpp");
    const auto json_src = read_file("src/compiler/evaluator_primitives_json.cpp");
    CHECK(list_src.find("pairs.reserve(pairs.size() + n)") == std::string::npos,
          "4453: list dropped exact size+n reserve");
    CHECK(json_src.find("pairs.reserve(pairs.size() + n)") == std::string::npos,
          "4453: json dropped exact size+n reserve");
    int sites = 0;
    for (std::size_t p = 0;;) {
        p = list_src.find("monotonic_pairs_reserve_cap", p);
        if (p == std::string::npos)
            break;
        ++sites;
        p += 28;
    }
    CHECK(sites >= 6, "4453: list/append/reverse/map/filter/list-sort");
    CHECK(json_src.find("monotonic_pairs_reserve_cap") != std::string::npos,
          "4453: json array uses the same policy");

    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto slot = ev.primitives().slot_for_name("list");
    CHECK(slot < ev.primitives().slot_count(), "4453: list slot");
    auto fnopt = ev.primitives().slot_lookup_fast(slot);
    CHECK(fnopt.has_value(), "4453: list fn");
    if (!fnopt)
        return;
    const auto list_fn = *fnopt;
    const std::array<EvalValue, 2> args{make_int(1), make_int(2)};
    constexpr int kCalls = 10000;
    const auto before = ev.pairs_size();
    const auto rss0 = vm_rss_kb();
    bool ok = true;
    for (int i = 0; i < kCalls; ++i) {
        auto r = list_fn(std::span<const EvalValue>(args));
        if (is_error(r) || !is_pair(r)) {
            ok = false;
            break;
        }
    }
    const auto rss1 = vm_rss_kb();
    const auto after = ev.pairs_size();
    CHECK(ok, "4453: 10000 list calls succeed");
    CHECK(after >= before + static_cast<std::size_t>(kCalls) * 2, "4453: two pairs per call");
    CHECK(rss0 > 0 && rss1 >= rss0, "4453: VmRSS readable");
    const auto delta = rss1 - rss0;
    std::println("4453: list x{} rss_delta_kb={} pairs={}", kCalls, delta, after - before);
    // size+n reserve peaked near 1.6GB at this N. A linear heap fits in
    // already-resident pages (delta may be 0) and must stay under 64MB.
    CHECK(delta < 64L * 1024L, "4453: RSS delta stays linear");

    auto sample = cs.eval("(car (cdr (list 7 8 9)))");
    CHECK(sample && is_int(*sample) && as_int(*sample) == 8, "4453: list order");
}

} // namespace

// ── Issue #4473: list builders mint through the #4459 pair freelist ──
// cons reuses reclaimed slots via mint_pair; list/append/reverse/map/filter/
// sort used to pairs.push_back directly, so a steady-state loop built with
// them grew pairs_ linearly while the same cons chain stayed flat. After the
// conversion every builder routes through mint_pair (per-mint quota: a
// freelist hit does not count), so all shapes stay at the live set.
static void ac4473_list_mint_reuse() {
    std::println("\n--- #4473: list builders reuse the pair freelist ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    // AC1: the issue repro — a list-building loop crosses many reclaims
    // (kFileReclaimAllocs = 128 mints) and must stay at the live set.
    auto r1 = cs.eval("(begin (define (lp i acc) (if (< i 20000) (begin (list i 2 3 4) "
                      "(lp (+ i 1) acc)) acc)) (lp 0 0))");
    CHECK(r1 && is_int(*r1) && as_int(*r1) == 0, "4473 AC1: list loop evals");
    // #5737 moved the reclaim trigger from a 128-object window to a
    // 256 KB byte window, so between marks a builder loop legitimately
    // holds more garbage pairs. Sample after an explicit collection:
    // the AC is that the builder reuses reclaimed slots, not that the
    // byte trigger fires at object-count cadence.
    (void)cs.eval("(gc-heap)");
    const auto pairs_after_list = ev.pairs_size();

    // AC2: the cons chain (the #4459 face) — the parity bound.
    auto r2 = cs.eval("(begin (define (lq i acc) (if (< i 20000) (begin (cons i (cons 2 "
                      "(cons 3 (cons 4 (quote ()))))) (lq (+ i 1) acc)) acc)) (lq 0 0))");
    CHECK(r2 && is_int(*r2) && as_int(*r2) == 0, "4473 AC2: cons loop evals");
    (void)cs.eval("(gc-heap)");
    const auto pairs_after_cons = ev.pairs_size();
    CHECK(pairs_after_list <= pairs_after_cons + 64,
          "4473 AC3: list-built pairs stay flat like cons (" + std::to_string(pairs_after_list) +
              " vs " + std::to_string(pairs_after_cons) + ")");

    // AC4: reverse + map shapes (named by the issue) stay flat too.
    auto r3 = cs.eval("(begin (define (lr i acc) (if (< i 10000) (begin (reverse (list i 2 3 "
                      "4)) (lr (+ i 1) acc)) acc)) (lr 0 0))");
    CHECK(r3 && is_int(*r3) && as_int(*r3) == 0, "4473 AC4: reverse loop evals");
    auto r4 = cs.eval("(begin (define (lm i acc) (if (< i 10000) (begin (map (lambda (x) x) "
                      "(list i 2 3 4)) (lm (+ i 1) acc)) acc)) (lm 0 0))");
    CHECK(r4 && is_int(*r4) && as_int(*r4) == 0, "4473 AC5: map loop evals");
    (void)cs.eval("(gc-heap)");
    const auto pairs_after_more = ev.pairs_size();
    CHECK(pairs_after_more <= pairs_after_cons + 256,
          "4473 AC6: reverse/map-built pairs stay flat (" + std::to_string(pairs_after_more) +
              " vs " + std::to_string(pairs_after_cons) + ")");

    // AC7: the builders honor the mint_pair deny sentinel (cons-shaped
    // typed quota error on the grow path).
    const auto src = read_file("src/compiler/evaluator_primitives_list.cpp");
    CHECK(src.find("kFileHeapMintDenied") != std::string::npos,
          "4473 AC7: list builders honor the mint_pair deny sentinel");
}

// ── Issue #4474: dynamic reclaim triggers (live/16, clamped) ──
// #4459's fixed every-128-allocations full-heap mark costs O(live) per
// allocation on large live heaps (1.7–2.8x on alloc-heavy loops). After
// a mark, the next trigger now scales with the reachable set the mark
// found; the floor keeps the #4459 small-heap cadence unchanged.
static void ac4474_dynamic_reclaim_trigger() {
    std::println("\n--- #4474: reclaim trigger scales with the live set ---");

    // AC1: floor — a fresh evaluator's first mark finds a tiny live set:
    // the next trigger stays at the #4459 128-allocation cadence.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        const bool ran = ev.reclaim_tw_unreachable({}, {});
        CHECK(ran, "4474 AC1: fresh-evaluator reclaim runs");
        CHECK(ev.file_heap_allocs_trigger_for_test() == 128,
              "4474 AC1: small live set keeps the 128 floor");
    }

    // AC2: scale — a ~48k-pair live heap lifts the next trigger to
    // ~live/16, so the mark cost amortizes instead of firing every 128.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto r = cs.eval("(begin (define v (make-vector 48000 0))"
                         "(define (fill i) (if (< i 48000)"
                         "(begin (vector-set! v i (cons i i)) (fill (+ i 1))) #f))"
                         "(fill 0))");
        CHECK(r.has_value(), "4474 AC2: 48k-pair live fill evals");
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto trig = ev.file_heap_allocs_trigger_for_test();
        CHECK(trig >= 1400, "4474 AC2: large live set scales the trigger (got " +
                                std::to_string(trig) + ", want >= 1400)");

        // AC3: memory stays bounded — a throwaway loop with the scaled
        // trigger grows pairs_ by at most ~one trigger window, then the
        // next mark folds the garbage into the freelist (flat like #4459).
        const auto before = ev.pairs_size();
        auto r2 = cs.eval("(begin (define (lp i acc) (if (< i 5000) (begin (cons i acc) "
                          "(lp (+ i 1) acc)) acc)) (lp 0 0))");
        CHECK(r2 && is_int(*r2), "4474 AC3: throwaway cons loop evals");
        // JIT/IR tiering can hold the loop's garbage in a request arena until
        // the call returns, so the shared pair vector legitimately grows by a
        // whole window before a mark sees it (measured 5000 on the CI
        // issue-farm runner). Collect explicitly, as the #4473 ACs above do:
        // the AC is
        // that the garbage is reclaimable and the heap returns to the live
        // set, not that every tier runs the mark at the same cadence.
        (void)cs.eval("(gc-heap)");
        const auto grown = ev.pairs_size() - before;
        CHECK(grown <= 3200, "4474 AC3: garbage between reclaims stays ~one trigger window (grew " +
                                 std::to_string(grown) + ")");
    }

    // AC4: cap — a huge live-set report scales the window past the old
    // 32768 ceiling (live/8 + 128 per #6080, which max(32768, live/4) never
    // reaches), and the #4525 burst-doubling escalation is bounded by
    // the heap-proportional ceiling (live/4 here) instead of the old
    // fixed cap. Third reopen: the fixed cap froze the window above
    // ~1M live objects and per-alloc cost regrew linearly with the heap.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.note_live_set_for_reclaim_trigger(100000000, /*mints_since_mark=*/0);
        CHECK(ev.file_heap_allocs_trigger_for_test() == 100000000 / 8 + 128,
              "4474 AC4: huge live set scales past the old 32768 ceiling (got " +
                  std::to_string(ev.file_heap_allocs_trigger_for_test()) + ", want " +
                  std::to_string(100000000 / 8 + 128) + ")");
    }
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        // Burst shape: 1M live, 4B mints — live*2 < mints doubles the
        // window every call until the live/4 proportional ceiling holds it.
        for (int i = 0; i < 24; ++i)
            ev.note_live_set_for_reclaim_trigger(1000000, 4000000000ULL);
        CHECK(ev.file_heap_allocs_trigger_for_test() == 250000,
              "4474 AC4: burst escalation clamps at the live/4 proportional ceiling (got " +
                  std::to_string(ev.file_heap_allocs_trigger_for_test()) + ", want 250000)");
    }
}

// ── Issue #4474 (third reopen): the window must keep scaling on ──
// ── multi-million-object live heaps ──
// kReclaimTriggerCeiling=32768 pinned the window above ~1M live
// objects, so each O(live) full-heap mark amortized over at most 32768
// allocations — the per-allocation cost grew linearly with the live
// heap again (reopen: ~3x alloc overhead at 3M live cells vs 300k;
// gdb 25/30 samples in maybe_reclaim_tw_unreachable; aura-memory
// write p50 0.82→1.57ms at a 20k-item store). The ceiling is now
// heap-proportional (max(32768, live/4)): live/16 scaling never hits
// it, and it only bounds the #4525 burst-doubling escalation.
static void ac4474r3_large_heap_window() {
    std::println("\n--- #4474 r3: window scales on multi-million live heaps ---");
    using clock = std::chrono::steady_clock;

    // Reopen repro shape: hold N live pairs in a global, force one mark
    // so the window reflects the live set, then time reps calls of a
    // 100-cons loop against an empty loop. The alloc-minus-empty
    // difference is the per-allocation reclaim amortization; both loops
    // run back to back in this process, so machine load cancels in the
    // big-vs-small ratio.
    struct Sample {
        std::uint32_t trigger;
        double alloc_us;
        double empty_us;
    };
    constexpr int kReps = 4000;
    const auto measure = [&](int n) -> Sample {
        CompilerService cs;
        auto& ev = cs.evaluator();
        const std::string prog = "(begin (define big (let loop ((i 0) (acc (list)))"
                                 "(if (< i " +
                                 std::to_string(n) + ") (loop (+ i 1) (cons i acc)) acc)))" +
                                 "(define (alloc) (let loop ((i 0) (acc (list)))"
                                 "(if (< i 100) (loop (+ i 1) (cons i acc)) acc)))" +
                                 "(define (empty) (let loop ((i 0) (acc (list)))"
                                 "(if (< i 100) (loop (+ i 1) acc) acc)))" +
                                 "(define (drive f n) (let loop ((i 0))"
                                 "(if (< i n) (begin (f) (loop (+ i 1))) #f)))" +
                                 "(length big))";
        auto built = cs.eval(prog);
        CHECK(built && is_int(*built) && as_int(*built) == n,
              "4474 r3: live list builds (n=" + std::to_string(n) + ")");
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto trigger = ev.file_heap_allocs_trigger_for_test();
        const auto t0 = clock::now();
        auto re = cs.eval("(drive empty " + std::to_string(kReps) + ")");
        const auto t1 = clock::now();
        auto ra = cs.eval("(drive alloc " + std::to_string(kReps) + ")");
        const auto t2 = clock::now();
        CHECK(static_cast<bool>(re) && static_cast<bool>(ra),
              "4474 r3: drive loops eval (n=" + std::to_string(n) + ")");
        const auto ms = [](clock::duration d) {
            return std::chrono::duration<double, std::milli>(d).count();
        };
        return Sample{trigger, ms(t2 - t1) * 1000.0 / kReps, ms(t1 - t0) * 1000.0 / kReps};
    };

    // Timing on a shared CI runner is one-sided noisy (a descheduled
    // loop reads slow). Take five samples per size and keep the median
    // overhead so polluted samples cannot fail the ratio.
    // Gate anchors (#4474 AC3): the flat-region tier is measure(300000)
    // and the reopen tier is measure(3000000); measure_median() wraps them.
    const auto measure_median = [&](int n) -> Sample {
        std::array<Sample, 5> samples{measure(n), measure(n), measure(n), measure(n), measure(n)};
        const auto ovh = [](const Sample& s) { return s.alloc_us - s.empty_us; };
        std::sort(samples.begin(), samples.end(),
                  [&](const Sample& a, const Sample& b) { return ovh(a) < ovh(b); });
        return samples[2];
    };
    const Sample mid = measure_median(300000);
    const Sample big = measure_median(3000000);

    // AC1: the window itself — ~300k live and ~3M live build-ups are
    // high-survival (#6162), so the window grows to the live/2 guardrail
    // instead of the old live/8 or the fixed 32768 ceiling.
    CHECK(mid.trigger >= 300000 / 4 && mid.trigger <= 300000 / 2 + 4096,
          "4474 r3 AC1: ~300k high-survival build-up scales toward live/2 (got " +
              std::to_string(mid.trigger) + ")");
    CHECK(big.trigger >= 3000000 / 4 && big.trigger <= 3000000 / 2 + 4096,
          "4474 r3 AC1: 3M live grows past the old 32768 ceiling (got " +
              std::to_string(big.trigger) + ")");

    // AC2: allocation amortization — the reopen measured alloc overhead
    // (alloc minus empty) roughly tripling at 3M live vs the 300k flat
    // region; with the proportional window the amortized mark cost per
    // allocation is the same constant (live/window ≈ 32) at both sizes.
    // Generous 2x + 3µs bound — pre-fix ratio is ~2.9x here.
    const double ovh_mid = mid.alloc_us - mid.empty_us;
    const double ovh_big = big.alloc_us - big.empty_us;
    CHECK(ovh_mid > 0.0 && ovh_big > 0.0, "4474 r3 AC2: overheads measurable (mid " +
                                              std::to_string(ovh_mid) + "µs, big " +
                                              std::to_string(ovh_big) + "µs per 100 conses)");
    CHECK(ovh_big <= 2.0 * ovh_mid + 3.0,
          "4474 r3 AC2: 3M-live alloc amortization within 2x of 300k (" + std::to_string(ovh_big) +
              "µs vs " + std::to_string(ovh_mid) + "µs per 100 conses)");
    std::println(
        "    4474 r3: window mid={} big={}  alloc/empty µs mid={:.1f}/{:.1f} big={:.1f}/{:.1f}",
        mid.trigger, big.trigger, mid.alloc_us, mid.empty_us, big.alloc_us, big.empty_us);
}

// ── Issue #4480: map's accumulator must survive reclaims triggered by the
// mapped procedure. #4459's tree-walker safepoint marks envs and pinned
// temporaries only; map accumulated row results into a raw host vector,
// so a reclaim inside a nested user-procedure call freelisted the already
// computed row pairs and the later row mints plus the outer-chain build
// recycled those slots — the returned list aliased live rows (early
// elements lost their heads and showed later elements; the 3-element
// issue repro stopped firing after #4474 lifted the trigger, so AC2
// forces the reclaim window with 200 rows × 2 mints > the 128 floor).
// The map lambda now holds Evaluator::TwVecPin roots over cars/mapped
// for the whole apply + construction.
static void ac4480_map_accumulator_pinned() {
    std::println("\n--- #4480: map results survive nested-call reclaims ---");
    CompilerService cs;

    // AC1: the issue repro — row calls f before (list x 2).
    auto r1 = cs.eval("(begin (define (f) 1)"
                      "(define (row x) (f) (list x 2))"
                      "(equal? (map row (list 1 2 3))"
                      "(quote ((1 2) (2 2) (3 2)))))");
    CHECK(r1 && is_bool(*r1) && as_bool(*r1),
          "4480 AC1: issue repro returns one fresh correct row per element");

    // AC2: force the #4459 reclaim mid-apply. 200 rows × 2 mints crosses
    // the 128-allocation floor between marks, so nested (f) calls hit the
    // safepoint while earlier row pairs are live only in map's
    // accumulator (the pre-fix corruption face).
    auto r2 = cs.eval("(begin (define (build i acc) (if (< i 0) acc (build (- i 1) (cons i acc))))"
                      "(define (ok res i) (if (null? res) #t"
                      "(if (and (= (car (car res)) i) (= (car (cdr (car res))) 2))"
                      "(ok (cdr res) (+ i 1)) #f)))"
                      "(ok (map (lambda (x) (f) (list x 2)) (build 199 (quote ()))) 0))");
    CHECK(r2 && is_bool(*r2) && as_bool(*r2),
          "4480 AC2: 200-row map under mid-apply reclaim stays fresh");

    // AC3: the hand-written recursive map (rooted via env frames) keeps
    // working with the same row — the pin must not change its face.
    auto r3 = cs.eval("(begin (define (mymap fn lst)"
                      "(if (null? lst) (quote ())"
                      "(cons (fn (car lst)) (mymap fn (cdr lst)))))"
                      "(equal? (mymap row (list 1 2 3))"
                      "(quote ((1 2) (2 2) (3 2)))))");
    CHECK(r3 && is_bool(*r3) && as_bool(*r3), "4480 AC3: hand-written recursive map keeps working");

    // AC4: plain map with no callee never reclaims mid-apply.
    auto r4 = cs.eval("(equal? (map (lambda (x) (list x 2)) (list 1 2 3))"
                      "(quote ((1 2) (2 2) (3 2))))");
    CHECK(r4 && is_bool(*r4) && as_bool(*r4), "4480 AC4: plain map without a callee keeps working");

    // AC5: the fix's anchor — map holds the accumulator root.
    const auto src = read_file("src/compiler/evaluator_primitives_list.cpp");
    CHECK(src.find("TwVecPin pin_mapped") != std::string::npos,
          "4480 AC5: map holds a TwVecPin root over its accumulator");
}

// ── Issue #4492: nested map (mapped procedure allocates) and filter with an
// allocating pred must survive reclaims forced by garbage between builds.
static void ac4492_nested_map_filter_pinned() {
    std::println("\n--- #4492: nested map / allocating filter survive reclaims ---");
    CompilerService cs;
    auto r1 = cs.eval(
        "(begin"
        "(define (index-of x xs) (let lp ((xs xs) (i 0)) (cond ((null? xs) -1)"
        "((eq? (car xs) x) i) (else (lp (cdr xs) (+ i 1))))))"
        "(define names (list 'a 'b 'c))"
        "(define (build) (map (lambda (a) (map (lambda (b) (index-of b names)) names)) names))"
        "(define (garbage n) (let lp ((i 0) (acc (list))) (if (< i n)"
        "(lp (+ i 1) (cons i (if (> (length acc) 20) (list) acc))) #t)))"
        "(define want (quote ((0 1 2) (0 1 2) (0 1 2))))"
        "(define v1 (build)) (garbage 2000)"
        "(define v2 (build)) (garbage 2000)"
        "(define v3 (build)) (garbage 2000)"
        "(and (equal? v1 want) (equal? v2 want) (equal? v3 want)))");
    CHECK(r1 && is_bool(*r1) && as_bool(*r1),
          "4492 AC1: nested-map results stay intact across forced reclaims");

    for (const char* d :
         {"(define (seq i acc) (if (< i 0) acc (seq (- i 1) (cons i acc))))",
          "(define (fb) (filter (lambda (p) (list p p p) (= (remainder (car p) 2) 0))"
          " (map (lambda (x) (list x 1)) (seq 199 (quote ())))))",
          "(define (ok res i) (if (null? res) (= i 200)"
          " (if (and (= (car (car res)) i) (= (car (cdr (car res))) 1)) (ok (cdr res) (+ i 2)) "
          "#f)))",
          "(define w1 (fb))", "(garbage 2000)", "(define w2 (fb))", "(garbage 2000)"})
        CHECK(cs.eval(d).has_value(), "4492 AC2: setup form evaluates");
    auto r2 = cs.eval("(if (ok w1 0) (ok w2 0) #f)");
    CHECK(r2 && is_bool(*r2) && as_bool(*r2),
          "4492 AC2: filter over a temporary list with allocating pred stays fresh");

    const auto src = read_file("src/compiler/evaluator_primitives_list.cpp");
    CHECK(src.find("TwVecPin pin_kept") != std::string::npos,
          "4492 AC3: filter holds a TwVecPin root over its snapshot/accumulator");
}

// ── Issue #4608: the string heap reclaims unreachable strings ──
// The file-mode reclaim recycled pairs, cells and closures, but never
// the string heap: every string minted and dropped inside a running
// program kept its slot until exit (~70 bytes per string — the slot
// object, the #4428 owner record and the vector's growth slack). A
// loop that mints and dropped strings (number->string, a c-func that
// returns a String) therefore grew the heap — and the RSS — linearly.
//
// The reclaim now marks the string slots the same way it marks pairs
// (the string value IS the slot index) and releases the unreachable
// ones onto the heap's free list, so the next mint reuses a slot
// instead of growing the heap. A reused slot is a fresh content write:
// the #4548 code-point cache entry for that slot is dropped and the
// #4428 owner stamp is rewritten by the mint hook.
static void ac4608_string_heap_reclaim() {
    std::println("\n--- #4608: the string heap reclaims unreachable strings ---");

    // AC1: a mint-and-drop loop keeps the string heap flat. Pre-fix the
    // loop grew the heap by one slot per minted string (20k slots for
    // 20k iterations); post-fix the dead slots go back on the free
    // list and the heap stays at the live set.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto warm = cs.eval("(begin (define (run n) (if (< n 20000) (begin (number->string n) "
                            "(run (+ n 1))) #t)) (run 0))");
        CHECK(warm.has_value(), "4608 AC1: warm-up eval");
        const auto before = ev.string_heap_size();
        auto r = cs.eval("(begin (define (run n) (if (< n 20000) (begin (number->string n) "
                         "(run (+ n 1))) #t)) (run 20000))");
        CHECK(r && is_bool(*r) && as_bool(*r), "4608 AC1: mint-and-drop loop evals");
        const auto grown = ev.string_heap_size() - before;
        CHECK(grown <= 1024,
              "4608 AC1: the string heap stays flat across 20k dropped strings (grew " +
                  std::to_string(grown) + " slots, want <= 1024)");
        // The loop's own next mint can drain the free list before the check
        // reads it. A forced sweep after the last mint leaves the released
        // slots parked on the list (and proves the release door ran).
        (void)cs.eval("(gc-heap)");
        CHECK(ev.string_heap_free_slots() > 0,
              "4608 AC1: the reclaim put the dead slots on the free list");
    }

    // AC2: the strings that ARE reachable survive the reclaim: an env
    // frame binding, a pair, a vector, a closure capture and a let
    // cell all keep their content across 20k minted-and-dropped
    // strings (5 of 5). `run` counts UP from its argument to 20000,
    // so the call must start at 0: (run 20000) is zero iterations and
    // the survival program would never mint a string, so the reclaim
    // would never fire and the free-slot check below would read 0.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto r =
            cs.eval("(begin"
                    " (define (run n) (if (< n 20000) (begin (number->string n) (run (+ n 1))) #t))"
                    " (define s (number->string 42))"
                    " (define p (cons s 1))"
                    " (define v (vector s))"
                    " (define f (lambda () s))"
                    " (define c (let ((x s)) (lambda () x)))"
                    " (run 0)"
                    " (+ (+ (+ (+ (if (string=? s \"42\") 1 0)"
                    "            (if (string=? (car p) \"42\") 1 0))"
                    "           (if (string=? (vector-ref v 0) \"42\") 1 0))"
                    "          (if (string=? (f) \"42\") 1 0))"
                    "         (if (string=? (c) \"42\") 1 0)))");
        CHECK(r && is_int(*r), "4608 AC2: survival program evals");
        CHECK(r && is_int(*r) && as_int(*r) == 5,
              "4608 AC2: live strings survive the reclaim (env/pair/vector/closure/cell), got " +
                  (r && is_int(*r) ? std::to_string(as_int(*r)) : std::string("no result")) +
                  " of 5");
        (void)cs.eval("(gc-heap)"); // park the last dead batch (see AC1)
        CHECK(ev.string_heap_free_slots() > 0,
              "4608 AC2: the reclaim ran under the survival program too");
    }

    // AC3: the source cite — the string heap is part of the mark and
    // the release, the free list lives in the string-heap owner.
    const auto gc = read_file("src/compiler/evaluator_gc.cpp") +
                    read_file("src/compiler/gc_marker.hh") +
                    read_file("src/compiler/gc_marker.cpp");
    CHECK(gc.find("seen_string") != std::string::npos,
          "4608 AC3: the reclaim marks the string slots");
    CHECK(gc.find("release_unreachable_string_slots") != std::string::npos,
          "4608 AC3: the reclaim releases the unreachable string slots");
    const auto heap = read_file("src/compiler/locked_string_heap.hh");
    CHECK(heap.find("release_unmarked") != std::string::npos,
          "4608 AC3: the string heap owns the free list");
    CHECK(heap.find("invalidate_cp_index_locked") != std::string::npos,
          "4608 AC3: a reused slot drops its cached code-point index");

    // Issue #5431: the empty string is immutable and has exactly one heap
    // representation, slot 0 (minted at construction, never reclaimed). It
    // must not be a fresh empty slot that a later reclaim can recycle into
    // unrelated text. Covers both the tree-walker literal and a define call
    // that can dispatch through the IR cache.
    {
        CompilerService cs;
        auto& ev5431 = cs.evaluator();
        auto lit = cs.eval(std::string(2, '"'));
        CHECK(lit && is_string(*lit) && ev5431.string_at(as_string_idx(*lit)).empty(),
              "5431: the empty literal stays empty");
        auto call_src =
            std::string("(begin (define (empty-5431) ") + std::string(2, '"') + ") (empty-5431))";
        auto call = cs.eval(call_src);
        CHECK(call && is_string(*call) && ev5431.string_at(as_string_idx(*call)).empty(),
              "5431: an empty function result stays empty");
    }
}

// ── Issue #4613: the file-mode reclaim frees the vector->list pairs,
// the list->vector results and the (hash) tables ──
// The reclaim recycled pairs, cells and closures, but the three
// primitives below minted their objects OUTSIDE the evaluator mint
// path: vector->list pushed the pairs straight into pairs_, list->vector
// pushed the result vector straight into vector_heap_, and (hash)
// published a fresh FlatHashTable every call. None of them consulted the
// reclaim free lists, and none of them counted toward the reclaim
// window, so a loop that minted and dropped one of them grew the heap
// (and the RSS) linearly:
//   (vector->list v), 64 slots    ~3.2 KB per iteration
//   (list->vector l), 64 elements ~0.55 KB per iteration
//   (hash)                       ~0.57 KB per iteration
// The mint now goes through mint_pair / mint_vector / mint_hash_table
// (the free-list path) and the hash table the reclaim proved
// unreachable is released onto the hash free list.
static void ac4613_pair_vector_hash_reclaim() {
    std::println("\n--- #4613: vector->list / list->vector / (hash) reclaim ---");

    // AC1: a vector->list loop keeps the pair heap flat. Pre-fix the
    // loop grew pairs_ by one slot per element (1.28M slots for 20k
    // iterations of a 64-slot vector); post-fix the dead pairs go back
    // on the free list and pairs_ stays at the live set.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto warm =
            cs.eval("(begin (define v (make-vector 64 0))"
                    " (define (run n) (if (< n 20000) (begin (vector->list v) (run (+ n 1))) #t))"
                    " (run 0))");
        CHECK(warm.has_value(), "4613 AC1: warm-up eval");
        const auto before = ev.pairs_size();
        auto r =
            cs.eval("(begin (define v (make-vector 64 0))"
                    " (define (run n) (if (< n 20000) (begin (vector->list v) (run (+ n 1))) #t))"
                    " (run 20000))");
        CHECK(r && is_bool(*r) && as_bool(*r), "4613 AC1: the vector->list loop evals");
        const auto grown = ev.pairs_size() - before;
        CHECK(grown <= 1024,
              "4613 AC1: the pair heap stays flat across 20k vector->list calls (grew " +
                  std::to_string(grown) + " pairs, want <= 1024)");
        // Issue #5662: a dead tail may be trimmed from pairs_ instead of
        // being pushed onto the reuse freelist. Either way the loop keeps
        // the pair high-water mark flat; assert that reclaim door.
        CHECK(ev.pair_heap_free_slots() > 0 || ev.pairs_size() <= before + 1024,
              "4613 AC1: the reclaim kept the dead pairs out of the high-water mark");
    }

    // AC2: a list->vector loop keeps the vector heap flat. Pre-fix the
    // loop grew vector_heap_ by one slot (and one element buffer) per
    // call; post-fix the dead vectors go back on the free list and the
    // next conversion reuses the slot (and its buffer).
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto warm =
            cs.eval("(begin (define l (list 1 2 3 4 5 6 7 8 9 10 11 12))"
                    " (define (run n) (if (< n 20000) (begin (list->vector l) (run (+ n 1))) #t))"
                    " (run 0))");
        CHECK(warm.has_value(), "4613 AC2: warm-up eval");
        const auto before = ev.vector_heap_size();
        auto r =
            cs.eval("(begin (define l (list 1 2 3 4 5 6 7 8 9 10 11 12))"
                    " (define (run n) (if (< n 20000) (begin (list->vector l) (run (+ n 1))) #t))"
                    " (run 20000))");
        CHECK(r && is_bool(*r) && as_bool(*r), "4613 AC2: the list->vector loop evals");
        const auto grown = ev.vector_heap_size() - before;
        CHECK(grown <= 1024,
              "4613 AC2: the vector heap stays flat across 20k list->vector calls (grew " +
                  std::to_string(grown) + " vectors, want <= 1024)");
        (void)cs.eval("(gc-heap)"); // park the last dead batch (see 4608 AC1)
        // Reclaim has two doors: the incremental sweep pushes dead ids on the
        // reuse freelist, the full tree-walker sweep compacts and clears that
        // list. Either way the high-water mark stays flat, so accept both —
        // same shape as the pair check above (4613 AC1).
        CHECK(ev.vector_heap_free_slots() > 0 || ev.vector_heap_size() <= before + 1024,
              "4613 AC2: the reclaim kept the dead vectors out of the high-water mark");
    }

    // AC3: an (hash) mint-and-drop loop keeps the hash table count
    // flat. Pre-fix every (hash) published a fresh table block
    // (~560 bytes) that nothing ever freed; post-fix the table the
    // reclaim proved unreachable is released and its slot reused.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto warm =
            cs.eval("(begin (define (run n) (if (< n 20000) (begin (hash) (run (+ n 1))) #t))"
                    " (run 0))");
        CHECK(warm.has_value(), "4613 AC3: warm-up eval");
        const auto before = ev.hash_table_slots();
        auto r = cs.eval("(begin (define (run n) (if (< n 20000) (begin (hash) (run (+ n 1))) #t))"
                         " (run 20000))");
        CHECK(r && is_bool(*r) && as_bool(*r), "4613 AC3: the (hash) loop evals");
        const auto grown = ev.hash_table_slots() - before;
        CHECK(grown <= 1024,
              "4613 AC3: the hash table count stays flat across 20k (hash) calls (grew " +
                  std::to_string(grown) + " tables, want <= 1024)");
        CHECK(ev.hash_tables_released_total() > 0,
              "4613 AC3: the reclaim released the dead hash tables");
    }

    // AC4: the objects that ARE reachable survive the reclaim: a live
    // vector, a live list and a live (hash) table all keep their
    // content across 20k mint-and-drop iterations (3 of 3).
    {
        CompilerService cs;
        auto r = cs.eval(
            "(begin"
            " (define v (make-vector 4 7))"
            " (define l (list 1 2 3 4))"
            " (define h (hash \"k\" 9))"
            " (define (run n) (if (< n 20000) (begin (vector->list v) (list->vector l) (hash)"
            " (run (+ n 1))) #t))"
            " (run 20000)"
            " (+ (if (= (vector-ref v 0) 7) 1 0)"
            "    (if (= (car l) 1) 1 0)"
            "    (if (equal? (hash-ref h \"k\") 9) 1 0)))");
        CHECK(r && is_int(*r), "4613 AC4: survival program evals");
        CHECK(r && is_int(*r) && as_int(*r) == 3,
              "4613 AC4: the live vector / list / hash survive the reclaim (3 of 3), got " +
                  (r && is_int(*r) ? std::to_string(as_int(*r)) : std::string("no result")));
    }

    // AC5: the source cite - the three primitives mint through the
    // evaluator heap and the reclaim releases the hash tables.
    const auto prims = read_file("src/compiler/evaluator_primitives_vector.cpp");
    CHECK(prims.find("ev.mint_pair(*it, result") != std::string::npos,
          "4613 AC5: vector->list mints the pairs through the evaluator heap");
    CHECK(prims.find("ev.mint_vector(std::move(elems)") != std::string::npos,
          "4613 AC5: list->vector mints the vector through the evaluator heap");
    CHECK(prims.find("ev.mint_hash_table(ht)") != std::string::npos,
          "4613 AC5: (hash) publishes the table through the evaluator heap");
    const auto gc = read_file("src/compiler/evaluator_gc.cpp") +
                    read_file("src/compiler/gc_marker.hh") +
                    read_file("src/compiler/gc_marker.cpp");
    CHECK(gc.find("release_unreachable_hash_tables(seen_hash, hash_at_mark") != std::string::npos,
          "4613 AC5: the reclaim releases the unreachable hash tables");
}

// ── Issue #5658: json-parse / stats:get result tables are evaluator-owned ──
// json-parse and the observation emitters used to append their result
// FlatHashTable straight to g_hash_tables and stamp the JIT owner. The
// file-mode reclaim only releases tables with hash_owned_ set, so every
// parsed object (and every stats:get) kept its ~560-byte block forever:
// a parse-and-drop loop grew RSS linearly. Both paths now publish through
// mint_hash_table, so the slot is evaluator-owned, counted in the reclaim
// window, and reused after the mark proves it unreachable.
static void ac5658_json_parse_hash_reclaim() {
    std::println("\n--- #5658: json-parse / stats:get hash reclaim ---");
    constexpr const char* kTickJson =
        R"({\"op\":\"tick\",\"jump\":0,\"slide\":0,\"lane\":1,\"skill\":0,\"combo\":2,\"near\":1,\"overtakes\":0,\"level\":21,\"hearts\":3,\"dt\":16,\"x\":2600.8})";

    // AC1: a json-parse mint-and-drop loop keeps the hash table count
    // flat and the reclaim releases the dead tables.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        const std::string warmup =
            std::string("(begin (define j \"") + kTickJson +
            "\") (define (run n) (if (< n 2000) (begin (json-parse j) (run (+ n 1))) #t)) (run 0))";
        CHECK(cs.eval(warmup).has_value(), "5658 AC1: json-parse warm-up eval");
        const auto before = ev.hash_table_slots();
        const auto released_before = ev.hash_tables_released_total();
        const std::string loop = std::string("(begin (define j \"") + kTickJson +
                                 "\") (define (run n) (if (< n 30000) (begin (json-parse j) (run "
                                 "(+ n 1))) #t)) (run 0))";
        auto r = cs.eval(loop);
        CHECK(r && is_bool(*r) && as_bool(*r), "5658 AC1: json-parse loop evals");
        const auto grown = ev.hash_table_slots() - before;
        CHECK(grown <= 1024,
              "5658 AC1: the hash table count stays flat across 30k json-parse calls (grew " +
                  std::to_string(grown) + " tables, want <= 1024)");
        CHECK(ev.hash_tables_released_total() > released_before,
              "5658 AC1: the reclaim released the dead json-parse tables");
    }

    // AC2: the same for a stats:get loop (the observation emitter path).
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(
            cs.eval(
                  R"((begin (define (run n) (if (< n 2000) (begin (stats:get "gc-heap-stats") (run (+ n 1))) #t)) (run 0)))")
                .has_value(),
            "5658 AC2: stats:get warm-up eval");
        const auto before = ev.hash_table_slots();
        const auto released_before = ev.hash_tables_released_total();
        auto r = cs.eval(
            R"((begin (define (run n) (if (< n 20000) (begin (stats:get "gc-heap-stats") (run (+ n 1))) #t)) (run 0)))");
        CHECK(r && is_bool(*r) && as_bool(*r), "5658 AC2: stats:get loop evals");
        // #5737 charges hash tables by bytes: a stats:get table is a
        // handful of bytes, so the 256 KB trigger admits thousands of
        // dead tables between marks. Collect, then measure the slot door.
        auto gc = cs.eval("(gc-heap)");
        CHECK(gc && is_bool(*gc), "5658 AC2: gc-heap after the stats:get loop");
        const auto grown = ev.hash_table_slots() - before;
        CHECK(grown <= 1024,
              "5658 AC2: the hash table count stays flat across 20k stats:get calls (grew " +
                  std::to_string(grown) + " tables, want <= 1024)");
        CHECK(ev.hash_tables_released_total() > released_before,
              "5658 AC2: the reclaim released the dead stats tables");
    }

    // AC3: source cite — both paths publish through the evaluator mint.
    const auto json_src = read_file("src/compiler/evaluator_primitives_json.cpp");
    CHECK(json_src.find("ev.mint_hash_table(ht)") != std::string::npos,
          "5658 AC3: json-parse publishes through the evaluator mint");
    const auto mem_src = read_file("src/compiler/evaluator_primitives_memory.cpp");
    CHECK(mem_src.find("ev.mint_hash_table(ht)") != std::string::npos,
          "5658 AC3: gc-heap-stats publishes through the evaluator mint");

    // AC4 (2026-12-09 review): the name-resolution cache ceiling is
    // budget-scaled (AURA_HEAP_MAX/16 clamped to [8 MiB, 32 MiB]) and the
    // stats face publishes the effective value, so a small machine cannot
    // spend most of its budget on one memo. A fresh CompilerService per
    // budget: the cap is sampled once per Evaluator.
    {
        const char* prev = ::getenv("AURA_HEAP_MAX");
        const std::string prev_val = prev != nullptr ? prev : "";
        const bool had_prev = prev != nullptr;
        ::aura::config::test_setenv("AURA_HEAP_MAX", "256M", 1);
        {
            CompilerService small;
            auto r = small.eval("(hash-ref (stats:get \"gc-heap-stats\") \"name-res-cap\" -1)");
            CHECK(r && is_int(*r) && as_int(*r) == 16 * 1024 * 1024,
                  "AC4: a 256M budget caps the name-res cache at 16 MiB");
        }
        ::aura::config::test_setenv("AURA_HEAP_MAX", "2G", 1);
        {
            CompilerService large;
            auto r = large.eval("(hash-ref (stats:get \"gc-heap-stats\") \"name-res-cap\" -1)");
            CHECK(r && is_int(*r) && as_int(*r) == 32 * 1024 * 1024,
                  "AC4: a 2G budget keeps the 32 MiB ceiling");
        }
        if (had_prev)
            ::aura::config::test_setenv("AURA_HEAP_MAX", prev_val.c_str(), 1);
        else
            ::aura::config::test_unsetenv("AURA_HEAP_MAX");
    }
}

// ── Issue #4525: float allocation pressure vs #4474 whole-heap reclaim ──
// Spike verdict (see close comment): boxed floats are bump-allocated in
// lib/runtime.c's float_pool — OUTSIDE the mark heap — so pure float loops
// fire zero whole-heap marks (M1/M4: 200k iters → marks=0) and a float
// nursery would need float-liveness roots that do not exist (the pool is
// process-global across evaluators). The real burst cost is let/cons
// garbage re-firing the mark at the 128 floor cadence (M5: 200k-iter
// let-cell loop → 1562 marks ≈ +15% wall). Landed shape: the issue's
// minimum — a burst-escalating #4474 window (double when <half the
// window's mints survived), the 128 floor, live/16 scaling, and a
// ceiling that is heap-proportional since the #4474 third reopen
// (max(32768, live/4)) — small-heap bursts still clamp at 32768.
static void ac4525_burst_rebalance() {
    std::println("\n--- #4525: burst-escalating reclaim window ---");
    using clock = std::chrono::steady_clock;
    const auto ms = [](clock::duration d) {
        return std::chrono::duration_cast<std::chrono::microseconds>(d).count() / 1000.0;
    };

    // AC1: pure float loop drives ZERO whole-heap marks — boxed-scalar
    // allocation is decoupled from the #4474 window (post-#4502 float
    // pool). Pins the decoupling: a future change that counts float
    // boxes against the window trips this AC.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto m0 = ev.file_heap_reclaim_runs_for_test();
        const auto t0 = clock::now();
        const auto r =
            cs.eval("(begin (define (lp i acc) (if (< i 50000) (lp (+ i 1) (+ acc 1.0)) acc))"
                    " (lp 0 0.0))");
        const auto wall = ms(clock::now() - t0);
        const auto marks = ev.file_heap_reclaim_runs_for_test() - m0;
        CHECK(r.has_value() && is_float(*r) && as_float(*r) == 50000.0,
              "4525 AC1: pure float loop returns 50000.0");
        CHECK(marks == 0, "4525 AC1: float loop fires zero whole-heap marks (got " +
                              std::to_string(marks) + ")");
        CHECK(ev.file_heap_allocs_since_reclaim() <= 4,
              "4525 AC1: float boxes do not advance the reclaim window (got " +
                  std::to_string(ev.file_heap_allocs_since_reclaim()) + " mints for 50k boxes)");
        std::println("    4525 AC1: 50k-iter float loop wall={:.1f}ms marks={}", wall, marks);
    }

    // AC2: burst escalation — a young-garbage let-cell loop re-fires the
    // mark at the floor cadence today (2000 mints ≈ 15 marks); the
    // #4525 window doubling cuts the mark count to ~4 while garbage
    // between reclaims stays bounded by the (doubled) trigger window.
    // Issue #4599: an uncaptured let no longer mints a cell. The burst
    // oracle set!s the binding so the let still allocates. Bounds stay.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto m0 = ev.file_heap_reclaim_runs_for_test();
        const auto c0 = ev.cells_size();
        const auto t0 = clock::now();
        const auto r = cs.eval("(begin (define (lp i acc) (if (< i 2000) (lp (+ i 1) (let ((x (+ "
                               "acc 1.0))) (begin (set! x x) x)))"
                               " acc)) (lp 0 0.0))");
        const auto wall = ms(clock::now() - t0);
        const auto marks = ev.file_heap_reclaim_runs_for_test() - m0;
        const auto grown = ev.cells_size() - c0;
        CHECK(r.has_value() && is_float(*r) && as_float(*r) == 2000.0,
              "4525 AC2: let-cell burst loop returns 2000.0");
        CHECK(marks <= 8, "4525 AC2: burst loop mark count drops (got " + std::to_string(marks) +
                              ", floor cadence would be ~15)");
        CHECK(ev.file_heap_allocs_trigger_for_test() >= 512,
              "4525 AC2: window escalated past the floor (got " +
                  std::to_string(ev.file_heap_allocs_trigger_for_test()) + ")");
        CHECK(grown <= 2560,
              "4525 AC2: garbage stays ~one trigger window (grew " + std::to_string(grown) + ")");
        std::println("    4525 AC2: 2k-iter let-cell loop wall={:.1f}ms marks={} grown={}", wall,
                     marks, grown);
    }

    // AC3: escalation clamps at the #4474 ceiling — a long burst loop's
    // window saturates at 32768 and garbage between reclaims stays
    // bounded (the #4474 cap still bounds the nursery-ward garbage).
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto m0 = ev.file_heap_reclaim_runs_for_test();
        const auto c0 = ev.cells_size();
        const auto r = cs.eval("(begin (define (lp i acc) (if (< i 100000) (lp (+ i 1) (let ((x (+ "
                               "acc 1.0))) (begin (set! x x) x)))"
                               " acc)) (lp 0 0.0))");
        const auto marks = ev.file_heap_reclaim_runs_for_test() - m0;
        const auto grown = ev.cells_size() - c0;
        CHECK(r.has_value() && is_float(*r) && as_float(*r) == 100000.0,
              "4525 AC3: 100k-iter burst loop returns 100000.0");
        CHECK(ev.file_heap_allocs_trigger_for_test() == 32768,
              "4525 AC3: escalation clamps at the 32768 ceiling");
        CHECK(marks <= 20, "4525 AC3: ceiling window amortizes the mark (got " +
                               std::to_string(marks) + ", floor cadence would be ~781)");
        CHECK(grown <= 34816, "4525 AC3: garbage bounded by the 32768 ceiling (grew " +
                                  std::to_string(grown) + ")");
    }

    // AC4: live-dominant loops keep the plain #4474 scaling — no burst
    // doubling when the mark finds most of the window's mints alive.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto fill = cs.eval("(begin (define v (make-vector 48000 0))"
                            "(define (f i) (if (< i 48000)"
                            "(begin (vector-set! v i (cons i i)) (f (+ i 1))) #f)) (f 0))");
        CHECK(fill.has_value(), "4525 AC4: 48k-pair live fill evals");
        (void)ev.reclaim_tw_unreachable({}, {});
        const auto trig0 = ev.file_heap_allocs_trigger_for_test();
        CHECK(trig0 >= 1400,
              "4525 AC4: scaled window from the 48k live set (got " + std::to_string(trig0) + ")");
        const auto m0 = ev.file_heap_reclaim_runs_for_test();
        const auto r = cs.eval("(begin (define (lp i acc) (if (< i 3000) (lp (+ i 1) (let ((x (+ "
                               "acc 1.0))) (begin (set! x x) x)))"
                               " acc)) (lp 0 0.0))");
        const auto marks = ev.file_heap_reclaim_runs_for_test() - m0;
        CHECK(r.has_value() && is_float(*r) && as_float(*r) == 3000.0,
              "4525 AC4: live-dominant burst loop returns 3000.0");
        CHECK(marks <= 1, "4525 AC4: live-dominant loop marks at the scaled cadence (got " +
                              std::to_string(marks) + ", want <= 1)");
        CHECK(ev.file_heap_allocs_trigger_for_test() < 2 * trig0,
              "4525 AC4: no burst doubling when the live set dominates");
    }
}

// ── Issue #4350 / #4474: top-level closures must not copy all of top_ ──
// Every TW closure capture copied the whole capturing env, so K top-level
// procedure defines held ~K^2/2 frame bindings: each primitive reference
// (an index miss) scanned the copy (#4350), and the file-mode reclaim mark
// walked every copy per window, fired by each `let` cell (#4474). A
// top-level closure now captures an empty frame and reads globals through
// the live top_ consult.
static std::string defs_program(int k, int iters, const char* body) {
    std::string src = "(begin ";
    for (int i = 0; i < k; ++i)
        src += "(define (filler" + std::to_string(i) + " x) (+ x " + std::to_string(i) + "))";
    src += "(define (g x) (let ((r 1)) r))";
    src += "(define (run) (let loop ((i 0)) (if (< i " + std::to_string(iters) + ") (begin ";
    src += body;
    src += " (loop (+ i 1))) i)))";
    src += "(run))";
    return src;
}

static void ac4350_4474_top_level_capture() {
    std::println("\n--- #4350/#4474: top-level closures capture live top_ ---");
    constexpr int kDefs = 2000;
    // AC1: frame bindings stay O(K), not O(K^2).
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto r = cs.eval(defs_program(kDefs, 10, "0"));
        CHECK(r && is_int(*r) && as_int(*r) == 10, "4350 AC1: 2000-define program runs");
        std::size_t total = 0;
        for (std::size_t id = 0; id < ev.env_frames_size(); ++id) {
            const auto& fr = ev.env_frame(static_cast<std::uint32_t>(id) /* EnvId */);
            total += fr.bindings_symid_.size() + fr.bindings_.size();
        }
        CHECK(total < 20u * kDefs, "4350 AC1: frame bindings O(K) for K top-level defines (got " +
                                       std::to_string(total) +
                                       ", K^2/2 = " + std::to_string(kDefs * kDefs / 2) + ")");
    }
    // AC2: semantics through the live consult — forward references,
    // redefinition, set! of a global from a top-level closure.
    {
        CompilerService cs;
        auto r = cs.eval("(begin (define (use) (later 5)) (define (later x) (* x 2))"
                         "(define gx 1) (define (read-gx) gx) (define gx 40)"
                         "(define n 0) (define (bump!) (set! n (+ n 1)) n) (bump!) (bump!)"
                         "(+ (use) (read-gx) (bump!) n))");
        CHECK(r && is_int(*r) && as_int(*r) == 10 + 40 + 3 + 3,
              "4350 AC2: forward ref / redefine / global set! through live top_");
    }
    // AC3: per-iteration cost of a primitive-referencing loop and of a
    // `let` no longer grows with the number of top-level defines. Generous
    // bound (3x, best of 3) — pre-fix ratios were ~3.4x (empty loop) and
    // ~150x (`let`) at K=4000.
    for (const char* body : {"0", "(g 1)"}) {
        auto timed = [&](int k) {
            CompilerService cs;
            auto r0 = cs.eval(defs_program(k, 20000, body));
            if (!r0 || !is_int(*r0))
                return -1.0;
            double best = 1e18;
            for (int rep = 0; rep < 3; ++rep) {
                const auto t0 = std::chrono::steady_clock::now();
                auto r = cs.eval("(run)");
                const auto t1 = std::chrono::steady_clock::now();
                if (!r)
                    return -1.0;
                best = std::min(best, std::chrono::duration<double, std::milli>(t1 - t0).count());
            }
            return best;
        };
        const double small = timed(0);
        const double big = timed(4000);
        CHECK(small > 0 && big > 0, std::string("4350 AC3: loop evals (body ") + body + ")");
        CHECK(big < 3.0 * small + 5.0,
              std::string("4350/4474 AC3: K=4000 within 3x of K=0 (body ") + body + ", " +
                  std::to_string(big) + " ms vs " + std::to_string(small) + " ms)");
    }
    // AC4 (#4474): procedure defines in a required module share one capture
    // frame (letrec cells are identical for every closure in the module body)
    // instead of K copies of the module env; private helpers and forward
    // references still resolve.
    auto module_program = [](int k) {
        const std::string path = "/tmp/aura_4474_mod_" + std::to_string(k) + ".aura";
        std::ofstream mod(path);
        mod << "(export modfwd dummy1)\n(define (modfwd x) (modpriv (* x 2)))\n"
               "(define (modpriv x) (+ x 1))\n";
        // dummy1 is exported, so even the K=0 baseline defines two procs.
        for (int i = 0; i < std::max(k, 2); ++i)
            mod << "(define (dummy" << i << " x) (+ x " << i << "))\n";
        mod.close();
        return "(begin (require \"" + path +
               "\" all:) (define (g x) (let ((r 1)) r))"
               "(define (run) (let loop ((i 0)) (if (< i 20000) (begin (g 1) (loop (+ i 1))) i)))"
               "(+ (modfwd 5) (dummy1 1)))";
    };
    {
        constexpr int kMod = 2000;
        CompilerService cs;
        auto& ev = cs.evaluator();
        const auto before = ev.env_frames_size();
        auto r = cs.eval(module_program(kMod));
        CHECK(r && is_int(*r) && as_int(*r) == 11 + 2,
              "4474 AC4: module forward ref + private helper resolve");
        std::size_t total = 0;
        for (std::size_t id = before; id < ev.env_frames_size(); ++id) {
            const auto& fr = ev.env_frame(static_cast<std::uint32_t>(id) /* EnvId */);
            total += fr.bindings_symid_.size() + fr.bindings_.size();
        }
        CHECK(total < 20u * kMod, "4474 AC4: module frame bindings O(K) for K module procs (got " +
                                      std::to_string(total) + ")");
        auto timed_mod = [&](int k) {
            CompilerService c2;
            auto r0 = c2.eval(module_program(k));
            if (!r0 || !is_int(*r0))
                return -1.0;
            double best = 1e18;
            for (int rep = 0; rep < 3; ++rep) {
                const auto t0 = std::chrono::steady_clock::now();
                auto rr = c2.eval("(run)");
                const auto t1 = std::chrono::steady_clock::now();
                if (!rr)
                    return -1.0;
                best = std::min(best, std::chrono::duration<double, std::milli>(t1 - t0).count());
            }
            return best;
        };
        const double small = timed_mod(0);
        const double big = timed_mod(kMod);
        CHECK(small > 0 && big > 0, "4474 AC4: module let loop evals");
        CHECK(big < 3.0 * small + 5.0, "4474 AC4: module K=2000 let within 3x of K=0 (" +
                                           std::to_string(big) + " ms vs " + std::to_string(small) +
                                           " ms)");
    }
}

// ── Issue #4599: call-path name-resolution cache (phase 2) ──
// Phase 1 cached prim calls + cells per node. This phase finishes payoff
// step 1 on the call path: a body-pool frame binding for the callee name
// skips the resolve + string probes, the "not a prim" decision is cached
// per call node (host, generation/snapshot guarded, prim-table names
// refused), and and/or clause lists are cached. The load-robust oracle
// is the StringPool shared-lock reader counter: a hot self-TCO loop must
// perform zero pool resolves, and a loop with one materialized closure
// call per iteration must show only the bind mirror's one resolve.
static void ac4599_call_resolve_cache() {
    std::println("\n--- #4599: call-path resolve cache (phase 2) ---");
    // AC1: semantics preserved through every fast path (later calls of
    // each shape ride the cache).
    {
        CompilerService cs;
        auto r1 = cs.eval("(begin (define (gs4599 x) (let ((+ (lambda (a b) (* a b)))) (+ 3 4)))"
                          " (gs4599 1) (gs4599 1))");
        CHECK(r1 && is_int(*r1) && as_int(*r1) == 12,
              "4599 AC1: prim-valued let shadow keeps calling the lambda (12)");
        auto r2 = cs.eval("(begin (define (lp4599) (let loop ((i 0) (acc 0))"
                          " (if (< i 5) (loop (+ i 1) (+ acc 1)) acc)))"
                          " (lp4599) (lp4599))");
        CHECK(r2 && is_int(*r2) && as_int(*r2) == 5,
              "4599 AC1: self-TCO loop with local callee still iterates (5)");
        auto r3 = cs.eval("(begin (define (a4599) (if (and #f (car ())) 1 0))"
                          " (a4599) (a4599) (a4599))");
        CHECK(r3 && is_int(*r3) && as_int(*r3) == 0,
              "4599 AC1: cached and short-circuits before the error (0)");
        auto r4 = cs.eval("(begin (define (o4599) (if (or 7 (car ())) 4 9))"
                          " (o4599) (o4599) (o4599))");
        CHECK(r4 && is_int(*r4) && as_int(*r4) == 4,
              "4599 AC1: cached or short-circuits before the error (4)");
        auto r5 = cs.eval("(begin (define (q4599) (w4599)) (define (w4599) 1)"
                          " (q4599) (q4599))");
        CHECK(r5 && is_int(*r5) && as_int(*r5) == 1,
              "4599 AC1: top closure call through the cached decision (1)");
        auto r6 = cs.eval("(begin (define (w4599) 99) (q4599))");
        CHECK(r6 && is_int(*r6) && as_int(*r6) == 99,
              "4599 AC1: re-define is visible through the cell (99)");
    }

    // AC2: a late define invalidates the stored not-prim decision (top
    // bind generation bump) — the cached shape must not pin unbound.
    {
        CompilerService cs;
        auto r1 = cs.eval("(define (u4599) zz4599late)");
        CHECK(r1.has_value(), "4599 AC2: callee-first define lands");
        auto r2 = cs.eval("(u4599)");
        CHECK(!r2.has_value() || is_error(*r2), "4599 AC2: call before the late define fails");
        auto r3 = cs.eval("(define zz4599late 42)");
        CHECK(r3.has_value(), "4599 AC2: late define lands");
        auto r4 = cs.eval("(u4599)");
        CHECK(r4 && is_int(*r4) && as_int(*r4) == 42,
              "4599 AC2: late define visible after invalidation (42)");
    }

    // AC3: the hot self-TCO loop's per-iteration pool-read budget. The
    // call-path caches (cached and, local callee, cached prim args, the
    // not-a-prim decision) remove the prelude resolves; the ceiling here
    // covers the remaining per-visit machinery and is the number the
    // next phases ratchet down. The reader counter is process-global;
    // this thread is the only active evaluator here.
    {
        CompilerService cs;
        (void)cs.eval("(begin (define (run4599z) (let loop ((i 0))"
                      "   (if (and (<= 0 i) (< i 2000)) (loop (+ i 1)) i))))");
        auto warm = cs.eval("(run4599z)");
        CHECK(warm && is_int(*warm) && as_int(*warm) == 2000, "4599 AC3: warm loop runs");
        // Hot threshold is 2, so the second call lowers and queues the
        // compile. #5739's pacer also arms on the first hot run. The second
        // warm absorbs both one-time paths so only the loop's own
        // per-iteration reads are billed.
        auto warm2 = cs.eval("(run4599z)");
        CHECK(warm2 && is_int(*warm2) && as_int(*warm2) == 2000,
              "4599 AC3: second warm absorbs the tier compile");
        const auto t0 = aura::ast::stringpool_intern_concurrent_readers_total();
        auto hot = cs.eval("(run4599z)");
        const auto t1 = aura::ast::stringpool_intern_concurrent_readers_total();
        CHECK(hot && is_int(*hot) && as_int(*hot) == 2000, "4599 AC3: hot loop runs");
        // 8/iter is the loop's own ceiling; #5739 leaves a handful of
        // one-time run reads (30 measured), far below a per-visit prelude.
        CHECK(t1 - t0 <= 8ULL * 2000 + 64,
              "4599 AC3: hot loop pool reads stay within the 8/iter budget + one-time prelude "
              "(got " +
                  std::to_string(t1 - t0) + " for 2000 iterations)");
    }

    // AC4: a loop with one materialized closure call per iteration pays
    // the materialize/bind path per call (payoff step 3, not this
    // phase); the prelude resolve + probes are silent after the cache
    // forms. 16 reads/iter is the measured ceiling, pinned so a
    // reintroduced per-visit string prelude cannot pass silently.
    {
        CompilerService cs;
        constexpr int kIters = 2000;
        (void)cs.eval("(begin (define (f1_4599c x) x)"
                      " (define (run4599c) (let loop ((i 0))"
                      "   (if (< i 2000) (begin (f1_4599c 1) (loop (+ i 1))) i))))");
        auto warm = cs.eval("(run4599c)");
        CHECK(warm && is_int(*warm) && as_int(*warm) == kIters, "4599 AC4: warm call loop runs");
        const auto t0 = aura::ast::stringpool_intern_concurrent_readers_total();
        auto hot = cs.eval("(run4599c)");
        const auto t1 = aura::ast::stringpool_intern_concurrent_readers_total();
        CHECK(hot && is_int(*hot) && as_int(*hot) == kIters, "4599 AC4: hot call loop runs");
        CHECK(t1 - t0 <= 16ULL * kIters,
              "4599 AC4: call loop pool reads stay within the 16/iter budget (got " +
                  std::to_string(t1 - t0) + " for " + std::to_string(kIters) + " calls)");
    }

    // AC5: relative budget — a 4000-define (f1 1) loop stays within 1.2x
    // of the 0-define loop (min of 3 reps each; the per-call work is
    // define-count independent after the cache). #4343/#4350/#4474.
    {
        using clock = std::chrono::steady_clock;
        auto prog = [](int k) {
            std::string s = "(begin (define (f1_4599d x) x)";
            for (int i = 0; i < k; ++i)
                s += "(define (fill4599_" + std::to_string(i) + " x) x)";
            s += " (define (run4599d) (let loop ((i 0))"
                 "   (if (< i 20000) (begin (f1_4599d 1) (loop (+ i 1))) i))) (run4599d))";
            return s;
        };
        // Interleaved reps: concurrent CI load inflates both sides; the
        // per-side min tracks the true ratio.
        CompilerService c_small;
        CompilerService c_big;
        auto r0s = c_small.eval(prog(0));
        auto r0b = c_big.eval(prog(4000));
        CHECK(r0s && is_int(*r0s) && r0b && is_int(*r0b), "4599 AC5: define-count loops eval");
        double small = 1e18, big = 1e18;
        for (int rep = 0; rep < 5; ++rep) {
            auto t0 = clock::now();
            auto rs = c_small.eval("(run4599d)");
            auto t1 = clock::now();
            if (rs && is_int(*rs))
                small = std::min(small, std::chrono::duration<double, std::milli>(t1 - t0).count());
            t0 = clock::now();
            auto rb = c_big.eval("(run4599d)");
            t1 = clock::now();
            if (rb && is_int(*rb))
                big = std::min(big, std::chrono::duration<double, std::milli>(t1 - t0).count());
        }
        CHECK(small > 0 && big > 0, "4599 AC5: both define-count loops eval");
        CHECK(big < 1.2 * small + 2.0, "4599 AC5: 4000-define loop within 1.2x of 0-define (" +
                                           std::to_string(big) + " ms vs " + std::to_string(small) +
                                           " ms)");
    }

    // AC6: the same-pool SymId chain read (phase 3) must keep the string
    // walk's exact answers. Every shape here rides the walk on its hot
    // visits (host, same-pool frames, aligned mirrors) and must still
    // resolve through cells, re-defined globals, keyword literals, and
    // unbound-name errors exactly like Env::lookup's string walk.
    {
        CompilerService cs;
        // Free var through the parent frame — the iters shape the walk
        // serves (integer compares, no pool resolve).
        auto r1 = cs.eval("(begin (define (f4599w n) (let loop ((i 0))"
                          "   (if (< i n) (loop (+ i 1)) i)))"
                          " (f4599w 7) (f4599w 7))");
        CHECK(r1 && is_int(*r1) && as_int(*r1) == 7,
              "4599 AC6: free var through the parent frame via the chain walk (7, got " +
                  (r1 ? std::to_string(as_int(*r1))
                      : std::string("nullopt: ") + std::string(r1.error().message)) +
                  ")");
        // set!-through-cell: the walk reads the cell, the deref stays exact.
        auto r2 = cs.eval("(begin (define (gs4599b) (let ((r 1))"
                          "   (let ((bump (lambda () (set! r 2)))) (begin (bump) r))))"
                          " (gs4599b) (gs4599b))");
        CHECK(r2 && is_int(*r2) && as_int(*r2) == 2,
              "4599 AC6: set!-through-cell stays exact through the walk (2, got " +
                  (r2 ? std::to_string(as_int(*r2)) : std::string("nullopt")) + ")");
        // A re-defined global stays visible (walk miss → string walk face).
        auto r3 = cs.eval("(begin (define x4599s 5) (define (sh4599) x4599s))");
        CHECK(r3.has_value(), "4599 AC6: global read lands");
        auto r4 = cs.eval("(sh4599)");
        CHECK(r4 && is_int(*r4) && as_int(*r4) == 5, "4599 AC6: global read via walk/fallback (5)");
        auto r5 = cs.eval("(define x4599s 9)");
        CHECK(r5.has_value(), "4599 AC6: re-define lands");
        auto r6 = cs.eval("(sh4599)");
        CHECK(r6 && is_int(*r6) && as_int(*r6) == 9,
              "4599 AC6: re-defined global visible through the chain (9)");
        // Keyword-named variables still take the keyword intern face.
        auto r7 = cs.eval("(begin (define (kw4599) :foo4599)"
                          "   (if (eq? (kw4599) :foo4599) 1 0))");
        CHECK(r7.has_value() && is_int(*r7) && as_int(*r7) == 1,
              "4599 AC6: keyword variable keeps the keyword intern identity");
        // Unbound names still produce the unbound Diagnostic.
        auto r8 = cs.eval("(begin (define (u4599z) no-such-4599z) (u4599z))");
        CHECK(!r8.has_value() || is_error(*r8),
              "4599 AC6: unbound name still errors through the walk");
        // Deep chain + let shadows between frames: nearest binding wins.
        auto r9 = cs.eval("(begin (define y4599 1)"
                          "   (define (d4599) (let ((y4599 2)) (let loop ((i 0))"
                          "      (if (< i 3) (loop (+ i 1)) y4599))))"
                          " (d4599) (d4599))");
        CHECK(r9 && is_int(*r9) && as_int(*r9) == 2,
              "4599 AC6: let shadow between chain frames wins (2, got " +
                  (r9 ? std::to_string(as_int(*r9)) : std::string("nullopt")) + ")");
    }
}

// ── Issue #4611: the cached prim-call fast path must root its arguments ──
// try_eval_flat_hot's cached primitive-call path evaluates a call's
// arguments into a stack buffer. Pinning that buffer as a GC root only
// AFTER the argument loop left the already-evaluated arguments unrooted
// while a later argument was evaluated: the nested eval reaches the top of
// its own TCO loop, where the periodic file-mode reclaim marks and sweeps
// the heap. An earlier argument's freshly minted pair was then unreachable
// from any root (env frame / pinned vector / pinned result) and the sweep
// freed it, so the call continued with a dangling pair.
//
// The visible face: (filter (lambda (i) (= (car i) 7)) items) over a
// named-let-built list read freed memory and reported
// "type mismatch — expected Int, got Pair" once the list was long enough
// for the reclaim to fire mid-build (the #4459 128-allocation floor).
static void ac4611_prim_call_arg_rooting() {
    std::println("\n--- #4611: cached prim-call arguments stay rooted across the reclaim ---");
    CompilerService cs;
    auto& ev = cs.evaluator();

    // AC1: the issue repro — a named-let-built list of 1000 elements; the
    // `=` predicate over (car i) keeps the single matching element.
    auto r1 = cs.eval("(begin"
                      " (define items4611 (let loop ((k 0) (acc (list)))"
                      "   (if (= k 1000) acc (loop (+ k 1) (cons (list k) acc)))))"
                      " (equal? (filter (lambda (i) (= (car i) 7)) items4611)"
                      " (quote ((7)))))");
    CHECK(r1 && is_bool(*r1) && as_bool(*r1),
          "4611 AC1: filter with = over (car i) on a 1000-element named-let list returns ((7))");

    // AC2: the `<` predicate over (car i) keeps the three matching elements.
    auto r2 = cs.eval("(begin"
                      " (define items4611b (let loop ((k 0) (acc (list)))"
                      "   (if (= k 1000) acc (loop (+ k 1) (cons (list k) acc)))))"
                      " (equal? (filter (lambda (i) (< (car i) 3)) items4611b)"
                      " (quote ((2) (1) (0)))))");
    CHECK(r2 && is_bool(*r2) && as_bool(*r2), "4611 AC2: filter with < over (car i) on a "
                                              "1000-element named-let list returns ((2) (1) (0))");

    // AC3: the predicate must not read freed memory — no element's car is
    // a pair, so the pair? filter keeps nothing.
    auto r3 = cs.eval("(begin"
                      " (define items4611c (let loop ((k 0) (acc (list)))"
                      "   (if (= k 1000) acc (loop (+ k 1) (cons (list k) acc)))))"
                      " (equal? (filter (lambda (i) (pair? (car i))) items4611c) (quote ())))");
    CHECK(r3 && is_bool(*r3) && as_bool(*r3),
          "4611 AC3: the pair? predicate reads no freed memory (keeps nothing)");

    // AC4: the built list itself stays intact — length, list-ref and the
    // mapped cars all match the named-let construction.
    auto r4 = cs.eval("(begin"
                      " (define items4611d (let loop ((k 0) (acc (list)))"
                      "   (if (= k 1000) acc (loop (+ k 1) (cons (list k) acc)))))"
                      " (and (= (length items4611d) 1000)"
                      "      (= (car (list-ref items4611d 7)) 992)"
                      "      (= (length (map (lambda (i) (car i)) items4611d)) 1000)))");
    CHECK(r4 && is_bool(*r4) && as_bool(*r4),
          "4611 AC4: the named-let-built list stays intact (length / list-ref / map)");

    // AC5: the window was really exercised — the periodic reclaim fired
    // while the list was built, so the ACs above are not vacuous.
    CHECK(ev.file_heap_reclaim_runs_for_test() > 0,
          "4611 AC5: the periodic reclaim fired during the 1000-element build");

    // AC6: the anchor — the cached prim-call path arms a live-count pin
    // before a non-leaf argument can reach a GC safepoint (the lazy
    // ensure_buf_pinned() #5838 form), so an argument that is already
    // evaluated stays a root while a later argument is evaluated.
    const auto src = read_file("src/compiler/evaluator_eval_flat.cpp");
    CHECK(src.find("pin.emplace(TwPinSpan::Live{}, buf.data(), &buf_n);") != std::string::npos,
          "4611 AC6: the cached prim-call path arms its live-count argument pin");
    CHECK(src.find("ensure_buf_pinned();") != std::string::npos,
          "4611 AC6: the argument pin is armed before a potentially-collecting eval");
    CHECK(src.find("buf_n = i + 1;") != std::string::npos,
          "4611 AC6: the pinned buffer publishes each evaluated argument");
}


// ── Issue #4714: per-fiber string nursery + promotion on publish ──
// The arena mints with no lock (unbound LockedStringHeap, per the #4543
// mint contract), promotion deep-copies a batch into the shared heap
// under ONE narrow lock (copy-on-send), and an unpublishing exit drops
// the whole arena. AC1 is a MEASUREMENT: the counter increments inside
// LockedStringHeap::Guard, and a bound-heap control proves it fires.
static std::size_t rss_kb_4714() {
    std::ifstream in("/proc/self/status");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::size_t kb = 0;
            std::sscanf(line.c_str() + 6, "%zu", &kb);
            return kb;
        }
    }
    return 0;
}

static void ac4714_fiber_string_arena() {
    std::println("\n--- #4714 AC1: per-fiber string nursery takes no lock on the fast path ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr int kFibers = 2;
    constexpr int kIters = 4000;
    constexpr int kWarm = 64;
    const std::uint64_t base_fid = 471400;
    const auto content = [](int f, int i) {
        return "s" + std::to_string(f) + "-" + std::to_string(i);
    };

    std::atomic<int> warmed{0};
    std::atomic<bool> go{false};
    std::atomic<int> errors{0};
    std::vector<std::thread> ts;
    ts.reserve(kFibers);
    for (int f = 0; f < kFibers; ++f) {
        ts.emplace_back([&ev, &warmed, &go, &errors, f, base_fid] {
            try {
                const std::uint64_t fid = base_fid + static_cast<std::uint64_t>(f);
                for (int i = 0; i < kWarm; ++i)
                    (void)ev.fiber_arena_mint(fid,
                                              "s" + std::to_string(f) + "-" + std::to_string(i));
                warmed.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                for (int i = kWarm; i < kIters; ++i)
                    (void)ev.fiber_arena_mint(fid,
                                              "s" + std::to_string(f) + "-" + std::to_string(i));
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (warmed.load(std::memory_order_acquire) < kFibers)
        std::this_thread::yield();
    // Steady state: every thread has resolved its arena once, so the
    // window below must not touch ANY lock.
    const auto mints0 = ev.fiber_arena_fast_path_mints();
    const auto locks0 = ev.fiber_arena_fast_path_locks();
    const auto table0 = ev.fiber_arena_table_locks();
    go.store(true, std::memory_order_release);
    for (auto& t : ts)
        t.join();
    const auto mints_d = ev.fiber_arena_fast_path_mints() - mints0;
    const auto locks_d = ev.fiber_arena_fast_path_locks() - locks0;
    const auto table_d = ev.fiber_arena_table_locks() - table0;
    const auto want =
        static_cast<std::uint64_t>(kFibers) * static_cast<std::uint64_t>(kIters - kWarm);
    CHECK(errors.load() == 0, "4714 AC1: 0 errors under 2-fiber concurrent nursery mint");
    CHECK(mints_d == want, "4714 AC1: both fibers minted on the fast path (got " +
                               std::to_string(mints_d) + ", want " + std::to_string(want) + ")");
    CHECK(locks_d == 0, "4714 AC1: steady-state nursery mints take NO heap lock (observed " +
                            std::to_string(locks_d) + ")");
    CHECK(table_d == 0, "4714 AC1: steady-state nursery mints take NO arena-table lock (observed " +
                            std::to_string(table_d) + ")");
    CHECK(
        ev.fiber_arena_control_lock_delta() > 0,
        "4714 AC1: the lock observer fires for a bound heap (control, so the 0 above is measured)");
    CHECK(ev.fiber_arena_size(base_fid) == static_cast<std::size_t>(kIters),
          "4714 AC1: fiber 0 nursery has one slot per mint");
    CHECK(ev.fiber_arena_string(base_fid, 1) == content(0, 1),
          "4714 AC1: fiber 0 slot 1 content is intact");
    CHECK(ev.fiber_arena_string(base_fid + 1, static_cast<std::size_t>(kIters) - 1) ==
              content(1, kIters - 1),
          "4714 AC1: fiber 1 last slot content is intact");

    std::println("\n--- #4714 AC2: promotion on publish is copy-on-send (one narrow lock) ---");
    const auto pl0 = ev.fiber_arena_promote_locks();
    const auto ps0 = ev.fiber_arena_promoted_strings();
    const auto remap0 = ev.publish_fiber_string_arena(base_fid);
    CHECK(remap0.size() == static_cast<std::size_t>(kIters),
          "4714 AC2: the whole fiber-0 nursery is promoted (got " + std::to_string(remap0.size()) +
              ")");
    CHECK(ev.fiber_arena_promote_locks() - pl0 == 1,
          "4714 AC2: the batch takes exactly ONE shared-heap lock (got " +
              std::to_string(ev.fiber_arena_promote_locks() - pl0) + ")");
    CHECK(ev.fiber_arena_promoted_strings() - ps0 == static_cast<std::uint64_t>(kIters),
          "4714 AC2: every slot is counted as promoted");
    bool content_ok = true;
    std::string first_bad;
    for (int i = 0; i < kIters; i += 251) {
        const auto got = ev.copy_string_heap_at(remap0[static_cast<std::size_t>(i)]);
        if (got != content(0, i)) {
            content_ok = false;
            first_bad =
                "slot " + std::to_string(i) + " want '" + content(0, i) + "' got '" + got + "'";
            break;
        }
    }
    CHECK(content_ok, "4714 AC2: promoted slots read back byte-identical from shared old space (" +
                          first_bad + ")");
    CHECK(ev.fiber_arena_count() == 1,
          "4714 AC2: publishing fiber 0 dropped only its own arena (count " +
              std::to_string(ev.fiber_arena_count()) + ")");
    const auto remap1 = ev.publish_fiber_string_arena(base_fid + 1);
    CHECK(remap1.size() == static_cast<std::size_t>(kIters),
          "4714 AC2: fiber 1 nursery is promoted too");
    CHECK(ev.fiber_arena_count() == 0, "4714 AC2: both arenas are dropped after publish");
    CHECK(ev.publish_fiber_string_arena(base_fid).empty(),
          "4714 AC2: a re-publish of a dropped arena copies no delta");
    const auto tail_ok =
        !remap1.empty() && ev.copy_string_heap_at(remap1.back()) == content(1, kIters - 1);
    CHECK(tail_ok, "4714 AC2: the promoted tail reads back intact");

    std::println("\n--- #4714 AC3: promotion cost + a 10k-entry hash join ---");
    const std::uint64_t fid10k = 471420;
    const auto tn0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 10000; ++i)
        (void)ev.fiber_arena_mint(fid10k, "key-" + std::to_string(i));
    const auto mint_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - tn0)
                             .count();
    const auto t0 = std::chrono::steady_clock::now();
    const auto remap10k = ev.publish_fiber_string_arena(fid10k);
    const auto promote_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(remap10k.size() == 10000, "4714 AC3: 10000 nursery strings promoted");
    const auto key10k_ok =
        remap10k.size() == 10000 && ev.copy_string_heap_at(remap10k.back()) == "key-9999";
    CHECK(key10k_ok, "4714 AC3: the 10000th promoted key reads back intact");
    // The issue's hard bound is the join row below; promotion cost is a
    // MEASUREMENT with a loose regression bound (the shared old-space
    // heap carries the #4608 free list + #4548 code-point index of the
    // earlier ACs, so a post-churn batch is slower than a fresh heap).
    CHECK(promote_us < 10000, "4714 AC3: 10k-string promotion completes (measured " +
                                  std::to_string(promote_us) + " us, regression bound 10 ms)");
    // Control: the same batch into a fresh heap (no free list / no
    // code-point cache) isolates the shared heap's steady-state cost.
    long long fresh_us = -1;
    {
        ::aura::compiler::FiberStringArena fresh;
        for (int i = 0; i < 10000; ++i)
            (void)fresh.mint("key-" + std::to_string(i));
        ::aura::compiler::LockedStringHeap target(std::pmr::new_delete_resource(), nullptr);
        const auto tf0 = std::chrono::steady_clock::now();
        const auto r = fresh.publish_into(target);
        fresh_us = std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - tf0)
                       .count();
        CHECK(r.remap.size() == 10000 && target.size() == 10000,
              "4714 AC3: the fresh-heap control promotes the same 10k batch");
    }
    std::println(
        "    4714 AC3: 10k nursery mints = {} us, promotion = {} us (fresh-heap control {} us, "
        "RSS {} KiB)",
        mint_us, promote_us, fresh_us, rss_kb_4714());

    // The hard row: join of a 10k-entry hash. The body returns an
    // already-built 10k hash, so the measured window is the join + the
    // result transfer (a body that BUILDS 10k entries inside the window
    // would measure the build, not the join).
    auto rdef = cs.eval("(define (mk4714 n) (let ((h (hash)))"
                        " (let loop ((i 0)) (if (< i n) (begin (hash-set! h i i)"
                        " (loop (+ i 1))) h))))");
    CHECK(rdef.has_value(), "4714 AC3: the 10k-hash builder defines");
    auto rp = cs.eval("(define h4714 (mk4714 10000))");
    const auto probe = [&cs](const char* src) -> std::string {
        auto r = cs.eval(src);
        if (!r)
            return "error: " + r.error().format();
        if (is_int(*r))
            return std::to_string(as_int(*r));
        if (is_bool(*r))
            return as_bool(*r) ? "#t" : "#f";
        return "non-scalar";
    };
    std::println("    4714 AC3 probe (mk4714 100) = {}", probe("(hash-length (mk4714 100))"));
    std::println("    4714 AC3 probe (mk4714 1000) = {}", probe("(hash-length (mk4714 1000))"));
    std::println("    4714 AC3 probe h4714 = {}", probe("(hash-length h4714)"));
    std::println("    4714 AC3 probe hash? h4714 = {}", probe("(hash? h4714)"));
    auto rpl = cs.eval("(hash-length h4714)");
    CHECK(rpl && is_int(*rpl) && as_int(*rpl) == 10000,
          "4714 AC3: the parent builds a 10k-entry hash (hash-length " +
              (rpl && is_int(*rpl) ? std::to_string(as_int(*rpl)) : std::string("no result")) +
              ")");
    const auto backend = cs.eval("(query :fiber-backend)");
    auto rf = cs.eval("(define f4714 (fiber:spawn (lambda () h4714)))");
    const auto spawned = rf.has_value() && is_int(*rf);
    CHECK(spawned,
          "4714 AC3: the 10k-entry hash fiber spawns (backend " +
              (backend && is_int(*backend) ? std::to_string(as_int(*backend)) : std::string("?")) +
              ", got " +
              (rf ? (is_int(*rf) ? std::to_string(as_int(*rf)) : std::string("non-int"))
                  : std::string("no result")) +
              ")");
    bool join_ok = false;
    long long join_us = 0;
    long long join_len = -1;
    if (spawned) {
        const auto tj0 = std::chrono::steady_clock::now();
        auto rj = cs.eval("(hash-length (fiber:join f4714))");
        join_us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - tj0)
                      .count();
        join_ok = rj && is_int(*rj);
        if (join_ok)
            join_len = as_int(*rj);
    }
    CHECK(join_ok && join_len == 10000,
          "4714 AC3: fiber:join returns the 10k-entry hash (got " +
              (join_ok ? std::to_string(join_len) : std::string("no result")) + ")");
    CHECK(join_ok && join_us < 2000, "4714 AC3: join of the 10k-entry hash < 2 ms (measured " +
                                         std::to_string(join_us) + " us)");
    std::println("    4714 AC3: fiber:join of a 10k-entry hash = {} us", join_us);

    std::println("\n--- #4714 AC4: fiber exit without publish drops the arena wholesale ---");
    const auto rss0 = rss_kb_4714();
    const std::uint64_t fidDrop = 471430;
    for (int i = 0; i < 100000; ++i)
        (void)ev.fiber_arena_mint(fidDrop, "drop-" + std::to_string(i));
    const auto rss1 = rss_kb_4714();
    const auto td0 = std::chrono::steady_clock::now();
    ev.drop_fiber_string_arena(fidDrop);
    const auto drop_us = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - td0)
                             .count();
    CHECK(ev.fiber_arena_count() == 0, "4714 AC4: drop removes the arena from the table");
    CHECK(drop_us < 5000, "4714 AC4: 100k-slot arena release is wholesale (measured " +
                              std::to_string(drop_us) + " us)");
    std::println("    4714 AC4: 100k slots held {} KiB, released in {} us (RSS {} -> {} KiB)",
                 rss1 - rss0, drop_us, rss1, rss_kb_4714());
    CHECK(ev.fiber_arena_string(fidDrop, 0).empty(), "4714 AC4: the dropped arena is unreachable");

    std::println("\n--- #4714 AC5: source cites ---");
    const auto arena_src = read_file("src/compiler/fiber_alloc_arena.hh");
    CHECK(arena_src.find("class FiberStringArena") != std::string::npos &&
              arena_src.find("PromoteResult publish_into(LockedStringHeap& shared)") !=
                  std::string::npos,
          "4714 AC5: the nursery has its own class + the copy-on-send publish");
    CHECK(arena_src.find("mu_ is null: the mint contract's unlocked path.") != std::string::npos,
          "4714 AC5: the fast path is the documented unbound-heap path");
    const auto heap_src = read_file("src/compiler/locked_string_heap.hh");
    CHECK(heap_src.find("set_lock_observer") != std::string::npos &&
              heap_src.find("obs->fetch_add(1") != std::string::npos,
          "4714 AC5: LockedStringHeap counts a lock only when the Guard takes it");
    const auto evsrc = read_file("src/compiler/evaluator.ixx");
    CHECK(evsrc.find("fiber_arena_mint") != std::string::npos &&
              evsrc.find("publish_fiber_string_arena") != std::string::npos &&
              evsrc.find("fiber_string_arenas_") != std::string::npos,
          "4714 AC5: the Evaluator owns the nursery table + the publish API");
    const auto msgsrc = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(msgsrc.find("publish_fiber_string_arena(static_cast<std::uint64_t>(fid))") !=
              std::string::npos,
          "4714 AC5: the fiber completion publishes BEFORE the result is marked ready");
}

// ── #4714 follow-up: the payload index space is decoded in ONE place ──
// Row 2 of #4714 ("production mints leave the shared lock") needs a second
// index space only if a reader can tell spaces apart. The migration below
// is the part that is provable today: every payload->bytes read in the
// engine goes through Evaluator::string_at(), so the decode exists once,
// and space 0 stays bit-identical to the pre-#4714 encoding (an additive
// change: no tag predicate, AOT preamble or JIT immediate moves).
static void ac4714s_string_space_accessor() {
    std::println("\n--- #4714S: two-index-space payload + one read accessor ---");
    // Declared before the service so the peer heap outlives the Evaluator
    // that holds a registered pointer to it.
    aura::compiler::LockedStringHeap peer(std::pmr::new_delete_resource());
    CompilerService cs;
    auto& ev = cs.evaluator();

    // The codec's own constants, read back through the Evaluator (the same
    // AURA_STR_* macros the engine compiles with: no duplicated literal).
    CHECK(ev.string_space_shift() == 48u, "4714S AC1: the space id is the top payload byte");
    CHECK(ev.string_slot_mask() == (1ULL << 48) - 1, "4714S AC1: the slot mask covers 48 bits");
    CHECK(ev.make_spaced_string_payload(0, 123456789ULL) == 123456789ULL,
          "4714S AC1: space 0 is bit-identical to a plain slot index");
    CHECK(ev.make_spaced_string_payload(1, 7) == (1ULL << 48) + 7,
          "4714S AC1: space 1 sets only the top payload byte");
    CHECK(is_string(EvalValue{ev.make_spaced_string_value(1, 7)}) &&
              !is_float(EvalValue{ev.make_spaced_string_value(1, 7)}),
          "4714S AC1: a spaced value keeps the String tag and no other kind");

    const auto shared = static_cast<std::uint64_t>(ev.push_string_heap("space0-alpha"));
    CHECK(ev.string_at(shared) == "space0-alpha",
          "4714S AC1: a space-0 payload still reads the shared heap");
    CHECK(ev.string_at_or(shared) == "space0-alpha",
          "4714S AC1: the bounds-checked accessor returns in-range bytes");
    CHECK(ev.string_at_or(shared + 1000000ULL, "oob") == "oob",
          "4714S AC1: the bounds-checked accessor falls back out of range");

    const auto p0 = static_cast<std::uint64_t>(peer.mint("space1-alpha"));
    (void)peer.mint("space1-beta");
    ev.register_string_space(1, &peer);
    // A space-1 String value: same kind byte, space id in the top payload byte.
    const auto payload1 = ev.make_spaced_string_payload(1, p0);
    CHECK(is_string(EvalValue{ev.make_spaced_string_value(1, p0)}),
          "4714S AC2: a space-1 value still classifies as String");
    CHECK((payload1 >> ev.string_space_shift()) == 1u, "4714S AC2: the space id is recoverable");
    const auto nz0 = ev.string_space_nonzero_reads();
    CHECK(ev.string_at(payload1) == "space1-alpha",
          "4714S AC2: string_at() decodes the space (no reader knows the index space)");
    CHECK(ev.string_at(ev.make_spaced_string_payload(1, 1)) == "space1-beta",
          "4714S AC2: the second peer slot resolves through the same door");
    CHECK(ev.string_space_nonzero_reads() - nz0 == 2,
          "4714S AC2: two non-zero-space resolutions are counted");
    const auto unk0 = ev.string_space_unknown_reads();
    CHECK(ev.string_at(ev.make_spaced_string_payload(3, 0)).empty(),
          "4714S AC2: an unregistered space fails closed to empty");
    CHECK(ev.string_space_unknown_reads() - unk0 == 1,
          "4714S AC2: the unregistered space is counted");
    CHECK(ev.string_at_or(ev.make_spaced_string_payload(1, 999), "fb") == "fb",
          "4714S AC2: an out-of-range peer slot falls back instead of reading OOB");

    const char* kReaderFiles[] = {
        "src/compiler/evaluator_eval_flat.cpp",
        "src/compiler/evaluator_primitives_agent.cpp",
        "src/compiler/evaluator_primitives_mutate.cpp",
        "src/compiler/evaluator_primitives_char.cpp",
        "src/compiler/evaluator_primitives_io.cpp",
        "src/compiler/evaluator_primitives_compile.cpp",
    };
    for (const auto* f : kReaderFiles) {
        const auto src = read_file(f);
        CHECK(!src.empty(), std::string("4714S AC3: source is readable: ") + f);
        CHECK(src.find("string_heap_[") == std::string::npos,
              std::string("4714S AC3: no direct heap index left in ") + f);
        CHECK(src.find("string_at(") != std::string::npos,
              std::string("4714S AC3: reads go through the accessor in ") + f);
    }
    const auto evsrc = read_file("src/compiler/evaluator.ixx");
    CHECK(evsrc.find("Issue #4714: the string index-space decision") != std::string::npos,
          "4714S AC3: the accessor block is the documented one decision point");
}

// ── Issue #4717 AC1: concurrent mint plus read ─────────────────────────
// The pre-#4717 heap was a std::pmr::vector<std::string>: a mint that grew it
// moved every slot, so a reader holding a reference from string_at() walked
// freed storage (TSan: mint_locked_impl vs data()). With the body mutex gone
// that is a live race between CLI bodies, not a theoretical one.
// The stable slot store keeps every minted slot at its address, so the
// reader below keeps seeing the same bytes while 6 minters grow the heap
// through several blocks. The reference-validity contract is documented at
// the store (locked_string_heap.hh).
static void ac4717_concurrent_mint_read() {
    std::println("\n--- #4717 AC1: concurrent mint plus read stays reference-valid ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr int kMinters = 6;
    constexpr int kIters = 1200;
    constexpr int kBand = 64;
    constexpr std::size_t kLen = 300;
    // Pre-mint a band the reader samples while the minters grow the heap.
    std::vector<std::uint64_t> band;
    band.reserve(kBand);
    for (int i = 0; i < kBand; ++i)
        band.push_back(ev.push_string_heap(std::string(kLen, static_cast<char>('a' + (i % 26)))));
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::atomic<std::int64_t> reads{0};
    std::thread reader([&ev, &band, &stop, &bad, &reads] {
        while (!stop.load(std::memory_order_acquire)) {
            for (int i = 0; i < kBand; ++i) {
                const std::string& s = ev.string_at(band[static_cast<std::size_t>(i)]);
                const char want = static_cast<char>('a' + (i % 26));
                if (s.size() != kLen || s.front() != want || s.back() != want) {
                    bad.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                reads.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    std::vector<std::thread> ts;
    ts.reserve(kMinters);
    for (int t = 0; t < kMinters; ++t) {
        ts.emplace_back([&ev, t] {
            for (int i = 0; i < kIters; ++i)
                (void)ev.push_string_heap(std::string(280, static_cast<char>('A' + (t % 26))));
        });
    }
    for (auto& th : ts)
        th.join();
    stop.store(true, std::memory_order_release);
    reader.join();
    CHECK(bad.load() == 0, "4717 AC1: concurrent mint plus read stays reference-valid");
    CHECK(reads.load() > 0, "4717 AC1: the reader observed the pre-mint band under growth");
    const auto heap = read_file("src/compiler/locked_string_heap.hh");
    CHECK(heap.find("Reference-validity contract") != std::string::npos,
          "4717 AC1: the reference-validity contract is stated at the store");
}

// ── Issue #4714 Row 2: the PRODUCTION mint path takes no shared lock ──
// Before this increment push_string_heap -> string_heap_.mint() took
// alloc_storage_lock_ once per mint. Now, inside a fiber body, the same door
// fills an exclusively claimed batch slot with NO acquisition; the batch
// claim (one per 512..8192 mints) is the only lock. Both numbers below are
// MEASURED through the same observer (LockedStringHeap::Guard increments
// Evaluator::string_heap_lock_count()), and a bound-heap control proves the
// observer fires, so the 0 is a measurement and not a dead hook.
static void ac4714r2_production_mint_no_lock() {
    std::println("\n--- #4714 Row 2 AC1: production push_string_heap takes no shared lock ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    constexpr int kFibers = 2;
    constexpr int kBeforeIters = 2000; // before window: the pre-#4714 path
    constexpr int kWarm = 9000;        // grows the batch to FiberSlabArena::kMaxBatch
    constexpr int kWindow = 4000;      // steady-state window measured below
    constexpr std::uint64_t kBaseFid = 4714'2000;
    const auto content = [](int f, int i) {
        return "r2-" + std::to_string(f) + "-" + std::to_string(i);
    };
    std::atomic<int> errors{0};

    // BEFORE: the pre-#4714 host path, two threads, same door.
    const auto locks_before_total = ev.string_heap_lock_count();
    std::atomic<int> before_mints{0};
    {
        std::vector<std::thread> ts;
        ts.reserve(kFibers);
        for (int f = 0; f < kFibers; ++f) {
            ts.emplace_back([&ev, &content, &before_mints, &errors, f] {
                try {
                    for (int i = 0; i < kBeforeIters; ++i) {
                        (void)ev.push_string_heap(content(f, i));
                        before_mints.fetch_add(1, std::memory_order_relaxed);
                    }
                } catch (...) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& t : ts)
            t.join();
    }
    const auto locks_before = ev.string_heap_lock_count() - locks_before_total;
    const auto before_n = static_cast<std::uint64_t>(before_mints.load());


    // AFTER: the production door inside a fiber context. Each thread pins
    // the fiber id exactly as serve/fiber.cpp exposes it through
    // g_current_fiber / aura_fiber_current_id.
    std::atomic<int> warmed{0};
    std::atomic<bool> go{false};
    // Sampled payloads: only the OPEN batch is addressable by local index
    // (a closed batch's slots stay live as ordinary shared slots), so the
    // content check goes through the payloads the fibers actually minted.
    std::vector<std::uint64_t> first_payload(kFibers, 0);
    std::vector<std::uint64_t> last_payload(kFibers, 0);
    std::vector<std::thread> ts;
    ts.reserve(kFibers);
    for (int f = 0; f < kFibers; ++f) {
        ts.emplace_back([&ev, &content, &warmed, &go, &errors, &first_payload, &last_payload, f,
                         kBaseFid] {
            try {
                const std::uint64_t fid = kBaseFid + static_cast<std::uint64_t>(f);
                // Static doors: call them through the instance (the test TU
                // does not name the module's Evaluator type).
                ev.set_fiber_mint_override_for_test(fid);
                for (int i = 0; i < kWarm; ++i)
                    (void)ev.push_string_heap(content(f, i));
                warmed.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire))
                    std::this_thread::yield();
                for (int i = kWarm; i < kWarm + kWindow; ++i) {
                    const auto idx = static_cast<std::uint64_t>(ev.push_string_heap(content(f, i)));
                    if (i == kWarm)
                        first_payload[static_cast<std::size_t>(f)] = idx;
                    last_payload[static_cast<std::size_t>(f)] = idx;
                }
            } catch (...) {
                errors.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (warmed.load(std::memory_order_acquire) < kFibers)
        std::this_thread::yield();
    // Steady state: each fiber holds a full batch, so the window below must
    // not acquire the shared heap lock once.
    const auto locks0 = ev.string_heap_lock_count();
    const auto slab_mints0 = ev.fiber_slab_mints();
    const auto claims0 = ev.fiber_slab_claims();
    go.store(true, std::memory_order_release);
    for (auto& t : ts)
        t.join();
    const auto locks_after = ev.string_heap_lock_count() - locks0;
    const auto mints_after = ev.fiber_slab_mints() - slab_mints0;
    const auto claims_total = ev.fiber_slab_claims() - claims0;
    const auto want = static_cast<std::uint64_t>(kFibers) * static_cast<std::uint64_t>(kWindow);

    CHECK(errors.load() == 0, "4714R2 AC1: 0 errors under 2-fiber production mint");
    CHECK(mints_after == want, "4714R2 AC1: the window went through the production slab (got " +
                                   std::to_string(mints_after) + ", want " + std::to_string(want) +
                                   ")");
    CHECK(locks_before == before_n,
          "4714R2 AC1: BEFORE - the host path takes one heap lock per mint (" +
              std::to_string(locks_before) + " locks for " + std::to_string(before_n) + " mints)");
    CHECK(locks_after == 0,
          "4714R2 AC1: AFTER - steady-state production mints take NO heap lock (observed " +
              std::to_string(locks_after) + " over " + std::to_string(want) + " mints)");
    CHECK(claims_total == 0,
          "4714R2 AC1: no batch claim inside the steady-state window (observed " +
              std::to_string(claims_total) + ")");
    CHECK(ev.fiber_arena_control_lock_delta() > 0,
          "4714R2 AC1: the lock observer fires for a bound heap (control, so the 0 is measured)");
    bool content_ok = true;
    std::string first_bad;
    for (int f = 0; f < kFibers; ++f) {
        const auto fid = kBaseFid + static_cast<std::uint64_t>(f);
        CHECK(ev.fiber_slab_size(fid) == static_cast<std::size_t>(kWarm + kWindow),
              "4714R2 AC1: fiber " + std::to_string(f) + " minted one slot per call");
        const auto fi = static_cast<std::size_t>(f);
        const auto got_first = ev.copy_string_heap_at(first_payload[fi]);
        const auto got_last = ev.copy_string_heap_at(last_payload[fi]);
        if (got_first != content(f, kWarm)) {
            content_ok = false;
            first_bad = "fiber " + std::to_string(f) + " first window payload want '" +
                        content(f, kWarm) + "' got '" + got_first + "'";
        } else if (got_last != content(f, kWarm + kWindow - 1)) {
            content_ok = false;
            first_bad = "fiber " + std::to_string(f) + " last window payload want '" +
                        content(f, kWarm + kWindow - 1) + "' got '" + got_last + "'";
        }
    }
    CHECK(content_ok, "4714R2 AC1: every sampled payload reads back byte-identical through "
                      "copy_string_heap_at (" +
                          first_bad + ")");
    CHECK(ev.fiber_slab_tenant(kBaseFid) == 1,
          "4714R2 AC1: the batch carries the #4428 owner record (tenant+1 = 1)");

    std::println("\n--- #4714 Row 2 AC2: publish is copy-free, one lock, tail returned ---");
#if defined(__SANITIZE_THREAD__)
    // A TSan build is ~75x slower; the 2 ms publish bound is a Release
    // measurement, so the sanitizer run gets a proportional allowance.
    constexpr long long kPublishBoundUs = 20000;
#else
    constexpr long long kPublishBoundUs = 2000;
#endif
    const auto pub_locks0 = ev.fiber_slab_publish_locks();
    const auto free0 = ev.string_heap_free_slots();
    // Thread CPU time, not wall time: this binary runs in the issue tier
    // beside other binaries, and a descheduled stretch lands inside the
    // publish window (quiet CI runs read 608-884 us; one contended run read
    // 2018 us for the same work). CPU time does not count descheduled time,
    // so contention cancels; a per-slot payload copy is real work and still
    // shows in every window.
    std::timespec tp0{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tp0);
    const auto published0 = ev.publish_fiber_slab(kBaseFid);
    const auto published1 = ev.publish_fiber_slab(kBaseFid + 1);
    std::timespec tp1{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &tp1);
    const auto publish_us =
        (static_cast<long long>(tp1.tv_sec) - static_cast<long long>(tp0.tv_sec)) * 1'000'000LL +
        (static_cast<long long>(tp1.tv_nsec) - static_cast<long long>(tp0.tv_nsec)) / 1'000LL;
    const auto free1 = ev.string_heap_free_slots();
    CHECK(!published0.empty() && !published1.empty(),
          "4714R2 AC2: publish returns the slots of the batch it closes");
    CHECK(ev.string_heap_claimed_slots() == 0,
          "4714R2 AC2: publishing leaves no claimed slot behind (got " +
              std::to_string(ev.string_heap_claimed_slots()) + ")");
    CHECK(ev.fiber_slab_publish_locks() - pub_locks0 == 2,
          "4714R2 AC2: exactly ONE shared-heap lock per publish batch (got " +
              std::to_string(ev.fiber_slab_publish_locks() - pub_locks0) + " for 2 batches)");
    CHECK(!published0.empty() &&
              ev.copy_string_heap_at(published0.back()) == content(0, kWarm + kWindow - 1),
          "4714R2 AC2: the last published slot is intact after the batch closes");
    CHECK(free1 > free0, "4714R2 AC2: the unused tail went back to the free list (" +
                             std::to_string(free0) + " -> " + std::to_string(free1) + ")");
    CHECK(ev.fiber_slab_count() == 0, "4714R2 AC2: both slabs are dropped after publish");
    CHECK(publish_us < kPublishBoundUs,
          "4714R2 AC2: publishing 2 x " + std::to_string(kWarm + kWindow) +
              " slot batches stays under the promotion bound (" + std::to_string(kPublishBoundUs) +
              " us CPU; measured " + std::to_string(publish_us) + " us, no copy)");
    std::println("    4714R2: BEFORE {} locks / {} mints; AFTER {} locks / {} window mints; "
                 "{} batch claims for {} warm mints; publish 2 x {} slots = {} us CPU, "
                 "{} free slots returned",
                 locks_before, before_n, locks_after, want, claims_total, kWarm, kWarm + kWindow,
                 publish_us, free1 - free0);

    std::println("\n--- #4714 Row 2 AC3: a mint inside a real fiber, joined byte-exact ---");
    // The #4709 join-void shape: the body builds string keys and returns the
    // hash; join must hand the parent byte-exact keys. This drives the REAL
    // fiber:spawn/join path (no override), so string-append / number->string
    // inside the body go through the production door.
    auto rdef = cs.eval("(define (mk4714r2 k n) (let ((h (hash)))"
                        " (let loop ((i 0)) (if (< i n) (begin"
                        " (hash-set! h (string-append \"k\" (number->string k) \"-\""
                        " (number->string i)) i)"
                        " (loop (+ i 1))) h))))");
    CHECK(rdef.has_value(), "4714R2 AC3: the string-keyed builder defines");
    // Spawn and join in ONE form: the parent blocks inside fiber:join instead
    // of evaluating a second form while the body allocates cells — cells_ is
    // still a shared, unsynchronized arena (#4714's cells/pairs slice), and a
    // parent eval running against a live body would surface that pre-existing
    // hole here instead of the string path this AC is about.
    auto rj =
        cs.eval("(define f4714r2_hv (fiber:join (fiber:spawn (lambda () (mk4714r2 9 200)))))");
    CHECK(rj.has_value(), "4714R2 AC3: the 200-key hash joins");
    auto rlen = cs.eval("(hash-length f4714r2_hv)");
    CHECK(rlen && is_int(*rlen) && as_int(*rlen) == 200,
          "4714R2 AC3: the joined hash has 200 entries (got " +
              (rlen && is_int(*rlen) ? std::to_string(as_int(*rlen)) : std::string("no result")) +
              ")");
    bool keys_ok = true;
    std::string key_bad;
    for (int i : {0, 1, 63, 199}) {
        const auto key = "k9-" + std::to_string(i);
        auto rv = cs.eval("(hash-ref f4714r2_hv \"" + key + "\")");
        if (!rv || !is_int(*rv) || as_int(*rv) != i) {
            keys_ok = false;
            key_bad = "key '" + key + "' -> " +
                      (rv ? (is_int(*rv) ? std::to_string(as_int(*rv)) : std::string("non-int"))
                          : std::string("error"));
            break;
        }
    }
    CHECK(keys_ok,
          "4714R2 AC3: joined string keys resolve byte-exact in the parent (" + key_bad + ")");

    std::println("\n--- #4714 Row 2 AC4: source cites ---");
    const auto heap_src = read_file("src/compiler/locked_string_heap.hh");
    CHECK(heap_src.find("claim_slots") != std::string::npos &&
              heap_src.find("write_claimed_slot") != std::string::npos &&
              heap_src.find("release_claimed_slots") != std::string::npos,
          "4714R2 AC4: the heap owns the exclusive batch API");
    const auto arena_src = read_file("src/compiler/fiber_alloc_arena.hh");
    CHECK(arena_src.find("class FiberSlabArena") != std::string::npos &&
              arena_src.find("FiberSlabTable") != std::string::npos,
          "4714R2 AC4: the production arena + table are in the arena header");
    const auto evsrc = read_file("src/compiler/evaluator.ixx");
    CHECK(evsrc.find("fiber_slab_arenas_") != std::string::npos &&
              evsrc.find("fiber_slab_mint(") != std::string::npos &&
              evsrc.find("publish_fiber_slab(") != std::string::npos,
          "4714R2 AC4: the Evaluator owns the slab table + the mint/publish doors");
    const auto push_at = evsrc.find("std::int32_t push_string_heap(const std::string& s)");
    CHECK(push_at != std::string::npos &&
              evsrc.substr(push_at, 1200).find("fiber_slab_mint(") != std::string::npos,
          "4714R2 AC4: the PRODUCTION door routes through the slab");
    const auto msgsrc = read_file("src/compiler/evaluator_primitives_messaging.cpp");
    CHECK(msgsrc.find("publish_fiber_slab(static_cast<std::uint64_t>(fid))") != std::string::npos,
          "4714R2 AC4: fiber completion publishes the slab before the result is ready");
}

// Issue #5292: a fiber stands the file-heap sweep down and resets the
// mint counter, so its exit mark used to see a tiny live set and leave
// the trigger at 128. The pair high-water stays, and every later
// main-thread allocation re-scans it. The window has to count those
// dead slots even when the burst double does not fire.
static void ac5292_fiber_dead_heap_window() {
    std::println("\n--- #5292: fiber dead high-water lifts the reclaim window ---");
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        ev.note_live_set_for_reclaim_trigger(10, /*mints_since_mark=*/0,
                                             /*dead_high_water=*/40000);
        CHECK(ev.file_heap_allocs_trigger_for_test() == 40010 / 8 + 128,
              "5292 AC1: dead high-water lifts the window off the floor (got " +
                  std::to_string(ev.file_heap_allocs_trigger_for_test()) + ")");
    }
    CompilerService cs;
    auto& ev = cs.evaluator();
    (void)ev.reclaim_tw_unreachable({}, {});
    // `(car (cdr (list i i)))` mints two dead pairs per step; the bare
    // `(car (list i i))` shape is folded by #5302 and mints none.
    auto joined = cs.eval("(fiber:join (fiber:spawn (lambda ()"
                          " (let loop ((i 0) (s 0))"
                          "   (if (>= i 8000) s"
                          "       (loop (+ i 1) (+ s (car (cdr (list i i))))))))))");
    CHECK(joined && is_int(*joined), "5292 AC2: list fiber joins");
    const auto pairs = ev.pairs_size();
    const auto trig = ev.file_heap_allocs_trigger_for_test();
    // The fiber's pairs are reclaimed before pairs_size() is read. The
    // window still has to remember that dead high-water (~16000/8 + 128).
    CHECK(trig >= 16000 / 8, "5292 AC2: exit mark keeps the dead pair high-water (got " +
                                 std::to_string(trig) + ", live pairs " + std::to_string(pairs) +
                                 ")");
    CHECK(trig >= pairs / 8,
          "5292 AC2: exit mark scales the window with the dead high-water (got " +
              std::to_string(trig) + ", pairs " + std::to_string(pairs) + ")");
    const auto m0 = ev.file_heap_reclaim_runs_for_test();
    auto hashed = cs.eval("(let loop ((i 0) (s 0))"
                          "  (if (>= i 1500) s"
                          "      (loop (+ i 1) (+ s (hash-ref (hash \"a\" i) \"a\")))))");
    const auto marks = ev.file_heap_reclaim_runs_for_test() - m0;
    CHECK(hashed && is_int(*hashed), "5292 AC3: host hash loop evals");
    // 1500 hash mints charge ~35 units each. At the 128 floor that is
    // ~400 full-heap marks. The lifted window stays far under that.
    CHECK(marks <= 120, "5292 AC3: host allocs do not re-scan at the 128 floor (got " +
                            std::to_string(marks) + " marks)");
    std::println("    5292: pairs={} trigger={} host-hash marks={}", pairs, trig, marks);
}

// ── The boxed-float pool reclaims unreachable boxes ──
// Every general-path float op boxes a double into the process-global
// g_float_pool. Before the fix the pool was append-only (only
// aura_reset_runtime cleared it), so a loop that defeats the #5302
// raw-double fast path grew the pool — and the RSS — by one slot per
// float op, without bound. The reclaim now marks the live boxes and
// releases the dead ones onto a free list aura_alloc_float reuses, the
// float-pool face of the #4608 string-heap reclaim.
static void ac_float_pool_reclaim() {
    std::println("\n--- float pool: the reclaim recycles unreachable boxes ---");

    // AC1: a general-path float loop keeps the pool high-water bounded.
    // The `or` test and the helper call defeat the #5302 fast path, so
    // each step boxes a fresh float; the cons charges the reclaim window
    // so the mark fires and the dead boxes recycle. Pre-fix the pool grew
    // by ~one slot per step (20k slots); post-fix it stays at the live set.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto warm = cs.eval("(begin (define (bump x) (+ x 0.5))"
                            " (define (run n) (let loop ((i 0) (s 0.0) (acc (list)))"
                            "   (if (or (>= i n) #f) (length acc)"
                            "       (loop (+ i 1) (bump s) (cons i acc)))))"
                            " (run 20000))");
        CHECK(warm.has_value(), "float AC1: warm-up eval");
        const auto before = aura_jit_float_pool_size();
        auto r = cs.eval("(run 20000)");
        CHECK(r && is_int(*r) && as_int(*r) == 20000, "float AC1: general-path loop evals");
        const auto grown = aura_jit_float_pool_size() - before;
        CHECK(grown <= 2048,
              "float AC1: the float pool stays flat across 20k dropped boxes (grew " +
                  std::to_string(grown) + " slots, want <= 2048)");
        std::println("    float AC1: 20k-step general-path loop pool grew {} slots", grown);
    }

    // AC2: the boxes that ARE reachable survive the reclaim — an env
    // binding, a pair field, a vector element and a closure capture all
    // keep their float value across a mint-and-drop loop. A released slot
    // reused under a live reference would read another value.
    {
        CompilerService cs;
        auto& ev = cs.evaluator();
        auto r = cs.eval("(begin"
                         " (define (bump x) (+ x 0.5))"
                         " (define (run n) (let loop ((i 0) (s 0.0) (acc (list)))"
                         "   (if (or (>= i n) #f) (length acc)"
                         "       (loop (+ i 1) (bump s) (cons i acc)))))"
                         " (define a 1.5)"
                         " (define p (cons 2.5 0))"
                         " (define v (vector 3.5))"
                         " (define f (lambda () 4.5))"
                         " (run 20000)"
                         " (+ (+ (+ (if (= a 1.5) 1 0) (if (= (car p) 2.5) 1 0))"
                         "        (if (= (vector-ref v 0) 3.5) 1 0))"
                         "       (if (= (f) 4.5) 1 0)))");
        CHECK(r && is_int(*r), "float AC2: survival program evals");
        CHECK(r && is_int(*r) && as_int(*r) == 4,
              "float AC2: live floats survive the reclaim (env/pair/vector/closure), got " +
                  (r && is_int(*r) ? std::to_string(as_int(*r)) : std::string("no result")) +
                  " of 4");
    }

    // AC3: the source cite — the float pool is part of the mark and the
    // release, and the free list lives in the runtime pool owner.
    const auto gc = read_file("src/compiler/evaluator_gc.cpp") +
                    read_file("src/compiler/gc_marker.hh") +
                    read_file("src/compiler/gc_marker.cpp");
    CHECK(gc.find("seen_float") != std::string::npos,
          "float AC3: the reclaim marks the float slots");
    CHECK(gc.find("aura_float_pool_release_unmarked") != std::string::npos,
          "float AC3: the reclaim releases the unreachable float slots");
    const auto rt = read_file("src/compiler/aura_jit_runtime.cpp");
    CHECK(rt.find("g_float_free_list") != std::string::npos,
          "float AC3: the runtime pool owns the free list");
}


// Issue #6112: worker StringTlab MPSC remote return under concurrent
// fiber-slab claim/publish, and unified WorkerTlabContext handles.
static void ac6112_worker_tlab_and_mpsc_returns() {
    std::println("\n--- #6112: worker StringTlab MPSC returns + unified context ---");
    {
        auto& c1 = aura::compiler::worker_tlab_context(nullptr, 0);
        auto& c2 = aura::compiler::worker_tlab_context(nullptr, 0);
        CHECK(&c1 == &c2, "6112: WorkerTlabContext is thread-local and stable");
        CHECK(c1.cell_ids.size() == aura::compiler::WorkerTlabContext::kCellTlabBatch,
              "6112: unified context carries cell TLAB capacity");
    }
    std::recursive_mutex mu;
    aura::compiler::LockedStringHeap heap(std::pmr::new_delete_resource(), &mu);
    aura::compiler::FiberSlabTable table;
    constexpr int kThreads = 8;
    constexpr int kFibers = 64;
    constexpr int kPer = 64;
    std::atomic<int> errors{0};
    std::array<aura::compiler::StringTlabNode*, kThreads> worker_nodes{};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            worker_nodes[static_cast<std::size_t>(t)] = heap.worker_string_tlab();
            for (int f = 0; f < kFibers; ++f) {
                const std::uint64_t fid = static_cast<std::uint64_t>(t * 1000 + f + 1);
                bool created = false;
                auto& arena = table.get_or_create(fid, heap, nullptr, nullptr, nullptr, &created);
                if (!created) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                for (int i = 0; i < kPer; ++i) {
                    std::string s = "t" + std::to_string(t) + "-f" + std::to_string(f) + "-i" +
                                    std::to_string(i);
                    auto idx = arena.mint(s);
                    if (!idx) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                }
                auto owned = table.take(fid);
                if (!owned) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                auto out = owned->publish();
                if (out.size() != static_cast<std::size_t>(kPer)) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                for (int i = 0; i < kPer; ++i) {
                    const std::string want = "t" + std::to_string(t) + "-f" + std::to_string(f) +
                                             "-i" + std::to_string(i);
                    if (heap.view_at(out[static_cast<std::size_t>(i)]) != want)
                        errors.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& th : threads)
        th.join();
    CHECK(errors.load() == 0, "6112: 8-thread fiber slab mint/publish content intact");
    CHECK(table.size() == 0, "6112: FiberSlabTable drained all fibers");
    CHECK(heap.claimed_live_count() == 0,
          "6112: deferred MPSC close drain leaves no claimed slots");
    CHECK(heap.free_slot_count() > 0, "6112: unused tails returned to the free list");
    std::uint64_t pushed = 0;
    std::uint64_t absorbed = 0;
    for (auto* node : worker_nodes) {
        if (node == nullptr) {
            errors.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        pushed += node->remote_pushed.load();
        absorbed += node->remote_absorbed.load();
    }
    CHECK(errors.load() == 0, "6112: concurrent get_or_create/take all succeeded");
    CHECK(pushed > 0, "6112: publish batches flowed through the worker MPSC return stack");
    CHECK(absorbed > 0, "6112: MPSC batches were absorbed in bulk");

    // Source-level direct RegionHeap bridge + PMR-free block allocation.
    const auto src = read_file("src/compiler/locked_string_heap.hh");
    CHECK(src.find("alloc_large_direct(sizeof(Block)") != std::string::npos,
          "6112: StringSlotStore blocks allocate directly from RegionHeap");
    CHECK(src.find("alloc_large_direct(sizeof(Page)") != std::string::npos,
          "6112: StringSlotStore pages allocate directly from RegionHeap");
    CHECK(src.find("block_resource()") == std::string::npos,
          "6112: StringSlotStore no longer splits blocks through PMR resources");
}

// Issue #6113: module epoch lifecycle, FlatAST recyclable dense columns, and
// the intrusive-bin ArenaSlabResource.
static void ac6113_epoch_and_recyclable_memory() {
    std::println("\n--- #6113: module epoch arena + FlatAST/ArenaSlab memory ---");
    {
        const auto ast_src = read_file("src/core/ast.ixx");
        CHECK(ast_src.find("aura::region_heap::RegionMemoryResource runtime_resource_") !=
                  std::string::npos,
              "6113: FlatAST dense columns use recyclable RegionHeap resource");
        CHECK(ast_src.find("std::pmr::monotonic_buffer_resource runtime_resource_") ==
                  std::string::npos,
              "6113: FlatAST monotonic tail-leak resource retired");
        const auto arena_src = read_file("src/core/arena.ixx");
        CHECK(arena_src.find("std::map<std::size_t, std::size_t> free_") == std::string::npos,
              "6113: ArenaSlabResource free map retired");
        CHECK(arena_src.find("std::map<std::size_t, std::size_t> live_") == std::string::npos,
              "6113: ArenaSlabResource live map retired");
        CHECK(arena_src.find("BlockHeader*") != std::string::npos,
              "6113: ArenaSlabResource uses intrusive block metadata");
        CHECK(arena_src.find("module_epochs_") != std::string::npos,
              "6113: ArenaGroup owns per-module epoch map");
    }

    // ArenaSlabResource: mixed-size/alignment alloc/reuse patterns stay
    // intact across frees, reuse, fallback and reset.
    {
        aura::ast::ASTArena arena(8uz * 1024 * 1024);
        auto* resource = arena.allocator().resource();
        struct Live {
            std::byte* ptr = nullptr;
            std::size_t bytes = 0;
            std::size_t align = 0;
            std::uint8_t tag = 0;
        };
        std::vector<Live> live;
        live.reserve(512);
        std::mt19937 rng(6113);
        for (int i = 0; i < 512; ++i) {
            const std::size_t bytes = 1 + (rng() % 4096);
            const std::size_t align = std::size_t{1} << (rng() % 9); // 1..256
            auto* ptr = static_cast<std::byte*>(resource->allocate(bytes, align));
            CHECK(ptr != nullptr, "6113: slab allocation non-null");
            if (ptr == nullptr)
                break;
            const auto tag = static_cast<std::uint8_t>((i % 251) + 1);
            std::memset(ptr, tag, bytes);
            live.push_back(Live{ptr, bytes, align, tag});
        }
        CHECK(live.size() == 512, "6113: slab allocated 512 mixed objects");
        for (std::size_t i = 0; i < live.size(); i += 2) {
            resource->deallocate(live[i].ptr, live[i].bytes, live[i].align);
        }
        for (std::size_t i = 0; i < 256; ++i) {
            const std::size_t bytes = 1 + (rng() % 2048);
            const std::size_t align = std::size_t{1} << (rng() % 8);
            auto* ptr = static_cast<std::byte*>(resource->allocate(bytes, align));
            CHECK(ptr != nullptr, "6113: slab reuse allocation non-null");
            if (ptr == nullptr)
                break;
            const auto tag = static_cast<std::uint8_t>((i % 211) + 33);
            std::memset(ptr, tag, bytes);
            live[i * 2] = Live{ptr, bytes, align, tag};
        }
        bool intact = true;
        for (const auto& entry : live) {
            const auto* bytes =
                static_cast<const std::uint8_t*>(static_cast<const void*>(entry.ptr));
            for (std::size_t j = 0; j < entry.bytes; ++j) {
                if (bytes[j] != entry.tag) {
                    intact = false;
                    break;
                }
            }
            if (!intact)
                break;
        }
        CHECK(intact, "6113: live objects intact after slab free/reuse");
        for (const auto& entry : live)
            resource->deallocate(entry.ptr, entry.bytes, entry.align);
        // Slab exhaust fallback path: a block larger than the slab goes to
        // upstream and releases cleanly.
        auto* huge = static_cast<std::byte*>(resource->allocate(9uz * 1024 * 1024, 4096));
        CHECK(huge != nullptr, "6113: slab fallback allocation non-null");
        if (huge != nullptr) {
            huge[0] = std::byte{0x61};
            resource->deallocate(huge, 9uz * 1024 * 1024, 4096);
        }
        arena.reset();
        CHECK(arena.used() == 0, "6113: slab reset releases accounting");
    }

    // FlatAST dense-column structural edit loop: old buffers recycle through
    // RegionHeap instead of accumulating in a monotonic resource.
    {
        auto warm = [] {
            aura::ast::FlatAST flat;
            const auto root = flat.add_node(aura::ast::NodeTag::Begin);
            for (std::uint32_t i = 0; i < 64; ++i) {
                const auto kid = flat.add_literal(static_cast<std::int64_t>(i));
                flat.insert_child(root, i, kid);
            }
            (void)flat.children_columnar(root);
        };
        for (int i = 0; i < 50; ++i)
            warm();
        const auto rss0 = vm_rss_kb();
        for (int round = 0; round < 1000; ++round) {
            aura::ast::FlatAST flat;
            const auto root = flat.add_node(aura::ast::NodeTag::Begin);
            for (std::uint32_t i = 0; i < 64; ++i) {
                const auto kid = flat.add_literal(static_cast<std::int64_t>(round + i));
                flat.insert_child(root, i, kid);
            }
            (void)flat.children_columnar(root);
            flat.insert_child(root, 0, flat.add_literal(round));
            flat.remove_child(root, 0);
            (void)flat.children_columnar(root);
        }
        const auto rss1 = vm_rss_kb();
        const auto delta = rss1 - rss0;
        std::println("6113: FlatAST 1000-round dense-edit rss_delta_kb={}", delta);
        CHECK(delta <= std::max<long>(1024, rss0 / 50),
              "6113: FlatAST structural-edit RSS drift < 2%");
    }

    // Module loader epoch: seal per load, retain across gc_module, release
    // old epoch by refcount, and keep RSS flat over 1000 revisions.
    {
        const auto path =
            "/tmp/aura_6113_epoch_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".aura";
        {
            std::ofstream mod(path);
            mod << "(export m)\n(define (m x) (+ x 1))\n";
        }
        CompilerService cs;
        auto& ev = cs.evaluator();
        const auto resolved = ev.resolve_module_path(path);
        CHECK(!resolved.empty(), "6113: temp module path resolves");
        const auto created0 =
            aura::core::g_module_epoch_arenas_created_total.load(std::memory_order_relaxed);
        const auto released0 =
            aura::core::g_module_epoch_arenas_released_total.load(std::memory_order_relaxed);
        for (int i = 0; i < 1000; ++i) {
            const auto value = ev.load_module_file(resolved);
            CHECK(is_module(value), "6113: module load returns module value");
            if (!is_module(value))
                break;
            auto* epoch = ev.arena_group().module_epoch_arena(resolved);
            CHECK(epoch != nullptr && epoch->sealed(), "6113: loaded module epoch sealed");
            if (epoch != nullptr) {
                const auto stats = epoch->stats();
                CHECK(stats.allocations >= 1 && stats.used_bytes >= sizeof(std::uint64_t),
                      "6113: module epoch records immutable metadata");
            }
            if (i == 0) {
                auto held = aura::core::ModuleEpochArenaPtr::retain_borrowed(epoch);
                CHECK(ev.gc_module(resolved), "6113: gc_module unloads revision");
                CHECK(epoch->references() == 1,
                      "6113: held snapshot keeps old epoch alive after unload");
                const auto live_before = aura::core::g_module_epoch_arenas_released_total.load(
                    std::memory_order_relaxed);
                held = {};
                CHECK(aura::core::g_module_epoch_arenas_released_total.load(
                          std::memory_order_relaxed) == live_before + 1,
                      "6113: dropping last snapshot releases old epoch");
            } else {
                CHECK(ev.gc_module(resolved), "6113: gc_module unloads revision");
            }
        }
        const auto created1 =
            aura::core::g_module_epoch_arenas_created_total.load(std::memory_order_relaxed);
        const auto released1 =
            aura::core::g_module_epoch_arenas_released_total.load(std::memory_order_relaxed);
        std::println("6113: module epoch 1000 revisions created={} released={}",
                     created1 - created0, released1 - released0);
        CHECK(created1 - created0 >= 1000, "6113: each revision creates an epoch arena");
        CHECK(released1 - released0 >= 1000, "6113: every old epoch is released");
        std::remove(path.c_str());
    }
}

// Issue #6107: explicit startup phase defers GC, bumps module metadata into the
// persistent arena, promotes slabs and module epochs once, and retires module
// records on gc_module while post-startup modules stay ordinary epochs.
static void ac6107_startup_persistent_bump() {
    std::println("\n--- #6107: startup-phase persistent bump arena ---");
    const auto path = "/tmp/aura_6107_startup_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                      ".aura";
    {
        std::ofstream mod(path);
        mod << "(export m)\n(define (m x) (+ x 1))\n";
    }
    CompilerService cs;
    auto& ev = cs.evaluator();
    const auto resolved = ev.resolve_module_path(path);
    CHECK(!resolved.empty(), "6107: temp module path resolves");
    ev.begin_startup_phase();
    CHECK(ev.in_startup_phase(), "6107: startup phase explicit flag active");
    const auto runs_before = ev.file_heap_reclaim_runs_for_test();
    const auto loaded = ev.load_module_file(resolved);
    CHECK(is_module(loaded), "6107: startup module load returns module value");
    CHECK(ev.startup_module_record_count() >= 1,
          "6107: startup module records persistent region descriptor");
    const auto loop = cs.eval("(define keep (let loop ((i 0) (acc '())) "
                              "(if (< i 20000) (loop (+ i 1) (cons i acc)) acc))) "
                              "(length keep)");
    CHECK(loop && is_int(*loop) && as_int(*loop) == 20000, "6107: startup workload evaluates");
    CHECK(ev.file_heap_reclaim_runs_for_test() == runs_before,
          "6107: startup phase defers GC reclamation");
    CHECK(ev.startup_gc_trigger_count() == 0, "6107: startup GC trigger count is zero");

    ev.end_startup_phase();
    CHECK(!ev.in_startup_phase(), "6107: startup phase ends explicitly");
    CHECK(ev.startup_phase_promoted(), "6107: startup arena promoted once");
    CHECK(ev.startup_arena_used_bytes() >= sizeof(aura::core::StartupModuleRecord),
          "6107: startup bump arena records promoted bytes");
    CHECK(ev.startup_promoted_slabs() >= 1, "6107: startup slabs marked persistent");
    CHECK(ev.startup_gc_trigger_count() == 0, "6107: zero startup GC triggers after promotion");
    auto* epoch = ev.arena_group().module_epoch_arena(resolved);
    CHECK(epoch != nullptr && epoch->sealed() && epoch->persistent(),
          "6107: startup module epoch promoted persistent");
    CHECK(ev.reclaim_tw_unreachable_now(), "6107: post-startup reclaim resumes");
    CHECK(ev.gc_module(resolved), "6107: startup module unloads after promotion");
    CHECK(ev.startup_module_record_count() == 0,
          "6107: startup module record retired on gc_module");

    const auto dynamic_path =
        "/tmp/aura_6107_dynamic_" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".aura";
    {
        std::ofstream mod(dynamic_path);
        mod << "(export d)\n(define (d x) (+ x 2))\n";
    }
    const auto dynamic_resolved = ev.resolve_module_path(dynamic_path);
    const auto dynamic_loaded = ev.load_module_file(dynamic_resolved);
    CHECK(is_module(dynamic_loaded), "6107: dynamic require after startup loads");
    auto* dynamic_epoch = ev.arena_group().module_epoch_arena(dynamic_resolved);
    CHECK(dynamic_epoch != nullptr && dynamic_epoch->sealed() && !dynamic_epoch->persistent(),
          "6107: post-startup dynamic module stays ordinary epoch");
    CHECK(ev.gc_module(dynamic_resolved), "6107: dynamic module unloads");
    std::remove(path.c_str());
    std::remove(dynamic_path.c_str());
}

int run_test_pmr_alloc_fiber_safe() {
    // #4474/#5292 assert the static #6080 trigger formula; the SLO pacer
    // (#6091) is a process-global multiplier with its own tests.
    ::aura::config::test_setenv("AURA_GC_SLO_PACE", "0", 1);
    // TEMPORARY local experiment (reverted before the commit): run only the
    // #4714 Row 2 block, which the full TSan run cannot reach past the
    // pre-existing #4474 r3 multi-million-live-heap AC.
    if (const char* only = std::getenv("AURA_4714_ONLY_R2"); only != nullptr && *only != 0) {
        ac4714r2_production_mint_no_lock();
        std::println("\n=== #4714R2-only: {} passed, {} failed ===", g_passed, g_failed);
        return g_failed ? 1 : 0;
    }
    std::println("=== Issue #2651: PMR / string_heap concurrent alloc safety ===");
    ac1_concurrent_push_string();
    ac2_concurrent_push_pair();
    ac3_string_append_correct();
    ac4_source_cite();
    ac5_concurrent_eval_append();
    ac6_concurrent_list_ctor();
    ac7_single_fiber_hotpath();
    ac4453_list_growth_linear();
    ac4473_list_mint_reuse();
    ac4474_dynamic_reclaim_trigger();
    ac4474r3_large_heap_window();
    ac4608_string_heap_reclaim();
    ac4613_pair_vector_hash_reclaim();
    ac5658_json_parse_hash_reclaim();
    ac4480_map_accumulator_pinned();
    ac4492_nested_map_filter_pinned();
    ac4525_burst_rebalance();
    ac4350_4474_top_level_capture();
    ac4599_call_resolve_cache();
    ac4611_prim_call_arg_rooting();
    ac4714_fiber_string_arena();
    ac4714s_string_space_accessor();
    ac4717_concurrent_mint_read();
    ac4714r2_production_mint_no_lock();
    ac6112_worker_tlab_and_mpsc_returns();
    ac6113_epoch_and_recyclable_memory();
    ac6107_startup_persistent_bump();
    ac5292_fiber_dead_heap_window();
    ac_float_pool_reclaim();
    std::println("\n=== #2651/#2997: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_pmr_alloc_fiber_safe();
}
#endif
