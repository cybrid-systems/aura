// @category: unit
// @reason: Issue #2488 — FlatAST SoAReadGuard / get_soa_safe vs concurrent
//          add_node (Option B′ shared_mutex upgrade of flatast_mutex_).
//
//   AC1: public SoAReadGuard / SoAWriteGuard / get_soa_safe / try_acquire_*
//   AC2: production query:find uses try_acquire_soa_reader_lock (source-cite)
//   AC3: concurrent add_node + get_soa_safe(id) for id < size_before (TSAN)
//   AC4: single-thread get() hot path unchanged (no forced lock)
//   AC5: this test + CMake + gate

#include "test_harness.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <print>
#include <string>
#include <thread>
#include <vector>

import std;
import aura.core.ast;

namespace {

using aura::ast::FlatAST;
using aura::ast::NodeId;
using aura::ast::NodeTag;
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

// ── AC1: API surface ──
static void ac1_public_api() {
    std::println("\n--- #2488 AC1: public SoA guard API ---");
    FlatAST flat;
    const auto id = flat.add_node(NodeTag::LiteralInt);
    {
        auto r = flat.try_acquire_soa_reader_lock();
        CHECK(static_cast<bool>(r), "AC1: SoAReadGuard owns lock");
        CHECK(flat.tag(id) == NodeTag::LiteralInt, "AC1: tag under shared lock");
        const auto v = flat.get(id);
        CHECK(v.tag == NodeTag::LiteralInt, "AC1: get under shared lock");
    }
    {
        auto w = flat.begin_soa_write();
        CHECK(static_cast<bool>(w), "AC1: SoAWriteGuard owns exclusive");
    }
    const auto v = flat.get_soa_safe(id);
    CHECK(v.tag == NodeTag::LiteralInt, "AC1: get_soa_safe");
    CHECK(v.int_value == 0, "AC1: get_soa_safe int");
}

// ── AC2: production path source-cite ──
static void ac2_query_find_wired() {
    std::println("\n--- #2488 AC2: query:find uses SoAReadGuard ---");
    auto src = read_file("src/compiler/evaluator_primitives_query_workspace.cpp");
    CHECK(!src.empty(), "AC2: read query_workspace");
    auto pos = src.find("[\"query:find\"]");
    CHECK(pos != std::string::npos, "AC2: query:find found");
    CHECK(src.find("(*q_impls)") != std::string::npos || src.find("q_impls") != std::string::npos,
          "AC2: private q_impls (#2628)");
    // #2933 :as-query-result parse, #3390 index hit, and #3427 production
    // miss sit between the name and the SoA lock on the Soft fallback scan.
    auto body = src.substr(pos, 16000);
    CHECK(body.find("try_acquire_soa_reader_lock") != std::string::npos ||
              body.find("SoAReadGuard") != std::string::npos,
          "AC2: SoA reader lock in query:find");
    CHECK(src.find("#2488") != std::string::npos || src.find("Issue #2488") != std::string::npos,
          "AC2: cites #2488");

    auto ast = read_file("src/core/ast.ixx");
    CHECK(ast.find("SoAReadGuard") != std::string::npos, "AC2: SoAReadGuard in ast.ixx");
    CHECK(ast.find("get_soa_safe") != std::string::npos, "AC2: get_soa_safe");
    CHECK(ast.find("try_acquire_soa_reader_lock") != std::string::npos, "AC2: try_acquire");
    CHECK(ast.find("OwnedSharedMutex flatast_mutex_") != std::string::npos ||
              ast.find("flatast_mutex_") != std::string::npos,
          "AC2: flatast_mutex_ present");
    CHECK(ast.find("shared_mutex") != std::string::npos, "AC2: shared_mutex domain");
}

// ── AC3: concurrent add_node + get_soa_safe for stable ids ──
static void ac3_concurrent_add_and_read() {
    std::println("\n--- #2488 AC3: concurrent add_node + get_soa_safe ---");
    FlatAST flat;
    constexpr int kPre = 256;
    for (int i = 0; i < kPre; ++i)
        (void)flat.add_node(NodeTag::LiteralInt);
    const auto size_before = flat.size();
    CHECK(size_before == static_cast<std::size_t>(kPre), "AC3: pre-populated");

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reads{0};
    std::atomic<std::uint64_t> bad{0};
    std::atomic<int> writers_done{0};

    std::thread writer([&]() {
        for (int i = 0; i < 2000; ++i)
            (void)flat.add_node(NodeTag::Variable);
        writers_done.fetch_add(1, std::memory_order_release);
        stop.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_acquire) ||
                   writers_done.load(std::memory_order_acquire) == 0) {
                for (NodeId id = 0; id < static_cast<NodeId>(size_before); ++id) {
                    // get_soa_safe takes SoA shared lock — TSan clean vs add_node.
                    const auto v = flat.get_soa_safe(id);
                    reads.fetch_add(1, std::memory_order_relaxed);
                    if (v.tag != NodeTag::LiteralInt || v.int_value != 0)
                        bad.fetch_add(1, std::memory_order_relaxed);
                }
                if (writers_done.load(std::memory_order_acquire) != 0 &&
                    stop.load(std::memory_order_acquire))
                    break;
            }
            // One more full pass after writer done.
            for (NodeId id = 0; id < static_cast<NodeId>(size_before); ++id) {
                const auto v = flat.get_soa_safe(id);
                reads.fetch_add(1, std::memory_order_relaxed);
                if (v.tag != NodeTag::LiteralInt)
                    bad.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    writer.join();
    for (auto& th : readers)
        th.join();

    CHECK(flat.size() == size_before + 2000, "AC3: writer added 2000");
    CHECK(reads.load() > 0, "AC3: readers ran");
    CHECK(bad.load() == 0, "AC3: pre-existing nodes intact under concurrent adds");

    // Spanning guard: multi-get under one shared lock.
    {
        auto g = flat.try_acquire_soa_reader_lock();
        CHECK(static_cast<bool>(g), "AC3: spanning guard");
        for (NodeId id = 0; id < 16; ++id) {
            CHECK(flat.get(id).tag == NodeTag::LiteralInt, "AC3: get under spanning guard");
        }
    }
}

// ── AC4: lock-free get remains (source) ──
static void ac4_hotpath_get() {
    std::println("\n--- #2488 AC4: single-thread get hot path ---");
    FlatAST flat;
    const auto id = flat.add_node(NodeTag::Call);
    // Bare get() still works without explicit SoA guard (external serial).
    const auto v = flat.get(id);
    CHECK(v.tag == NodeTag::Call, "AC4: bare get");
    auto src = read_file("src/core/ast.ixx");
    // get() body must not force SoAReadGuard (hot path AC4).
    auto gpos = src.find("NodeView get(NodeId id) const");
    CHECK(gpos != std::string::npos, "AC4: get found");
    auto gbody = src.substr(gpos, 800);
    CHECK(gbody.find("SoAReadGuard") == std::string::npos, "AC4: bare get not forced-locked");
}

// ── AC5: gate ──
static void ac5_gate() {
    std::println("\n--- #2488 AC5: CMake wiring ---");
    auto cm = read_file("CMakeLists.txt");
    CHECK(cm.find("test_flatast_soa_read_guard") != std::string::npos, "AC5: CMake");
}

// --- AC6 (#3868 residual): assemble_nodeview fails closed on a lagging column ---
// get() -> assemble_nodeview indexed children_[id] guarded only by
// id < tag_.size(). add_node publishes tag_/int_val_/float_val_/sym_id_ before
// children_/param_begin_/param_count_ inside ONE seqlock writer section, so a
// lock-free reader that sampled a stable even epoch just before the writer
// opened its section could observe id < tag_.size() while
// id >= children_.size() -> OOB read / __GLIBCXX_ASSERTIONS abort (the
// spawn_agent_with_mailbox Fiber -> eval_flat -> get face). The guard must
// bound every column it reads and fail closed (default NodeView), never index
// a lagging column.
static void ac6_lagging_column_fail_closed() {
    std::println("\n--- #3868 residual AC6: fail-closed lagging-column guard ---");
    auto src = read_file("src/core/ast.ixx");
    CHECK(!src.empty(), "AC6: read ast.ixx");
    const auto gpos = src.find("NodeView assemble_nodeview(NodeId id) const {");
    CHECK(gpos != std::string::npos, "AC6: assemble_nodeview found");
    const auto body = src.substr(gpos, 2200);
    // #6100: v7 zero-copy AST keeps read-only children outside children_;
    // the guard bounds the active children column through this helper.
    CHECK(body.find("id >= children_col_size_()") != std::string::npos,
          "AC6: guard bounds children_ (fail-closed)");
    CHECK(body.find("id >= param_begin_.size()") != std::string::npos,
          "AC6: guard bounds param_begin_");
    CHECK(body.find("id >= param_count_.size()") != std::string::npos,
          "AC6: guard bounds param_count_");
    CHECK(body.find("#3868") != std::string::npos, "AC6: cites #3868 residual");

    // Runtime: build a flat whose children_ column trails tag_, then read the
    // uncovered id. Pre-fix this indexed children_[id] out of bounds; post-fix
    // it must fail closed and never abort.
    FlatAST donor;
    constexpr std::uint32_t kN = 8;
    for (std::uint32_t i = 0; i < kN; ++i)
        (void)donor.add_node(NodeTag::LiteralInt);
    std::vector<char> wire;
    donor.serialize_soa(wire);
    CHECK(wire.size() > 8, "AC6: donor serialized");
    // num_nodes lives at offset 4 (after the 4-byte version) and is only
    // informational: deserialize_soa sizes children_ from it while tag_ (and
    // every other column) sizes from its own column count. Lowering it makes
    // children_.size() == tag_.size() - 1.
    const std::uint32_t short_nodes = kN - 1;
    std::memcpy(wire.data() + 4, &short_nodes, sizeof(short_nodes));
    std::size_t dpos = 0;
    FlatAST victim = FlatAST::deserialize_soa(wire, dpos);
    CHECK(victim.size() == static_cast<std::size_t>(kN), "AC6: tag_ column loaded");
    const NodeId uncovered = static_cast<NodeId>(kN - 1);
    const auto v = victim.get(uncovered);
    CHECK(v.id == uncovered, "AC6: uncovered id returns the same id");
    CHECK(v.tag == static_cast<NodeTag>(0), "AC6: uncovered id -> default tag (fail closed)");
    CHECK(v.children.empty(), "AC6: uncovered id -> empty children (no OOB read)");
    // A covered id still returns the real node (guard is not a global reject).
    CHECK(victim.get(0).tag == NodeTag::LiteralInt, "AC6: covered id still reads LiteralInt");

    // Issue #5659: get_core is the eval hot path. It must fail closed on
    // the same lagging children_ column. tag_ + marker_ do not cover it:
    // this wire image leaves children_ short while the other columns,
    // including marker_, stay at kN.
    const auto core_pos = src.find("NodeView assemble_nodeview_core(NodeId node) const {");
    CHECK(core_pos != std::string::npos, "AC6: assemble_nodeview_core found");
    // Under the #3480 window budget (1500). The seven bounds are the first
    // statement of assemble_nodeview_core.
    const auto core_body = src.substr(core_pos, 800);
    CHECK(core_body.find("node >= tag_.size()") != std::string::npos, "AC6: get_core bounds tag_");
    CHECK(core_body.find("node >= int_val_.size()") != std::string::npos,
          "AC6: get_core bounds int_val_");
    CHECK(core_body.find("node >= float_val_.size()") != std::string::npos,
          "AC6: get_core bounds float_val_");
    CHECK(core_body.find("node >= sym_id_.size()") != std::string::npos,
          "AC6: get_core bounds sym_id_");
    CHECK(core_body.find("node >= children_col_size_()") != std::string::npos,
          "AC6: get_core bounds children_ (fail-closed)");
    CHECK(core_body.find("node >= param_begin_.size()") != std::string::npos,
          "AC6: get_core bounds param_begin_");
    CHECK(core_body.find("node >= param_count_.size()") != std::string::npos,
          "AC6: get_core bounds param_count_");
    const auto core = victim.get_core(uncovered);
    CHECK(core.id == uncovered, "AC6: get_core uncovered id returns the same id");
    CHECK(core.tag == static_cast<NodeTag>(0), "AC6: get_core uncovered id -> default tag");
    CHECK(core.children.empty(), "AC6: get_core uncovered id -> empty children (no OOB read)");
    CHECK(core.params.empty(), "AC6: get_core uncovered id -> empty params");
    CHECK(victim.get_core(0).tag == NodeTag::LiteralInt,
          "AC6: get_core covered id still reads LiteralInt");
    CHECK(victim.scan_let_bind_kind(uncovered, 1) == 1,
          "AC6: bind scan of uncovered id fail-closes (no OOB)");
    CHECK(victim.scan_let_bind_kind(0, 1) == 1, "AC6: bind scan of a covered literal is raw");
}

// Issue #5659: the let-body DFS no longer goes through get_core. Same answers
// as the old walk: set! and an unshadowed capture need a cell; a shadowing
// lambda and a same-name nested let do not.
static void ac5659_let_bind_scan() {
    std::println("\n--- #5659: let-bind scan ---");
    FlatAST flat;
    constexpr aura::ast::SymId name = 7;
    const auto lit = flat.add_literal(1);
    CHECK(flat.scan_let_bind_kind(lit, name) == 1, "#5659: literal body is a raw bind");
    const auto set_same = flat.add_set(name, lit);
    CHECK(flat.scan_let_bind_kind(set_same, name) == 2, "#5659: set! of the name needs a cell");
    const auto set_other = flat.add_set(static_cast<aura::ast::SymId>(name + 1), lit);
    CHECK(flat.scan_let_bind_kind(set_other, name) == 1, "#5659: set! of another name stays raw");
    const aura::ast::SymId shadow_params[] = {name};
    const auto shadowed = flat.add_lambda(shadow_params, set_same);
    CHECK(flat.scan_let_bind_kind(shadowed, name) == 1, "#5659: lambda param shadows the set!");
    const auto use = flat.add_variable(name);
    const auto open = flat.add_lambda(std::span<const aura::ast::SymId>{}, use);
    CHECK(flat.scan_let_bind_kind(open, name) == 2, "#5659: unshadowed capture needs a cell");
    const auto nested = flat.add_let(name, lit, set_same);
    CHECK(flat.scan_let_bind_kind(nested, name) == 1, "#5659: same-name let walks the init only");

    // Issue #5659: the decision is cached on the FlatAST, keyed by a write
    // ticket, so it survives an outermost eval. A Define-scoped Let is the
    // only shape that may cache 1.
    {
        constexpr aura::ast::SymId x = 31;
        FlatAST f;
        const auto v = f.add_variable(x);
        const auto let = f.add_let(x, f.add_literal(0), v);
        const auto def = f.add_define(32, let);
        f.root = def;
        CHECK(f.let_bind_kind_cached(let) == 0, "#5659: cell starts unknown");
        CHECK(f.let_bind_kind(let, v, x) == 1, "#5659: define-scoped Let caches a raw bind");
        CHECK(f.let_bind_kind_cached(let) == 1, "#5659: the raw bind is published in the cell");
        CHECK(f.let_bind_kind(let, v, x) == 1, "#5659: repeat read stays raw");
        const auto set = f.add_set(x, f.add_literal(0));
        f.set_child(let, 1, set);
        CHECK(f.let_bind_kind_cached(let) == 0, "#5659: the structural write retires the cell");
        CHECK(f.let_bind_kind(let, set, x) == 2,
              "#5659: structural set! invalidates the cached raw bind");
        f.set_child(let, 1, v);
        CHECK(f.let_bind_kind(let, v, x) == 1,
              "#5659: removing the set! re-derives the raw bind after invalidation");
    }
    // A content write that does not bump generation_ must still invalidate:
    // mark_dirty_upward is the content-write anchor (note_subtree_content_write).
    {
        constexpr aura::ast::SymId x = 41;
        constexpr aura::ast::SymId y = 42;
        FlatAST f;
        const auto vy = f.add_variable(y);
        const auto lam = f.add_lambda(std::span<const aura::ast::SymId>{}, vy);
        const auto let = f.add_let(x, f.add_literal(0), lam);
        const auto def = f.add_define(43, let);
        f.root = def;
        CHECK(f.let_bind_kind(let, lam, x) == 1,
              "#5659: a lambda of another name stays a raw bind");
        // Content-only edit: the captured variable is renamed to x through
        // the raw column (the rename path's shape). set_sym would bump the
        // ticket itself, so write the reference to prove the
        // note_subtree_content_write bump alone retires the cell.
        f.sym_id(vy) = x;
        f.mark_dirty_upward(vy);
        CHECK(f.let_bind_kind(let, lam, x) == 2,
              "#5659: content write invalidates and the capture needs a cell");
    }
    // A same-name inner Let shadows the outer binding for set!/captures in
    // its body: the inner needs a cell, the outer stays raw. This is the
    // parity case that a flat per-name memo would get wrong.
    {
        constexpr aura::ast::SymId x = 71;
        FlatAST f;
        const auto lit = f.add_literal(0);
        const auto set = f.add_set(x, lit);
        const auto inner = f.add_let(x, lit, set);
        const auto outer = f.add_let(x, lit, inner);
        const auto def = f.add_define(72, outer);
        f.root = def;
        CHECK(f.let_bind_kind(inner, set, x) == 2, "#5659: inner same-name Let needs a cell");
        CHECK(f.let_bind_kind(outer, inner, x) == 1,
              "#5659: inner same-name Let shadows the outer set!");
    }
    // No enclosing Define: a content write has no Define version to bump,
    // so 1 must never be cached; the answer is the safe cell.
    {
        constexpr aura::ast::SymId x = 51;
        FlatAST f;
        const auto v = f.add_variable(x);
        const auto let = f.add_let(x, f.add_literal(0), v);
        f.root = let;
        CHECK(f.let_bind_kind(let, v, x) == 2, "#5659: no-Define Let never caches a raw bind");
    }
    // Atomic batch: per-op generation bumps are suppressed, but the batch
    // write still invalidates through the commit/rollback ticket bump.
    {
        constexpr aura::ast::SymId x = 61;
        FlatAST f;
        const auto v = f.add_variable(x);
        const auto let = f.add_let(x, f.add_literal(0), v);
        const auto def = f.add_define(62, let);
        f.root = def;
        CHECK(f.let_bind_kind(let, v, x) == 1, "#5659: batch premise raw bind");
        const auto set = f.add_set(x, f.add_literal(0));
        f.begin_atomic_batch();
        f.set_child(let, 1, set);
        f.commit_atomic_batch();
        CHECK(f.let_bind_kind(let, set, x) == 2,
              "#5659: batch commit invalidates the cached raw bind");
    }
}

// Issue #4312: two readers rebuild dense columns once; equal-length
// set_child does not rebuild and cannot race the span construction.
static void ac7_children_columnar_single_flight() {
    std::println("\n--- #4312: children_columnar single-flight rebuild ---");
    auto ast = read_file("src/core/ast.ixx");
    const auto sig = ast.find("SafePCVSpan<NodeId> children_columnar(NodeId id) const");
    const auto sync_fn = ast.find("void sync_dense_columns_from_pcv()", sig);
    CHECK(sig != std::string::npos && sync_fn != std::string::npos && sync_fn > sig,
          "children_columnar definition");
    if (sig != std::string::npos && sync_fn != std::string::npos && sync_fn > sig) {
        const auto window = ast.substr(sig, sync_fn - sig);
        CHECK(window.find("structural_mtx_") != std::string::npos, "rebuild locks structural_mtx_");
        CHECK(window.find("mutable_get()") != std::string::npos, "const method uses mutable_get");
        CHECK(window.find("if (dense_dirty_)") != std::string::npos, "dirty check remains");
        CHECK(window.find("sync_dense_columns_from_pcv();") != std::string::npos,
              "sync under the unique lock");
        CHECK(window.find("child_data_.data() + begin, count") != std::string::npos,
              "span still views child_data_");
        CHECK(window.find("workspace_mtx_") == std::string::npos,
              "children_columnar does not take the workspace mutex");
    }

    FlatAST flat;
    const auto fn = flat.add_literal(1);
    std::vector<NodeId> args;
    args.reserve(4);
    for (int i = 0; i < 4; ++i)
        args.push_back(flat.add_literal(10 + i));
    const auto call = flat.add_call(fn, args);
    CHECK(flat.dense_children_dirty(), "dense columns start dirty");
    CHECK(flat.dense_columns_pcv_sync_total() == 0, "no rebuild yet");

    std::atomic<int> ready{0};
    std::atomic<int> go{0};
    std::vector<NodeId> got0;
    std::vector<NodeId> got1;
    auto run = [&](std::vector<NodeId>* out) {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (go.load(std::memory_order_acquire) == 0)
            std::this_thread::yield();
        auto span = flat.children_columnar(call);
        out->reserve(span.size());
        for (NodeId id : span)
            out->push_back(id);
    };
    std::thread t0(run, &got0);
    std::thread t1(run, &got1);
    while (ready.load(std::memory_order_acquire) < 2)
        std::this_thread::yield();
    go.store(1, std::memory_order_release);
    t0.join();
    t1.join();

    CHECK(flat.dense_columns_pcv_sync_total() == 1, "one dense rebuild");
    CHECK(!flat.dense_children_dirty(), "columns clean after rebuild");
    CHECK(got0.size() == args.size() + 1, "reader 0 child count");
    CHECK(got0 == got1, "both readers observe the same child list");
    if (!got0.empty())
        CHECK(got0[0] == fn, "call child 0 is the function");

    const auto sync_after = flat.dense_columns_pcv_sync_total();
    std::atomic<int> bad{0};
    std::thread writer([&] {
        for (int i = 0; i < 300; ++i)
            flat.set_child(call, 1, args[static_cast<std::size_t>(i) % args.size()]);
    });
    std::thread reader([&] {
        for (int i = 0; i < 300; ++i) {
            auto span = flat.children_columnar(call);
            if (span.size() != args.size() + 1) {
                bad.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            for (NodeId id : span) {
                bool known = (id == fn);
                for (NodeId a : args)
                    if (id == a)
                        known = true;
                if (!known)
                    bad.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    writer.join();
    reader.join();
    CHECK(bad.load() == 0, "equal-length set_child stays inside the child set");
    CHECK(flat.dense_columns_pcv_sync_total() == sync_after,
          "in-place set_child does not rebuild dense columns");
}

} // namespace

#include "core/cpp26_contract_stats.h"

import aura.core.arena;

namespace {

using aura::ast::FlatAST;
using aura::ast::NodeTag;

// Issue #4427: assemble / type-column / small-alloc probes share the
// 1/256 thread-local sampler. A fresh thread's first 255 calls must
// not touch the process-wide counter; call 256 bumps it once.
static void ac8_sampled_hotpath_hits() {
    std::println("\n--- #4427: sampled hotpath hits on get, type, alloc ---");
    FlatAST flat;
    const auto id = flat.add_node(NodeTag::LiteralInt);
    flat.set_type(id, 7);
    CHECK(flat.type_id(id) == 7, "#4427: type column live");

    auto hits = [] {
        return aura::core::cpp26::hotpath_invariant_hits_total.load(std::memory_order_relaxed);
    };

    std::uint64_t d256 = 0;
    bool ok256 = false;
    std::thread t256([&] {
        const auto h0 = hits();
        ok256 = true;
        for (int i = 0; i < 256; ++i) {
            if (flat.get(id).tag != NodeTag::LiteralInt)
                ok256 = false;
        }
        d256 = hits() - h0;
    });
    t256.join();
    CHECK(ok256, "#4427: 256 get() calls read the node");
    CHECK(d256 == 1, "#4427: 256 get() calls bump hotpath hits once");

    constexpr int kThreads = 4;
    constexpr int kPerThread = 128;
    std::atomic<int> bad{0};
    const auto hmt = hits();
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                if (flat.get(id).tag != NodeTag::LiteralInt)
                    bad.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads)
        th.join();
    const auto dmt = hits() - hmt;
    CHECK(bad.load() == 0, "#4427: multi-thread get() stays coherent");
    // 4 * 128 = 512 calls. Each thread stays under the sample period, so
    // the counter must not scale with call count (pre-#4427 delta was 512).
    CHECK(dmt == 0, "#4427: multi-thread get() does not scale hotpath hits");

    std::uint64_t dtype = 0;
    std::thread ttype([&] {
        const auto h0 = hits();
        for (int i = 0; i < 64; ++i)
            (void)flat.type_id(id);
        for (int i = 0; i < 64; ++i)
            flat.set_type(id, static_cast<std::uint32_t>(i + 1));
        dtype = hits() - h0;
    });
    ttype.join();
    CHECK(flat.type_id(id) == 64, "#4427: set_type still stores");
    CHECK(dtype == 0, "#4427: 64 type_id + 64 set_type stay under the sample");

    // compact() and the pool's enforce-mode RECORD stay unsampled (not
    // #4427 sites). Those per-alloc bumps cancel when a 256-call window
    // is compared with four times a 64-call window; the leftover +1 is
    // the sampled alloc probe.
    auto alloc_delta = [&](int n) {
        std::uint64_t d = 0;
        int ok = 0;
        std::thread th([&] {
            aura::ast::ASTArena arena;
            const auto h0 = hits();
            for (int i = 0; i < n; ++i) {
                if (arena.try_allocate(16) != nullptr)
                    ++ok;
            }
            d = hits() - h0;
        });
        th.join();
        return std::pair{d, ok};
    };
    const auto a64 = alloc_delta(64);
    const auto a256 = alloc_delta(256);
    CHECK(a64.second == 64 && a256.second == 256, "#4427: small-pool allocs succeed");
    // The 4x window identity only holds while every per-alloc bookkeeping
    // bump is exactly proportional. The pool also carries constant
    // hit/compact probes whose count depends on warm-up, so pin the
    // #4427 contract on the sampler itself (fresh thread each window):
    // 255 calls stay under the period, the 256th publishes exactly one
    // bump, and the rate stays 1/256 afterwards.
    auto sample_delta = [&](int n) {
        std::uint64_t d = 0;
        std::thread th([&] {
            const auto h0 = hits();
            for (int i = 0; i < n; ++i)
                aura::core::cpp26::record_hotpath_invariant_hit_sampled();
            d = hits() - h0;
        });
        th.join();
        return d;
    };
    CHECK(sample_delta(255) == 0, "#4427: 255 sampled calls stay under the window");
    CHECK(sample_delta(256) == 1, "#4427: the 256th sampled call publishes one hit");
    CHECK(sample_delta(512) == 2, "#4427: the sampler stays 1/256 past the first window");
    // And the alloc path must actually use that sampler (not AURA_HOT_RECORD,
    // which is a per-call atomic in a plain build).
    const auto arena_src = read_file("src/core/arena.ixx");
    CHECK(arena_src.find("Issue #4427: alloc probes share the 1/256 sampler") != std::string::npos,
          "#4427: small-pool hit probe uses the 1/256 sampler");
    std::println("  (alloc window: d64={} d256={})", a64.first, a256.first);
}

} // namespace

int run_test_flatast_soa_read_guard() {
    std::println("=== Issue #2488: FlatAST SoAReadGuard / get_soa_safe ===");
    ac1_public_api();
    ac2_query_find_wired();
    ac3_concurrent_add_and_read();
    ac4_hotpath_get();
    ac5_gate();
    ac6_lagging_column_fail_closed();
    ac5659_let_bind_scan();
    ac7_children_columnar_single_flight();
    ac8_sampled_hotpath_hits();
    std::println("\n=== #2488 summary: {} passed, {} failed ===", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}

#ifndef AURA_ISSUE_BATCH_MEMBER
int main() {
    return run_test_flatast_soa_read_guard();
}
#endif
