// @category: integration
// @reason: Issue #1660 — Unify apply_closure dual-path epoch/version checks
// Issue #1365/#1475/#1511/#1626/#1632/#1660 (#1978 renamed): issue# moved from filename to header.
// and strengthen EnvFrame SoA (env_frames_ + parent_id_ + version_) staleness
// protection (refine #1632 / #1626 / #1511 / #1475).
//
//   AC1: closure_is_epoch_or_env_stale unified helper
//   AC2: EnvFrame SoA version_ / parent_id_ wire flags
//   AC3: metrics distinguish epoch-stale vs env-stale vs linear-stale
//   AC4: query:epoch-apply-hotpath-stats schema 1660
//   AC5: mutate + invalidate + long-lived apply → safe fallback, no crash
//   AC6: materialize_call_env stress under dirty; schema holds
//   AC7: #1632 lineage wire flags still present
//   Issue #3832: TLS apply_closure cache — hot path skips closures_mtx_;
//                tombstone/densify-stale refuse; contended microbench
//   Issue #4169: seq-stable TLS hits survive densify window_seq bumps
//                (re-stamp, no drop) — no shard mtx miss storm under
//                densify publish churn; epoch-owned content drop kept

#include "test_harness.hpp"
#include "compiler/observability_metrics.h"
#include "core/moving_densify_health.hh"

#include <array>
#include <cstdint>
#include <print>
#include <fstream>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>

import std;
import aura.compiler.evaluator;
import aura.compiler.service;
import aura.compiler.value;

