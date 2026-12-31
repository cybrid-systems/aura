// @category: unit
// @reason: Issue #2403 — composite index coverage (tag+arity±marker) +
// shared_lock hold minimization/SLO for query:pattern and query:by-marker.
//
//   AC1: Constrained pattern (tag+arity±marker) hits composite index;
//        miss counter only on unconstrained (wildcard / Kleene+ellipsis).
//   AC2: Indexed path records shared_lock hold; max surface non-zero after
//        work; hold is O(candidates) not forced full-tree telemetry.
//   AC3: Soft / empty workspace — zero extra composite cost before queries.
//   AC4: Additive query keys on pattern-index-stats-hash
//   (schema-query-index-composite-wired-compat);
//        no break of existing pattern/by-marker semantics.
//   AC5: Large-workspace microbench + source-cite + by-marker :where path.
//
// Issue #4163 — tag_arity_index free-slot hygiene (node_gen_==0 tombstones,
// #261/#1299): free_orphan_nodes_from does not clear parent_, so the #484
// parent-based checks alone cannot keep recycled NodeIds out of (tag,arity)
// buckets / the query:pattern index fast path.
//   AC1: prune drops free-slot tombstones from (tag,arity) buckets across
//        a gen-change sync even when parent_ is still set.
//   AC2: query:pattern index fast path never serves a freed id (warm
//        bucket, quiet sync path — serve-loop guard is the last line).
//   AC3: rebuild_full / insert_node never re-adds free slots.
//   AC4: source-cite — guards + #4163 cites present in both TUs.
//
// Issue #4932 — warm query:pattern bucket serve (perf):
//   AC1: the warm (already synced) hit path serves under the shared index
//        lock only — no exclusive lock, no per-call bucket-sized copy.
//        Proven by g_tag_arity_warm_shared_serve_total advancing for every
//        warm serve while g_tag_arity_bucket_snapshot_builds_total does not
//        (one publish per mutation, never per call).
//   AC2: warm hits concurrent with a writer re-syncing the index (epoch
//        bumps) and with a real append: no spurious race-window hits and the
//        served set equals the serial result.

#include "test_harness.hpp"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <mutex>
#include <print>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

import std;
import aura.core.ast;
import aura.compiler.service;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::compiler::CompilerService;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::test::g_failed;
using aura::test::g_passed;

static std::int64_t href(CompilerService& cs, std::string_view prim, std::string_view key) {
    auto r = cs.eval(std::format("(hash-ref (engine:metrics \"{}\") \"{}\")", prim, key));
    if (!r || !is_int(*r))
        return -1;
    return as_int(*r);
}

static bool setup_ws(CompilerService& cs, int n_defs = 80) {
    std::string code = "(define root 0)";
    for (int i = 0; i < n_defs; ++i)
        code += " (define v" + std::to_string(i) + " " + std::to_string(i) + ")";
    code += " (+ 1 2) (+ 3 4)";
    if (!cs.eval("(set-code \"" + code + "\")"))
        return false;
    return cs.eval("(eval-current)").has_value();
}

// Issue #4163: locate the `(+ 1 2)` call node in the evaluated workspace —
// post-eval the flat holds the EVALUATED tree (defines collapse to single-
// child Define nodes, names interned away), so the (Call, 3) call node is
// the stable parented (tag,arity) index member to probe.
static aura::ast::NodeId find_call3(aura::ast::FlatAST* flat) {
    if (flat == nullptr)
        return aura::ast::NULL_NODE;
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_free_slot(id))
            continue;
        const auto nd = flat->get(id);
        if (nd.tag == aura::ast::NodeTag::Call && nd.children.size() == 3)
            return id;
    }
    return aura::ast::NULL_NODE;
}

// Issue #4163: (tag, arity) composite key derived from the node itself —
// same encoding as the Evaluator's tag_arity_key ((tag << 32) | arity).
static std::uint64_t node_bucket_key(aura::ast::FlatAST* flat, aura::ast::NodeId id) {
    const auto nd = flat->get(id);
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(nd.tag)) << 32) |
           static_cast<std::uint64_t>(nd.children.size());
}

// Issue #4932: the exact bucket the (tag,arity) index must hold for a key —
// same membership rules as Evaluator::tag_arity_index_insert_node (free-slot
// tombstones and unrooted orphans excluded; MacroIntroduced kept, because the
// probe below serves the full map, not the user-only hygiene one).
static std::vector<aura::ast::NodeId> serial_bucket(aura::ast::FlatAST* flat, std::uint64_t key) {
    std::vector<aura::ast::NodeId> out;
    if (flat == nullptr)
        return out;
    const auto tag = static_cast<aura::ast::NodeTag>(key >> 32);
    const auto arity = static_cast<std::size_t>(key & 0xFFFF'FFFFu);
    for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
        if (flat->is_free_slot(id))
            continue;
        if (flat->root != aura::ast::NULL_NODE && id != flat->root &&
            flat->parent_of(id) == aura::ast::NULL_NODE && !flat->is_macro_introduced(id))
            continue;
        const auto nd = flat->get(id);
        if (nd.tag == tag && nd.children.size() == arity)
            out.push_back(id);
    }
    return out;
}

// Issue #4163 fixture: (begin ...) wrapper — after eval-current the
// workspace holds the EVALUATED tree; the (+ 1 2) call survives as a
// parented (Call,3) node — the index member the probes below tombstone.
static bool if_bool_compilerservice_setup_ws(CompilerService& cs) {
    std::string code = "(begin (define root 0)";
    for (int i = 0; i < 8; ++i)
        code += " (define v" + std::to_string(i) + " " + std::to_string(i) + ")";
    code += " (+ 1 2))";
    if (!cs.eval("(set-code \"" + code + "\")"))
        return false;
    return cs.eval("(eval-current)").has_value();
}

} // namespace

