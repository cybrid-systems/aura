// @category: unit
// @reason: Issue #6135 — Verify RootProviderRegistry (concept RootSource,
// non-virtual static thunk table, concurrent snapshot enumeration), stack RAII
// Rooted<EvalValue> / RootSpan (fixed sizeof, zero heap allocation, move
// semantics, thread-local paired depth), and Evaluator GC root preservation.

#include "compiler/gc_roots.hh"
#include "test_harness.hpp"

#include <array>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <new>
#include <print>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

import std;
import aura.compiler.evaluator;
import aura.compiler.value;

namespace {

thread_local bool t_count_allocs = false;
thread_local std::size_t t_alloc_count = 0;

} // namespace

void* operator new(std::size_t size) {
    if (t_count_allocs)
        ++t_alloc_count;
    void* ptr = std::malloc(size == 0 ? 1 : size);
    if (ptr == nullptr)
        throw std::bad_alloc{};
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}
void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

using aura::compiler::Evaluator;
using aura::compiler::gc_roots::GlobalRootSlotRegistry;
using aura::compiler::gc_roots::Rooted;
using aura::compiler::gc_roots::RootProviderRegistry;
using aura::compiler::gc_roots::RootSource;
using aura::compiler::gc_roots::RootSpan;
using aura::compiler::gc_roots::RootVisitor;
using aura::compiler::types::as_string_idx;
using aura::compiler::types::EvalValue;
using aura::compiler::types::is_string;
using aura::compiler::types::make_int;
using aura::compiler::types::make_string;

static_assert(!std::is_polymorphic_v<RootProviderRegistry>);
static_assert(!std::is_polymorphic_v<RootVisitor>);
static_assert(!std::is_polymorphic_v<Rooted<EvalValue>>);
static_assert(!std::is_polymorphic_v<RootSpan>);
static_assert(!std::is_copy_constructible_v<Rooted<EvalValue>>);
static_assert(!std::is_copy_assignable_v<Rooted<EvalValue>>);
static_assert(std::is_move_constructible_v<Rooted<EvalValue>>);
static_assert(std::is_move_assignable_v<Rooted<EvalValue>>);
static_assert(!std::is_copy_constructible_v<RootSpan>);
static_assert(!std::is_copy_assignable_v<RootSpan>);
static_assert(std::is_move_constructible_v<RootSpan>);
static_assert(std::is_move_assignable_v<RootSpan>);
static_assert(RootSource<GlobalRootSlotRegistry>);
static_assert(sizeof(Rooted<EvalValue>) <= 64);
static_assert(sizeof(RootSpan) <= 64);

struct TestCustomProvider {
    std::array<std::int64_t, 3> values{101, 202, 303};
    std::uint32_t frame_id{77};

    void enumerate_roots(RootVisitor& visitor) const {
        visitor.visit_span(values);
        visitor.visit_frame(frame_id);
    }
};
static_assert(RootSource<TestCustomProvider>);

void test_zero_heap_alloc_and_move_semantics() {
    // Warm up the thread-local root list once so registration does not count.
    (void)GlobalRootSlotRegistry::current_list();
    const auto baseline_depth = GlobalRootSlotRegistry::current_depth();

    t_alloc_count = 0;
    t_count_allocs = true;
    {
        for (int i = 0; i < 64; ++i) {
            Rooted<EvalValue> r1(make_int(i));
            Rooted<EvalValue> r2(std::move(r1));
            Rooted<EvalValue> r3;
            r3 = std::move(r2);
            r3.set(make_int(i + 1000));

            std::array<std::int64_t, 4> raw_buf{1, 2, 3, 4};
            RootSpan s1(raw_buf.data(), raw_buf.size());
            RootSpan s2(std::move(s1));
            RootSpan s3;
            s3 = std::move(s2);
            (void)r3.get();
            (void)s3.size();
        }
    }
    t_count_allocs = false;

    CHECK(t_alloc_count == 0, "6135: Rooted<EvalValue> and RootSpan perform zero heap allocations");
    CHECK(GlobalRootSlotRegistry::current_depth() == baseline_depth,
          "6135: thread root depth restored after RAII unwind");
}

