// @category: unit
// @reason: Issues #6032/#6033/#6034/#6035 - invalidation heat halving,
// per-UnitKey deopt storm backoff, unified code budget eviction, trace/stats.

#include "test_harness.hpp"

#include "compiler/adaptive_jit.hh"
#include "compiler/jit_assumptions.hh"

#include <chrono>
#include <cstdint>
#include <string>

namespace ae = aura::compiler::adaptive;

int main() {
    using ae::InvalidateReason;
    using ae::UnitKey;
    auto& graph = ae::units();

    // Issue #6032: selective invalidation keeps unrelated units and halves heat.
    graph.clear_for_test();
    auto* wc = aura::compiler::jit_assume::DefineVersions::instance().word("ut_p8_c");
    auto* wb = aura::compiler::jit_assume::DefineVersions::instance().word("ut_p8_b");
    UnitKey a{1, 0, 1, 11, 1, 0};
    UnitKey b{1, 0, 1, 12, 1, 0};
    UnitKey c{1, 0, 1, 13, 1, 0};
    UnitKey d{1, 0, 1, 14, 1, 0};
    const auto aid = graph.publish_new(a, {ae::kInvalidUnit, 0x1001, {}, 0, 0, 512, 0})
                         ? graph.find(a)
                         : ae::kInvalidUnit;
    const auto bid = graph.intern(b);
    CHECK(graph.publish({bid, 0x1002, {{ae::dep_define_key(&wb->v), wb->v.load()}}, 0, 0, 512, 0}),
          "publish B");
    (void)aid;
    const auto cid =
        graph.publish_new(c, {ae::kInvalidUnit, 0x1003, {}, 0, 0, 512, 0}) ? graph.find(c) : 0;
    const auto did =
        graph.publish_new(
            d,
            {ae::kInvalidUnit, 0x1004, {{ae::dep_define_key(&wc->v), wc->v.load()}}, 0, 0, 512, 0})
            ? graph.find(d)
            : ae::kInvalidUnit;
    (void)cid;
    graph.note_heat(bid, 10);
    CHECK(graph.invalidate_define_cell(&wc->v, InvalidateReason::Rebind) == 1,
          "only D depends directly on C");
    const auto b_snap = graph.snapshot(bid);
    CHECK(b_snap.state == ae::UnitState::Live, "B stays live when only C word untouched");
    CHECK(graph.invalidate_dep(ae::dep_define_key(&wb->v), InvalidateReason::Rebind) == 1,
          "B invalidated through B dependency");
    const auto b_after = graph.snapshot(bid);
    CHECK(b_after.state == ae::UnitState::Invalidated, "B invalidated");
    CHECK(b_after.heat == 5, "heat halved on invalidation");
    const auto d_after = graph.snapshot(did);
    CHECK(d_after.state == ae::UnitState::Invalidated, "D depending on C invalidated");
    const auto a_after = graph.snapshot(graph.find(a));
    CHECK(a_after.state == ae::UnitState::Live, "A without dependency stays live");

    // Issue #6033: storm window, downgrade, exponential backoff and recovery.
    ae::storm_reset_for_test();
    UnitKey storm_key{2, 0, 2, 21, 1, 0};
    CHECK(ae::storm_check(storm_key, 1000).allow, "cold storm key allowed");
    for (int i = 0; i < 3; ++i)
        ae::storm_note_guard_failure(storm_key, 1000);
    auto sd = ae::storm_check(storm_key, 1001);
    CHECK(!sd.allow, "3 guard failures blacklist");
    CHECK(sd.retry_after_ms == 999, "first backoff 1s");
    CHECK(ae::storm_check(storm_key, 2001).allow, "backoff expires");
    for (int i = 0; i < 3; ++i)
        ae::storm_note_guard_failure(storm_key, 2001);
    sd = ae::storm_check(storm_key, 2002);
    CHECK(!sd.allow && sd.retry_after_ms == 1999, "second backoff doubles");
    ae::storm_note_compile_ok(storm_key);
    CHECK(ae::storm_check(storm_key, 2003).allow, "success clears storm");
    UnitKey rebind_key{2, 0, 2, 22, 1, 0};
    for (int i = 0; i < 3; ++i)
        ae::storm_note_rebind(rebind_key, 3000);
    CHECK(!ae::storm_check(rebind_key, 3001).allow, "rebind churn delays promotion");

    // Issue #6034: unified byte budget and cold eviction.
    graph.clear_for_test();
    ae::set_code_budget_for_test(16ull * 1024ull * 1024ull);
    for (std::uint64_t i = 0; i < 5000; ++i) {
        if (!ae::code_budget_admit(4096)) {
            std::uint64_t freed = 0;
            (void)ae::code_budget_evict_one(&freed);
        }
        UnitKey key{3 + i, 0, 3, static_cast<std::uint32_t>(100 + i), 1, 0};
        CHECK(graph.publish_new(key, {ae::kInvalidUnit, 0x2000 + i, {}, 0, 0, 4096, 0}),
              "publish budget unit");
    }
    const auto used = ae::code_budget_used();
    CHECK(used <= ae::code_budget_limit() * 11 / 10, "budget bounds live code bytes");
    CHECK(ae::adaptive_stats().code_evictions > 0, "eviction counter advances");
    ae::set_code_budget_for_test(0);

    // Issue #6035: trace ring and aggregated stats; bounded jit:units time.
    ae::trace_reset_for_test();
    ae::trace_event("tier2", "unit");
    ae::trace_event("deopt", "guard");
    const auto recent = ae::trace_recent(8);
    if (ae::trace_enabled())
        CHECK(recent.size() >= 2, "trace ring records events when enabled");
    graph.clear_for_test();
    for (std::uint64_t i = 0; i < 10000; ++i) {
        UnitKey key{10000 + i, 0, 10, static_cast<std::uint32_t>(i), 1, 0};
        graph.intern(key);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto rendered = graph.render_units(256);
    const auto us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(!rendered.empty() && rendered.find("unit=") != std::string::npos,
          "bounded jit:units render");
    CHECK(us < 10'000, "jit:units bounded render under 10 ms");
    const auto stats = ae::adaptive_stats();
    CHECK(stats.units_total >= 10000, "stats reports unit count");
    CHECK(stats.trace_events >= 2, "stats reports trace events");

    std::println("test_adaptive_runtime: {}/{} passed", aura::test::g_passed,
                 aura::test::g_passed + aura::test::g_failed);
    return aura::test::g_failed == 0 ? 0 : 1;
}