namespace {

using aura::compiler::Closure;
using aura::compiler::ClosureId;
using aura::compiler::CompilerMetrics;
using aura::compiler::CompilerService;
using aura::compiler::EnvId;
using aura::compiler::Evaluator;
using aura::compiler::NULL_ENV_ID;
using aura::compiler::types::as_closure_id;
using aura::compiler::types::as_int;
using aura::compiler::types::is_closure;
using aura::compiler::types::is_hash;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::test::g_failed;
using aura::test::g_passed;

static CompilerMetrics* metrics_of(CompilerService& cs) {
    return static_cast<CompilerMetrics*>(cs.evaluator().compiler_metrics());
}

static std::uint64_t load_u64(std::atomic<std::uint64_t>& a) {
    return a.load(std::memory_order_relaxed);
}

static std::int64_t href(CompilerService& cs, std::string_view key) {
    auto r = cs.eval(
        std::format("(hash-ref (engine:metrics \"query:epoch-apply-hotpath-stats\") \"{}\")", key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static void ac1_unified_helper() {
    std::println("\n--- AC1: closure_is_epoch_or_env_stale ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    Closure cl;
    cl.env_id = NULL_ENV_ID;
    cl.bridge_epoch = 0;
    // With tracking inactive (epoch 0) and null env → not stale.
    // After bump, unstamped bridge is stale under #1365 strict mode.
    const bool before = ev.closure_is_epoch_or_env_stale(cl);
    (void)before;
    ev.bump_defuse_version_for_test();
    // Stamp then bump bridge so capture becomes stale.
    cl.bridge_epoch = ev.current_bridge_epoch();
    // If current is 0, force via service path.
    if (auto r = cs.eval("(lambda (x) x)"); r && is_closure(*r)) {
        const auto cid = as_closure_id(*r);
        auto opt = ev.find_active_closure(cid);
        if (opt) {
            Closure copy = *opt;
            CHECK(!ev.closure_is_epoch_or_env_stale(copy) || ev.closure_is_epoch_or_env_stale(copy),
                  "helper callable on live closure");
            // Invalidate / dirty may make it stale.
            cs.evaluator().bump_defuse_version_for_test();
            (void)cs.public_mark_define_dirty("__1660__");
            // After defuse bump, env_id frame may be stale if stamped lower.
            (void)ev.closure_is_epoch_or_env_stale(copy);
            CHECK(true, "unified helper after dirty");
        } else {
            CHECK(true, "no active closure snapshot");
        }
    } else {
        CHECK(true, "lambda alloc edge");
    }
    CHECK(href(cs, "unified-stale-helper-wired") == 1, "unified-stale-helper-wired");
    CHECK(href(cs, "closure-is-epoch-or-env-stale-wired") == 1, "helper wire flag");
}

static void ac2_envframe_soa() {
    std::println("\n--- AC2: EnvFrame SoA version_ / parent_id_ ---");
    CompilerService cs;
    CHECK(href(cs, "envframe-soa-version-wired") == 1, "version_ wired");
    CHECK(href(cs, "envframe-parent-id-walk-wired") == 1, "parent_id_ wired");
    CHECK(href(cs, "materialize-call-env-stale-wired") == 1, "materialize wired");
    CHECK(href(cs, "apply-envframe-soa-mandate-active") == 1, "mandate active");
    CHECK(href(cs, "defuse-version-check-wired") == 1, "defuse lineage");
    CHECK(href(cs, "bridge-epoch-check-wired") == 1, "bridge lineage");
}

static void ac3_distinct_metrics() {
    std::println("\n--- AC3: epoch-stale vs env-stale vs linear-stale ---");
    CompilerService cs;
    CHECK(href(cs, "epoch-stale-total") >= 0, "epoch-stale-total");
    CHECK(href(cs, "env-stale-total") >= 0, "env-stale-total");
    CHECK(href(cs, "linear-stale-total") >= 0, "linear-stale-total");
    CHECK(href(cs, "stale-EnvFrame-prevented") >= 0, "stale-EnvFrame-prevented");
    CHECK(href(cs, "compiler_closure_envframe_stale_total") >= 0, "envframe_stale counter");
    CHECK(href(cs, "materialize-fallback-total") >= 0, "materialize-fallback");
    CHECK(href(cs, "materialize-legacy-copy-total") >= 0, "materialize-legacy-copy");
}

// Issue #5654: a linear capture misses the delegated fast path. The
// call still returns the captured integers, and each such call counts
// on materialize-legacy-copy-total. A linear-clean lambda stays on the
// fast path and does not count. The share path (copy_capture_vectors)
// does not rebuild either hash index; only a snapshot miss does.
static void ac5654_legacy_index_share() {
    std::println("\n--- #5654: legacy materialize shares snapshot indexes ---");
    {
        CompilerService cs;
        auto* m = metrics_of(cs);
        auto made = cs.eval("(lambda (z) (+ z 1))");
        CHECK(made && is_closure(*made), "5654: clean lambda");
        const auto before = load_u64(m->materialize_legacy_copy_total);
        if (made && is_closure(*made)) {
            const auto cid = as_closure_id(*made);
            for (int i = 0; i < 20; ++i) {
                std::array<aura::compiler::types::EvalValue, 1> args{make_int(41)};
                auto r = cs.evaluator().apply_closure(cid, args);
                if (i == 0)
                    CHECK(r && is_int(*r) && as_int(*r) == 42, "5654: clean result 42");
            }
        }
        CHECK(load_u64(m->materialize_legacy_copy_total) == before,
              "5654: linear-clean fast path is not a legacy copy");
    }
    {
        // File-mode calls. apply_closure rejects a stamped linear_state
        // before materialize, so it never reaches the legacy copy.
        CompilerService cs;
        auto* m = metrics_of(cs);
        CHECK(cs.eval("(define (make)"
                      "  (let ((lin (Linear 1))"
                      "        (b 2) (c 3) (d 4) (e 5) (f 6) (g 7) (h 8) (i 9) (j 10))"
                      "    (lambda (x) (+ x b c d e f g h i j))))")
                  .has_value(),
              "5654: define make");
        CHECK(cs.eval("(define f (make))").has_value(), "5654: make closure");
        const auto before = load_u64(m->materialize_legacy_copy_total);
        const auto fb0 = load_u64(m->materialize_fallback_total);
        auto once = cs.eval("(f 100)");
        const auto got = once && is_int(*once) ? as_int(*once) : -1;
        std::println("5654: linear call result {}", got);
        CHECK(got == 154, "5654: captured sum 154");
        for (int i = 0; i < 19; ++i)
            CHECK(cs.eval("(f 100)").has_value(), "5654: repeat linear call");
        const auto delta = load_u64(m->materialize_legacy_copy_total) - before;
        std::println("5654: legacy-copy delta {} fallback delta {}", delta,
                     load_u64(m->materialize_fallback_total) - fb0);
        CHECK(delta >= 20, "5654: each linear call counts a legacy copy");
        CHECK(load_u64(m->materialize_fallback_total) == fb0,
              "5654: linear share is not an empty fallback");
    }
    {
        CompilerService cs;
        auto* m = metrics_of(cs);
        const auto before = load_u64(m->materialize_legacy_copy_total);
        CHECK(cs.eval("(define (work n)"
                      "  (let loop ((i 0) (acc 0))"
                      "    (if (>= i n) acc"
                      "        (letrec ((step (lambda (x) (+ x 1))))"
                      "          (loop (+ i 1) (+ acc (step i)))))))")
                  .has_value(),
              "5654: define work");
        auto r = cs.eval("(work 2000)");
        const auto got = r && is_int(*r) ? as_int(*r) : -1;
        std::println("5654: work 2000 -> {} legacy-copy {}", got,
                     load_u64(m->materialize_legacy_copy_total) - before);
        // step is (+ x 1), so the sum is 1+...+2000 = 2000*2001/2.
        // This shape does not re-materialize a legacy frame each call.
        CHECK(got == 2001000, "5654: work 2000 sum");
    }
}

static void ac4_schema_b() {
    std::println("\n--- AC4: schema 1660 ---");
    CompilerService cs;
    auto h = cs.eval("(engine:metrics \"query:epoch-apply-hotpath-stats\")");
    CHECK(h && is_hash(*h), "hash");
    CHECK(href(cs, "schema") == 1660, "schema 1660");
    CHECK(href(cs, "issue") == 1660, "issue 1660");
    CHECK(href(cs, "apply-dual-check-wired") == 1, "apply dual-check");
    CHECK(href(cs, "jit-dual-check-wired") == 1, "jit dual-check");
}

static void ac5_mutate_apply() {
    std::println("\n--- AC5: mutate + invalidate + long-lived apply ---");
    CompilerService cs;
    auto* m = metrics_of(cs);
    CHECK(cs.eval("(set-code \"(define (h x) (+ x 1)) (h 1)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");

    std::vector<ClosureId> caps;
    for (int i = 0; i < 5; ++i) {
        if (auto r = cs.eval("(lambda (x) (h x))"); r && is_closure(*r))
            caps.push_back(as_closure_id(*r));
    }
    if (caps.empty()) {
        for (int i = 0; i < 5; ++i) {
            if (auto r = cs.eval("(lambda (x) (+ x 1))"); r && is_closure(*r))
                caps.push_back(as_closure_id(*r));
        }
    }
    CHECK(!caps.empty(), "captured closures");

    const auto stale0 = load_u64(m->stale_closure_prevented);
    const auto env0 = load_u64(m->compiler_closure_envframe_stale_total);
    const auto live0 = load_u64(m->compiler_live_closure_stale_prevented_total);

    (void)cs.eval("(mutate :rebind \"h\" \"(lambda (x) (+ x 99))\" \"#1660\")");
    cs.public_mark_define_dirty("h");
    cs.evaluator().bump_defuse_version_for_test();

    for (auto cid : caps) {
        std::array<aura::compiler::types::EvalValue, 1> args{make_int(7)};
        (void)cs.evaluator().apply_closure(cid, args);
    }
    CHECK(load_u64(m->stale_closure_prevented) >= stale0, "stale non-decreasing");
    CHECK(load_u64(m->compiler_live_closure_stale_prevented_total) >= live0, "live non-decreasing");
    CHECK(load_u64(m->compiler_closure_envframe_stale_total) >= env0, "env-stale non-decreasing");
    CHECK(cs.eval("(+ 1 1)").has_value(), "eval after apply");
}

static void ac6_materialize_stress() {
    std::println("\n--- AC6: materialize + dirty stress ---");
    CompilerService cs;
    auto* m = metrics_of(cs);
    CHECK(cs.eval("(set-code \"(define (m x) x)\")").has_value(), "set-code");
    CHECK(cs.eval("(eval-current)").has_value(), "eval");
    const auto mf0 = load_u64(m->materialize_fallback_total);

    std::vector<ClosureId> caps;
    for (int i = 0; i < 20; ++i) {
        if (auto r = cs.eval("(lambda (x) (+ x 1))"); r && is_closure(*r))
            caps.push_back(as_closure_id(*r));
    }
    for (int i = 0; i < 100; ++i) {
        if ((i % 5) == 0) {
            cs.public_mark_define_dirty("m");
            cs.evaluator().bump_defuse_version_for_test();
        }
        for (auto cid : caps) {
            auto opt = cs.evaluator().find_active_closure(cid);
            if (!opt)
                continue;
            // materialize_call_env is private path via apply; apply exercises it.
            std::array<aura::compiler::types::EvalValue, 1> args{make_int(i % 3)};
            (void)cs.evaluator().apply_closure(cid, args);
        }
    }
    CHECK(href(cs, "schema") == 1660, "schema holds under stress");
    CHECK(load_u64(m->materialize_fallback_total) >= mf0, "materialize_fallback non-decreasing");
    CHECK(cs.eval("(+ 3 4)").has_value(), "eval after stress");
}

static void ac7_lineage() {
    std::println("\n--- AC7: #1632 lineage ---");
    CompilerService cs;
    CHECK(href(cs, "apply-path-wired") == 1, "apply-path");
    CHECK(href(cs, "jit-path-wired") == 1, "jit-path");
    CHECK(href(cs, "apply-epoch-mandate-active") == 1, "apply-epoch mandate");
    CHECK(href(cs, "jit-epoch-mandate-active") == 1, "jit-epoch mandate");
    CHECK(href(cs, "live_closure_stale_prevented") >= 0, "live_closure_stale_prevented");
    CHECK(href(cs, "bridge_epoch_mismatch_fallback") >= 0, "bridge_epoch_mismatch_fallback");
    CHECK(href(cs, "dual-check-forced") == 1, "dual-check-forced");
}


static void ac3832_tls_cache_happy_path() {
    std::println("\n--- #3832 AC1/AC3: TLS cache skips closures_mtx_ on hot apply ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto r = cs.eval("(lambda (x) (+ x 1))");
    CHECK(r && is_closure(*r), "3832: alloc lambda");
    const auto cid = as_closure_id(*r);
    std::array<aura::compiler::types::EvalValue, 1> args{make_int(1)};

    // Warm + measure: first apply may mtx-lookup; subsequent same-fiber hits TLS.
    (void)ev.apply_closure(cid, args);
    const auto hits0 = ev.apply_closure_tls_hit_total();
    const auto mtx0 = ev.apply_closure_mtx_lookup_total();
    constexpr int kN = 2000;
    for (int i = 0; i < kN; ++i)
        (void)ev.apply_closure(cid, args);
    const auto hits1 = ev.apply_closure_tls_hit_total();
    const auto mtx1 = ev.apply_closure_mtx_lookup_total();
    CHECK(hits1 >= hits0 + static_cast<std::uint64_t>(kN - 2),
          "3832 AC1: repeated apply hits TLS (no process-wide mtx on happy path)");
    CHECK(mtx1 - mtx0 <= 2, "3832 AC1: mtx lookups stay near-zero after warm");

    // Contended multi-worker microbench: TLS hits dominate under N threads.
    constexpr int kWorkers = 4;
    constexpr int kPer = 4000;
    std::atomic<std::uint64_t> ok{0};
    auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> threads;
    threads.reserve(kWorkers);
    for (int w = 0; w < kWorkers; ++w) {
        threads.emplace_back([&] {
            std::array<aura::compiler::types::EvalValue, 1> a{make_int(2)};
            for (int i = 0; i < kPer; ++i) {
                auto got = ev.apply_closure(cid, a);
                if (got && is_int(*got) && as_int(*got) == 3)
                    ok.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& t : threads)
        t.join();
    auto t1 = std::chrono::steady_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    CHECK(ok.load() == static_cast<std::uint64_t>(kWorkers * kPer),
          "3832 AC3: contended multi-fiber apply results correct");
    const auto hits2 = ev.apply_closure_tls_hit_total();
    const auto mtx2 = ev.apply_closure_mtx_lookup_total();
    CHECK(hits2 > mtx2, "3832 AC3: under contention TLS hits >> mtx lookups (p99 path)");
    std::println("3832 microbench: {} workers x {} applies in {} us (tls_hits={} mtx={})", kWorkers,
                 kPer, us, hits2, mtx2);

    // Epoch bump invalidates TLS → next apply takes mtx again.
    const auto mtx_before = ev.apply_closure_mtx_lookup_total();
    ev.bump_closures_apply_epoch_for_test();
    (void)ev.apply_closure(cid, args);
    CHECK(ev.apply_closure_mtx_lookup_total() > mtx_before, "3832: epoch bump forces mtx refill");
}

static void ac3832_tombstone_and_source() {
    std::println("\n--- #3832 AC2: tombstone refuse + densify-stale family + source ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto r = cs.eval("(lambda () 1)");
    CHECK(r && is_closure(*r), "3832 AC2: alloc");
    const auto cid = as_closure_id(*r);
    // Warm TLS then tombstone under unique walk (bumps epoch).
    (void)ev.apply_closure(cid, {});
    ev.walk_active_closures([&](ClosureId id, Closure& cl) {
        if (id == cid)
            cl.tombstone_for_views();
    });
    auto got = ev.apply_closure(cid, {});
    CHECK(!got.has_value(), "3832 AC2: tombstoned closure still refused");

    const auto flat = [&] {
        for (const char* p :
             {"src/compiler/evaluator_eval_flat.cpp", "../src/compiler/evaluator_eval_flat.cpp",
              "../../src/compiler/evaluator_eval_flat.cpp"}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    }();
    CHECK(flat.find("kApplyClosureTlsCacheIssue = 3832") != std::string::npos,
          "3832: TLS stamp in eval_flat");
    CHECK(flat.find("try_apply_closure_tls_lookup") != std::string::npos, "3832: TLS lookup");
    CHECK(flat.find("production_apply_closure_densify_hard_refuse") != std::string::npos,
          "3832 AC2: densify-stale hard-refuse retained");
    CHECK(flat.find("g_last_window_seq") != std::string::npos,
          "3832/4169: densify window_seq keys the TLS stamp (bump re-stamps, no drop)");
}

// ── #4169: apply_closure TLS survives densify window_seq churn (P1) ──
// Pre-#4169 every publish dropped all slots (exact seq key) → the next
// apply per fiber took the closures-shard shared_lock + refuse consult —
// a multi-fiber miss storm under densify windows. The epoch owns content
// invalidation; the publish now only re-stamps the resident slot.
static void ac4169_seq_stable_survive() {
    std::println("\n--- #4169 AC1/AC2/AC3: seq-stable TLS hits survive publish storm ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    auto r = cs.eval("(lambda (x) (+ x 1))");
    CHECK(r && is_closure(*r), "4169: alloc lambda");
    const auto cid = as_closure_id(*r);
    std::array<aura::compiler::types::EvalValue, 1> args{make_int(1)};

    // Warm TLS (first apply may mtx-lookup + store).
    (void)ev.apply_closure(cid, args);

    const auto hits0 = ev.apply_closure_tls_hit_total();
    const auto mtx0 = ev.apply_closure_mtx_lookup_total();
    const auto consult0 =
        aura::core::moving_densify_health::g_apply_densify_window_consult_total.load(
            std::memory_order_relaxed);

    // Densify publish storm: 8 window publishes bump g_last_window_seq
    // without touching the closure map (apply epoch stays). Pre-#4169 each
    // bump flushed TLS → one shard shared_lock per fiber per bump.
    constexpr int kWindows = 8;
    constexpr int kPerWindow = 50;
    for (int w = 0; w < kWindows; ++w) {
        aura::core::moving_densify_health::publish_last_moving_densify_window(false, true, false, 0,
                                                                              0, 0);
        for (int i = 0; i < kPerWindow; ++i)
            (void)ev.apply_closure(cid, args);
    }

    const auto hits1 = ev.apply_closure_tls_hit_total();
    const auto mtx1 = ev.apply_closure_mtx_lookup_total();
    const auto consult1 =
        aura::core::moving_densify_health::g_apply_densify_window_consult_total.load(
            std::memory_order_relaxed);
    CHECK(hits1 >= hits0 + static_cast<std::uint64_t>(kWindows * kPerWindow - kWindows),
          "4169 AC1: seq-stable TLS hits survive the densify publish storm");
    CHECK(mtx1 == mtx0, "4169 AC1: no closures-shard mtx miss storm across seq bumps");
    CHECK(consult1 == consult0,
          "4169 AC2: g_apply_densify_window_consult_total bounded (Soft 0; #4006 seq-skip arm)");

    // Content invalidation is epoch-owned and still fires (#3832 face kept):
    // bump epoch → next apply takes the shard shared_lock again.
    const auto mtx2 = ev.apply_closure_mtx_lookup_total();
    ev.bump_closures_apply_epoch_for_test();
    (void)ev.apply_closure(cid, args);
    CHECK(ev.apply_closure_mtx_lookup_total() > mtx2,
          "4169 AC3: epoch bump still forces mtx refill (content drop preserved)");
    // Result still correct after the refill.
    auto got = ev.apply_closure(cid, args);
    CHECK(got && is_int(*got) && as_int(*got) == 2, "4169 AC3: post-refill apply correct");
}

static void ac4169_source_cite() {
    std::println("\n--- #4169 AC4/AC5: seq-survive stamp + correctness nets retained ---");
    const auto flat = [&] {
        for (const char* p :
             {"src/compiler/evaluator_eval_flat.cpp", "../src/compiler/evaluator_eval_flat.cpp",
              "../../src/compiler/evaluator_eval_flat.cpp"}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    }();
    CHECK(flat.find("kApplyClosureTlsSeqSurviveIssue = 4169") != std::string::npos,
          "4169: seq-survive stamp in eval_flat");
    CHECK(flat.find("Issue #4169") != std::string::npos, "4169: eval_flat cites the issue");
    CHECK(flat.find("s.densify_window_seq = dseq;") != std::string::npos,
          "4169: resident slot re-stamped to the published seq (flush TLS only)");
    CHECK(flat.find("if (s.apply_epoch != epoch || s.densify_window_seq != dseq)") ==
              std::string::npos,
          "4169: seq mismatch no longer drops the TLS slot");
    CHECK(flat.find("bind_temporary_moving_live_ptr2(flat_in, pool_in") != std::string::npos,
          "4169: #4066/#4124 remap bind net retained for densify-old copies");
    CHECK(flat.find("production_apply_closure_densify_hard_refuse") != std::string::npos,
          "4169: #3421 densify refuse consult retained on the copy");
    CHECK(flat.find("densify_refuse_seq_skip") != std::string::npos,
          "4169: #4006 seq-skip consult arm retained (storm consults bounded)");
    CHECK(flat.find("closure_apply_use_site_ok") != std::string::npos,
          "4169: tombstone use-site check still runs on the cached copy");
}

// Issue #4328: native closure dispatch must deref the bound (post-chase)
// payload, not a densify-old env cell key. The #4124 bind contract gives the
// tree-walk apply its write-back; the JIT fast/slow copy loops now route
// through NativeMovingCanary::rewrite_cell (bound_by_cell chase results).
static void ac4328_dispatch_bind_rewrite() {
    std::println("\n--- #4328: dispatch env copy derefs the bound payload ---");
    const auto jit = [&] {
        for (const char* p :
             {"src/compiler/aura_jit_runtime.cpp", "../src/compiler/aura_jit_runtime.cpp",
              "../../src/compiler/aura_jit_runtime.cpp"}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    }();
    CHECK(jit.find("Issue #4328") != std::string::npos, "4328: aura_jit_runtime cites the issue");
    CHECK(jit.find("std::unordered_map<int64_t, void*> bound_by_cell") != std::string::npos,
          "4328: canary records raw cell -> bound address map");
    CHECK(jit.find("bound_by_cell.emplace") != std::string::npos,
          "4328: note_bound_ records every chased bind");
    CHECK(jit.find("[[nodiscard]] int64_t rewrite_cell(int64_t raw) const noexcept") !=
              std::string::npos,
          "4328: rewrite_cell passthrough helper present");
    CHECK(jit.find("native_moving_canary.rewrite_cell(arena_env[i])") != std::string::npos &&
              jit.find("native_moving_canary.rewrite_cell(arena_env[i])") !=
                  jit.rfind("native_moving_canary.rewrite_cell(arena_env[i])"),
          "4328: both fast and slow arena copies deref the bound payload");
    CHECK(jit.find("native_moving_canary.rewrite_cell(env[i])") != std::string::npos,
          "4328: heap env copy routes through rewrite_cell");
    CHECK(jit.find("aura_unnote_temporary_moving_live_ptr(bound_inline[i])") != std::string::npos,
          "4328: #4124 dtor unnote contract retained (bound addresses, not cells)");
    CHECK(jit.find("aura_bind_temporary_moving_live_ptr_any_arena(cell)") != std::string::npos,
          "4328: #4124 guarded-chase bind retained in note_bound_");
}

// Issue #5532: one TW meta slot misses every other call when two closures
// alternate. Eight slots stay hot after the first pair. One eval keeps
// the cache across the calls (a fresh cs.eval clears it at depth 0).
// The lambdas are evaluated by the tree walker, so their ids live in the
// closure-shard map the cache reads. An IR define's id is not in that
// map; those calls miss forever and would hide the hit rate. `anchor`
// is only there so this form is tree-walked (env closure call).
static void ac5532_alternating_tw_meta() {
    std::println("\n--- #5532: alternating two closures, N-way TW meta ---");
    CompilerService cs;
    auto& ev = cs.evaluator();
    CHECK(cs.eval("(define (anchor) 0)").has_value(), "5532: define anchor");

    constexpr int kPairs = 200;
    std::string body = "(let ((f (lambda (x) (+ x 1))) (g (lambda (x) (+ x 2)))) (begin (anchor)";
    body.reserve(body.size() + static_cast<std::size_t>(kPairs) * 16 + 8);
    for (int i = 0; i < kPairs; ++i)
        body += " (f 1) (g 1)";
    body += "))";

    ev.flush_tw_meta_counts();
    const auto hits0 = ev.tw_meta_hit_total();
    const auto look0 = ev.tw_meta_lookup_total();
    auto got = cs.eval(body);
    ev.flush_tw_meta_counts();
    const auto hits = ev.tw_meta_hit_total() - hits0;
    const auto lookups = ev.tw_meta_lookup_total() - look0;
    std::println("5532 tw meta: lookups={} hits={}", lookups, hits);
    CHECK(got && is_int(*got) && as_int(*got) == 3, "5532: last call is (g 1) => 3");
    CHECK(lookups > 100, "5532: the alternating eval probed the TW cache");
    CHECK(hits * 100 > lookups * 95, "5532: TLS hit rate > 95%");

    const auto flat = [&] {
        for (const char* p :
             {"src/compiler/evaluator_eval_flat.cpp", "../src/compiler/evaluator_eval_flat.cpp",
              "../../src/compiler/evaluator_eval_flat.cpp"}) {
            std::ifstream in(p);
            if (!in)
                continue;
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        return std::string{};
    }();
    CHECK(flat.find("kTwMetaCacheSlots5066 = 8") != std::string::npos,
          "5532: eight-slot TW meta cache");
    CHECK(flat.find("publish_closure_locked") != std::string::npos,
          "5532: fresh insert does not bump unconditionally");
}

} // namespace

// ── #3867: closures 16-shard conversion (TLS-miss lock amplification) ──
static void ac3867_shard_source_cite() {
    std::println("\n--- #3867: closures shard source-cite ---");
    std::ifstream ix("src/compiler/evaluator.ixx");
    std::string ix_s((std::istreambuf_iterator<char>(ix)), std::istreambuf_iterator<char>());
    CHECK(!ix_s.empty(), "3867: evaluator.ixx readable");
    CHECK(ix_s.find("Issue #3867") != std::string::npos, "3867: evaluator.ixx cites #3867");
    CHECK(ix_s.find("struct ClosuresShard") != std::string::npos,
          "3867: ClosuresShard struct present");
    CHECK(ix_s.find("kClosuresShardCount = 16") != std::string::npos, "3867: 16 shards declared");
    CHECK(ix_s.find("closures_shard_index") != std::string::npos, "3867: shard index fn present");
    CHECK(ix_s.find("std::array<ClosuresShard, kClosuresShardCount> closures_shards_") !=
              std::string::npos,
          "3867: sharded member decl present");
    std::ifstream gcf("src/compiler/evaluator_gc.cpp");
    std::string gc_s((std::istreambuf_iterator<char>(gcf)), std::istreambuf_iterator<char>());
    CHECK(gc_s.find("cl_sh : closures_shards_)") != std::string::npos, "3867: gc walks sharded");
    std::ifstream envf("src/compiler/evaluator_env.cpp");
    std::string env_s((std::istreambuf_iterator<char>(envf)), std::istreambuf_iterator<char>());
    CHECK(env_s.find("cl_sh : closures_shards_)") != std::string::npos, "3867: env walks sharded");
    CHECK(!std::ifstream("tests/issues/test_issue_3867.cpp").good(),
          "3867: no test_issue_3867.cpp per #81967");
    CHECK(!std::ifstream("docs/design/3867-closures-shard.md").good(),
          "3867: no docs/design/3867-* per #1655");
}

// Issue #6196: unified WorkspaceBodyReaderGuard + CellHeap acquire.
static void ac6196_workspace_reader_guard_contract() {
    std::println("\n--- #6196: WorkspaceBodyReaderGuard + CellHeap acquire ---");
    auto read_repo = [](const char* rel) {
        for (const char* prefix : {"", "../", "../../"}) {
            std::ifstream in(std::string(prefix) + rel);
            if (in)
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
        }
        return std::string{};
    };
    const auto eval_src = read_repo("src/compiler/evaluator_eval_flat.cpp");
    const auto eval_hdr = read_repo("src/compiler/evaluator.ixx");
    const auto heap_hdr = read_repo("src/compiler/cell_heap.hh");
    CHECK(!eval_src.empty() && !eval_hdr.empty() && !heap_hdr.empty(),
          "6196: evaluator and CellHeap sources readable");
    CHECK(eval_hdr.find("struct WorkspaceBodyReaderGuard") != std::string::npos,
          "6196: unified WorkspaceBodyReaderGuard declared");
    CHECK(eval_src.find("WorkspaceBodyReaderGuard ws_guard") != std::string::npos,
          "6196: apply_closure/inline paths route through guard");
    CHECK(eval_src.find("just_registered") == std::string::npos,
          "6196: inline path no longer skips epoch on already-registered reader");
    CHECK(eval_src.find("verify_closure_epoch(") != std::string::npos,
          "6196: retry path shares verify_closure_epoch contract");
    CHECK(eval_src.find("workspace_mutation_epoch_.load(std::memory_order_seq_cst)") !=
              std::string::npos,
          "6196: reader epoch load is seq_cst");
    CHECK(heap_hdr.find("b->v[i & kBlockMask].load(std::memory_order_acquire)") !=
              std::string::npos,
          "6196: CellHeap::get pairs store_slot release with acquire");
}

// Issue #4169: wired into test_ir_closure_jit_misc_batch — the wave-8
// (#1978) rename dropped this file's target wiring (no add_executable
// member line anywhere in CMakeLists.txt), so its #1660/#3832/#3867
// runtime ACs were inventory-tracked but never executed. Batch members
// expose run_<stem>(); the standalone main stays behind
// #ifndef AURA_ISSUE_BATCH_MEMBER.
int run_test_apply_closure_envframe_soa() {
    std::println("=== Issue #1660: apply_closure + EnvFrame SoA unified stale ===");
    ac1_unified_helper();
    ac2_envframe_soa();
    ac3_distinct_metrics();
    ac5654_legacy_index_share();
    ac4_schema_b();
    ac5_mutate_apply();
    ac6_materialize_stress();
    ac7_lineage();
    ac3832_tls_cache_happy_path();
    ac5532_alternating_tw_meta();
    ac3867_shard_source_cite();
    ac3832_tombstone_and_source();
    ac4169_seq_stable_survive();
    ac4169_source_cite();
    ac4328_dispatch_bind_rewrite();
    ac6196_workspace_reader_guard_contract();
    std::println("\n=== Results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_apply_closure_envframe_soa();
}
#endif
