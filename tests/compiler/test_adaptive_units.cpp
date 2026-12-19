// @category: unit
// @reason: Issue #6027 - CompiledUnit registry, reverse dependency graph,
// publish-torn fail-closed, invalidation selectivity and 10k-unit memory bound.

#include "test_harness.hpp"

#include "compiler/adaptive_jit.hh"
#include "compiler/jit_assumptions.hh"

#include <cstdint>
#include <print>

namespace {
using aura::compiler::adaptive::DepSpec;
using aura::compiler::adaptive::InvalidateReason;
using aura::compiler::adaptive::UnitKey;
using aura::compiler::adaptive::UnitState;
using aura::test::g_failed;
using aura::test::g_passed;

UnitKey make_key(std::uint64_t source, std::uint32_t def, std::uint32_t node, std::uint32_t body,
                 std::uint8_t tier = 1) {
    UnitKey key;
    key.source_id = source;
    key.define_sym = def;
    key.source_node = node;
    key.body_id = body;
    key.tier = tier;
    return key;
}
} // namespace

int main() {
    namespace ad = aura::compiler::adaptive;
    namespace ja = aura::compiler::jit_assume;
    auto& graph = ad::units();
    graph.clear_for_test();

    auto* c_word = ja::DefineVersions::instance().word("ut6027_c");
    auto* b_word = ja::DefineVersions::instance().word("ut6027_b");
    auto* d_word = ja::DefineVersions::instance().word("ut6027_d");
    const auto c_dep = ad::dep_define_key(&c_word->v);
    const auto b_dep = ad::dep_define_key(&b_word->v);
    const auto d_dep = ad::dep_define_key(&d_word->v);

    const auto a_id = graph.intern(make_key(1, 10, 11, 12));
    const auto b_id = graph.intern(make_key(2, 20, 21, 22));
    const auto c_id = graph.intern(make_key(3, 30, 31, 32));
    const auto d_id = graph.intern(make_key(4, 40, 41, 42, 2));
    CHECK(a_id != ad::kInvalidUnit && b_id != ad::kInvalidUnit && c_id != ad::kInvalidUnit &&
              d_id != ad::kInvalidUnit,
          "units intern distinct ids");

    const std::vector<DepSpec> a_deps{{b_dep, b_word->v.load(std::memory_order_acquire)}};
    const std::vector<DepSpec> b_deps{{c_dep, c_word->v.load(std::memory_order_acquire)}};
    const std::vector<DepSpec> d_deps{{d_dep, d_word->v.load(std::memory_order_acquire)}};
    CHECK(graph.publish({a_id, 0x1001, a_deps, 0, 0, 256, 0}), "publish A");
    CHECK(graph.publish({b_id, 0x2002, b_deps, 0, 0, 256, 0}), "publish B");
    CHECK(graph.publish({c_id, 0x3003, {}, 0, 0, 256, 0}), "publish C");
    CHECK(graph.publish({d_id, 0x4004, d_deps, 0, 0, 512, 0}), "publish D");
    auto snap_d_before = graph.snapshot(d_id);
    CHECK(snap_d_before.state == UnitState::Live && snap_d_before.code_ptr == 0x4004,
          "D is live before C rebind");

    const auto hit = graph.invalidate_define_cell(&c_word->v, InvalidateReason::Rebind);
    CHECK(hit == 1, "only B depends on C directly (hit=1)");
    CHECK(graph.snapshot(b_id).state == UnitState::Invalidated, "B invalidated");
    CHECK(graph.snapshot(b_id).last_reason == InvalidateReason::Rebind, "B reason rebind");
    CHECK(graph.snapshot(a_id).state == UnitState::Live, "A not invalidated (no direct C dep)");
    CHECK(graph.snapshot(c_id).state == UnitState::Live, "C itself is a live unit");
    auto snap_d_after = graph.snapshot(d_id);
    CHECK(snap_d_after.state == UnitState::Live && snap_d_after.code_ptr == 0x4004,
          "unrelated D stays live with unchanged code pointer");

    // Publish-torn: the hook bumps the dependency version between snapshot
    // and publish; publication must be refused fail-closed.
    const auto e_id = graph.intern(make_key(5, 50, 51, 52));
    const auto d_ver = d_word->v.load(std::memory_order_acquire);
    graph.set_publish_hook_for_test([&] { (void)ja::DefineVersions::instance().bump("ut6027_d"); });
    const bool torn_pub = graph.publish({e_id, 0x5005, {{d_dep, d_ver}}, 0, 0, 256, 0});
    graph.set_publish_hook_for_test(nullptr);
    CHECK(!torn_pub, "publish rejected when dependency moved");
    CHECK(graph.stats().publish_torn == 1, "publish_torn incremented");
    CHECK(graph.snapshot(e_id).state == UnitState::Invalidated, "torn unit left invalidated");

    // Render includes unit rows and dependency lists.
    const auto text = graph.render_units(32);
    CHECK(text.find("units=") != std::string::npos && text.find("deps=") != std::string::npos,
          "jit:units render includes rows and deps");

    // Memory bound: 10k units with one dependency each <= 2 MB accounting.
    graph.clear_for_test();
    auto* dep_word = ja::DefineVersions::instance().word("ut6027_bulk");
    const auto bulk_dep = ad::dep_define_key(&dep_word->v);
    const auto bulk_ver = dep_word->v.load(std::memory_order_acquire);
    for (std::uint64_t i = 0; i < 10000; ++i) {
        const auto id = graph.intern(make_key(1000 + i, static_cast<std::uint32_t>(i),
                                              static_cast<std::uint32_t>(i + 1),
                                              static_cast<std::uint32_t>(i + 2)));
        if (!graph.publish({id, 0x6000 + i, {{bulk_dep, bulk_ver}}, 0, 0, 64, 0})) {
            CHECK(false, "bulk publish failed");
            break;
        }
    }
    const auto mem_stats = graph.stats();
    CHECK(mem_stats.units == 10000, "10k units interned");
    CHECK(mem_stats.graph_memory_bytes <= 2ull * 1024ull * 1024ull,
          "graph memory for 10k units <= 2 MB (got " +
              std::to_string(mem_stats.graph_memory_bytes) + ")");
    CHECK(graph.invalidate_define_cell(&dep_word->v, InvalidateReason::Rebind) == 10000,
          "bulk reverse invalidation hits all units");

    std::println("test_adaptive_units_6027: {}/{} passed", g_passed, g_passed + g_failed);
    return g_failed == 0 ? 0 : 1;
}