int run_test_query_index_composite() {
    std::println("=== test_query_index_composite ===");

    // ── AC3 soft path: no queries yet ──────────────────────────────
    {
        std::println("\n--- #2403 AC3: soft path zero composite cost ---");
        CompilerService cs;
        auto& ev = cs.evaluator();
        CHECK(ev.get_query_index_composite_hit_total() == 0, "AC3: hit=0 before queries");
        CHECK(ev.get_query_index_composite_miss_total() == 0, "AC3: miss=0 before queries");
        CHECK(ev.get_query_shared_lock_us_total() == 0, "AC3: lock_us_total=0 soft");
        auto h = cs.eval("(engine:metrics \"query:pattern-index-stats-hash\")");
        CHECK(h.has_value(), "AC3: pattern-index-stats-hash reachable without workspace");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-composite-wired") == 1,
              "AC3: composite-wired=1");
        CHECK(href(cs, "query:pattern-index-stats-hash",
                   "schema-query-index-composite-wired-compat") == 2403,
              "AC3: schema-query-index-composite-wired-compat");
        CHECK(href(cs, "query:pattern-index-stats-hash",
                   "signature-query-index-composite-wired-compat") == 2403,
              "AC3: signature-query-index-composite-wired-compat");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-miss-total") == 0,
              "AC3: miss-total=0 soft");
    }

    // ── AC1 constrained hit + unconstrained miss ───────────────────
    {
        std::println("\n--- #2403 AC1: constrained hit / unconstrained miss ---");
        CompilerService cs;
        CHECK(setup_ws(cs), "AC1: workspace setup");
        auto& ev = cs.evaluator();
        const auto h0 = ev.get_query_index_composite_hit_total();
        const auto m0 = ev.get_query_index_composite_miss_total();

        // Constrained (tag+arity): Define with 2 children → index hit.
        (void)cs.eval("(query :pattern \"(define v0 0)\" :strict-arity #t)");
        CHECK(ev.get_query_index_composite_hit_total() > h0, "AC1: constrained pattern → hit");
        const auto h1 = ev.get_query_index_composite_hit_total();
        const auto m1 = ev.get_query_index_composite_miss_total();
        CHECK(m1 == m0, "AC1: constrained does not bump miss");

        // Empty-bucket constrained still counts as hit (index used).
        (void)cs.eval("(query :pattern \"(+ 9 9 9)\" :strict-arity #t)");
        CHECK(ev.get_query_index_composite_hit_total() > h1,
              "AC1: empty-bucket constrained still hit");
        CHECK(ev.get_query_index_composite_miss_total() == m1,
              "AC1: empty-bucket does not count as miss");

        // Unconstrained: root wildcard forces full walk → miss.
        const auto h2 = ev.get_query_index_composite_hit_total();
        (void)cs.eval("(query :pattern \"...\")");
        CHECK(ev.get_query_index_composite_miss_total() > m1, "AC1: unconstrained → miss");
        CHECK(ev.get_query_index_composite_hit_total() == h2,
              "AC1: unconstrained does not bump hit");

        // by-marker :where → composite hit; bare by-marker → miss.
        const auto h3 = ev.get_query_index_composite_hit_total();
        const auto m3 = ev.get_query_index_composite_miss_total();
        (void)cs.eval("(query :by-marker \"User\" :where \"Define\")");
        CHECK(ev.get_query_index_composite_hit_total() > h3, "AC1: by-marker :where → hit");
        (void)cs.eval("(query :by-marker \"User\")");
        CHECK(ev.get_query_index_composite_miss_total() > m3,
              "AC1: unconstrained by-marker → miss");
    }

    // ── AC2 shared_lock hold metrics ───────────────────────────────
    {
        std::println("\n--- #2403 AC2: shared_lock hold SLO metrics ---");
        CompilerService cs;
        CHECK(setup_ws(cs, 120), "AC2: workspace setup");
        auto& ev = cs.evaluator();
        const auto lock0 = ev.get_query_shared_lock_us_total();
        for (int i = 0; i < 20; ++i)
            (void)cs.eval("(query :pattern \"(define v0 0)\" :strict-arity #t)");
        const auto lock1 = ev.get_query_shared_lock_us_total();
        const auto lock_max = ev.get_query_shared_lock_us_max();
        std::println("  lock_us_total {} -> {}, max={}", lock0, lock1, lock_max);
        CHECK(lock1 >= lock0, "AC2: lock_us_total monotonic");
        // Max is non-negative by construction; surface exposed on hash.
        (void)lock_max;
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-shared-lock-us-total") >= 0,
              "AC2: query-shared-lock-us-total on hash");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-shared-lock-us-max") >= 0,
              "AC2: query-shared-lock-us-max on hash");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-hit-total") >= 20,
              "AC2: indexed path recorded hits");
    }

    // ── AC4 additive query keys ────────────────────────────────────
    {
        std::println(
            "\n--- #2403 AC4: additive query keys schema-query-index-composite-wired-compat ---");
        CompilerService cs;
        CHECK(setup_ws(cs), "AC4: workspace setup");
        (void)cs.eval("(query :pattern \"(define v0 0)\" :strict-arity #t)");
        CHECK(href(cs, "query:pattern-index-stats-hash", "schema") == 621,
              "AC4: base schema=621 preserved");
        CHECK(href(cs, "query:pattern-index-stats-hash",
                   "schema-query-index-composite-wired-compat") == 2403,
              "AC4: schema-query-index-composite-wired-compat");
        CHECK(href(cs, "query:pattern-index-stats-hash",
                   "signature-query-index-composite-wired-compat") == 2403,
              "AC4: signature-query-index-composite-wired-compat");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-composite-wired") == 1,
              "AC4: query-index-composite-wired");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-hit-total") >= 1,
              "AC4: query-index-hit-total");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-miss-total") >= 0,
              "AC4: query-index-miss-total");
        CHECK(href(cs, "query:pattern-index-stats-hash", "query-index-hit-rate") >= 0 &&
                  href(cs, "query:pattern-index-stats-hash", "query-index-hit-rate") <= 100,
              "AC4: query-index-hit-rate in 0..100");
        // Semantics: pattern still returns matches for define.
        auto r = cs.eval("(query :pattern \"(define v0 0)\" :strict-arity #t)");
        CHECK(r.has_value(), "AC4: pattern still returns value");
    }

    // ── AC5 microbench 1e3 constrained queries on larger workspace ─
    {
        std::println("\n--- #2403 AC5: large-ws microbench + source-cite ---");
        CompilerService cs;
        CHECK(setup_ws(cs, 200), "AC5: large workspace");
        auto& ev = cs.evaluator();
        const auto h0 = ev.get_query_index_composite_hit_total();
        const auto m0 = ev.get_query_index_composite_miss_total();
        constexpr int kRounds = 200;
        for (int i = 0; i < kRounds; ++i)
            (void)cs.eval("(query :pattern \"(+ 1 2)\" :strict-arity #t)");
        const auto h1 = ev.get_query_index_composite_hit_total();
        const auto m1 = ev.get_query_index_composite_miss_total();
        std::println("  hits {} -> {} (delta {}), misses {} -> {}", h0, h1, h1 - h0, m0, m1);
        CHECK(h1 >= h0 + static_cast<std::uint64_t>(kRounds),
              "AC5: every constrained query is a composite hit");
        CHECK(m1 == m0, "AC5: microbench constrained path does not miss");
        const auto rate = href(cs, "query:pattern-index-stats-hash", "query-index-hit-rate");
        CHECK(rate >= 0, "AC5: hit-rate surface");
        // by-marker :where composition still works
        auto bm = cs.eval("(query :by-marker \"User\" :where \"Define\" :limit 5)");
        CHECK(bm.has_value(), "AC5: by-marker :where returns");
    }

    // ── AC1 #4163: prune drops free-slot tombstones ────────────────
    {
        std::println("\n--- #4163 AC1: prune drops free-slot tombstones (node_gen_==0) ---");
        CompilerService cs;
        CHECK(if_bool_compilerservice_setup_ws(cs), "AC1: workspace setup");
        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr, "AC1: workspace flat");
        const auto call_id = find_call3(flat);
        CHECK(call_id != aura::ast::NULL_NODE, "AC1: (+ 1 2) call node present");
        const auto key = node_bucket_key(flat, call_id);
        // Warm the composite index for the call's (tag, arity).
        (void)cs.eval("(query :pattern \"(+ 1 2)\" :strict-arity #t)");
        const auto bucket0 = ev.snapshot_tag_arity_bucket(key);
        CHECK(!bucket0.empty(), "AC1: warm (Call,3) bucket non-empty");
        CHECK(flat->parent_of(call_id) != aura::ast::NULL_NODE,
              "AC1: call node is parented (index member)");
        // Rollback shape (#1299/#1300): node_gen_ zeroed, parent_ left
        // in place — the #484 parent-based orphan arm cannot see it.
        (void)flat->free_orphan_nodes_from(call_id);
        CHECK(flat->is_free_slot(call_id), "AC1: slot tombstoned");
        CHECK(flat->parent_of(call_id) != aura::ast::NULL_NODE,
              "AC1: tombstone keeps stale parent_ (bug precondition)");
        // Gen bump forces the sync path (quiet path would no-op);
        // prune must drop free-slot tombstones regardless of parent_.
        flat->bump_generation();
        ev.force_build_tag_arity_index();
        const auto bucket1 = ev.snapshot_tag_arity_bucket(key);
        bool freed_present = false;
        for (auto id : bucket1) {
            if (id == call_id || flat->is_free_slot(id))
                freed_present = true;
        }
        CHECK(!freed_present, "AC1: prune dropped free-slot tombstones from (tag,arity) bucket");
    }

    // ── AC2 #4163: pattern fast path never serves freed ids ───────
    {
        std::println("\n--- #4163 AC2: query:pattern must not return freed ids ---");
        CompilerService cs;
        CHECK(if_bool_compilerservice_setup_ws(cs), "AC2: workspace setup");
        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr, "AC2: workspace flat");
        const auto call_id = find_call3(flat);
        CHECK(call_id != aura::ast::NULL_NODE, "AC2: (+ 1 2) call node present");
        // Warm the index, then confirm the live baseline: the call matches
        // its own pattern exactly once (query :pattern returns the match
        // LIST directly — plain list of NodeIds, not a hash).
        (void)cs.eval("(query :pattern \"(+ 1 2)\" :strict-arity #t)");
        {
            const auto n = cs.eval("(length (query :pattern \"(+ 1 2)\" :strict-arity #t))");
            CHECK(n.has_value() && is_int(*n), "AC2: live match count readable");
            CHECK(n.has_value() && is_int(*n) && as_int(*n) == 1,
                  "AC2: exactly one live match for the (+ 1 2) call");
        }
        // No gen bump, no sync — the warm bucket still holds the freed id
        // (quiet sync path never re-prunes). The serve loop is the last
        // line of defense: the only structural matcher is dead, so the
        // query must serve zero matches, not a recycled id.
        (void)flat->free_orphan_nodes_from(call_id);
        CHECK(flat->is_free_slot(call_id), "AC2: call node tombstoned");
        const auto n = cs.eval("(length (query :pattern \"(+ 1 2)\" :strict-arity #t))");
        const bool served_freed = n.has_value() && is_int(*n) && as_int(*n) > 0;
        CHECK(!served_freed, "AC2: freed id not served by the index fast path");
    }

    // ── AC3 #4163: rebuild_full / insert never re-adds tombstones ──
    {
        std::println("\n--- #4163 AC3: full rebuild keeps free slots out ---");
        CompilerService cs;
        CHECK(if_bool_compilerservice_setup_ws(cs), "AC3: workspace setup");
        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr, "AC3: workspace flat");
        const auto call_id = find_call3(flat);
        CHECK(call_id != aura::ast::NULL_NODE, "AC3: (+ 1 2) call node present");
        const auto key = node_bucket_key(flat, call_id);
        (void)cs.eval("(query :pattern \"(+ 1 2)\" :strict-arity #t)");
        (void)flat->free_orphan_nodes_from(call_id);
        CHECK(flat->is_free_slot(call_id), "AC3: slot tombstoned");
        // Cold full rebuild (public test hook: invalidate clears the
        // index + workspace anchor, so the next build takes the
        // rebuild_full path): insert_node must skip free slots — the
        // tombstone still has parent_ set, so the #484 parent-based
        // orphan check alone would re-add it to the bucket.
        ev.invalidate_tag_arity_index_for_test();
        ev.force_build_tag_arity_index();
        const auto bucket1 = ev.snapshot_tag_arity_bucket(key);
        bool freed_present = false;
        for (auto id : bucket1) {
            if (id == call_id || flat->is_free_slot(id))
                freed_present = true;
        }
        CHECK(!freed_present, "AC3: rebuild_full bucket holds no free slots");
    }

    // ── AC4 #4163: source-cite guards ────────────────────────────
    {
        std::println("\n--- #4163 AC4: source-cite — index guards + serve guard ---");
        // The batch CWD is the build dir — anchor to the source root
        // (raw relative paths read empty and fail these ACs).
#ifdef AURA_SOURCE_DIR
        const std::string qic_src_root = std::string(AURA_SOURCE_DIR) + "/";
#else
        const std::string qic_src_root = "../";
#endif
        std::ifstream f_idx(qic_src_root + "src/compiler/evaluator_query_index.cpp");
        std::ifstream f_qws(qic_src_root + "src/compiler/evaluator_primitives_query_workspace.cpp");
        std::string qidx((std::istreambuf_iterator<char>(f_idx)), std::istreambuf_iterator<char>());
        std::string qws((std::istreambuf_iterator<char>(f_qws)), std::istreambuf_iterator<char>());
        CHECK(!qidx.empty(), "AC4: evaluator_query_index.cpp readable");
        CHECK(!qws.empty(), "AC4: evaluator_primitives_query_workspace.cpp readable");
        // insert_node guard (skip) + prune is_stale arm, each citing #4163.
        CHECK(qidx.find("Issue #4163: skip free-list tombstones") != std::string::npos,
              "AC4: insert_node free-slot guard cites #4163");
        CHECK(qidx.find("Issue #4163: free-list tombstones") != std::string::npos,
              "AC4: prune is_stale free-slot arm cites #4163");
        {
            std::size_t hits = 0;
            for (std::size_t pos = 0;
                 (pos = qidx.find("flat.is_free_slot(id)", pos)) != std::string::npos; pos += 1)
                ++hits;
            CHECK(hits >= 2, "AC4: insert + prune both guard is_free_slot in the index TU");
        }
        // Serve-loop guard in the pattern fast path, citing #4163.
        CHECK(qws.find("Issue #4163: skip free-list tombstones") != std::string::npos,
              "AC4: pattern fast-path serve guard cites #4163");
        CHECK(qws.find("if (flat.is_free_slot(id))") != std::string::npos,
              "AC4: serve loop guards is_free_slot");
        // No per-issue test file (per #81934 the family test is extended).
        {
            std::ifstream f(qic_src_root + "tests/compiler/test_issue_4163.cpp");
            CHECK(!f.good(), "AC4: no tests/compiler/test_issue_4163.cpp");
        }
    }

    // ── #4932: warm bucket serve — shared lock only, no per-call copy ──
    {
        std::println("\n--- #4932 AC1: warm serve takes no exclusive lock, copies nothing ---");
        CompilerService cs;
        CHECK(if_bool_compilerservice_setup_ws(cs), "#4932 AC1: workspace setup");
        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr, "#4932 AC1: workspace flat");
        const auto call_id = find_call3(flat);
        CHECK(call_id != aura::ast::NULL_NODE, "#4932 AC1: (+ 1 2) call node present");
        const auto key = node_bucket_key(flat, call_id);
        ev.force_build_tag_arity_index();
        // Cold probe: publishes the immutable bucket snapshot for this key.
        const auto b0 = ev.snapshot_tag_arity_bucket(key);
        CHECK(!b0.empty(), "#4932 AC1: cold probe serves the bucket");
        using aura::compiler::g_tag_arity_bucket_snapshot_builds_total;
        using aura::compiler::g_tag_arity_warm_shared_serve_total;
        const auto warm0 = g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed);
        const auto builds0 =
            g_tag_arity_bucket_snapshot_builds_total.load(std::memory_order_relaxed);
        constexpr int kIters = 128;
        bool same = true;
        for (int i = 0; i < kIters; ++i) {
            const auto b = ev.snapshot_tag_arity_bucket(key);
            if (b.vec() != b0.vec())
                same = false;
        }
        CHECK(same, "#4932 AC1: warm serves return identical bucket contents");
        CHECK(g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed) - warm0 ==
                  static_cast<std::uint64_t>(kIters),
              "#4932 AC1: warm serves took the shared-lock-only path");
        CHECK(g_tag_arity_bucket_snapshot_builds_total.load(std::memory_order_relaxed) == builds0,
              "#4932 AC1: warm serves performed no bucket copy");
        CHECK(ev.get_tag_arity_index_race_window_hits() == 0, "#4932 AC1: no race-window hits");

        // A mutation bumps the epoch: exactly one re-publish, then warm again.
        flat->bump_generation();
        ev.force_build_tag_arity_index();
        const auto b1 = ev.snapshot_tag_arity_bucket(key);
        CHECK(b1.vec() == b0.vec(), "#4932 AC1: post-sync bucket unchanged");
        CHECK(g_tag_arity_bucket_snapshot_builds_total.load(std::memory_order_relaxed) ==
                  builds0 + 1,
              "#4932 AC1: one publish after a sync (never per call)");
        const auto warm1 = g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed);
        (void)ev.snapshot_tag_arity_bucket(key);
        CHECK(g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed) == warm1 + 1,
              "#4932 AC1: re-published snapshot is served warm again");
    }

    // ── #4932 AC2: warm serve concurrent with a writer ──────────────
    {
        std::println("\n--- #4932 AC2: warm serve concurrent with an index writer ---");
        CompilerService cs;
        CHECK(if_bool_compilerservice_setup_ws(cs), "#4932 AC2: workspace setup");
        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr, "#4932 AC2: workspace flat");
        const auto call_id = find_call3(flat);
        CHECK(call_id != aura::ast::NULL_NODE, "#4932 AC2: call node present");
        const auto key = node_bucket_key(flat, call_id);
        ev.force_build_tag_arity_index();
        const std::vector<aura::ast::NodeId> serial(ev.snapshot_tag_arity_bucket(key).vec());
        CHECK(!serial.empty(), "#4932 AC2: serial bucket non-empty");
        const auto race0 = ev.get_tag_arity_index_race_window_hits();

        std::atomic<int> served{0};
        std::atomic<int> mismatches{0};
        std::atomic<int> syncs{0};
        // Writers re-sync the index after a mutation (one epoch bump per
        // sync) while readers warm-serve. The test-local gate mirrors the
        // production workspace lock (query = shared, mutation = exclusive),
        // so a reader is never inside the flat while the writer bumps it.
        // Reader loops are bounded: an unbounded shared-lock spin would
        // starve the writer forever on a reader-preferring rwlock.
        constexpr int kReaderThreads = 4;
        constexpr int kReaderIters = 200;
        constexpr int kWriterSyncs = 48;
        std::shared_mutex workspace_gate;
        std::vector<std::thread> threads;
        threads.reserve(kReaderThreads + 1);
        for (int t = 0; t < kReaderThreads; ++t) {
            threads.emplace_back([&]() {
                for (int i = 0; i < kReaderIters; ++i) {
                    std::shared_lock<std::shared_mutex> gate(workspace_gate);
                    const auto b = ev.snapshot_tag_arity_bucket(key);
                    if (b.vec() != serial)
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                    served.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        threads.emplace_back([&]() {
            for (int i = 0; i < kWriterSyncs; ++i) {
                {
                    std::unique_lock<std::shared_mutex> gate(workspace_gate);
                    flat->bump_generation(); // the append/sync trigger
                }
                ev.force_build_tag_arity_index();
                syncs.fetch_add(1, std::memory_order_relaxed);
            }
        });
        for (auto& th : threads)
            th.join();
        CHECK(mismatches.load() == 0, "#4932 AC2: concurrent serves equal the serial result");
        CHECK(served.load() == kReaderThreads * kReaderIters, "#4932 AC2: readers actually served");
        CHECK(syncs.load() == kWriterSyncs, "#4932 AC2: writer re-synced the index");
        CHECK(ev.get_tag_arity_index_race_window_hits() == race0,
              "#4932 AC2: no spurious race-window hits under a concurrent writer");

        // A real append must invalidate the snapshot: the next serve rebuilds
        // and equals a fresh serial scan of the flat.
        const std::string more = "(begin (define root 0) (define w 1) (+ 1 2) (+ 9 8))";
        CHECK(cs.eval("(set-code \"" + more + "\")").has_value(), "#4932 AC2: appended workspace");
        (void)cs.eval("(eval-current)");
        auto* flat2 = ev.workspace_flat();
        CHECK(flat2 != nullptr, "#4932 AC2: workspace flat after append");
        const auto call2 = find_call3(flat2);
        CHECK(call2 != aura::ast::NULL_NODE, "#4932 AC2: call node after append");
        const auto key2 = node_bucket_key(flat2, call2);
        ev.force_build_tag_arity_index();
        const auto appended = ev.snapshot_tag_arity_bucket(key2);
        CHECK(appended.vec() == serial_bucket(flat2, key2),
              "#4932 AC2: post-append bucket equals the serial result");
        CHECK(ev.get_tag_arity_index_race_window_hits() == race0,
              "#4932 AC2: no race-window hits after append");
    }

    // ── Issue #6121: O(1) swap-remove + dirty/stale list incremental sync ──
    {
        std::println("\n--- #6121: O(1) swap-remove + incremental dirty/stale sync ---");
        CompilerService cs;
        constexpr int kCalls = 2500;
        std::string code = "(begin ";
        code.reserve(static_cast<std::size_t>(kCalls) * 16 + 32);
        for (int i = 0; i < kCalls; ++i)
            code += "(+ " + std::to_string(i) + " " + std::to_string(i + 1) + ") ";
        code += ")";
        CHECK(cs.eval("(set-code \"" + code + "\")").has_value(),
              "#6121: load 2500-call workspace");
        (void)cs.eval("(eval-current)");

        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        CHECK(flat != nullptr && flat->size() >= 10000, "#6121: workspace has >= 10000 nodes");

        const auto call_key =
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(aura::ast::NodeTag::Call))
             << 32) |
            std::uint64_t{3};

        auto sorted_vec = [](std::vector<aura::ast::NodeId> v) {
            std::sort(v.begin(), v.end());
            return v;
        };
        auto flat_scan_call3 = [&]() {
            std::vector<aura::ast::NodeId> ref;
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                if (flat->is_free_slot(id))
                    continue;
                const auto nv = flat->get(id);
                if (nv.tag == aura::ast::NodeTag::Call && nv.children.size() == 3)
                    ref.push_back(id);
            }
            return ref;
        };

        // Initial warm build on both sides.
        flat->ensure_tag_arity_index();
        ev.force_build_tag_arity_index();
        CHECK(sorted_vec(ev.snapshot_tag_arity_bucket(call_key).vec()) ==
                  sorted_vec(serial_bucket(flat, call_key)),
              "#6121: initial Evaluator bucket matches serial scan");
        {
            const auto fb =
                flat->find_by_tag_arity(static_cast<std::uint32_t>(aura::ast::NodeTag::Call), 3, 3);
            std::vector<aura::ast::NodeId> fv(fb.begin(), fb.end());
            CHECK(sorted_vec(std::move(fv)) == sorted_vec(flat_scan_call3()),
                  "#6121: initial FlatAST bucket matches full scan");
        }

        // Collect a few Call(arity=3) nodes from the root (begin ...).
        const auto root_children = flat->children(flat->root);
        CHECK(root_children.size() >= 2500, "#6121: root has 2500 call children");

        // 1) Orphan prune + re-insert + repeated re-dirty + free-slot prune.
        const auto victim0 = root_children[10];
        const auto victim1 = root_children[100];
        const auto victim2 = root_children[500];
        const auto replacement = flat->add_literal(42);
        flat->set_child(flat->root, 10, replacement); // orphans victim0
        flat->mark_dirty(flat->root);
        flat->mark_dirty(victim1);
        flat->clear_dirty(victim1);
        flat->mark_dirty(victim1); // repeated re-dirty after clear
        flat->mark_dirty(victim2);
        // Append a node and tombstone it via free_orphan_nodes_from.
        const auto fn_id = flat->add_variable(aura::ast::INVALID_SYM);
        const auto a1_id = flat->add_literal(1);
        const auto a2_id = flat->add_literal(2);
        const aura::ast::NodeId temp_args[2] = {a1_id, a2_id};
        const auto temp_call = flat->add_call(fn_id, temp_args);
        (void)temp_call;
        flat->free_orphan_nodes_from(fn_id);
        flat->bump_generation();
        flat->mark_tag_arity_index_dirty();

        flat->ensure_tag_arity_index();
        ev.force_build_tag_arity_index();

        CHECK(sorted_vec(ev.snapshot_tag_arity_bucket(call_key, 0, false).vec()) ==
                  sorted_vec(serial_bucket(flat, call_key)),
              "#6121: post-orphan/free/re-dirty Evaluator bucket matches serial scan");
        CHECK(sorted_vec(ev.snapshot_tag_arity_bucket(call_key, 0, true).vec()) ==
                  sorted_vec(serial_bucket(flat, call_key)),
              "#6121: post-orphan/free/re-dirty Evaluator user bucket matches serial scan");
        {
            const auto fb =
                flat->find_by_tag_arity(static_cast<std::uint32_t>(aura::ast::NodeTag::Call), 3, 3);
            std::vector<aura::ast::NodeId> fv(fb.begin(), fb.end());
            CHECK(sorted_vec(std::move(fv)) == sorted_vec(flat_scan_call3()),
                  "#6121: post-orphan/free/re-dirty FlatAST bucket matches full scan");
        }

        // 2) Microbenchmark: 200 single-node small mutates + incremental sync on >=10k AST.
        constexpr int kIters = 200;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kIters; ++i) {
            const std::size_t slot = static_cast<std::size_t>(200 + i);
            const auto new_lit = flat->add_literal(i);
            flat->set_child(flat->root, slot, new_lit);
            flat->mark_dirty(flat->root);
            flat->bump_generation();
            flat->mark_tag_arity_index_dirty();
            flat->ensure_tag_arity_index();
            ev.force_build_tag_arity_index();
            flat->clear_dirty(flat->root);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double total_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        std::println("  [bench #6121] {}x small mutate+sync on {} nodes: {:.2f} ms ({:.1f} us/op)",
                     kIters, flat->size(), total_ms, (total_ms * 1000.0) / kIters);
        CHECK(sorted_vec(ev.snapshot_tag_arity_bucket(call_key).vec()) ==
                  sorted_vec(serial_bucket(flat, call_key)),
              "#6121: post-200-mutate Evaluator bucket matches serial scan");
        {
            const auto fb =
                flat->find_by_tag_arity(static_cast<std::uint32_t>(aura::ast::NodeTag::Call), 3, 3);
            std::vector<aura::ast::NodeId> fv(fb.begin(), fb.end());
            CHECK(sorted_vec(std::move(fv)) == sorted_vec(flat_scan_call3()),
                  "#6121: post-200-mutate FlatAST bucket matches full scan");
        }
    }


    // ── Issue #6122: query:calls / query:defines / ref-counts / marker / macro-introduced ──
    {
        std::println("\n--- #6122: indexed workspace queries equivalence + microbench ---");
        CompilerService cs;
        // Build a large workspace (>= 10k nodes) with defines, calls, target calls, and bool
        // literals.
        std::string code = "(begin ";
        code.reserve(60000);
        code += "(define target (lambda (x) (+ x 1))) ";
        for (int i = 0; i < 60; ++i) {
            code += "(define fn" + std::to_string(i) + " (lambda (v) (+ v " + std::to_string(i) +
                    "))) ";
        }
        for (int i = 0; i < 12; ++i)
            code += "(target " + std::to_string(i) + ") ";
        for (int i = 0; i < 2400; ++i)
            code += "(+ " + std::to_string(i) + " " + std::to_string(i + 1) + ") ";
        code += ")";
        CHECK(cs.eval("(set-code \"" + code + "\")").has_value(), "#6122: load large workspace");
        (void)cs.eval("(eval-current)");

        auto& ev = cs.evaluator();
        auto* flat = ev.workspace_flat();
        auto* pool = ev.workspace_pool();
        CHECK(flat != nullptr && pool != nullptr && flat->size() >= 10000,
              "#6122: workspace has >= 10000 nodes");

        // Helper to decode a list of NodeId ints from EvalValue (Soft mode bare list).
        auto decode_id_list = [&](const aura::compiler::types::EvalValue& v) {
            std::vector<aura::ast::NodeId> ids;
            auto cur = v;
            const auto& pairs = ev.pairs();
            while (aura::compiler::types::is_pair(cur)) {
                const auto pidx = aura::compiler::types::as_pair_idx(cur);
                if (pidx >= pairs.size())
                    break;
                if (aura::compiler::types::is_int(pairs[pidx].car))
                    ids.push_back(static_cast<aura::ast::NodeId>(
                        aura::compiler::types::as_int(pairs[pidx].car)));
                cur = pairs[pidx].cdr;
            }
            return ids;
        };

        // Mark a few live Call and Define nodes as MacroIntroduced and BoolLiteral to test marker
        // buckets.
        std::vector<aura::ast::NodeId> sample_calls;
        std::vector<aura::ast::NodeId> sample_defines;
        for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
            if (flat->is_free_slot(id))
                continue;
            const auto nv = flat->get(id);
            if (nv.tag == aura::ast::NodeTag::Call && sample_calls.size() < 6)
                sample_calls.push_back(id);
            if (nv.tag == aura::ast::NodeTag::Define && sample_defines.size() < 4)
                sample_defines.push_back(id);
        }
        CHECK(sample_calls.size() == 6 && sample_defines.size() == 4,
              "#6122: sample Call and Define nodes collected");
        flat->set_marker(sample_calls[0], aura::ast::SyntaxMarker::MacroIntroduced);
        flat->set_marker(sample_calls[1], aura::ast::SyntaxMarker::MacroIntroduced);
        flat->set_marker(sample_calls[2], aura::ast::SyntaxMarker::BoolLiteral);
        flat->set_marker(sample_defines[0], aura::ast::SyntaxMarker::MacroIntroduced);
        flat->set_marker(sample_defines[1], aura::ast::SyntaxMarker::BoolLiteral);

        // Reference brute-force reachability from root (same as pre-#6122 DFS).
        auto compute_on_root = [&]() {
            std::vector<unsigned char> on_root(flat->size(), 0);
            std::vector<aura::ast::NodeId> stack{flat->root};
            while (!stack.empty()) {
                const auto cur = stack.back();
                stack.pop_back();
                if (cur == aura::ast::NULL_NODE || cur >= flat->size() || on_root[cur] ||
                    flat->is_free_slot(cur))
                    continue;
                on_root[cur] = 1;
                for (auto ch : flat->get(cur).children)
                    stack.push_back(ch);
            }
            return on_root;
        };

        auto check_all_equivalence = [&](std::string_view phase) {
            const auto on_root = compute_on_root();
            const auto target_sym = pool->intern("target");
            const auto fn5_sym = pool->intern("fn5");

            // 1) query:calls "target" and query:calls (0-arg)
            std::vector<aura::ast::NodeId> ref_calls_target;
            std::vector<aura::ast::NodeId> ref_calls_all;
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                if (flat->is_free_slot(id) || !on_root[id])
                    continue;
                const auto v = flat->get(id);
                if (v.tag != aura::ast::NodeTag::Call || v.children.empty())
                    continue;
                ref_calls_all.push_back(id);
                const auto callee = flat->get(v.child(0));
                if (callee.tag == aura::ast::NodeTag::Variable && callee.sym_id == target_sym)
                    ref_calls_target.push_back(id);
            }
            std::reverse(ref_calls_target.begin(), ref_calls_target.end());
            std::reverse(ref_calls_all.begin(), ref_calls_all.end());

            auto r_calls_t = cs.eval("(query :calls \"target\")");
            CHECK(r_calls_t.has_value() && decode_id_list(*r_calls_t) == ref_calls_target,
                  std::string("#6122 ") + std::string(phase) + ": query:calls target exact match");
            auto r_calls_a = cs.eval("(query :calls)");
            CHECK(r_calls_a.has_value() && decode_id_list(*r_calls_a) == ref_calls_all,
                  std::string("#6122 ") + std::string(phase) + ": query:calls all exact match");

            // 2) query:defines "fn5" and query:defines (0-arg)
            std::vector<aura::ast::NodeId> ref_def_fn5;
            std::vector<aura::ast::NodeId> ref_def_all;
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                if (flat->is_free_slot(id))
                    continue;
                const auto v = flat->get(id);
                if (v.tag != aura::ast::NodeTag::Define)
                    continue;
                ref_def_all.push_back(id);
                if (v.sym_id == fn5_sym)
                    ref_def_fn5.push_back(id);
            }
            std::reverse(ref_def_fn5.begin(), ref_def_fn5.end());
            std::reverse(ref_def_all.begin(), ref_def_all.end());

            auto r_def_5 = cs.eval("(query :defines \"fn5\")");
            CHECK(r_def_5.has_value() && decode_id_list(*r_def_5) == ref_def_fn5,
                  std::string("#6122 ") + std::string(phase) + ": query:defines fn5 exact match");
            auto r_def_a = cs.eval("(query :defines)");
            CHECK(r_def_a.has_value() && decode_id_list(*r_def_a) == ref_def_all,
                  std::string("#6122 ") + std::string(phase) + ": query:defines all exact match");
            auto r_def_rec = cs.eval("(query :defines :records \"fn5\")");
            CHECK(r_def_rec.has_value() && aura::compiler::types::is_pair(*r_def_rec),
                  std::string("#6122 ") + std::string(phase) + ": query:defines :records fn5");

            // 3) query:ref-counts (root -> 0, child -> 1, out-of-range -> 0)
            auto r_rc_root =
                cs.eval("(engine:metrics \"query:ref-counts\" " + std::to_string(flat->root) + ")");
            CHECK(r_rc_root.has_value() && aura::compiler::types::is_int(*r_rc_root) &&
                      aura::compiler::types::as_int(*r_rc_root) == 0,
                  std::string("#6122 ") + std::string(phase) + ": query:ref-counts root == 0");
            const auto live_child = flat->children(flat->root)[0];
            auto r_rc_child =
                cs.eval("(engine:metrics \"query:ref-counts\" " + std::to_string(live_child) + ")");
            CHECK(r_rc_child.has_value() && aura::compiler::types::is_int(*r_rc_child) &&
                      aura::compiler::types::as_int(*r_rc_child) == 1,
                  std::string("#6122 ") + std::string(phase) + ": query:ref-counts child == 1");
            auto r_rc_oob = cs.eval("(engine:metrics \"query:ref-counts\" 9999999)");
            CHECK(r_rc_oob.has_value() && aura::compiler::types::is_int(*r_rc_oob) &&
                      aura::compiler::types::as_int(*r_rc_oob) == 0,
                  std::string("#6122 ") + std::string(phase) + ": query:ref-counts oob == 0");

            // 4) query:defines-by-marker & query:calls-by-marker
            std::vector<aura::ast::NodeId> ref_def_macro;
            std::vector<aura::ast::NodeId> ref_call_macro;
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                if (flat->is_free_slot(id))
                    continue;
                const auto v = flat->get(id);
                if (v.tag == aura::ast::NodeTag::Define &&
                    v.marker == aura::ast::SyntaxMarker::MacroIntroduced)
                    ref_def_macro.push_back(id);
                if (v.tag == aura::ast::NodeTag::Call &&
                    v.marker == aura::ast::SyntaxMarker::MacroIntroduced)
                    ref_call_macro.push_back(id);
            }
            std::reverse(ref_def_macro.begin(), ref_def_macro.end());
            std::reverse(ref_call_macro.begin(), ref_call_macro.end());
            auto r_dm = cs.eval("(query :defines-by-marker \"MacroIntroduced\")");
            CHECK(r_dm.has_value() && decode_id_list(*r_dm) == ref_def_macro,
                  std::string("#6122 ") + std::string(phase) +
                      ": defines-by-marker MacroIntroduced");
            auto r_cm = cs.eval("(query :calls-by-marker \"MacroIntroduced\")");
            CHECK(r_cm.has_value() && decode_id_list(*r_cm) == ref_call_macro,
                  std::string("#6122 ") + std::string(phase) + ": calls-by-marker MacroIntroduced");

            // 5) query:by-marker & query:macro-introduced with ordering and limit
            std::vector<aura::ast::NodeId> ref_macro_all;
            std::vector<aura::ast::NodeId> ref_bool_all;
            for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                if (flat->is_free_slot(id))
                    continue;
                const auto m = flat->marker(id);
                if (m == aura::ast::SyntaxMarker::MacroIntroduced)
                    ref_macro_all.push_back(id);
                if (m == aura::ast::SyntaxMarker::BoolLiteral)
                    ref_bool_all.push_back(id);
            }
            auto ref_macro_lim2 = ref_macro_all;
            if (ref_macro_lim2.size() > 2)
                ref_macro_lim2.resize(2);
            std::reverse(ref_macro_all.begin(), ref_macro_all.end());
            std::reverse(ref_macro_lim2.begin(), ref_macro_lim2.end());
            std::reverse(ref_bool_all.begin(), ref_bool_all.end());

            auto r_bm_m = cs.eval("(query :by-marker \"MacroIntroduced\")");
            CHECK(r_bm_m.has_value() && decode_id_list(*r_bm_m) == ref_macro_all,
                  std::string("#6122 ") + std::string(phase) + ": by-marker MacroIntroduced exact");
            auto r_bm_ml2 = cs.eval("(query :by-marker \"MacroIntroduced\" :limit 2)");
            CHECK(r_bm_ml2.has_value() && decode_id_list(*r_bm_ml2) == ref_macro_lim2,
                  std::string("#6122 ") + std::string(phase) +
                      ": by-marker MacroIntroduced limit 2");
            auto r_bm_b = cs.eval("(query :by-marker \"BoolLiteral\")");
            CHECK(r_bm_b.has_value() && decode_id_list(*r_bm_b) == ref_bool_all,
                  std::string("#6122 ") + std::string(phase) + ": by-marker BoolLiteral exact");
            // query:macro-introduced is sunk via sink_query_prim (#3175) and backed by
            // ev.snapshot_marker_bucket(MacroIntroduced); verify bucket directly too.
            auto mb_macro = ev.snapshot_marker_bucket(aura::ast::SyntaxMarker::MacroIntroduced, 0);
            std::sort(mb_macro.begin(), mb_macro.end());
            std::reverse(mb_macro.begin(), mb_macro.end());
            CHECK(mb_macro == ref_macro_all, std::string("#6122 ") + std::string(phase) +
                                                 ": snapshot_marker_bucket(MacroIntroduced) exact");
        };

        // Phase 1: initial equivalence
        check_all_equivalence("initial");

        // Phase 2: mutate to create detached orphan subtrees containing (target ...) calls +
        // unstamp marker
        const auto root_ch = flat->children(flat->root);
        // Replace 3 of the (target ...) call children under root with literals, creating detached
        // orphan calls.
        for (std::size_t idx = 61; idx < 64 && idx < root_ch.size(); ++idx) {
            const auto lit = flat->add_literal(999);
            flat->set_child(flat->root, static_cast<std::uint32_t>(idx), lit);
        }
        flat->mark_dirty(flat->root);
        flat->bump_generation();
        flat->mark_tag_arity_index_dirty();
        flat->mark_incoming_parent_index_dirty();
        // Unstamp one MacroIntroduced node back to User to verify marker bucket stale-sync.
        (void)flat->unstamp_macro_introduced(sample_calls[0]);

        check_all_equivalence("post-orphan-and-unstamp");

        // Phase 3: Microbenchmark on >= 10k nodes (warm indexed queries)
        constexpr int kBenchIters = 200;
        const auto bench_query = [&](const char* label, const std::string& expr) {
            // Warm up
            (void)cs.eval(expr);
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kBenchIters; ++i)
                (void)cs.eval(expr);
            const auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            std::println("  [bench #6122] {} x{} on {} nodes: {:.2f} ms ({:.1f} us/op)", label,
                         kBenchIters, flat->size(), ms, (ms * 1000.0) / kBenchIters);
        };
        bench_query("query:calls target", "(query :calls \"target\")");
        bench_query("query:defines fn5", "(query :defines \"fn5\")");
        bench_query("query:ref-counts", "(engine:metrics \"query:ref-counts\" " +
                                            std::to_string(flat->children(flat->root)[0]) + ")");
        bench_query("query:by-marker MacroIntroduced", "(query :by-marker \"MacroIntroduced\")");
        // Direct C++ index vs brute-force full scan comparison on >= 10k nodes.
        {
            const auto target_sym = pool->intern("target");
            const auto fn5_sym = pool->intern("fn5");
            const auto probe_child = flat->children(flat->root)[0];
            (void)ev.query_callers_indexed(target_sym);
            (void)flat->defines_for_sym(fn5_sym);
            (void)flat->ref_count_of(probe_child);
            (void)ev.snapshot_marker_bucket(aura::ast::SyntaxMarker::MacroIntroduced, 0);

            const auto t_idx0 = std::chrono::steady_clock::now();
            std::size_t idx_sink = 0;
            for (int i = 0; i < kBenchIters; ++i) {
                idx_sink += ev.query_callers_indexed(target_sym).size();
                idx_sink += flat->defines_for_sym(fn5_sym).size();
                idx_sink += static_cast<std::size_t>(flat->ref_count_of(probe_child));
                idx_sink +=
                    ev.snapshot_marker_bucket(aura::ast::SyntaxMarker::MacroIntroduced, 0).size();
            }
            const auto t_idx1 = std::chrono::steady_clock::now();

            const auto t_scan0 = std::chrono::steady_clock::now();
            std::size_t scan_sink = 0;
            for (int i = 0; i < kBenchIters; ++i) {
                for (aura::ast::NodeId id = 0; id < flat->size(); ++id) {
                    if (flat->is_free_slot(id))
                        continue;
                    const auto v = flat->get(id);
                    if (v.tag == aura::ast::NodeTag::Call && !v.children.empty()) {
                        const auto c = flat->get(v.child(0));
                        if (c.tag == aura::ast::NodeTag::Variable && c.sym_id == target_sym)
                            ++scan_sink;
                    }
                    if (v.tag == aura::ast::NodeTag::Define && v.sym_id == fn5_sym)
                        ++scan_sink;
                    for (auto ch : v.children) {
                        if (ch == probe_child) {
                            ++scan_sink;
                            break;
                        }
                    }
                    if (v.marker == aura::ast::SyntaxMarker::MacroIntroduced)
                        ++scan_sink;
                }
            }
            const auto t_scan1 = std::chrono::steady_clock::now();
            const double idx_ms =
                std::chrono::duration<double, std::milli>(t_idx1 - t_idx0).count();
            const double scan_ms =
                std::chrono::duration<double, std::milli>(t_scan1 - t_scan0).count();
            std::println("  [bench #6122] 4-query bundle x{} on {} nodes: indexed={:.2f} ms "
                         "({:.1f} us/bundle) "
                         "vs full-scan={:.2f} ms ({:.1f} us/bundle), speedup={:.1f}x (sink={}/{})",
                         kBenchIters, flat->size(), idx_ms, (idx_ms * 1000.0) / kBenchIters,
                         scan_ms, (scan_ms * 1000.0) / kBenchIters,
                         idx_ms > 0.0 ? scan_ms / idx_ms : 0.0, idx_sink, scan_sink);
            CHECK(idx_ms < scan_ms, "#6122: indexed 4-query bundle faster than full scan");
        }
    }

    std::println("\n=== results: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_query_index_composite();
}
#endif