void test_provider_registry_and_concurrency() {
    RootProviderRegistry registry;
    TestCustomProvider p1{{11, 22, 33}, 7};
    TestCustomProvider p2{{44, 55, 66}, 8};

    registry.register_provider(p1, "p1");
    registry.register_provider(p2, "p2");
    CHECK(registry.size() == 2, "6135: registry holds 2 registered providers");
    CHECK(registry.contains(&p1) && registry.contains(&p2),
          "6135: registry contains registered providers");

    std::vector<std::int64_t> seen_vals;
    std::vector<std::uint32_t> seen_frames;
    struct CollectCtx {
        std::vector<std::int64_t>* vals;
        std::vector<std::uint32_t>* frames;
    } ctx{&seen_vals, &seen_frames};

    RootVisitor visitor(
        &ctx,
        [](void* ud, std::int64_t raw) { static_cast<CollectCtx*>(ud)->vals->push_back(raw); },
        [](void* ud, std::uint32_t fid) { static_cast<CollectCtx*>(ud)->frames->push_back(fid); });
    registry.enumerate_all(visitor);
    CHECK(seen_vals.size() == 6 && seen_vals[0] == 11 && seen_vals[5] == 66,
          "6135: enumerate_all visits every provider in registration order");
    CHECK(seen_frames.size() == 2 && seen_frames[0] == 7 && seen_frames[1] == 8,
          "6135: enumerate_all visits provider frames");

    registry.unregister_provider(&p1);
    CHECK(registry.size() == 1 && !registry.contains(&p1) && registry.contains(&p2),
          "6135: unregister_provider removes only target provider");

    // Concurrent enumeration + stack Rooted/RootSpan churn across threads.
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> scans{0};
    std::thread scanner([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            std::size_t local_count = 0;
            RootVisitor v(&local_count,
                          [](void* ud, std::int64_t) { ++(*static_cast<std::size_t*>(ud)); });
            registry.enumerate_all(v);
            GlobalRootSlotRegistry::instance().enumerate_roots(v);
            scans.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::vector<std::thread> workers;
    for (int t = 0; t < 3; ++t) {
        workers.emplace_back([t]() {
            for (int iter = 0; iter < 500; ++iter) {
                Rooted<EvalValue> r(make_int(t * 1000 + iter));
                std::array<std::int64_t, 2> arr{r.raw(), make_int(iter).val};
                RootSpan sp(arr.data(), arr.size());
                Rooted<EvalValue> moved(std::move(r));
                (void)moved.get();
                (void)sp.is_rooted();
            }
        });
    }
    for (auto& w : workers)
        w.join();
    stop.store(true, std::memory_order_release);
    scanner.join();

    CHECK(scans.load() > 0, "6135: concurrent scanner completed without race");
    registry.unregister_provider(&p2);
    CHECK(registry.size() == 0, "6135: registry empty after full unregistration");
}

void test_evaluator_gc_preserves_rooted_values() {
    Evaluator ev;

    // Verify all 8 builtin providers are registered on Evaluator.
    std::vector<std::string> names;
    ev.root_providers().for_each_name([&](const char* name) { names.emplace_back(name); });
    CHECK(names.size() >= 8, "6135: Evaluator registers builtin RootProviders");
    auto has_name = [&](const char* target) {
        for (const auto& n : names) {
            if (n == target)
                return true;
        }
        return false;
    };
    CHECK(has_name("env_and_modules") && has_name("fiber_results") && has_name("fiber_overlays") &&
              has_name("metrics_intern") && has_name("codec_inflight") &&
              has_name("evaluator_interns") && has_name("switch_define_snaps") &&
              has_name("scoped_raii_handles"),
          "6135: Evaluator builtin RootProvider set is complete");

    // Allocate fresh heap strings not bound in any Env, held solely by Rooted & RootSpan.
    const std::string payload_a = "issue-6135-rooted-payload-alpha-0123456789";
    const std::string payload_b = "issue-6135-rootspan-payload-beta-9876543210";
    const std::string payload_c = "issue-6135-rootspan-payload-gamma-abcdefghi";

    auto alloc_str = [&](const std::string& s) {
        return make_string(static_cast<std::uint64_t>(ev.push_string_heap(s)));
    };
    Rooted<EvalValue> rooted_a(alloc_str(payload_a));
    Rooted<EvalValue> moved_a(std::move(rooted_a));
    CHECK(!rooted_a.is_rooted() && moved_a.is_rooted(),
          "6135: move transfers Rooted registration cleanly");

    std::array<EvalValue, 2> span_vals{alloc_str(payload_b), alloc_str(payload_c)};
    const RootSpan span_guard{std::span<const EvalValue>(span_vals)};

    // Force multiple full GC cycles while generating unrooted garbage strings.
    for (int cycle = 0; cycle < 4; ++cycle) {
        for (int g = 0; g < 64; ++g)
            (void)alloc_str("garbage-6135-" + std::to_string(cycle) + "-" + std::to_string(g));
        (void)ev.reclaim_tw_step_incremental(-1, 1);
    }

    CHECK(is_string(moved_a.get()) && ev.string_at(as_string_idx(moved_a.get())) == payload_a,
          "6135: Rooted<EvalValue> string survives full GC cycles");
    CHECK(is_string(span_vals[0]) && ev.string_at(as_string_idx(span_vals[0])) == payload_b,
          "6135: RootSpan[0] string survives full GC cycles");
    CHECK(is_string(span_vals[1]) && ev.string_at(as_string_idx(span_vals[1])) == payload_c,
          "6135: RootSpan[1] string survives full GC cycles");
}

void test_fiber_root_list_follows_context_across_threads() {
    namespace fc = aura::core::fiber_ctx;
    auto* ctx = fc::aura_fiber_ctx_create(6135);
    CHECK(ctx != nullptr, "6135: fiber context created");
    std::unique_ptr<Rooted<EvalValue>> root;
    std::thread first([&]() {
        fc::aura_fiber_ctx_attach(ctx);
        root = std::make_unique<Rooted<EvalValue>>(make_int(4242));
        fc::aura_fiber_ctx_detach();
    });
    first.join();
    CHECK(root != nullptr && root->is_rooted(), "6135: root stays linked across fiber detach");

    std::int64_t scanned = -1;
    RootVisitor visitor(&scanned,
                        [](void* ud, std::int64_t raw) { *static_cast<std::int64_t*>(ud) = raw; });
    GlobalRootSlotRegistry::instance().enumerate_roots(visitor);
    CHECK(scanned == make_int(4242).val,
          "6135: detached fiber root remains visible to GlobalRootSlotRegistry");

    std::thread second([&]() {
        fc::aura_fiber_ctx_attach(ctx);
        root.reset();
        fc::aura_fiber_ctx_detach();
    });
    second.join();
    fc::aura_fiber_ctx_destroy(ctx);
}

void test_source_invariants() {
    auto read_file = [](const char* path) -> std::string {
        std::ifstream in(path);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    };
    const std::string header_raw = read_file("src/compiler/gc_roots.hh");
    std::string header;
    std::istringstream hs(header_raw);
    for (std::string line; std::getline(hs, line);) {
        const auto pos = line.find("//");
        if (pos != std::string::npos)
            line.erase(pos);
        header += line;
        header.push_back('\n');
    }
    CHECK(!header_raw.empty(), "6135: gc_roots.hh readable");
    CHECK(header.find("std::function") == std::string::npos,
          "6135: gc_roots.hh uses no std::function");
    CHECK(header.find("virtual ") == std::string::npos,
          "6135: gc_roots.hh uses no virtual dispatch");

    const std::string gc_src = read_file("src/compiler/evaluator_gc.cpp");
    CHECK(gc_src.find("root_providers_.enumerate_all(visitor)") != std::string::npos,
          "6135: collect_roots_into delegates to root_providers_.enumerate_all");
}

} // namespace

int main() {
    std::println("=== Issue #6135: GC RootProvider registry & RAII Rooted/RootSpan ===");
    test_zero_heap_alloc_and_move_semantics();
    test_provider_registry_and_concurrency();
    test_evaluator_gc_preserves_rooted_values();
    test_fiber_root_list_follows_context_across_threads();
    test_source_invariants();
    std::println("\n=== #6135 results: {} passed, {} failed ===", aura::test::g_passed,
                 aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
