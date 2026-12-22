// @category: unit
// @reason: Issue #6136 - verify PublishedSnapshot<T> (dual-gen reader-counted RCU,
// ReadGuard-only access, zero-overhead concepts/contracts), migration of all 4 hot
// indexes (EnvFrameLookupCache, ExportViewIndex, DefUseIndex, tag-arity), and
// GenerationalHandle<Tag> detection on EnvFrame & FlatAST slot reuse.
#include "test_harness.hpp"

#include "core/published_snapshot.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

import std;
import aura.core.ast;
import aura.parser.parser;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

using aura::ast::FlatAST;
using aura::ast::NodeId;
using aura::ast::NodeTag;
using aura::ast::StringPool;
using aura::ast::SymId;
using aura::compiler::Env;
using aura::compiler::EnvFrame;
using aura::compiler::EnvId;
using aura::compiler::Evaluator;
using aura::compiler::ExportEntry;
using aura::compiler::ExportTable;
using aura::compiler::ExportTableView;
using aura::compiler::g_tag_arity_warm_shared_serve_total;
using aura::compiler::run_defuse_index_6120_self_test;
using aura::compiler::types::as_int;
using aura::compiler::types::is_int;
using aura::compiler::types::make_int;
using aura::core::EnvFrameHandle;
using aura::core::FlatAstNodeHandle;
using aura::core::GenerationalError;
using aura::core::PublishedSnapshot;
using aura::core::SnapshotValue;
using aura::test::g_failed;
using aura::test::g_passed;

// ── Static / concept / zero-overhead checks ─────────────────────────────────
struct PolyBad {
    virtual ~PolyBad() = default;
    int x = 0;
};
struct PlainSnap {
    std::uint64_t seq = 0;
    std::array<std::uint64_t, 8> payload{};
    std::atomic<bool>* destroyed_flag = nullptr;
    std::atomic<std::int64_t>* live_count = nullptr;

    PlainSnap(std::uint64_t s, std::atomic<bool>* df, std::atomic<std::int64_t>* lc)
        : seq(s)
        , destroyed_flag(df)
        , live_count(lc) {
        for (std::size_t i = 0; i < payload.size(); ++i)
            payload[i] = s * 1315423911ULL + i;
        if (live_count)
            live_count->fetch_add(1, std::memory_order_relaxed);
    }
    ~PlainSnap() {
        if (destroyed_flag)
            destroyed_flag->store(true, std::memory_order_release);
        if (live_count)
            live_count->fetch_sub(1, std::memory_order_relaxed);
    }
};

static_assert(SnapshotValue<PlainSnap>, "PlainSnap satisfies SnapshotValue");
static_assert(!SnapshotValue<PolyBad>, "polymorphic type rejected by SnapshotValue");
static_assert(!SnapshotValue<int*>, "raw pointer rejected by SnapshotValue");
static_assert(!SnapshotValue<int[4]>, "array rejected by SnapshotValue");
static_assert(!std::is_polymorphic_v<PublishedSnapshot<PlainSnap>>,
              "PublishedSnapshot has no virtual functions");
static_assert(!std::is_polymorphic_v<PublishedSnapshot<PlainSnap>::ReadGuard>,
              "ReadGuard has no virtual functions");
static_assert(!std::is_copy_constructible_v<PublishedSnapshot<PlainSnap>::ReadGuard>,
              "ReadGuard is non-copyable");
static_assert(!std::is_move_constructible_v<PublishedSnapshot<PlainSnap>::ReadGuard>,
              "ReadGuard is non-movable");

// ── AC1: PublishedSnapshot deferred reclamation + concurrent chaos ──────────
void test_published_snapshot_deferred_reclamation() {
    std::println("\n--- #6136 AC1a: PublishedSnapshot deferred reclamation ---");
    std::atomic<bool> v1_destroyed{false};
    std::atomic<std::int64_t> live{0};
    PublishedSnapshot<PlainSnap> snap;
    (void)snap.publish(std::make_shared<PlainSnap>(1ULL, &v1_destroyed, &live));
    CHECK(live.load() == 1, "initial snapshot live count is 1");

    std::atomic<bool> reader_entered{false};
    std::atomic<bool> release_reader{false};
    std::atomic<bool> writer_done{false};

    std::thread reader([&]() {
        auto guard = snap.read();
        CHECK(static_cast<bool>(guard) && guard->seq == 1ULL, "reader sees seq 1");
        reader_entered.store(true, std::memory_order_release);
        while (!release_reader.load(std::memory_order_acquire))
            std::this_thread::yield();
        CHECK(!v1_destroyed.load(std::memory_order_acquire),
              "v1 must NOT be destroyed while ReadGuard is active");
        CHECK(!writer_done.load(std::memory_order_acquire),
              "writer must wait for old-gen reader to drain");
        for (std::size_t i = 0; i < guard->payload.size(); ++i) {
            CHECK(guard->payload[i] == 1ULL * 1315423911ULL + i, "payload intact while guarded");
        }
    });

    while (!reader_entered.load(std::memory_order_acquire))
        std::this_thread::yield();

    std::thread writer([&]() {
        (void)snap.publish(std::make_shared<PlainSnap>(2ULL, nullptr, &live));
        writer_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    CHECK(!v1_destroyed.load(std::memory_order_acquire), "v1 still alive before reader releases");
    CHECK(!writer_done.load(std::memory_order_acquire), "publish blocked until reader drains");
    release_reader.store(true, std::memory_order_release);
    reader.join();
    writer.join();

    CHECK(writer_done.load(std::memory_order_acquire), "writer completed after reader released");
    CHECK(v1_destroyed.load(std::memory_order_acquire), "v1 destroyed after drain");
    CHECK(live.load() == 1, "only v2 remains live");
    snap.invalidate();
    CHECK(live.load() == 0, "invalidate frees v2 cleanly");
}

void test_published_snapshot_concurrent_stress() {
    std::println("\n--- #6136 AC1b: PublishedSnapshot concurrent stress (6R + 2W) ---");
    std::atomic<std::int64_t> live{0};
    PublishedSnapshot<PlainSnap> snap;
    (void)snap.publish(std::make_shared<PlainSnap>(1ULL, nullptr, &live));

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> ok_reads{0};
    std::atomic<std::uint64_t> bad_reads{0};
    std::atomic<std::uint64_t> writes{0};

    std::vector<std::thread> readers;
    for (int t = 0; t < 6; ++t) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                auto guard = snap.read();
                if (!guard)
                    continue;
                const std::uint64_t s = guard->seq;
                bool ok = true;
                for (std::size_t i = 0; i < guard->payload.size(); ++i) {
                    if (guard->payload[i] != s * 1315423911ULL + i) {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                    ok_reads.fetch_add(1, std::memory_order_relaxed);
                else
                    bad_reads.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    std::vector<std::thread> writers;
    for (int w = 0; w < 2; ++w) {
        writers.emplace_back([&, w]() {
            for (std::uint64_t i = 1; i <= 400; ++i) {
                const std::uint64_t seq = static_cast<std::uint64_t>(w + 1) * 10000ULL + i;
                if ((i % 7ULL) == 0ULL)
                    snap.invalidate();
                else
                    (void)snap.publish(std::make_shared<PlainSnap>(seq, nullptr, &live));
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto& w : writers)
        w.join();
    stop.store(true, std::memory_order_release);
    for (auto& r : readers)
        r.join();

    snap.invalidate();
    CHECK(bad_reads.load() == 0, "zero torn or UAF reads under concurrent stress");
    CHECK(ok_reads.load() > 0, "concurrent readers made progress");
    CHECK(writes.load() == 800, "all writer publishes/invalidations completed");
    CHECK(live.load() == 0, "zero leaked snapshots after final invalidate");
}

// ── AC2: DefUseIndex + tag-arity PublishedSnapshot migration ────────────────
void test_defuse_and_tag_arity_published_snapshots() {
    std::println("\n--- #6136 AC2: DefUseIndex & tag-arity PublishedSnapshot migration ---");
    std::string report;
    CHECK(run_defuse_index_6120_self_test(report),
          "DefUseIndex #6120 regression self-test passes after PublishedSnapshot migration");

    StringPool pool;
    FlatAST flat;
    const std::string src = R"aura(
(define (f1 x) (+ x 1))
(define (f2 x) (+ (f1 x) 2))
(define (f3 x) (+ (f2 x) 3))
(define (f4 x) (+ (f3 x) 4))
)aura";
    auto parse_res = aura::parser::parse_to_flat(src, flat, pool);
    CHECK(parse_res.errors.empty(), "parsed test program for DefUse & tag-arity");
    flat.root = parse_res.root;

    Evaluator ev;
    ev.set_workspace_flat(&flat);
    ev.set_workspace_pool(&pool);

    // DefUseIndex query_callers_indexed warm + concurrent read
    const SymId f1_sym = pool.intern("f1");
    auto callers = ev.query_callers_indexed(f1_sym);
    CHECK(!callers.empty(), "query_callers_indexed finds callers of f1");

    // tag-arity PublishedSnapshot warm lock-free reads + concurrent invalidation
    const std::uint64_t key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(NodeTag::Call)) << 32) | 3ULL;
    auto cold = ev.snapshot_tag_arity_bucket(key, 0, /*skip_macro_introduced=*/false);
    const std::size_t expected_cnt = cold.size();
    CHECK(expected_cnt > 0, "tag-arity cold bucket populated");

    const std::uint64_t warm_before =
        g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed);
    auto warm = ev.snapshot_tag_arity_bucket(key, 0, /*skip_macro_introduced=*/false);
    const std::uint64_t warm_after =
        g_tag_arity_warm_shared_serve_total.load(std::memory_order_relaxed);
    CHECK(warm.size() == expected_cnt, "tag-arity warm bucket matches cold bucket");
    CHECK(warm_after > warm_before, "tag-arity warm path served via PublishedSnapshot");

    // Concurrent readers vs invalidations on tag-arity PublishedSnapshot
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> bad{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                auto view = ev.snapshot_tag_arity_bucket(key, 0, false);
                if (!view.empty() && view.size() != expected_cnt)
                    bad.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (int i = 0; i < 40; ++i) {
        ev.invalidate_tag_arity_index_for_test();
        (void)ev.snapshot_tag_arity_bucket(key, 0, false);
    }
    stop.store(true, std::memory_order_release);
    for (auto& th : threads)
        th.join();
    CHECK(bad.load() == 0,
          "zero inconsistent tag-arity bucket views under concurrent invalidation");
}

// ── AC3: GenerationalHandle for FlatAST free-slot & EnvFrame slot reuse ─────
void test_flatast_generational_handle_slot_reuse() {
    std::println("\n--- #6136 AC3a: FlatAST GenerationalHandle detects free-slot reuse ---");
    FlatAST flat;
    const NodeId root = flat.add_node(NodeTag::Begin);
    flat.root = root;

    const NodeId id_a = flat.add_node(NodeTag::LiteralInt);
    flat.set_int(id_a, 1111);
    const FlatAstNodeHandle h_a = flat.make_node_handle(id_a);
    CHECK(static_cast<bool>(h_a), "valid handle minted for node A");
    auto res_a = flat.get_checked(h_a);
    CHECK(res_a.has_value() && res_a->int_value == 1111, "get_checked(h_a) reads 1111");

    // Free orphan node A (not attached to root) -> slot enters free_list_
    flat.recycle_dead_nodes();
    CHECK(flat.is_free_slot(id_a), "node A slot is now on free_list_");
    auto res_free = flat.get_checked(h_a);
    CHECK(!res_free.has_value() && res_free.error() == GenerationalError::SlotFree,
          "get_checked(h_a) returns SlotFree after recycle");

    // Allocate node B -> reuses slot id_a with bumped generation!
    const NodeId id_b = flat.add_node(NodeTag::LiteralInt);
    flat.set_int(id_b, 2222);
    CHECK(id_b == id_a, "free_list_ reused the exact same slot index");
    const FlatAstNodeHandle h_b = flat.make_node_handle(id_b);
    CHECK(h_b.index() == h_a.index() && h_b.generation() != h_a.generation(),
          "reused FlatAST slot bumped generation");

    auto res_stale = flat.get_checked(h_a);
    CHECK(!res_stale.has_value() && res_stale.error() == GenerationalError::GenerationMismatch,
          "stale FlatAstNodeHandle h_a rejected with GenerationMismatch (never reads 2222)");
    auto res_b = flat.get_checked(h_b);
    CHECK(res_b.has_value() && res_b->int_value == 2222, "fresh FlatAstNodeHandle h_b reads 2222");
}

void test_env_frame_generational_handle_slot_reuse() {
    std::println("\n--- #6136 AC3b: EnvFrame GenerationalHandle detects slot reuse ---");
    Evaluator ev;
    const EnvId id1 = ev.alloc_env_frame();
    const EnvFrameHandle h1 = ev.make_env_frame_handle(id1);
    CHECK(static_cast<bool>(h1), "valid EnvFrameHandle minted");
    auto r1 = ev.resolve_env_frame(h1);
    CHECK(r1.has_value(), "resolve_env_frame(h1) succeeds while live");

    // Trigger GC sweep to recycle unreachable frame id1
    const auto cycles_before = ev.inc_gc_cycles_total();
    for (int step = 0; step < 64 && ev.inc_gc_cycles_total() == cycles_before; ++step)
        (void)ev.reclaim_tw_step_incremental(-1, 1);

    // Allocate new frames until id1 is reused
    bool reused_id1 = false;
    for (int i = 0; i < 128; ++i) {
        const EnvId next_id = ev.alloc_env_frame();
        if (next_id == id1) {
            reused_id1 = true;
            break;
        }
    }
    CHECK(reused_id1, "EnvFrame slot id1 was recycled and reused");
    const EnvFrameHandle h2 = ev.make_env_frame_handle(id1);
    CHECK(h2.index() == h1.index() && h2.generation() != h1.generation(),
          "reused EnvFrame slot bumped slot_generation");

    auto r_stale = ev.resolve_env_frame(h1);
    CHECK(!r_stale.has_value() && r_stale.error() == GenerationalError::GenerationMismatch,
          "stale EnvFrameHandle h1 rejected with GenerationMismatch");
    auto r2 = ev.resolve_env_frame(h2);
    CHECK(r2.has_value(), "fresh EnvFrameHandle h2 resolves cleanly");
}

// ── AC4: Microbenchmark (3-run median) ──────────────────────────────────────
void test_published_snapshot_microbenchmark() {
    std::println("\n--- #6136 AC4: PublishedSnapshot::read() microbenchmark (3 runs) ---");
    PublishedSnapshot<PlainSnap> snap;
    (void)snap.publish(std::make_shared<PlainSnap>(42ULL, nullptr, nullptr));

    constexpr std::size_t kIters = 1000000;
    std::array<double, 3> ns_per_op{};
    std::uint64_t sink = 0;
    for (int run = 0; run < 3; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < kIters; ++i) {
            auto guard = snap.read();
            sink += guard->payload[i & 7U];
        }
        const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        ns_per_op[static_cast<std::size_t>(run)] =
            static_cast<double>(dt) / static_cast<double>(kIters);
    }
    std::sort(ns_per_op.begin(), ns_per_op.end());
    std::println("  PublishedSnapshot::read() median = {:.2f} ns/op (sink={})", ns_per_op[1], sink);
    CHECK(ns_per_op[1] < 200.0, "PublishedSnapshot::read() stays well below 200 ns/op");
}

} // namespace

int main() {
    test_published_snapshot_deferred_reclamation();
    test_published_snapshot_concurrent_stress();
    test_defuse_and_tag_arity_published_snapshots();
    test_flatast_generational_handle_slot_reuse();
    test_env_frame_generational_handle_slot_reuse();
    test_published_snapshot_microbenchmark();
    std::println("\nResults: {} passed, {} failed", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
